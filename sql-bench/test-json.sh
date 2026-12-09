#!/usr/bin/env perl
# Copyright (c) 2026, MariaDB Corporation.
#
# This library is free software; you can redistribute it and/or
# modify it under the terms of the GNU Library General Public
# License as published by the Free Software Foundation; version 2
# of the License.
#
# This library is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
# Library General Public License for more details.
#
# You should have received a copy of the GNU Library General Public
# License along with this library; if not, write to the Free
# Software Foundation, Inc., 51 Franklin St, Fifth Floor, Boston,
# MA 02110-1335  USA
#
# Test of the speed of JSON functions.
#
# Every test runs one JSON function (or one JSON operation) over all
# rows of a table and prints one line:
#   Time for <tag> (<rows>): <timing>
# <rows> is the number of rows handled: the number of times the table
# was read or changed times its rows. For key lookups it is the number
# of queries. This lets compare-results --adjust compare runs with
# different --max-table-size.
#
# Tags are <function>[_<position>]_<size>_<type>[_chain<n>], where
#   position is first, mid or last (which key or array element is used)
#   size     is the size of each JSON document (00001K ... 32000K). The
#            numbers have leading zeros so that the tags sort by size.
#   type     is 1D, 2D, 5D (object of that depth) or A (array)
#   chain<n> means the function is applied n times, on its own result
#
# The main tables json_<size>_<1|2|5|array> are created at start.
# Use --skip-create to reuse tables from an earlier run and --skip-drop
# (--skip-delete) to keep them for the next run.
#

##################### Standard benchmark inits ##############################

use Cwd;
use DBI;
use Benchmark;
use POSIX qw(floor);
use Time::HiRes;

$opt_loop_count= 1;             # Not used; see the loop counts below
$scan_loop_count= 1;            # Scans, functions that read the whole doc
$path_loop_count= 10;           # Scans, path lookups and cheap functions
$modify_loop_count= 1;          # Scans with functions that build new JSON
$key_loop_count= 40000;         # Key lookups on a generated column
$numbers_loop_count= 1;         # Scans of the json_numbers table
$copy_loop_count= 1;            # Copying a table, text <-> JSON
$copy_max_loops= 64;            # Max copies of a table, see below
$update_loop_count= 1;          # Updates of all rows in a table
$opt_time_limit= 30;            # Estimate the time of longer tests
$rows_per_loop= 1;              # Rows handled per loop, see print_test_time()

$pwd= cwd(); $pwd= "." if ($pwd eq '');
require "$pwd/bench-init.pl" || die "Can't read Configuration file: $!\n";

if ($opt_small_test)
{
  $key_loop_count/= 100;
  $path_loop_count= 1;
}

####
#### Test configuration
####

#
# The sizes and types that are not run by default give about the same
# results as their neighbours. Use --json-sizes=all and --json-types=all
# to run all of them.
#
# [ tag part, size, run by default, short name for --json-sizes ]
@all_sizes= (["00001K", 1024, 1, "1K"], ["00004K", 4096, 0, "4K"],
             ["00016K", 16384, 0, "16K"], ["00064K", 65536, 0, "64K"],
             ["00128K", 131072, 1, "128K"], ["01000K", 1048576, 1, "1M"],
             ["02000K", 2097152, 0, "2M"], ["32000K", 33554432, 1, "32M"]);
# [ table name part, tag part, depth, run by default ]. Depth 0 is array.
@all_types= (["1", "1D", 1, 1], ["2", "2D", 2, 0], ["5", "5D", 5, 1],
             ["array", "A", 0, 1]);
# Tests that don't need all sizes are only run on tables of this size
$default_size= "00128K";
# The search tests are only run on tables of this size and type
$search_size= "01000K";
$search_type= "1D";

$opt_max_rows= 1000 if (!$opt_max_rows);
$opt_max_rows= 10 if ($opt_small_test && $opt_max_rows > 10);
$max_table_size= parse_size(defined($opt_max_table_size) ?
                            $opt_max_table_size : "1G");
$numbers_rows= $opt_small_test ? 1000 : 100000;
$json_type= $server->{'json_type'} || "json";
$json_cast= $server->{'json_cast'} || "cast(%s as json)";
$is_mariadb= ($server->version() =~ /MariaDB/i);

# Max number of different values the update tests change
$max_update_paths= 10000;

# Slot types in the JSON templates
$SLOT_STR= 0; $SLOT_NUM= 1; $SLOT_FIRST= 2; $SLOT_MID= 3; $SLOT_LAST= 4;

# String values for the JSON documents
@value_pool= map { base36(($_ * 2654435761 + 12345) % 3656158440062976, 10) }
  (0 .. 4095);

@sizes= filter_list(\@all_sizes, $opt_json_sizes, [0, 3], 2);
@types= filter_list(\@all_types, $opt_json_types, [0, 1], 3);

print "Testing the speed of JSON functions\n";
print "Max $opt_max_rows rows and " . size_str($max_table_size) .
  " of JSON data per table\n\n";

####
#### Connect and check which JSON functions the server supports
####

$dbh= $server->connect();
$start_time= new Benchmark;

#
# The server returns NULL for a JSON result that is longer than
# max_allowed_packet. Some functions return up to twice the size of the
# document, so skip the sizes where that could happen.
#

($max_packet)= $dbh->selectrow_array("select \@\@max_allowed_packet");
if ($max_packet)
{
  my (@skipped);
  @skipped= map { $_->[0] } grep { $_->[1] * 2 > $max_packet } @sizes;
  @sizes= grep { $_->[1] * 2 <= $max_packet } @sizes;
  print "max_allowed_packet is " . size_str($max_packet) .
    ", sizes skipped: " . join(", ", @skipped) . "\n\n" if (@skipped);
}

# If the size or type isn't used in this run, use the biggest size and
# the first type
$default_size= pick_tag(\@sizes, 0, $default_size, $sizes[-1]);
$search_size= pick_tag(\@sizes, 0, $search_size, $sizes[-1]);
$search_type= pick_tag(\@types, 1, $search_type, $types[0]);

#
# Functions that not all servers have. They are only tested if the
# limit json_func_<name> is set in server-cfg for this server and for
# all servers in --cmp. Tests that use them are not added to the group
# totals, so that the totals can be compared between servers.
#

%extension_functions= map { $_ => 1 }
  qw(json_compact json_detailed json_equals json_exists json_loose
     json_normalize json_query json_array_intersect json_key_value
     json_object_filter_keys json_object_to_array json_schema_valid);

