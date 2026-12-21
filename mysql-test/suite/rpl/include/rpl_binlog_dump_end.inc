# ==== Purpose ====
#
# End the window started by rpl_binlog_dump_begin.inc: let the slave catch up
# and dump the binary logs of the master and of the slave to
#   $MYSQL_TMP_DIR/mysqlbinlog_master.out
#   $MYSQL_TMP_DIR/mysqlbinlog_slave.out
# to be searched with include/search_pattern_in_file.inc.
#
# 'master' is left as the current connection.

--source include/sync_slave_sql_with_master.inc

--connection master
FLUSH NO_WRITE_TO_BINLOG BINARY LOGS;
--connection slave
FLUSH NO_WRITE_TO_BINLOG BINARY LOGS;
--connection master

--echo # MYSQL_BINLOG master binlog > MYSQL_TMP_DIR/mysqlbinlog_master.out
--exec $MYSQL_BINLOG $dump_master_binlog > $MYSQL_TMP_DIR/mysqlbinlog_master.out
--echo # MYSQL_BINLOG slave binlog > MYSQL_TMP_DIR/mysqlbinlog_slave.out
--exec $MYSQL_BINLOG $dump_slave_binlog > $MYSQL_TMP_DIR/mysqlbinlog_slave.out
