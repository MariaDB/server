# -*- cperl -*-

# Copyright (c) 2007, 2010, Oracle and/or its affiliates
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
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA

package My::Config::Option;

use strict;
use warnings;
use Carp;

# Define all MariaDB options that the user should be able to specify
# many times in the config file. Note that options must be written
# using '-' instead of '_' here!

my %multipart_options=
  (
   "plugin-load-add" => 1,
   "optimizer-switch" => 1,
);


sub new {
  my ($class, $option_name, $option_value)= @_;
  my $self= bless { name => $option_name,
		    value => $option_value
		  }, $class;
  return $self;
}


sub name {
  my ($self)= @_;
  return $self->{name};
}


sub value {
  my ($self)= @_;
  return $self->{value};
}

sub option {
  my ($self)= @_;
  my $name=  $self->{name};
  my $value= $self->{value};

  my $opt= $name;
  $opt= "$name=$value" if (defined $value);
  $opt= "--$opt" unless ($opt =~ /^--/);
  return $opt;
}

package My::Config::Group;

use strict;
use warnings;
use Carp;

sub new {
  my ($class, $group_name)= @_;
  my $self= bless { name => $group_name,
		    options => [],
		    options_by_name => {},
		  }, $class;
  return $self;
}


sub insert {
  my ($self, $option_name, $value, $if_not_exist)= @_;
  my $option= $self->option($option_name);
  if (defined($option) and !$if_not_exist) {
    $option->{value}= $value;
  }
  else {
    $option= My::Config::Option->new($option_name, $value);
    # Insert option in list
    push(@{$self->{options}}, $option);
    # Insert option in hash
    $self->{options_by_name}->{$option_name}= $option;
  }
  return $option;
}

sub remove {
  my ($self, $option_name)= @_;

  # Check that option exists
  my $option= $self->option($option_name);

  return undef unless defined $option;

  # Remove from the hash
  delete($self->{options_by_name}->{$option_name}) or croak;

  # Remove from the array
  @{$self->{options}}= grep { $_->name ne $option_name } @{$self->{options}};

  return $option;
}


sub options {
  my ($self)= @_;
  return @{$self->{options}};
}


sub name {
  my ($self)= @_;
  return $self->{name};
}

sub suffix {
  my ($self)= @_;
  # Everything in name from the last .
  my @parts= split(/\./, $self->{name});
  my $suffix= pop(@parts);
  return ".$suffix";
}

sub after {
  my ($self, $prefix)= @_;
  die unless defined $prefix;

  # everything after $prefix
  my $name= $self->{name};
  if ($name =~ /^\Q$prefix\E(.*)$/)
  {
    return $1;
  }
  die "Failed to extract the value after '$prefix' in $name";
}


sub split {
  my ($self)= @_;
  # Return an array with name parts
  return split(/\./, $self->{name});
}

#
# Return a specific option in the group
#
sub option {
  my ($self, $option_name)= @_;

  return $self->{options_by_name}->{$option_name};
}


#
# Return value for an option in the group, fail if it does not exist
#
sub value {
  my ($self, $option_name)= @_;
  my $option= $self->option($option_name);

  croak "No option named '$option_name' in group '$self->{name}'"
    if ! defined($option);

  return $option->value();
}

#
# Return value for an option if it exist
#
sub if_exist {
  my ($self, $option_name)= @_;
  my $option= $self->option($option_name);

  return undef if ! defined($option);

  return $option->value();
}

package My::Config::Group::ENV;
our @ISA=qw(My::Config::Group);

use strict;
use warnings;
use Carp;

sub new {
  my ($class, $group_name)= @_;
  bless My::Config::Group->new($group_name), $class;
}

#
# Return value for an option in the group, fail if it does not exist
#
sub value {
  my ($self, $option_name)= @_;
  my $option= $self->option($option_name);

  if (! defined($option)) {
    my $value= $ENV{$option_name};
    $option= My::Config::Option->new($option_name, $value);
  }
  return $option->value();
}

package My::Config::Group::OPT;
our @ISA=qw(My::Config::Group);

use strict;
use warnings;
use Carp;

sub new {
  my ($class, $group_name)= @_;
  bless My::Config::Group->new($group_name), $class;
}

sub options {
  my ($self)= @_;
  ()
}

sub value {
  my ($self, $option_name)= @_;
  my $option= $self->option($option_name);

  croak "No option named '$option_name' in group '$self->{name}'"
    if ! defined($option);

  return $option->value()->();
}

package My::Config;

use strict;
use warnings;
use Carp;
use IO::File;
use File::Basename;
use POSIX ();