%probe_sql=
(
  'json_array'              => "json_array(1)",
  'json_array_append'       => "json_array_append('[]','\$',1)",
  'json_array_insert'       => "json_array_insert('[]','\$[0]',1)",
  'json_array_intersect'    => "json_array_intersect('[1]','[1]')",
  'json_arrayagg'           => "(select json_arrayagg(1))",
  'json_cast'               => sprintf($json_cast, "'[1]'"),
  'json_compact'            => "json_compact('{}')",
  'json_contains'           => "json_contains('[1]','1')",
  'json_contains_path'      => "json_contains_path('{}','one','\$.a')",
  'json_depth'              => "json_depth('{}')",
  'json_detailed'           => "json_detailed('{}')",
  'json_equals'             => "json_equals('{}','{}')",
  'json_exists'             => "json_exists('{}','\$.a')",
  'json_extract'            => "json_extract('{}','\$.a')",
  'json_insert'             => "json_insert('{}','\$.a',1)",
  'json_key_value'          => "json_key_value('{}','\$')",
  'json_keys'               => "json_keys('{}')",
  'json_length'             => "json_length('{}')",
  'json_loose'              => "json_loose('{}')",
  'json_merge_patch'        => "json_merge_patch('{}','{}')",
  'json_merge_preserve'     => "json_merge_preserve('{}','{}')",
  'json_normalize'          => "json_normalize('{}')",
  'json_object'             => "json_object('a',1)",
  'json_object_filter_keys' => "json_object_filter_keys('{}','[]')",
  'json_object_to_array'    => "json_object_to_array('{}')",
  'json_objectagg'          => "(select json_objectagg('a',1))",
  'json_overlaps'           => "json_overlaps('{}','{}')",
  'json_pretty'             => "json_pretty('{}')",
  'json_query'              => "json_query('{}','\$')",
  'json_quote'              => "json_quote('a')",
  'json_remove'             => "json_remove('{\"a\":1}','\$.a')",
  'json_replace'            => "json_replace('{}','\$.a',1)",
  'json_schema_valid'       => "json_schema_valid('{}','{}')",
  'json_search'             => "json_search('{}','one','a')",
  'json_set'                => "json_set('{}','\$.a',1)",
  'json_table'              => "(select count(*) from json_table('[1]', " .
                               "'\$[*]' columns (v int path '\$')) as jt)",
  'json_type'               => "json_type('{}')",
  'json_unquote'            => "json_unquote('\"a\"')",
  'json_valid'              => "json_valid('{}')",
  'json_value'              => "json_value('{}','\$.a')",
  'path_double_wild'        => "json_extract('{}','\$**.a')",
  'path_last'               => "json_extract('[1]','\$[last]')",
  'path_range'              => "json_extract('[1,2]','\$[0 to 1]')",
);

#
# A function in %extension_functions is only tested if all servers in
# --cmp have it in their limits (see %extension_functions). The other
# functions are tested if this server has them.
#

foreach $name (sort keys %probe_sql)
{
  if ($extension_functions{$name} && !$limits->{"json_func_$name"})
  {
    push(@not_in_limits, $name);
    next;
  }
  $supported{$name}= probe($probe_sql{$name});
}
@missing= grep { !$supported{$_} } sort keys %supported;
print "Not in the limits of " .
  ($opt_cmp ? "all of $opt_cmp" : $opt_server) . ", tests skipped: " .
  join(", ", @not_in_limits) . "\n" if (@not_in_limits);
print "Not supported by the server, tests skipped: " .
  join(", ", @missing) . "\n" if (@missing);
print "\n" if (@not_in_limits || @missing);

####
#### Tests that are run on each JSON table
####
#
# name      Start of the tag
# need      Names in %probe_sql that must be supported
# types     'O' objects only, 'A' arrays only, undef for both
# min_depth Minimum depth for object tables
# pos       1 if the test is run for the first, mid and last position
# expr      sub($t, $pos) returning the expression. It is tested with
#           select sum(isnull(<expr>)) from <table>
# query     sub($t, $pos) returning a full query (instead of expr)
# chain     sub($t, $n) returning the expression chained $n times, or
#           undef if chaining doesn't make sense for this table
# group     Group for the totals at the end, if not the default one.
#           "" means that the test is not added to any group.
#

$new_value= "'zzzzzzzzzz'";

#
# Tests that build a new JSON document. They use $modify_loop_count
# instead of $scan_loop_count.
#

%modify_tests= map { $_ => 1 }
  qw(json_compact json_loose json_pretty json_normalize
     json_object_to_array json_key_value json_object_filter_keys
     json_array_intersect json_merge_patch json_merge_preserve json_set
     json_replace json_insert json_remove json_array_append
     json_array_insert);

#
# Tests that look up a value at a path, or that are cheap on a server
# that stores JSON in a binary format. They use $path_loop_count.
# json_contains searches the whole array on array tables, so it uses
# $scan_loop_count there.
#

%path_tests= map { $_ => 1 }
  qw(json_valid json_length json_type json_contains_path_all json_extract
     json_value json_unquote json_query json_exists json_contains_path
     json_contains json_extract_last_keyword json_extract_range
     sum_json_extract sum_json_value);
%array_scan_tests= map { $_ => 1 } qw(json_contains);

#
# Tests that are only run on the tables of $default_size, as
# <name>[_<position>]_<O|A>. Comparing an array with itself lets a
# server stop at the first element. This shows how the function works,
# but bigger documents don't add anything.
#

%default_size_tests= map { $_ => 1 }
  qw(json_overlaps_A json_contains_first_A);


