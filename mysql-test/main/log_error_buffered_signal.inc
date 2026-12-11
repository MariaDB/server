# Log one failed login, end the server with the signal $signal, print
# how many failed logins are in the error log $log, and remove the log
--disable_query_log
--disable_result_log
--error ER_ACCESS_DENIED_ERROR
--connect (bad,localhost,us_user,wrong,test)
--connection default
--enable_result_log
--enable_query_log
--let $_expect_file_name= `select regexp_replace(@@tmpdir, '^.*/','')`
--let $_expect_file_name= $MYSQLTEST_VARDIR/tmp/$_expect_file_name.expect
--write_line wait $_expect_file_name
--let USPIDF= `SELECT @@pid_file`
--let USSIG= $signal
--perl
open(my $fh, '<', $ENV{USPIDF}) or die; my $pid= <$fh>; close($fh); chomp $pid;
kill($ENV{USSIG}, $pid);
for (1 .. 300) { last unless -d "/proc/$pid"; select(undef, undef, undef, 0.1); }
EOF
--source include/wait_until_disconnected.inc
--let USLOGF= $log
--perl
open(my $fh, '<', $ENV{USLOGF}) or die "$ENV{USLOGF}: $!"; my @l= <$fh>; close($fh);
print "Access denied lines in the error log: ", scalar(grep { /Access denied for user 'us_user'/ } @l), "\n";
EOF
--remove_file $log
