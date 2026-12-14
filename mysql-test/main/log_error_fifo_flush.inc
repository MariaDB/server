# FLUSH ERROR LOGS when the error log is a named pipe whose reader is
# gone, with log_error_file_buffer_size= $buffer_size
--let PIPE_LOG_FILE= $MYSQLTEST_VARDIR/tmp/err_pipe.log
--let READER_PID_FILE= $MYSQLTEST_VARDIR/tmp/err_pipe.pid
--exec mkfifo $MYSQLTEST_VARDIR/tmp/err_pipe.log

--let READER_COPY= $MYSQLTEST_VARDIR/tmp/err_pipe.1
--source log_error_fifo_reader_start.inc
--let $restart_noprint= 2
--let $restart_parameters= --log-error=$MYSQLTEST_VARDIR/tmp/err_pipe.log --log-error-file-buffer-size=$buffer_size --log-warnings=2
--source include/restart_mysqld.inc

--echo # The reader of the pipe is gone: FLUSH ERROR LOGS gives an error
--source log_error_fifo_reader_stop.inc
--replace_regex /'[^']*err_pipe.log'/'err_pipe.log'/ /(errno: 6) .*/\1)/
--error ER_CANT_CREATE_FILE
FLUSH ERROR LOGS;

--echo # With a new reader, FLUSH ERROR LOGS writes to the pipe again
--let READER_COPY= $MYSQLTEST_VARDIR/tmp/err_pipe.2
--source log_error_fifo_reader_start.inc
FLUSH ERROR LOGS;
--disable_query_log
--disable_result_log
--error ER_ACCESS_DENIED_ERROR
--connect (con_bad,localhost,user_after_flush,wrong_password,test)
--enable_result_log
--enable_query_log
--connection default

--let $restart_parameters=
--source include/restart_mysqld.inc
--perl
my $file= $ENV{READER_COPY};
my ($found, $shutdown)= (0, 0);
# The reader can still be copying the pipe to the file after the restart
for (my $try= 0; $try < 300 && !$shutdown; $try++) {
  if (open(my $fh, '<', $file)) {
    while (<$fh>) {
      $found= 1 if /Access denied for user 'user_after_flush'/;
      $shutdown= 1 if /Shutdown complete/;
    }
    close($fh);
  }
  select(undef, undef, undef, 0.1) unless $shutdown;
}
print "the new reader has the message after FLUSH: $found\n";
print "the new reader has the shutdown message: $shutdown\n";
EOF
--source log_error_fifo_reader_stop.inc
--remove_files_wildcard $MYSQLTEST_VARDIR/tmp err_pipe.*