@table_tests=
(
  # Whole document, no path
  { name => "json_valid", need => ["json_valid"],
    expr => sub { "json_valid(j)" } },
  { name => "json_depth", need => ["json_depth"],
    expr => sub { "json_depth(j)" } },
  { name => "json_length", need => ["json_length"],
    expr => sub { "json_length(j)" } },
  { name => "json_type", need => ["json_type"],
    expr => sub { "json_type(j)" } },
  # Not in a group: O(n^2) in the number of keys in MariaDB 10.11
  { name => "json_keys", need => ["json_keys"], types => 'O', group => "",
    expr => sub { "json_keys(j)" } },
  { name => "cast_char", need => [], group => "convert",
    expr => sub { "cast(j as char)" } },
  { name => "json_compact", need => ["json_compact"],
    expr => sub { "json_compact(j)" },
    chain => sub { chain_func("json_compact", $_[1]) } },
  { name => "json_loose", need => ["json_loose"],
    expr => sub { "json_loose(j)" },
    chain => sub { chain_func("json_loose", $_[1]) } },
  { name => "json_pretty", need => ["json_pretty"],
    expr => sub { "json_pretty(j)" },
    chain => sub { chain_func("json_pretty", $_[1]) } },
  { name => "json_normalize", need => ["json_normalize"],
    expr => sub { "json_normalize(j)" },
    chain => sub { chain_func("json_normalize", $_[1]) } },
  { name => "json_equals", need => ["json_equals"],
    expr => sub { "json_equals(j,j)" } },
  { name => "json_overlaps", need => ["json_overlaps"],
    expr => sub { "json_overlaps(j,j)" } },
  { name => "json_schema_valid", need => ["json_schema_valid"],
    expr => sub { "json_schema_valid('{\"type\": \"" .
                  ($_[0]->{depth} ? "object" : "array") . "\"}', j)" } },
  { name => "json_object_to_array", need => ["json_object_to_array"],
    types => 'O',
    expr => sub { "json_object_to_array(j)" } },
  { name => "json_key_value", need => ["json_key_value"], types => 'O',
    expr => sub { "json_key_value(j,'\$')" } },
  { name => "json_object_filter_keys", need => ["json_object_filter_keys"],
    types => 'O',
    expr => sub { "json_object_filter_keys(j, json_array('" .
                  $_[0]->{first_key} . "','" . $_[0]->{last_key} . "'))" } },
  { name => "json_array_intersect", need => ["json_array_intersect"],
    types => 'A',
    expr => sub { "json_array_intersect(j,j)" } },
  { name => "json_merge_patch", need => ["json_merge_patch"],
    expr => sub { merge_expr("json_merge_patch", $_[0], 1) },
    chain => sub { merge_expr("json_merge_patch", $_[0], $_[1]) } },
  { name => "json_merge_preserve", need => ["json_merge_preserve"],
    expr => sub { merge_expr("json_merge_preserve", $_[0], 1) },
    chain => sub { merge_expr("json_merge_preserve", $_[0], $_[1]) } },
  { name => "json_contains_path_all", need => ["json_contains_path"],
    expr => sub { "json_contains_path(j,'all','" .
                  join("','", map { $_[0]->{path}{$_} } @positions) .
                  "')" } },

  # Tests on the first, mid and last key or array element
  { name => "json_extract", need => ["json_extract"], pos => 1,
    expr => sub { "json_extract(j,'$_[0]->{path}{$_[1]}')" },
    chain => sub { chain_extract("json_extract", $_[0], $_[1], 0) } },
  { name => "json_value", need => ["json_value"], pos => 1,
    expr => sub { "json_value(j,'$_[0]->{path}{$_[1]}')" } },
  { name => "json_unquote", need => ["json_unquote", "json_extract"],
    pos => 1,
    expr => sub { "json_unquote(json_extract(j," .
                  "'$_[0]->{path}{$_[1]}'))" } },
  { name => "json_query", need => ["json_query"], pos => 1, min_depth => 2,
    types => 'O',
    expr => sub { "json_query(j,'" . parent_path($_[0]->{path}{$_[1]}) .
                  "')" },
    chain => sub { chain_extract("json_query", $_[0], $_[1], 1) } },
  { name => "json_exists", need => ["json_exists"], pos => 1,
    expr => sub { "json_exists(j,'$_[0]->{path}{$_[1]}')" } },
  { name => "json_contains_path", need => ["json_contains_path"], pos => 1,
    expr => sub { "json_contains_path(j,'one','$_[0]->{path}{$_[1]}')" } },
  { name => "json_contains", need => ["json_contains"], pos => 1,
    expr => sub
    {
      # Objects: value at a path. Arrays: search for the element.
      $_[0]->{depth} ?
        "json_contains(j,json_quote(k_$_[1]),'$_[0]->{path}{$_[1]}')" :
        "json_contains(j,json_quote(k_$_[1]))";
    } },
  { name => "json_search_one", need => ["json_search"], pos => 1,
    expr => sub { "json_search(j,'one',k_$_[1])" } },
  { name => "json_search_all", need => ["json_search"], pos => 1,
    expr => sub { "json_search(j,'all',k_$_[1])" } },
  { name => "json_set", need => ["json_set"], pos => 1,
    expr => sub { "json_set(j,'$_[0]->{path}{$_[1]}',$new_value)" },
    chain => sub { chain_modify("json_set", $_[0], $_[1], 1) } },
  { name => "json_replace", need => ["json_replace"], pos => 1,
    expr => sub { "json_replace(j,'$_[0]->{path}{$_[1]}',$new_value)" },
    chain => sub { chain_modify("json_replace", $_[0], $_[1], 1) } },
  { name => "json_insert", need => ["json_insert"], pos => 1, types => 'O',
    expr => sub { "json_insert(j,'" . parent_path($_[0]->{path}{$_[1]}) .
                  ".zzzzz',$new_value)" },
    chain => sub { chain_insert($_[0], $_[1]) } },
  { name => "json_remove", need => ["json_remove"], pos => 1,
    expr => sub { "json_remove(j,'$_[0]->{path}{$_[1]}')" },
    chain => sub { chain_modify("json_remove", $_[0], $_[1], 0) } },
  { name => "json_array_append", need => ["json_array_append"], pos => 1,
    expr => sub { "json_array_append(j,'$_[0]->{path}{$_[1]}',1)" },
    chain => sub { chain_modify("json_array_append", $_[0], $_[1], 2) } },
  { name => "json_array_insert", need => ["json_array_insert"], pos => 1,
    types => 'A',
    expr => sub { "json_array_insert(j,'" . insert_path($_[0], $_[1]) .
                  "',$new_value)" } },

  # Different kinds of path expressions
  { name => "json_extract_wild", need => ["json_extract"],
    expr => sub { "json_extract(j,'" . ($_[0]->{depth} ? "\$.*" : "\$[*]") .
                  "')" } },
  { name => "json_extract_double_wild", need => ["path_double_wild"],
    types => 'O',
    expr => sub { "json_extract(j,'\$**.$_[0]->{last_key}')" } },
  { name => "json_extract_last_keyword", need => ["path_last"], types => 'A',
    expr => sub { "json_extract(j,'\$[last]')" } },
  { name => "json_extract_range", need => ["path_range"], types => 'A',
    expr => sub { "json_extract(j,'\$[$_[0]->{mid_index} to " .
                  ($_[0]->{mid_index} + 9) . "]')" } },
  { name => "json_table", need => ["json_table"], types => 'A',
    query => sub { "select count(*) from $_[0]->{name}, json_table(j, " .
                   "'\$[*]' columns (v varchar(20) path '\$')) as jt" } },

  # Arithmetic on numbers stored in JSON
  { name => "sum_json_extract", need => ["json_extract"],
    query => sub { "select sum(json_extract(j,'$_[0]->{num_path}[0]') + " .
                   "json_extract(j,'$_[0]->{num_path}[1]')) " .
                   "from $_[0]->{name}" } },
  { name => "sum_json_value", need => ["json_value"],
    query => sub { "select sum(json_value(j,'$_[0]->{num_path}[0]') + " .
                   "json_value(j,'$_[0]->{num_path}[1]')) " .
                   "from $_[0]->{name}" } },
);

@positions= ("first", "mid", "last");

####
#### Tests that are not dependent on the JSON tables. These are run on
#### the table json_numbers with $numbers_rows rows.
####

@number_tests=
(
  { name => "json_object", need => ["json_object"],
    expr => "json_object('aaaaa', a, 'aaaab', 'abcdefghij')" },
  { name => "json_array", need => ["json_array"],
    expr => "json_array(a, 'abcdefghij')" },
  { name => "json_quote", need => ["json_quote"],
    expr => "json_quote(concat('abcdefghij', a))" },
  { name => "json_unquote", need => ["json_unquote"],
    expr => "json_unquote(concat('\"abcdefghij', a, '\"'))" },
  { name => "json_valid", need => ["json_valid"],
    expr => "json_valid(concat('{\"aaaaa\": ', a, '}'))" },
  { name => "cast_json", need => ["json_cast"],
    expr => sprintf($json_cast, "concat('[', a, ']')") },
  { name => "json_arrayagg", need => ["json_arrayagg"],
    query => "select length(json_arrayagg(a)) from json_numbers" },
  { name => "json_objectagg", need => ["json_objectagg"],
    query => "select length(json_objectagg(concat('k', a), a)) " .
             "from json_numbers" },
);

####
#### Create the tables
####

@tables= ();
foreach $size (@sizes)
{
  foreach $type (@types)
  {
    push(@tables, new_table($size, $type));
  }
}

#
# The template for a table can be big (one string per JSON value), so it
# is made and freed one table at a time
#

print "Creating tables\n" if (!$opt_skip_create);
create_numbers_table() if (!$opt_skip_create);
foreach $t (@tables)
{
  make_template($t);
  create_json_table($t) if (!$opt_skip_create);
  free_template($t);
}
print "\n" if (!$opt_skip_create);
check_tables() if ($opt_skip_create);

