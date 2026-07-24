# -*- cperl -*-
# Copyright (c) 2008, 2013, Oracle and/or its affiliates. All rights reserved.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1335  USA

package My::CoreDump;

use strict;
use Carp;
use My::Platform;
use Text::Wrap;
use Data::Dumper;

use File::Temp qw/ tempfile tempdir /;
use File::Find;
use File::Basename;
use mtr_results;
use mtr_report;

my %opts;
my %config;
my $help = "\n\nOptions for printing core dumps\n\n";

sub register_opt($$$) {
  my ($name, $format, $msg)= @_;
  my @names= split(/\|/, $name);
  my $option_name= $names[0];
  $option_name=~ s/-/_/;
  $opts{$name. $format}= \$config{$option_name};
  $help.= wrap(sprintf("  %-23s", join(', ', @names)), ' 'x25, "$msg\n");
}

# To preserve order we use array instead of hash
my @print_formats= (
  short => {
    description => "Failing stack trace",
    codes => {}
  },
  medium => {
    description => "All stack traces",
    codes => {}
  },
  detailed => {
    description => "All stack traces with debug context",
    codes => {}
  },
  custom => {
    description => "Custom gdb script for printing stack"
  },
  # 'no' must be last (check generated help)
  no => {
    description => "Skip stack trace printing"
  }
);

# TODO: make class for each {method, get_code}
my @print_methods= (IS_WINDOWS) ? (cdb => { method => \&_cdb }) : (
  gdb => {
    method => \&_gdb,
    get_code => \&_gdb_format,
  },
  dbx => {
    method => \&_dbx
  },
  lldb => {
    method => \&_lldb
  },
  # 'auto' must be last (check generated help)
  auto => {
    method => \&_auto
  }
);

# Keys of a list of key/value pairs, in their order
sub pair_keys(@)
{
  my $x= 0;
  return grep { ++$x % 2 } @_;
}

# But we also use hash
my %print_formats= @print_formats;
my %print_methods= @print_methods;

# and scalar
my $print_formats=
  join(', ', map { $_ eq 'custom' ? 'custom:<gdb commands>' : $_ }
            grep { !(IS_WINDOWS and $_ eq 'custom') }
            pair_keys(@print_formats));
my $print_methods= join(', ', pair_keys(@print_methods));

# The methods 'auto' tries, in their order
my @auto_methods= grep { $_ ne 'auto' } pair_keys(@print_methods);

# Fill 'short' and 'detailed' formats per each print_method
# that has interface for that
for my $f (keys %print_formats)
{
  next unless exists $print_formats{$f}->{codes};
  for my $m (keys %print_methods)
  {
    next unless exists $print_methods{$m}->{get_code};
    # That calls f.ex. _gdb_format('short')
    # and assigns { gdb => value-of-_gdb_format } into $print_formats{short}->{format}: 
    $print_formats{$f}->{codes}->{$m}= $print_methods{$m}->{get_code}->($f);
  }
}

register_opt('print-core|C', ':s',
  "Print core dump format: ". $print_formats. " (for not printing cores). ".
  "Defaults to value of MTR_PRINT_CORE or 'medium'. Without a value: 'short'");
if (!IS_WINDOWS)
{
  register_opt('print-method', '=s',
    "Print core method: ". join(', ', $print_methods). " (try each method until success). ".
    "Defaults to 'auto'");
}

sub options() { %opts }

# The place of --print-method in the [mtr] group, for an error message; the
# option does not exist on Windows
sub print_method_where()
{
  return IS_WINDOWS ? '' : ::config_where('print-method');
}
sub help() { $help }

# --print-core or -C without a value means 'short'. Giving it the value
# here keeps the optional value from taking the next argument (a test name).
# The next argument is still taken as the value when it is a format, as in
# "--print-core detailed". This covers an abbreviated --print-core and -C
# bundled after -v (-vC).
sub fix_options(@)
{
  my @args= @_;
  my @fixed;
  while (@args)
  {
    my $arg= shift @args;
    if ($arg =~ /^-(v*)C$/) {
      push @fixed, "-$1" if $1;
    } elsif ($arg !~ /^--print-c(?:o(?:r(?:e)?)?)?$/i) {
      push @fixed, $arg;
      next;
    }
    my $value= 'short';
    $value= shift @args
      if @args and ($args[0] =~ /^custom:/s or
                    exists $print_formats{$args[0]});
    push @fixed, "--print-core=$value";
  }
  return @fixed;
}