#
# Constructor for My::Config
# - represents a my.cnf config file
#
# Array of arrays
#
# With $user_file the file is parsed as a user option file, by the rules of
# my_load_defaults() (mysys/my_default.c) instead of those of a test .cnf
# template:
# - a world-writable file is ignored with a warning, also when it is read by
#   !include or !includedir;
# - a line starting with '#' or ';' is a comment, also inside a group, and
#   an unquoted '#' starts a comment anywhere in an option line;
# - a group name ends at the first ']';
# - quotes around a value are removed and backslash escapes are processed;
# - every occurrence of a repeated option is kept, and entries() lists
#   all the options in file order, also when a group is opened again;
# - an unknown !directive and a file read by !include or !includedir that
#   is missing or cannot be read are ignored;
# - a !directive at include depth 10 is skipped with a warning (in a test
#   .cnf template it is an error).
#
# Unlike my_load_defaults():
# - a relative !include or !includedir is looked up next to the including
#   file first, as in a test .cnf template, and only then relative to the
#   current directory;
# - an error in a file read by !include or !includedir is an error of the
#   including file too (my_load_defaults() reports it and goes on with the
#   including file), so that it is not overlooked.
#
# $level is the include depth, 0 for the top file.
#
sub new {
  my ($class, $path, $user_file, $level)= @_;
  $level//= 0;
  my $group_name= undef;

  my $self= bless { groups => [
      My::Config::Group::ENV->new('ENV'),
      My::Config::Group::OPT->new('OPT'),
    ], user_file => $user_file, path => $path, entries => [] }, $class;

  # Anyone could have changed a world-writable file. As in mysys, this is not
  # checked if the file cannot be written because of a read-only filesystem
  # or because the file is immutable.
  if ($user_file and $^O ne 'MSWin32')
  {
    my @st= stat($path);
    if (@st and POSIX::S_ISREG($st[2]) and ($st[2] & 0002) and
        (POSIX::access($path, &POSIX::W_OK) or not ($!{EROFS} or $!{EPERM})))
    {
      warning("World-writable config file '$path' is ignored");
      return $self;
    }
  }

  my $F= IO::File->new($path, "<")
    or die "Can't open config file '$path': $!\n";

  while (  my $line= <$F> ) {
    chomp($line);
    # Remove any trailing CR from Windows edited files
    $line=~ s/\cM$//;
    # Leading whitespace and whitespace after a '!' are insignificant, as in
    # my_load_defaults()
    $line=~ s/^\s+//;
    $line=~ s/^!\s+/!/;
    $line=~ s/\s+$// if $line =~ /^!/;

    if ( $user_file && $line !~ /^[\[!]/ ) {
      next if $line =~ /^[#;]/;
      $line= remove_end_comment($line);
    }

    # [group]
    if ( $line =~ ($user_file ? qr/^\[([^\]]*?)\s*\]/ : qr/^\[(.*)\]/) ) {
      # New group found
      $group_name= $1;
      #print "group: $group_name\n";

      $self->insert($group_name, undef, undef);
    }

    # Magic #! comments
    elsif ( $line =~ /^(#\!\S+)(?:\s*(.*?)\s*)?$/) {
      my ($magic, $arg)= ($1, $2);
      die "$path:$.: magic comment '$magic' outside of any group\n"
	unless $group_name;

      #print "$magic\n";
      $self->insert($group_name, $magic, $arg);
    }

    # Empty lines (including whitespace-only)
    elsif ( $line =~ /^\s*$/ ) {
      # Skip empty lines
      next;
    }

    # Stop include cycles, like my_load_defaults() does
    elsif ( $line =~ /^\!/ and $level >= 10 ) {
      die "$path:$.: maximum include depth reached at '$line'\n"
        unless $user_file;
      warning("skipping '$line' directive as maximum include recursion ".
              "level was reached in file $path at line $.");
    }

    # !includedir <dir> - include all .cnf files in the directory
    elsif ( $line =~ /^\!includedir\s+(.*?)\s*$/ ) {
      # Resolve relative to the including file first, like !include; fall back
      # to the raw path only if that directory does not exist.
      my $dir= $1;
      my $tried= $dir;
      if ($dir !~ m{^/}) {
        $tried= dirname($path)."/".$dir;
        $dir= $tried if -d $tried;
      }

      # A directory that cannot be opened is an error, as in
      # my_load_defaults()
      opendir(my $dh, $dir)
        or die "$path:$.: cannot open includedir '$dir'".
               ($tried ne $dir ? " (nor '$tried')" : "").": $!\n";
      foreach my $name ( sort grep { /\.cnf$/ } readdir($dh) ) {
        my $file= "$dir/$name";
        # Skip anything that is not a regular file (e.g. a subdirectory
        # named *.cnf), so a stray entry does not turn into a hard open
        # failure. A symlink to a regular file is read. In a user option
        # file a file that cannot be read is skipped too, as in mysys.
        next unless -f $file;
        next if $user_file and not -r $file;
        $self->append(My::Config->new($file, $user_file, $level + 1));
      }
      closedir($dh);
    }

    # !include <filename>
    elsif ( $line =~ /^\!include\s+(.*?)\s*$/ ) {
      my $include_file_name= dirname($path)."/".$1;

      # Check that the file exists relative to path of first config file
      if (! -f $include_file_name){
	# Try to include file relativ to current dir
	$include_file_name= $1;
      }
      # A file that is missing or cannot be read is skipped in a user
      # option file, as my_load_defaults() does
      next if $user_file and not (-f $include_file_name and
                                  -r $include_file_name);
      die "$path:$.: include file '$include_file_name' does not exist\n"
	unless -f $include_file_name;

      $self->append(My::Config->new($include_file_name, $user_file,
                                    $level + 1));
    }

    # !include or !includedir without a name is an error, as in
    # my_load_defaults()
    elsif ( $line =~ /^\!(include(?:dir)?)\s*$/ ) {
      die "$path:$.: '!$1' needs a name\n";
    }

    # Any other !directive is ignored in a user option file, as
    # my_load_defaults() does. In a test .cnf template or a .combinations
    # file it is a mistake (e.g. a misspelled !include).
    elsif ( $line =~ /^\!/ ) {
      die "$path:$.: unknown directive '$line'\n" unless $user_file;
      next;
    }

    # A '#' or ';' line before any group is a header/comment (e.g. "#MySQL
    # option file") - not an option. In-group '#foo' pseudo-options (below),
    # used in test .cnf templates, are unaffected.
    elsif ( !$group_name && $line =~ /^\s*[#;]/ ) {
      next;
    }

    # <option>  (a leading '#' makes it a pseudo-option, e.g. #galera_port,
    # used in .cnf templates as an addressable name - not a comment)
    elsif ( $line =~ /^(#?[\w-]+)\s*$/ ) {
      my $option= $1;

      die "$path:$.: option '$option' outside of any group\n"
	unless $group_name;

      #print "$option\n";
      $self->insert($group_name, $option, undef, $user_file);
    }

    # <option>=<value>
    elsif ( $line =~ /^(#?[\w-]+)\s*=\s*(.*?)\s*$/ ) {
      my $option= $1;
      my $value= $2;

      die "$path:$.: option '$option=$value' outside of any group\n"
	unless $group_name;

      $value= unquote_value($value) if $user_file;
      #print "$option=$value\n";
      $self->insert($group_name, $option, $value, $user_file);
    }

    # Comments
    elsif ( $line =~ /^#/ || $line =~ /^;/) {
      # Skip comment
      next;
    }
    # In a user option file any line in a group is an option, as in
    # my_load_defaults(): the name is the text before '=' (e.g. a
    # multi-source s1.replicate-do-db, a key cache name, or even a malformed
    # "key_buffer_size 1M", which only matters if its group is read)
    elsif ( $user_file and $line =~ /^([^=\[][^=]*?)?\s*(?:=\s*(.*?))?\s*$/ ) {
      my ($option, $value)= ($1 // '', $2);
      die "$path:$.: option '$line' outside of any group\n"
	unless $group_name;
      $value= unquote_value($value) if defined $value;
      $self->insert($group_name, $option, $value, $user_file);
    }
    # Correctly process Replication Filter when they are defined
    # with connection name.
    elsif ( $line =~ /^([\w]+.[\w]+)\s*=\s*(.*)\s*/){
       my $option= $1;
       my $value= $2;
       $self->insert($group_name, $option, $value, $user_file);
    }
    else {
      die "$path:$.: unexpected line '$line'\n";
    }
  }
  undef $F;			# Close the file

  return $self;
}

#
# Remove the quotes around an option value and process its backslash
# escapes, like my_load_defaults() in mysys/my_default.c
#
sub unquote_value
{
  my $value= shift;
  $value= substr($value, 1, -1)
    if length($value) > 1 and $value =~ /^(["'])/ and substr($value, -1) eq $1;
  my %escape= (n => "\n", t => "\t", r => "\r", b => "\b", s => ' ',
               '"' => '"', "'" => "'", '\\' => '\\');
  $value =~ s/\\(.)/exists $escape{$1} ? $escape{$1} : "\\$1"/ge;
  return $value;
}

#
# Print a warning about an option file, through mtr_warning() if mtr is
# running
#
sub warning
{
  my $msg= shift;
  if (defined &main::mtr_warning)
  {
    main::mtr_warning($msg);
  }
  else
  {
    print STDERR "Warning: $msg\n";
  }
}

#
# Cut an unquoted '#' comment off the end of the line, like
# remove_end_comment() in mysys/my_default.c
#
sub remove_end_comment
{
  my $line= shift;
  my ($quote, $escape)= ('', 0);
  for my $i (0 .. length($line) - 1)
  {
    my $c= substr($line, $i, 1);
    if (($c eq "'" or $c eq '"') and !$escape)
    {
      if (!$quote)
      {
        $quote= $c;
      }
      elsif ($quote eq $c)
      {
        $quote= '';
      }
    }
    if (!$quote and $c eq '#')
    {
      $line= substr($line, 0, $i);
      last;
    }
    $escape= ($quote and $c eq '\\' and !$escape);
  }
  $line=~ s/\s+$//;
  return $line;
}

#
# Insert a new group if it does not already exist
# and add option if defined
#
sub insert {
  my ($self, $group_name, $option, $value, $if_not_exist)= @_;
  my $group;

  # Create empty array for the group if it doesn't exist
  if ( !$self->group_exists($group_name) ) {
    $group= $self->_group_insert($group_name);
  }
  else {
    $group= $self->group($group_name);
  }

  if ( defined $option ) {
    #print "option: $option, value: $value\n";
    my $tmp_option= $option;
    $tmp_option =~ s/_/-/g;

    # If the option is an option that one can specify many times, always add
    $if_not_exist= 1 if ($multipart_options{$tmp_option});

    # Add the option to the group
    my $opt= $group->insert($option, $value, $if_not_exist);
    push @{$self->{entries}}, [ $group_name, $opt, $self->{path} ]
      if $self->{user_file};
  }
  return $group;
}

#
# List of [ group name, My::Config::Option, file name ] of a user option file
# in file order, also for the files it includes (empty for a test .cnf
# template)
#
sub entries {
  my ($self)= @_;
  return @{$self->{entries}};
}

#
# Remove a option, given group and option name
#
sub remove {
  my ($self, $group_name, $option_name)= @_;
  my $group= $self->group($group_name);

  croak "group '$group_name' does not exist"
    unless defined($group);

  $group->remove($option_name) or
    croak "option '$option_name' does not exist";
}



#
# Check if group with given name exists in config
#
sub group_exists {
  my ($self, $group_name)= @_;

  foreach my $group ($self->groups()) {
    return 1 if $group->{name} eq $group_name;
  }
  return 0;
}


#
# Insert a new group into config
#
sub _group_insert {
  my ($self, $group_name)= @_;
  caller eq __PACKAGE__ or croak;

  # Check that group does not already exist
  croak "Group already exists" if $self->group_exists($group_name);

  my $group= My::Config::Group->new($group_name);
  push(@{$self->{groups}}, $group);
  return $group;
}


#
# Append a configuration to current config
#
sub append {
  my ($self, $from)= @_;

  if ($self->{user_file}) {
    # Keep the file order of the appended options
    foreach my $entry ($from->entries()) {
      $self->insert($entry->[0], $entry->[1]->name(), $entry->[1]->value(),
                    1);
      # The option comes from the included file
      $self->{entries}->[-1]->[2]= $entry->[2];
    }
    return;
  }

  foreach my $group ($from->groups()) {
    foreach my $option ($group->options()) {
      $self->insert($group->name(), $option->name(), $option->value());
    }

  }
}


#
# Return a list with all the groups in config
#
sub groups {
  my ($self)= @_;
  return ( @{$self->{groups}} );
}


#
# Return a list with "real" groups in config, those
# that should be written to a my.cnf file, those that contain options.
# Same as groups() but without auto-generated groups like ENV or OPT.
#
sub option_groups {
  my ($self)= @_;
  return ( grep { ref $_ eq 'My::Config::Group' } @{$self->{groups}} );
}


#
# Return a list of all the groups in config
# starting with the given string
#
sub like {
  my ($self, $prefix)= @_;
  return ( grep ( $_->{name} =~ /^$prefix/, $self->groups()) );
}


#
# Return the first group in config
# starting with the given string
#
sub first_like {
  my ($self, $prefix)= @_;
  return ($self->like($prefix))[0];
}


#
# Return a specific group in the config
#
sub group {
  my ($self, $group_name)= @_;

  foreach my $group ( $self->groups() ) {
    return $group if $group->{name} eq $group_name;
  }
  return undef;
}


#
# Return a list of all options in a specific group in the config
#
sub options_in_group {
  my ($self, $group_name)= @_;

  my $group= $self->group($group_name);
  return () unless defined $group;
  return $group->options();
}


#
# Return a value given group and option name
#
sub value {
  my ($self, $group_name, $option_name)= @_;
  my $group= $self->group($group_name);

  croak "group '$group_name' does not exist"
    unless defined($group);

  my $option= $group->option($option_name);
  croak "option '$option_name' does not exist"
    unless defined($option);

  return $option->value();
}


#
# Check if an option exists
#
sub exists {
  my ($self, $group_name, $option_name)= @_;
  my $group= $self->group($group_name);

  croak "group '$group_name' does not exist"
    unless defined($group);

  my $option= $group->option($option_name);
  return defined($option);
}

1;
