# One crash while FLUSH ERROR LOGS writes the buffer: after the write()
# and before the buffer start moves.
# Parameter: $crash_point, the debug keyword of the crash.

--perl
open(my $of, '>', $ENV{OFFF}) or die; print $of -s $ENV{LOGF}; close $of;
EOF
# 200 failed logins wait in the buffer
--disable_query_log
--disable_result_log
--let $u= dup_xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx_
--let $i= 0
while ($i < 200)
{
  --error ER_ACCESS_DENIED_ERROR
  --connect (bad,localhost,$u$i,wrong,test)
  --inc $i
}
--connection default
--enable_result_log
--enable_query_log

--write_line wait $_expect_file_name
--connect (con1,localhost,root,,)
--disable_query_log
--eval SET debug_dbug= '+d,$crash_point'
--enable_query_log
--send FLUSH ERROR LOGS
--connection default
--source include/wait_until_disconnected.inc
--connection con1
--error 2013,2006
--reap
--disconnect con1
--connection default

--perl
open(my $of, '<', $ENV{OFFF}) or die; my $off= <$of>; close $of;
open(my $fh, '<', $ENV{LOGF}) or die; seek($fh, $off, 0);
my (%n, $asan, $sig11);
while (my $l= <$fh>) {
  $n{$1}++ if $l =~ /Access denied for user 'dup_x+_(\d+)'/;
  $asan= 1 if $l =~ /AddressSanitizer/;
  $sig11= 1 if $l =~ /got signal 11/;
}
my ($miss, $dup)= (0, 0);
for my $i (0..199) { my $c= $n{$i} || 0; $miss++ unless $c; $dup++ if $c > 1; }
print "missing messages: $miss\n";
print "messages written twice or more: ", ($dup ? "yes" : "no"), "\n";
print "crash report for signal 11 written: ", ($sig11 ? "yes" : "no"), "\n";
print "AddressSanitizer report in the log: ", ($asan ? "yes" : "no"), "\n";
EOF
--remove_file $OFFF
--source include/start_mysqld.inc
