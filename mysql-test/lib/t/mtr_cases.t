# -*- cperl -*-

use strict;
use Test::More tests => 4;
use mtr_cases;

my $suite= { name => 'sample', opts => [], skip => 'Missing library' };
local $mtr_cases::disabled{'sample.example'}= 'Known failure';

my $test= mtr_cases::collect_one_test_case($suite, '.', 'example');
ok($test->{disable}, 'disabled by default');
is($test->{comment}, 'Known failure', 'disabled.def supplies the reason');

local $mtr_cases::enable_disabled= 1;
$test= mtr_cases::collect_one_test_case($suite, '.', 'example');
ok($test->{skip} && !$test->{disable}, 're-enabled test skipped by suite');
is($test->{comment}, 'Missing library', 'suite supplies the skip reason');