if ($is_mariadb)
{
  # JSON_ARRAYAGG() and JSON_OBJECTAGG() are limited by this in MariaDB
  $dbh->do("set session group_concat_max_len= 1024*1024*1024");
}

####
#### Run the tests
####

foreach $t (@tables)
{
  print "Testing table $t->{name}: $t->{rows} rows of " .
    size_str($t->{size}) . ", " .
    ($t->{depth} ? "objects of depth $t->{depth}" : "arrays") . "\n";
  run_read_test($t);
  foreach $test (@table_tests)
  {
    run_table_test($t, $test);
  }
  run_search_tests($t);
  run_scratch_tests($t);
  print "\n";
}

print "Tests without JSON tables ($numbers_rows rows)\n";
foreach $test (@number_tests)
{
  run_number_test($test);
}
print "\n";
print_group_totals();

####
#### Drop the tables
####

if (!$opt_skip_delete)
{
  foreach $t (@tables)
  {
    $dbh->do("drop table $t->{name}" . $server->{'drop_attr'});
  }
  $dbh->do("drop table json_numbers" . $server->{'drop_attr'});
}

$dbh->disconnect;
end_benchmark($start_time);


############################ HELP FUNCTIONS ##############################

#
# Parse a size like 64K, 1M or 1G
#

sub parse_size
{
  my ($str)= @_;
  my ($num, $unit);

  die "Wrong size: '$str'\n" if ($str !~ /^(\d+)([kmg]?)$/i);
  ($num, $unit)= ($1, lc($2));
  return $num * ($unit eq "k" ? 1024 : $unit eq "m" ? 1048576 :
                 $unit eq "g" ? 1073741824 : 1);
}


sub size_str
{
  my ($size)= @_;

  return ($size / 1073741824) . "G" if ($size >= 1073741824 &&
                                        !($size % 1073741824));
  return ($size / 1048576) . "M" if ($size >= 1048576 &&
                                     !($size % 1048576));
  return ($size / 1024) . "K" if ($size >= 1024 && !($size % 1024));
  return "$size bytes";
}


#
# Select elements from @$list. $filter is a comma separated list of
# names, which are matched against the fields in @$fields. Without a
# filter, the elements that have $default_field set are used. 'all'
# selects all elements.
#

sub filter_list
{
  my ($list, $filter, $fields, $default_field)= @_;
  my (%wanted, @res, $elem);

  return grep { $_->[$default_field] } @$list
    if (!defined($filter) || !length($filter));
  return @$list if (lc($filter) eq "all");
  %wanted= map { lc($_) => 1 } split(/,/, $filter);
  foreach $elem (@$list)
  {
    push(@res, $elem) if (grep { $wanted{lc($elem->[$_])} } @$fields);
  }
  die "No element matched '$filter'\n" if (!@res);
  return @res;
}


#
# Return $tag if an element of @$list has it in field $field, otherwise
# the tag of $default
#

sub pick_tag
{
  my ($list, $field, $tag, $default)= @_;

  return $tag if (grep { $_->[$field] eq $tag } @$list);
  return $default->[$field];
}


sub probe
{
  my ($expr)= @_;
  my ($sth, $res);

  $sth= $dbh->prepare("select $expr");
  $res= $sth && $sth->execute;
  $sth->finish if ($res);
  return $res ? 1 : 0;
}


sub want_test
{
  my ($tag)= @_;
  return !defined($opt_json_tests) || $tag =~ /$opt_json_tests/;
}


#
# Run a query $loops times and print the time.
# Returns 0 on error.
#

sub time_query
{
  my ($tag, $query, $loops, $args)= @_;
  my ($sth, $loop_time, $end_time, $i, $count, $estimated, $rows);

  print "$tag: $query\n" if ($opt_debug);
  if (!($sth= $dbh->prepare($query)))
  {
    print "Error for $tag: $DBI::errstr\nQuery: $query\n";
    return 0;
  }
  $count= 0;
  $loop_time= new Benchmark;
  for ($i= 1 ; $i <= $loops ; $i++)
  {
    $count++;
    if (!$sth->execute($args ? $args->($i) : ()))
    {
      print "Error for $tag: $DBI::errstr\nQuery: $query\n";
      die if ($opt_die_on_errors);
      $sth->finish;
      return 0;
    }
    $rows= $sth->fetchall_arrayref;
    if ($opt_debug && $i == 1 && $rows && @$rows)
    {
      print "$tag result: " .
        join(",", map { defined($_) ? $_ : "NULL" } @{$rows->[0]}) . "\n";
    }
    $end_time= new Benchmark;
    last if ($estimated= predict_query_time($loop_time, $end_time, \$count,
                                            $i, $loops));
  }
  $sth->finish;
  print_test_time($tag, $count, $estimated, $loop_time, $end_time);
  return 1;
}


#
# Print the time of a test and add it to the total of $test_group.
# $end_time is the estimated end time if $estimated is set. The count
# printed is $count times $rows_per_loop, the rows handled per loop.
#

sub print_test_time
{
  my ($tag, $count, $estimated, $loop_time, $end_time)= @_;
  my ($diff);

  $count*= $rows_per_loop;
  $diff= timediff($end_time, $loop_time);
  print_time($estimated);
  print " for $tag ($count): " . timestr($diff, "all") . "\n";
  return if (!$test_group);
  $group_time{$test_group}= $group_time{$test_group} ?
    Benchmark::timesum($group_time{$test_group}, $diff) : $diff;
  $group_count{$test_group}+= $count;
  $group_estimated{$test_group}= 1 if ($estimated);
}


#
# Print the total time of each group of similar tests. The groups only
# have tests that all servers can run, so they can be compared.
#

sub print_group_totals
{
  my ($group);

  print "Totals for groups of similar tests\n";
  foreach $group (sort keys %group_time)
  {
    print_time($group_estimated{$group});
    print " for total_$group ($group_count{$group}): " .
      timestr($group_time{$group}, "all") . "\n";
  }
  print "\n";
}


sub supported
{
  my ($need)= @_;
  foreach my $name (@$need)
  {
    return 0 if (!$supported{$name});
  }
  return 1;
}


####
#### Generating the JSON data
####
#
# All rows in a table have the same structure: the same keys in the same
# order. Only the values differ between rows. The structure is kept in a
# template: a list of values (slots) and the text between them.
# Most values are 10 character strings. Every 10th value is a 10 digit
# number and every 50th value is true, false or null.
# The documents are stored in the format MariaDB uses when it writes
# JSON, with ': ' and ', ' as separators. Modifying functions then
# don't change the size of the parts of the document they don't touch.
#

sub new_table
{
  my ($size, $type)= @_;
  my ($t, $rows);

  $rows= int($max_table_size / $size->[1]);
  $rows= 1 if ($rows < 1);
  $rows= $opt_max_rows if ($rows > $opt_max_rows);
  $t= { name => "json_$size->[0]_$type->[0]",
        tag => "$size->[0]_$type->[1]", size_tag => $size->[0],
        type_tag => $type->[1],
        size => $size->[1], depth => $type->[2], rows => $rows };
  # Scan tests are run more times on smaller tables, so that each test
  # reads about $max_table_size bytes of JSON
  $t->{loop_factor}= $opt_small_test ? 1 :
    max(1, int($max_table_size / ($rows * $size->[1])));
  return $t;
}


