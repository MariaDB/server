# Skip the test unless the server uses the GNU C library: only with it do
# stdout and stderr go through the buffered error log
--let GLIBC_PIDF= `SELECT @@pid_file`
--let GLIBC_INC= $MYSQLTEST_VARDIR/tmp/log_error_buffered_glibc_skip.inc
--perl
open(my $fh, '<', $ENV{GLIBC_PIDF}) or die; my $pid= <$fh>; close($fh); chomp $pid;
open(my $m, '<', "/proc/$pid/maps") or die; my $glibc= grep { m{/libc\.so\.6$} } <$m>; close($m);
open(my $o, '>', $ENV{GLIBC_INC}) or die;
print $o ($glibc ? "" : "--skip Needs the GNU C library\n");
close($o);
EOF
--source $GLIBC_INC
--remove_file $GLIBC_INC