# custom:<code> holds gdb commands, so only the methods that run gdb take it
sub custom_allowed()
{
  return $config{print_method} =~ m/^(gdb|auto)$/;
}

sub env_or_default($$) {
  my ($default, $env)= @_;
  # An empty value is the same as none
  if (($ENV{$env} // '') ne '') {
    my $f= $ENV{$env};
    my $why= '';
    if ($f =~ m/^custom:./s) {
      return $f if custom_allowed();
      $why= " (custom:<code> needs gdb, print method is ".
            "$config{print_method})";
    } elsif ($f ne 'custom' and exists $print_formats{$f}) {
      return $f;
    }
    mtr_warning("$env value '$f' ignored$why, '$default' is used");
  }
  return $default;
}

sub pre_setup() {
  # print_method is set first: env_or_default() checks it for a custom:<code>
  # value of MTR_PRINT_CORE
  $config{print_method}= (IS_WINDOWS) ? 'cdb' : 'auto'
    if not defined $config{print_method};
  $config{print_core}= env_or_default('medium', 'MTR_PRINT_CORE')
    if not defined $config{print_core};
  $config{print_core}= 'short'
    if $config{print_core} eq '';
  mtr_error "--print-core=custom:<code>". ::config_where('print-core').
    " needs gdb, print method is $config{print_method}".
    print_method_where()
    if $config{print_core} =~ m/^custom(:|$)/ and not custom_allowed();
  # If the user has specified custom:<code> we fill appropriate print_format
  # and that will be used automatically
  # Note: this can assign 'custom' to method 'auto'.
  if ($config{print_core} =~ m/^custom:(.+)$/s) {
    $config{print_core}= 'custom';
    $print_formats{'custom'}->{codes}= {
      $config{print_method} => $1
    };
  } elsif ($config{print_core} eq 'custom') {
    mtr_error "--print-core=custom". ::config_where('print-core').
      " needs gdb commands: custom:<code>";
  }
  mtr_error "Wrong value '$config{print_core}' for --print-core".
    ::config_where('print-core')
    if not exists $print_formats{$config{print_core}};
  mtr_error "Wrong value '$config{print_method}' for --print-method".
    print_method_where()
    if not exists $print_methods{$config{print_method}};

  mtr_debug(Data::Dumper->Dump(
    [\%config, \%print_formats, \%print_methods],
    [qw(config print_formats print_methods)]));
}

# The server path mtr ran: when no path is found in the core, it is the guess
# for a truncated path that it starts with, and otherwise the last resort
my $hint_mysqld;

# If path in core file is 79 chars we assume it's been truncated. The full
# path is looked for in the core with 'strings'. When it is not there, the
# path of the server mtr ran is taken: as a guess if it starts with the
# truncated path, and as the last resort otherwise.

sub _verify_binpath {
  my ($binary, $core_name)= @_;
  my $binpath;

  if (length $binary != 79) {
    $binpath= $binary;
    print "Core generated by '$binpath'\n";
  } else {
    # The core has the full path too (the name the binary was run by). It is
    # the first path in the strings of the core that starts with the truncated
    # one and names an executable file. The truncated path is in the core as
    # well and may be such a file itself (.../client/mariadb for
    # .../client/mariadb-test), so it is taken only when there is no longer
    # one. A path of exactly 79 characters that is not truncated cannot be
    # told from a truncated one, so a longer one is taken instead of it, too.
    my $same;
    if (open(my $strings, '-|', 'strings', $core_name)) {
      while (<$strings>) {
        next unless index($_, $binary) >= 0 and /(\Q$binary\E\S*)/ and
                    -f $1 and -x _;
        if ($1 eq $binary) {
          $same= $1;
          next;
        }
        $binpath= $1;
        last;
      }
      # Once a path is found, how 'strings' ended does not matter: it is not
      # read to its end, so it may be killed by SIGPIPE
      close($strings) or $binpath or _print_failure('strings', $?, '');
    } else {
      print "Cannot run 'strings': $!\n";
    }
    $binpath //= $same;
    if ($binpath) {
      print "Guessing that core was generated by '$binpath'\n";
    } elsif ($hint_mysqld and index($hint_mysqld, $binary) == 0) {
      # The truncated path is the start of the path of the server mtr ran
      $binpath= $hint_mysqld;
      print "Guessing that core was generated by '$binpath' (the path in ".
            "the core is truncated)\n";
    } else {
      return unless $hint_mysqld;
      $binpath= $hint_mysqld;
      print "Wild guess that core was generated by '$binpath'\n";
    }
  }
  return $binpath;
}


# Returns GDB code according to specified format

# Note: this is like simple hash, separate interface was made
# in advance for implementing below TODO

# TODO: _gdb_format() and _gdb() should be separate class
# (like the other printing methods)

sub _gdb_format($) {
  my ($format)= @_;
  my %formats= (
    short => "bt\n",
    medium => "thread apply all bt\n",
    detailed =>
      "bt\n".
      "set print sevenbit on\n".
      "set print static-members off\n".
      "set print frame-arguments all\n".
      "thread apply all bt full\n".
      "quit\n"
  );
  confess "Unknown format: ". $format
    unless exists $formats{$format};
  return $formats{$format};
}


# Print the stack trace a debugger gave, under its banner unless the hints
# are left out (--omit-hints). Returns true, as the print methods do when
# they have printed a stack trace.
sub _print_trace
{
  my ($banner, $output)= @_;
  resfile_print(($::opt_omit_hints ? '' : $banner). $output. "\n");
  return 1;
}


# Show why the debugger, or another program run for a core, failed: how it
# ended (its wait status $status) and its output, if any is given, where it
# prints the error
sub _print_failure
{
  my ($debugger, $status, $output)= @_;
  my $how= $status == -1 ? "could not be run" :
           ($status & 127) ? "was killed by signal ". ($status & 127) :
                             "failed with exit status ". ($status >> 8);
  print "$debugger $how\n". ($output // '');
}


sub _gdb {
  my ($core_name, $code)= @_;
  confess "Undefined format"
    unless defined $code;

  # Check that gdb exists
  `gdb --version`;
  if ($?) {
    print "gdb not found, cannot get the stack trace\n";
    return;
  }

  if (-f $core_name) {
    mtr_verbose("Trying 'gdb' to get a backtrace from coredump $core_name");
  } else {
    print "\nCoredump $core_name does not exist, cannot run 'gdb'\n";
    return;
  }

  # Find out name of binary that generated core
  my $gdb_info= `gdb -c '$core_name' --batch 2>&1`;
  my $gdb_status= $?;
  my ($binary)= $gdb_info =~ /Core was generated by `([^\s\'\`]+)/;
  unless ($binary) {
    # What gdb said shows why
    print "gdb cannot tell which binary generated $core_name\n";
    if ($gdb_status) {
      _print_failure('gdb', $gdb_status, $gdb_info);
    } else {
      print $gdb_info;
    }
    return;
  }

  $binary= _verify_binpath ($binary, $core_name);
  unless ($binary) {
    print "Cannot find the binary that generated $core_name\n";
    return;
  }

  # Create tempfile containing gdb commands
  my ($tmp, $tmp_name) = tempfile();
  print $tmp $code;
  close $tmp or die "Error closing $tmp_name: $!";

  # Run gdb
  my $gdb_output=
    `gdb '$binary' -c '$core_name' -x '$tmp_name' --batch 2>&1`;

  unlink $tmp_name or die "Error removing $tmp_name: $!";

  if ($?) {
    _print_failure('gdb', $?, $gdb_output);
    return;
  }
  return unless $gdb_output;

  my %banner= (
    short => "The stack trace is from the failing thread.\n",
    medium => "The stack traces are from all threads.\n",
    detailed =>
      "The first stack trace is from the failing thread.\n".
      "The following stack traces are from all threads (so the failing one is\n".
      "duplicated).\n"
  );
  return _print_trace("Output from gdb follows.".
    ($banner{$config{print_core}} ? " $banner{$config{print_core}}" : "\n").
    "--------------------------\n", $gdb_output);
}


sub _dbx {
  my ($core_name, $format)= @_;

  print "\nTrying 'dbx' to get a backtrace\n";

  return unless -f $core_name;

  # Find out name of binary that generated core
  `echo | dbx - '$core_name' 2>&1` =~
    /Corefile specified executable: "([^"]+)"/;
  my $binary= $1 or return;

  $binary= _verify_binpath ($binary, $core_name) or return;

  # Find all threads
  my @thr_ids = `echo threads | dbx '$binary' '$core_name' 2>&1` =~ /t@\d+/g;

  # Create tempfile containing dbx commands
  my ($tmp, $tmp_name) = tempfile();
  foreach my $thread (@thr_ids) {
    print $tmp "where $thread\n";
  }
  print $tmp "exit\n";
  close $tmp or die "Error closing $tmp_name: $!";

  # Run dbx
  my $dbx_output=
    `cat '$tmp_name' | dbx '$binary' '$core_name' 2>&1`;

  unlink $tmp_name or die "Error removing $tmp_name: $!";

  return if $? >> 8;
  return unless $dbx_output;

  return _print_trace(<<EOF, $dbx_output);
Output from dbx follows. Stack trace is printed for all threads in order,
above this you should see info about which thread was the failing one.
----------------------------
EOF
}


# Check that Debugging tools for Windows are installed
sub cdb_check {
   `cdb -? 2>&1`;
  if ($? >> 8)
  {
    print "Cannot find the cdb debugger. Please install Debugging tools for Windows\n";
    print "and set PATH environment variable to include location of cdb.exe";
  }
}


sub _cdb {
  my ($core_name, $format)= @_;
  print "\nTrying 'cdb' to get a backtrace\n";
  return unless -f $core_name;
  # Read module list, find out the name of executable and 
  # build symbol path (required by cdb if executable was built on 
  # different machine)
  my $tmp_name= $core_name.".cdb_lmv";
  `cdb -z $core_name -c \"lmv;q\" > $tmp_name 2>&1`;
  if ($? >> 8)
  {
    unlink($tmp_name);
    # check if cdb is installed and complain if not
    cdb_check();
    return;
  }
  
  open(temp,"< $tmp_name");
  my %dirhash=();
  while(<temp>)
  {
    if($_ =~ /Image path\: (.*)/)
    {
      if (rindex($1,'\\') != -1)
      {
        my $dir= substr($1, 0, rindex($1,'\\'));
        $dirhash{$dir}++;
      }
    }
  }
  close(temp);
  unlink($tmp_name);
  
  my $image_path= join(";", (keys %dirhash),".");

  # For better callstacks, setup _NT_SYMBOL_PATH to include
  # OS symbols. Note : Dowloading symbols for the first time 
  # can take some minutes
  if (!$ENV{'_NT_SYMBOL_PATH'})
  {
    my $windir= $ENV{'windir'};
    my $symbol_cache= substr($windir ,0, index($windir,'\\'))."\\symbols";

    print "OS debug symbols will be downloaded and stored in $symbol_cache.\n";
    print "You can control the location of symbol cache with _NT_SYMBOL_PATH\n";
    print "environment variable. Please refer to Microsoft KB article\n";
    print "http://support.microsoft.com/kb/311503  for details about _NT_SYMBOL_PATH\n";
    print "-------------------------------------------------------------------------\n";

    $ENV{'_NT_SYMBOL_PATH'}.= 
      "srv*".$symbol_cache."*http://msdl.microsoft.com/download/symbols";
  }
  
  my $symbol_path= $image_path.";".$ENV{'_NT_SYMBOL_PATH'};
  
  
  # Run cdb. Use "analyze" extension to print crashing thread stacktrace
  # and "uniqstack" to print other threads

  my $cdb_cmd = "!sym prompts off; !analyze -v; .ecxr; !for_each_frame dv /t;!uniqstack -p;q";
  my $cdb_output=
    `cdb -c "$cdb_cmd" -z $core_name -i "$image_path" -y "$symbol_path" -t 0 -lines 2>&1`;
  return if $? >> 8;
  return unless $cdb_output;
  
  # Remove comments (lines starting with *), stack pointer and frame 
  # pointer adresses and offsets to function to make output better readable
  $cdb_output=~ s/^\*.*\n//gm;   
  $cdb_output=~ s/^([\:0-9a-fA-F\`]+ )+//gm; 
  $cdb_output=~ s/^ChildEBP RetAddr//gm;
  $cdb_output=~ s/^Child\-SP          RetAddr           Call Site//gm;
  $cdb_output=~ s/\+0x([0-9a-fA-F]+)//gm;
  
  return _print_trace(<<EOF, $cdb_output);
Output from cdb follows. Faulting thread is printed twice,with and without function parameters
Search for STACK_TEXT to see the stack trace of 
the faulting thread. Callstacks of other threads are printed after it.
EOF
}


sub _lldb
{
  my ($core_name)= @_;

  print "\nTrying 'lldb' to get a backtrace from coredump $core_name\n";

  # Create tempfile containing lldb commands
  my ($tmp, $tmp_name)= tempfile();
  print $tmp
    "bt\n",
    "thread backtrace all\n",
    "quit\n";
  close $tmp or die "Error closing $tmp_name: $!";

  # When lldb cannot load the core it does not get to the "quit" command.
  # Without --batch it then waits for input, and mtr hangs. It also gets no
  # input to read, so it does not wait even if --batch does not end it.
  my $lldb_output=
    `lldb --batch -c '$core_name' -s '$tmp_name' 2>&1 < /dev/null`;

  unlink $tmp_name or die "Error removing $tmp_name: $!";

  # The shell exits with 127 when it does not find the command
  if (($? >> 8) == 127)
  {
    print "lldb not found, cannot get the stack trace\n";
    return;
  }

  if ($?)
  {
    _print_failure('lldb', $?, $lldb_output);
    return;
  }
  return unless $lldb_output;

  return _print_trace(<<EOF, $lldb_output);
Output from lldb follows. The first stack trace is from the failing thread.
The following stack traces are from all threads (so the failing one is
duplicated).
--------------------------
EOF
}


sub _auto
{
  my ($core_name, $code)= @_;
  my $f= $config{print_core};
  foreach my $m (@auto_methods)
  {
    my $debugger= $print_methods{$m};
    # The custom code is for gdb, the other debuggers would ignore it
    next if $f eq 'custom' and $m ne 'gdb';
    # 'custom' keeps its code under 'auto'. The other formats keep theirs
    # under the debugger, and only gdb has any.
    my $method_code= $code // $print_formats{$f}->{codes}->{$m};
    mtr_verbose2("Trying to print with method ${m}:${f}");
    if ($debugger->{method}->($core_name, $method_code)) {
      return 1;
    }
  }
  return;
}


sub show {
  my ($core_name, $exe_mysqld)= @_;
  if ($config{print_core} ne 'no') {
    my $f= $config{print_core};
    my $m= $config{print_method};
    $hint_mysqld= $exe_mysqld;
    my $code= undef;
    if (exists $print_formats{$f}->{codes} and
        exists $print_formats{$f}->{codes}->{$m}) {
      $code= $print_formats{$f}->{codes}->{$m};
    }
    mtr_verbose2("Printing core with method ${m}:${f}");
    mtr_debug("code: ${code}");
    mtr_report(" - no stack trace printed (print method ${m})")
      unless $print_methods{$m}->{method}->($core_name, $code);
  }
  return;
}


sub core_wanted($$$$) {
  my ($num_saved_cores, $opt_max_save_core, $compress, $exe_mysqld)= @_;
  my $core_file= $File::Find::name;
  my $core_name= basename($core_file);

  # Name beginning with core, not ending in .gz
  if (($core_name =~ /^core/ and $core_name !~ /\.gz$/)
      or (IS_WINDOWS and $core_name =~ /\.dmp$/))
  {
    # Ending with .dmp
    mtr_report(" - found '$core_name'",
               "($$num_saved_cores/$opt_max_save_core)");

    show($core_file, $exe_mysqld);

    # Limit number of core files saved
    if ($$num_saved_cores >= $opt_max_save_core)
    {
      mtr_report(" - deleting it, already saved",
                 "$opt_max_save_core");
      unlink("$core_file");
    }
    else
    {
      main::mtr_compress_file($core_file) if $compress;
      ++$$num_saved_cores;
    }
  }
}


# Report, print and save (or delete) the core files found under $dir
sub find_cores($$$$$)
{
  my ($dir, $num_saved_cores, $opt_max_save_core, $compress, $exe_mysqld)= @_;
  # Keep the warnings of find() about directories it cannot read
  use warnings;
  find({
    no_chdir => 1,
    wanted => sub
    {
      core_wanted($num_saved_cores, $opt_max_save_core, $compress,
                  $exe_mysqld);
    }
  }, $dir);
}


1;