sub key_name
{
  my ($n)= @_;
  my ($name, $i);

  $name= "";
  for ($i= 0 ; $i < 5 ; $i++)
  {
    $name= chr(ord('a') + $n % 26) . $name;
    $n= int($n / 26);
  }
  return $name;
}


sub add_text
{
  my ($t, $text)= @_;
  $t->{pieces}[-1].= $text;
  $t->{cur_size}+= length($text);
}


sub add_value
{
  my ($t, $path)= @_;
  my ($n);

  $n= $t->{values}++;
  if ($n % 50 == 27)
  {
    add_text($t, ("true", "false", "null")[int($n / 50) % 3]);
    return;
  }
  push(@{$t->{types}}, ($n % 10 == 3) ? $SLOT_NUM : $SLOT_STR);
  push(@{$t->{paths}}, $path);
  push(@{$t->{pieces}}, "");
  $t->{cur_size}+= ($n % 10 == 3) ? 10 : 12;
}


#
# Add an object of depth $depth - $level + 1 that is about $budget bytes
#

sub add_object
{
  my ($t, $level, $budget, $path)= @_;
  my ($start, $n, $child, $min_child, $key);

  $start= $t->{cur_size};
  $n= 0;
  add_text($t, "{");
  if ($level == $t->{depth})
  {
    do
    {
      $key= key_name($n);
      add_text($t, ($n ? ", " : "") . "\"$key\": ");
      add_value($t, "$path.$key");
      $n++;
    } while ($t->{cur_size} - $start + 24 <= $budget);
  }
  else
  {
    $min_child= 30 * ($t->{depth} - $level);
    $child= int(($budget - 2) / $t->{fan_out});
    $child= $min_child if ($child < $min_child);
    do
    {
      $key= key_name($n);
      add_text($t, ($n ? ", " : "") . "\"$key\": ");
      add_object($t, $level + 1,
                 min($child, $budget - ($t->{cur_size} - $start) - 1),
                 "$path.$key");
      $n++;
    } while ($budget - ($t->{cur_size} - $start) - 1 >= $min_child + 9);
  }
  add_text($t, "}");
}


sub add_array
{
  my ($t, $budget)= @_;
  my ($n);

  $n= 0;
  add_text($t, "[");
  do
  {
    add_text($t, ", ") if ($n);
    add_value($t, "\$[$n]");
    $n++;
  } while ($t->{cur_size} + 14 + 1 <= $budget);
  add_text($t, "]");
  $t->{elements}= $n;
}


sub parent_path
{
  my ($path)= @_;
  $path =~ s/(\.[a-z]+|\[\d+\])$//;
  return $path;
}


sub last_key
{
  my ($path)= @_;
  return $path =~ /\.([a-z]+)$/ ? $1 : "";
}


