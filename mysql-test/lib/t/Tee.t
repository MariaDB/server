# -*- cperl -*-

use strict;
use Test::More;
use File::Temp qw(tempdir);
use My::Platform;
use My::Tee;

plan skip_all => 'MTR does not tee output on Windows' if IS_WINDOWS;
plan tests => 1;

our $opt_vardir= tempdir(TMPDIR => 1, CLEANUP => 1);
mkdir "$opt_vardir/log" or die $!;
open my $out, '>', "$opt_vardir/console" or die $!;
binmode $out, ':via(My::Tee)' or die $!;

# A worker may log a restart before the parent closes its output stream.
print $out "main.1st [ pass ]\n";
open my $log, '<', "$opt_vardir/log/stdout.log" or die $!;
is(scalar <$log>, "main.1st [ pass ]\n", 'result is visible before a worker writes');