sub make_template
{
  my ($t)= @_;
  my (@str_slots, @num_slots, $i, %index_slot, $pos);

  $t->{pieces}= [""];
  $t->{types}= [];
  $t->{paths}= [];
  $t->{values}= 0;
  $t->{cur_size}= 0;
  if ($t->{depth})
  {
    # Number of values per object so that fan_out ** depth values fill
    # the document
    $t->{fan_out}= int(($t->{size} / 23) ** (1 / $t->{depth}) + 0.5);
    $t->{fan_out}= 2 if ($t->{fan_out} < 2);
    add_object($t, 1, $t->{size}, "\$");
  }
  else
  {
    add_array($t, $t->{size});
  }
  $t->{json_size}= $t->{cur_size};

  for ($i= 0 ; $i <= $#{$t->{types}} ; $i++)
  {
    push(@str_slots, $i) if ($t->{types}[$i] == $SLOT_STR);
    push(@num_slots, $i) if ($t->{types}[$i] == $SLOT_NUM);
  }
  # The first, mid and last string values have a unique value per row
  # and are indexed through a generated column
  $t->{slot}{first}= $str_slots[0];
  $t->{slot}{mid}= $str_slots[int($#str_slots / 2)];
  $t->{slot}{last}= $str_slots[-1];
  $t->{types}[$t->{slot}{first}]= $SLOT_FIRST;
  $t->{types}[$t->{slot}{mid}]= $SLOT_MID;
  $t->{types}[$t->{slot}{last}]= $SLOT_LAST;
  foreach $pos ("first", "mid", "last")
  {
    $t->{path}{$pos}= $t->{paths}[$t->{slot}{$pos}];
    $index_slot{$t->{slot}{$pos}}= 1;
  }
  $t->{mid_index}= ($t->{path}{mid} =~ /^\$\[(\d+)\]$/) ? $1 : 0;
  $t->{first_key}= last_key($t->{path}{first});
  $t->{last_key}= last_key($t->{path}{last});
  # The last three string values, used for chained modifications
  $t->{chain_paths}= [ map { $t->{paths}[$_] } reverse(@str_slots[-3..-1]) ];
  # Two numbers for the arithmetic tests
  @num_slots= (0, 0) if (!@num_slots);
  push(@num_slots, $num_slots[0]) if (@num_slots == 1);
  $t->{num_path}= [ $t->{paths}[$num_slots[0]], $t->{paths}[$num_slots[1]] ];
  # String values that are not indexed, used by the update tests
  @str_slots= grep { !$index_slot{$_} } @str_slots;
  splice(@str_slots, $max_update_paths) if (@str_slots > $max_update_paths);
  $t->{update_paths}= [ map { $t->{paths}[$_] } @str_slots ];
}


sub free_template
{
  my ($t)= @_;
  delete @$t{"pieces", "types", "paths"};
}


#
# Pseudo random values. They are the same in every run.
#

sub base36
{
  my ($n, $length)= @_;
  my ($res, $digit);

  $res= "";
  while (length($res) < $length)
  {
    $digit= $n % 36;
    $res= chr($digit < 10 ? ord('0') + $digit : ord('a') + $digit - 10) .
      $res;
    $n= int($n / 36);
  }
  return $res;
}


#
# A value that is unique for each row. $which is 0, 1 or 2 for the first,
# mid and last indexed value.
#

sub unique_value
{
  my ($row, $which)= @_;
  return base36(($row * 2654435761 + $which * 1000000007) %
                3656158440062976, 10);
}


sub make_row
{
  my ($t, $row)= @_;
  my ($pieces, $types, $doc, $i, $n, @unique);

  $pieces= $t->{pieces};
  $types= $t->{types};
  @unique= ("", "", '"' . unique_value($row, 0) . '"',
            '"' . unique_value($row, 1) . '"',
            '"' . unique_value($row, 2) . '"');
  $doc= $pieces->[0];
  $n= scalar(@$types);
  for ($i= 0 ; $i < $n ; $i++)
  {
    if ($types->[$i] == $SLOT_STR)
    {
      $doc.= '"' . $value_pool[($row * 31 + $i) & 4095] . '"';
    }
    elsif ($types->[$i] == $SLOT_NUM)
    {
      $doc.= 1000000000 + (($row * 2654435761 + $i * 40503) % 1000000000);
    }
    else
    {
      $doc.= $unique[$types->[$i]];
    }
    $doc.= $pieces->[$i + 1];
  }
  return $doc;
}


####
#### Table handling
####

sub json_table_fields
{
  my ($t)= @_;
  my (@fields, $pos);

  @fields= ("a int not null auto_increment", "j $json_type");
  foreach $pos (@positions)
  {
    push(@fields, "k_$pos varchar(20) collate utf8mb4_bin as " .
         "(json_value(j,'$t->{path}{$pos}')) stored");
  }
  return @fields;
}


sub json_table_keys
{
  return ("primary key (a)", map { "key k_$_ (k_$_)" } @positions);
}


sub create_json_table
{
  my ($t)= @_;
  my (@fields, @keys, $rows_per_insert, $row, $query, $loop_time,
      $end_time, $i);

  @fields= json_table_fields($t);
  @keys= json_table_keys();
  $dbh->do("drop table if exists $t->{name}");
  do_many($dbh, $server->create($t->{name}, \@fields, \@keys));

  # Insert at most 16M of data per statement
  $rows_per_insert= int(min(16 * 1048576, $max_packet / 2) /
                        $t->{json_size});
  $rows_per_insert= 1 if ($rows_per_insert < 1);

  $loop_time= new Benchmark;
  for ($row= 1 ; $row <= $t->{rows} ; $row+= $rows_per_insert)
  {
    $query= "insert into $t->{name} (j) values ";
    for ($i= $row ; $i < $row + $rows_per_insert && $i <= $t->{rows} ; $i++)
    {
      $query.= "," if ($i != $row);
      $query.= "('" . make_row($t, $i) . "')";
    }
    do_query($dbh, $query);
  }
  $end_time= new Benchmark;
  print "Time for create_$t->{tag} ($t->{rows}): " .
    timestr(timediff($end_time, $loop_time), "all") . "\n";
}


sub create_numbers_table
{
  my ($row, $query, $i);

  $dbh->do("drop table if exists json_numbers");
  do_many($dbh, $server->create("json_numbers", ["a int not null"],
                                ["primary key (a)"]));
  for ($row= 1 ; $row <= $numbers_rows ; $row+= 1000)
  {
    $query= "insert into json_numbers values " .
      join(",", map { "($_)" } ($row .. min($row + 999, $numbers_rows)));
    do_query($dbh, $query);
  }
}


sub check_tables
{
  my ($t, $rows);

  foreach $t (@tables, { name => "json_numbers", rows => $numbers_rows })
  {
    ($rows)= $dbh->selectrow_array("select count(*) from $t->{name}");
    die "Table $t->{name} is missing or has wrong number of rows. " .
      "Run without --skip-create\n"
      if (!defined($rows) || $rows != $t->{rows});
  }
}


####
#### Running the tests
####

#
# The baseline: read all JSON documents without looking at them.
# On a server that stores JSON as text, JSON_VALID() has to parse the
# document, so LENGTH() is used. On a server with a binary format,
# LENGTH() has to convert the document to text, so JSON_VALID() is used.
# On the tables of $default_size, both are also run on all servers to
# show the difference.
#

sub run_read_test
{
  my ($t)= @_;
  my ($tag, $query, $loops, $test);

  $loops= $path_loop_count * $t->{loop_factor};
  $tag= "read_$t->{tag}";
  if (want_test($tag))
  {
    $query= "select sum(" .
      ($server->{'json_read_requires_validation'} ? "length(j)" :
                                                    "json_valid(j)") .
      ") from $t->{name}";
    # The first run is to get the table into the cache
    fetch_all_rows($dbh, $query);
    $test_group= "read";
    $rows_per_loop= $t->{rows};
    time_query($tag, $query, $loops);
  }
  return if ($t->{size_tag} ne $default_size);
  $test_group= "";
  $rows_per_loop= $t->{rows};
  foreach $test (["length", "length(j)"], ["valid", "json_valid(j)"])
  {
    $tag= "read_$test->[0]_$t->{tag}";
    next if (!want_test($tag));
    time_query($tag, "select sum($test->[1]) from $t->{name}", $loops);
  }
}


#
# Returns modify, path or scan: the kind of loop count a test uses
#

sub test_class
{
  my ($test, $t)= @_;

  return "modify" if ($modify_tests{$test->{name}});
  return "scan" if (!$t->{depth} && $array_scan_tests{$test->{name}});
  return $path_tests{$test->{name}} ? "path" : "scan";
}


#
# Returns the group of a test for the totals, or "" if it is not in a
# group
#

sub test_group
{
  my ($test, $class)= @_;
  my ($name);

  foreach $name (@{$test->{need}})
  {
    return "" if ($extension_functions{$name});
  }
  return defined($test->{group}) ? $test->{group} : $class;
}


sub run_table_test
{
  my ($t, $test)= @_;
  my ($pos, $name, $tag, $expr, $query, $n, $loops, $class, $group);

  return if ($test->{types} && ($test->{types} eq 'O') != ($t->{depth} > 0));
  return if ($test->{min_depth} && $t->{depth} < $test->{min_depth});
  return if (!supported($test->{need}));
  $class= test_class($test, $t);
  $loops= ($class eq "modify" ? $modify_loop_count :
           $class eq "path" ? $path_loop_count : $scan_loop_count) *
    $t->{loop_factor};
  $group= test_group($test, $class);
  $rows_per_loop= $t->{rows};

  foreach $pos ($test->{pos} ? @positions : (undef))
  {
    $name= $test->{name} . (defined($pos) ? "_$pos" : "");
    $tag= "${name}_$t->{tag}";
    next if (!want_test($tag));
    $test_group= $group;
    if ($default_size_tests{$name . ($t->{depth} ? "_O" : "_A")})
    {
      next if ($t->{size_tag} ne $default_size);
      $test_group= "";
    }
    if ($test->{query})
    {
      $query= $test->{query}->($t, $pos);
    }
    else
    {
      $query= "select sum(isnull(" . $test->{expr}->($t, $pos) .
        ")) from $t->{name}";
    }
    run_scan_test($t, $tag, $query, $loops);
  }
  return if (!$test->{chain});
  $test_group= test_group($test, "chain");
  for ($n= 2 ; $n <= 3 ; $n++)
  {
    $tag= "$test->{name}_$t->{tag}_chain$n";
    next if (!want_test($tag));
    next if (!defined($expr= $test->{chain}->($t, $n)));
    $query= "select sum(isnull($expr)) from $t->{name}";
    run_scan_test($t, $tag, $query, $loops);
  }
}


#
# Search for a value in each row, once with the generated column and once
# with the JSON expression the column is defined with. The second one
# shows if the optimizer can use the index for the expression.
# The size and depth of the documents don't change the results much, so
# this is only done on the table of $search_size and $search_type.
#

sub run_search_tests
{
  my ($t)= @_;
  my ($pos, $which, $tag, $loops, $rows);

  return if (!supported(["json_value"]));
  return if ($t->{size_tag} ne $search_size ||
             $t->{type_tag} ne $search_type);
  $rows= $t->{rows};
  $which= 0;
  foreach $pos (@positions)
  {
    my $w= $which++;
    my $args= sub { (unique_value(($_[0] - 1) % $rows + 1, $w)) };

    $tag= "search_col_${pos}_$t->{tag}";
    if (want_test($tag))
    {
      $loops= $key_loop_count;
      $test_group= "key";
      $rows_per_loop= 1;
      time_query($tag, "select count(*) from $t->{name} where k_$pos=?",
                 $loops, $args);
    }
    $tag= "search_expr_${pos}_$t->{tag}";
    if (want_test($tag))
    {
      $loops= $path_loop_count * $t->{loop_factor};
      $test_group= "path";
      $rows_per_loop= $rows;
      time_query($tag, "select count(*) from $t->{name} where " .
                 "json_value(j,'$t->{path}{$pos}')=?", $loops, $args);
    }
  }
}


sub run_number_test
{
  my ($test)= @_;
  my ($tag, $query);

  return if (!supported($test->{need}));
  $tag= "$test->{name}_numbers";
  return if (!want_test($tag));
  $query= $test->{query} ||
    "select sum(isnull($test->{expr})) from json_numbers";
  $test_group= "numbers";
  $rows_per_loop= $numbers_rows;
  time_query($tag, $query, $numbers_loop_count);
}


####
#### Tests that copy and modify a JSON table. They are run on scratch
#### tables, so the main tables are never changed.
####

#
# Run a statement $loops times and print the time.
#   $sql      sub($loop) returning the statement for loop number $loop
#   $setup    Optional sub($loop) that is run before each statement. It
#             is part of the time, so it should be cheap.
#

sub time_statements
{
  my ($tag, $loops, $sql, $setup)= @_;
  my ($loop_time, $end_time, $i, $count, $estimated, $query);

  $count= 0;
  $loop_time= new Benchmark;
  for ($i= 1 ; $i <= $loops ; $i++)
  {
    $count++;
    $setup->($i) if ($setup);
    $query= $sql->($i);
    print "$tag: $query\n" if ($opt_debug && $i == 1);
    if (!$dbh->do($query))
    {
      print "Error for $tag: $DBI::errstr\nQuery: $query\n";
      die if ($opt_die_on_errors);
      return 0;
    }
    $end_time= new Benchmark;
    last if ($estimated= predict_query_time($loop_time, $end_time, \$count,
                                            $i, $loops));
  }
  print_test_time($tag, $count, $estimated, $loop_time, $end_time);
  return 1;
}


sub create_scratch_table
{
  my ($name, $type)= @_;

  $dbh->do("drop table if exists $name");
  do_many($dbh, $server->create($name, ["a int not null", "j $type"],
                                ["primary key (a)"]));
}


#
# A string value with $length characters that is different for each
# loop
#

sub update_value
{
  my ($loop, $length)= @_;
  return "'" . sprintf("u%0*d", $length - 1, $loop) . "'";
}


sub json_size
{
  my ($table)= @_;
  my ($size)= $dbh->selectrow_array("select sum(length(j)) from $table");
  return $size || 0;
}


#
# Tests that copy and update the table $t. They are done on scratch
# tables, so the main tables are never changed. The tests are:
#   copy_json       INSERT ... SELECT of the table into a JSON table
#   json_to_text    The same into a LONGTEXT table, with CAST(j AS CHAR)
#   text_to_text    LONGTEXT to LONGTEXT. No JSON is involved, so this
#                   shows the cost of copying the data itself.
#   text_to_json    LONGTEXT to JSON, with the server's JSON cast
#   update_equal, update_shorter, update_longer
#                   JSON_SET() of one value in all rows, to a new string
#                   that has the same length, is 2 characters shorter
#                   or is 2 characters longer. This shows if the server
#                   can change the document in place.
#   update_spaced, update_compact
#                   JSON_SET() of the first and the last value, one 2
#                   characters longer and one 2 characters shorter, so
#                   the size doesn't change. Done on the stored format
#                   and on a JSON_COMPACT() copy.
#   add_json_index  ALTER TABLE that adds an indexed stored generated
#                   column for the mid value. This is done once.
# The copy tests are in group "convert", the others in group "update"
# (update_compact in none). The copies and updates are done
# $copy_loop_count and $update_loop_count times loop_factor, so that
# each test handles about --max-table-size bytes of JSON. The copies are
# done at most $copy_max_loops times: with small documents a copy costs
# per row, not per byte, and a 1K table would be copied 262 times for
# 256M, which takes more than $opt_time_limit seconds.
#

sub run_scratch_tests
{
  my ($t)= @_;
  my ($tag, $loops, $paths, $n_paths, $first, $last, $before, $after,
      $size);

  $loops= min($copy_loop_count * $t->{loop_factor}, $copy_max_loops);
  $test_group= "convert";
  $rows_per_loop= $t->{rows};
  create_scratch_table("json_scratch", $json_type);
  create_scratch_table("json_scratch_text", "longtext");
  create_scratch_table("json_scratch_text2", "longtext");

  # Copy the table. The last copy is used by the following tests.
  $tag= "copy_json_$t->{tag}";
  time_statements($tag, $loops,
                  sub { "insert into json_scratch select a, j " .
                        "from $t->{name}" },
                  sub { $dbh->do("truncate table json_scratch") })
    if (want_test($tag));
  $dbh->do("insert into json_scratch select a, j from $t->{name}")
    if (!want_test($tag));

  # JSON -> text, text -> text and text -> JSON
  $tag= "json_to_text_$t->{tag}";
  time_statements($tag, $loops,
                  sub { "insert into json_scratch_text " .
                        "select a, cast(j as char) from json_scratch" },
                  sub { $dbh->do("truncate table json_scratch_text") })
    if (want_test($tag));
  $dbh->do("insert into json_scratch_text select a, cast(j as char) " .
           "from json_scratch")
    if (!want_test($tag));

  $tag= "text_to_text_$t->{tag}";
  time_statements($tag, $loops,
                  sub { "insert into json_scratch_text2 " .
                        "select a, j from json_scratch_text" },
                  sub { $dbh->do("truncate table json_scratch_text2") })
    if (want_test($tag));

  $tag= "text_to_json_$t->{tag}";
  time_statements($tag, $loops,
                  sub { "insert into json_scratch select a, " .
                        sprintf($json_cast, "j") .
                        " from json_scratch_text" },
                  sub { $dbh->do("truncate table json_scratch") })
    if (supported(["json_cast"]) && want_test($tag));
  if (!supported(["json_cast"]) || !want_test($tag))
  {
    $dbh->do("truncate table json_scratch");
    $dbh->do("insert into json_scratch select a, j from $t->{name}");
  }

  #
  # Update one value in all rows. Each loop changes the next value in
  # the document and sets it to a new string, so an update is never a
  # no-op.
  #
  $test_group= "update";
  if (supported(["json_set"]))
  {
    $paths= $t->{update_paths};
    $n_paths= scalar(@$paths);
    $loops= $update_loop_count * $t->{loop_factor};
    foreach my $test (["equal", 10], ["shorter", 8], ["longer", 12])
    {
      my ($name, $length)= @$test;
      $tag= "update_${name}_$t->{tag}";
      next if (!want_test($tag));
      $dbh->do("truncate table json_scratch");
      $dbh->do("insert into json_scratch select a, j from $t->{name}");
      time_statements($tag, $loops,
                      sub { "update json_scratch set j= json_set(j,'" .
                            $paths->[($_[0] - 1) % $n_paths] . "'," .
                            update_value($_[0], $length) . ")" });
    }
  }

  #
  # Make the first value 2 characters longer and the last value 2
  # characters shorter, and the other way around in every second loop.
  # This is done once on the table in the stored format, with spaces
  # after ':' and ',', and once on a compact copy.
  #
  if (supported(["json_set"]))
  {
    $first= $t->{path}{first};
    $last= $t->{path}{last};
    $loops= $update_loop_count * $t->{loop_factor};
    foreach my $format ("spaced", "compact")
    {
      $tag= "update_${format}_$t->{tag}";
      next if (!want_test($tag));
      next if ($format eq "compact" && !supported(["json_compact"]));
      # Not all servers have JSON_COMPACT(), so it is not in the totals
      $test_group= $format eq "compact" ? "" : "update";
      $dbh->do("truncate table json_scratch");
      $dbh->do("insert into json_scratch select a, " .
               ($format eq "compact" ? "json_compact(j)" : "j") .
               " from $t->{name}");
      $before= json_size("json_scratch");
      time_statements($tag, $loops,
                      sub
                      {
                        my $odd= $_[0] & 1;
                        "update json_scratch set j= json_set(j,'$first'," .
                          update_value($_[0], $odd ? 12 : 8) . ",'$last'," .
                          update_value($_[0], $odd ? 8 : 12) . ")";
                      });
      $after= json_size("json_scratch");
      print "Size of $format table before and after: $before $after\n";
    }
  }

  # Add an indexed generated column for the mid value
  $tag= "add_json_index_$t->{tag}";
  $test_group= "update";
  if (want_test($tag) && supported(["json_value"]))
  {
    $dbh->do("truncate table json_scratch");
    $dbh->do("insert into json_scratch select a, j from $t->{name}");
    time_statements($tag, 1,
                    sub { "alter table json_scratch add column " .
                          "k varchar(20) collate utf8mb4_bin as " .
                          "(json_value(j,'$t->{path}{mid}')) stored, " .
                          "add key (k)" });
  }

  foreach my $name ("json_scratch", "json_scratch_text",
                    "json_scratch_text2")
  {
    $dbh->do("drop table $name" . $server->{'drop_attr'});
  }
}


#
# Add a statement timeout to a SELECT
#

sub with_timeout
{
  my ($query, $secs)= @_;

  return "set statement max_statement_time=$secs for $query"
    if ($is_mariadb);
  $query =~ s/^select /select \/*+ MAX_EXECUTION_TIME(${secs}000) *\/ /i;
  return $query;
}


#
# Run a scan test on a JSON table.
# Some functions are much slower than linear in the document size. The
# query is first run with a timeout on about 1M of JSON (at least one
# row) to get the time per row. If that times out, the test is skipped.
# If one loop over the table would take longer than $opt_time_limit, the
# table is scanned in parts, so that predict_query_time() can estimate
# the time for the whole test when it takes longer than $opt_time_limit.
#

sub run_scan_test
{
  my ($t, $tag, $query, $loops)= @_;
  my ($start, $row_time, $probe_rows, $part_rows);

  $probe_rows= min($t->{rows}, max(1, int(1048576 / $t->{size})));
  $start= Time::HiRes::time();
  if (!$dbh->do(with_timeout("$query where $t->{name}.a <= $probe_rows",
                             $opt_time_limit)))
  {
    print "Note: $tag skipped, $probe_rows rows take more than " .
      "$opt_time_limit seconds or fail: $DBI::errstr\n";
    return;
  }
  $row_time= (Time::HiRes::time() - $start) / $probe_rows;
  if ($row_time * $t->{rows} <= $opt_time_limit)
  {
    time_query($tag, $query, $loops);
    return;
  }
  # Parts that take about a tenth of the time limit
  $part_rows= max(1, int($opt_time_limit / 10 / $row_time));
  time_query_parts($t, $tag, $query, $loops, $part_rows);
}


#
# Run a query $loops times on all rows of a table, $part_rows rows at a
# time, and print the time. If it takes longer than $opt_time_limit, the
# time for all loops is estimated. The count is the number of loops over
# the whole table, so it is the same as when time_query() is used.
#

sub time_query_parts
{
  my ($t, $tag, $query, $loops, $part_rows)= @_;
  my ($sth, $parts, $total, $part, $loop_time, $end_time, $i, $count,
      $estimated);

  $query.= " where $t->{name}.a between ? and ?";
  print "$tag: $query\n" if ($opt_debug);
  if (!($sth= $dbh->prepare($query)))
  {
    print "Error for $tag: $DBI::errstr\nQuery: $query\n";
    return 0;
  }
  $parts= int(($t->{rows} + $part_rows - 1) / $part_rows);
  $total= $loops * $parts;
  $count= 0;
  $loop_time= new Benchmark;
  for ($i= 1 ; $i <= $total ; $i++)
  {
    $count++;
    $part= ($i - 1) % $parts;
    if (!$sth->execute($part * $part_rows + 1, ($part + 1) * $part_rows))
    {
      print "Error for $tag: $DBI::errstr\nQuery: $query\n";
      die if ($opt_die_on_errors);
      $sth->finish;
      return 0;
    }
    $sth->fetchall_arrayref;
    $end_time= new Benchmark;
    last if ($estimated= predict_query_time($loop_time, $end_time, \$count,
                                            $i, $total));
  }
  $sth->finish;
  print_test_time($tag, $loops, $estimated, $loop_time, $end_time);
  return 1;
}


####
#### Building chained expressions
####

sub chain_func
{
  my ($func, $n)= @_;
  my ($expr);

  $expr= "j";
  $expr= "$func($expr)" while ($n--);
  return $expr;
}


#
# Apply a modifying function $n times on the last string values.
# $value: 0 no value argument, 1 a new string, 2 a number
#

sub chain_modify
{
  my ($func, $t, $n, $value)= @_;
  my ($expr, $i);

  $expr= "j";
  for ($i= 0 ; $i < $n ; $i++)
  {
    $expr= "$func($expr,'$t->{chain_paths}[$i]'" .
      ($value == 1 ? ",$new_value" : $value == 2 ? ",1" : "") . ")";
  }
  return $expr;
}


sub chain_insert
{
  my ($t, $n)= @_;
  my ($expr, $i, $parent);

  $parent= parent_path($t->{path}{last});
  $expr= "j";
  for ($i= 0 ; $i < $n ; $i++)
  {
    $expr= "json_insert($expr,'$parent.zzzz" . chr(ord('a') + $i) .
      "',$new_value)";
  }
  return $expr;
}


#
# Walk down to the last value one level per call:
#   json_extract(json_extract(j,'$.k1'),'$.k2.k3')
# For json_query ($to_parent) the walk ends at the object holding the
# last value.
#

sub chain_extract
{
  my ($func, $t, $n, $to_parent)= @_;
  my (@keys, $expr, $i);

  return undef if (!$t->{depth});
  @keys= split(/\./, $t->{path}{last});
  shift(@keys);                                 # Remove '$'
  pop(@keys) if ($to_parent);
  return undef if (@keys < $n);
  $expr= "j";
  for ($i= 0 ; $i < $n - 1 ; $i++)
  {
    $expr= "$func($expr,'\$.$keys[$i]')";
  }
  return "$func($expr,'\$." . join(".", @keys[$n - 1 .. $#keys]) . "')";
}


sub merge_expr
{
  my ($func, $t, $n)= @_;
  my ($expr, $i, $doc);

  $expr= "j";
  for ($i= 0 ; $i < $n ; $i++)
  {
    $doc= $t->{depth} ? "'{\"zzzz" . chr(ord('a') + $i) . "\": 1}'" : "'[1]'";
    $expr= "$func($expr,$doc)";
  }
  return $expr;
}


sub insert_path
{
  my ($t, $pos)= @_;
  return "\$[0]" if ($pos eq "first");
  return "\$[$t->{mid_index}]" if ($pos eq "mid");
  return "\$[$t->{elements}]";
}
