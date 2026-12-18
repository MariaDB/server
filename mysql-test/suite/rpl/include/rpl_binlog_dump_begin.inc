# ==== Purpose ====
#
# Start a window in the binary logs of the master and of the slave: both are
# rotated (the rotation itself is not replicated), so that
# rpl_binlog_dump_end.inc can dump just what was executed in between.
#
# ==== Usage ====
#
# --source suite/rpl/include/rpl_binlog_dump_begin.inc
# <statements>
# --source suite/rpl/include/rpl_binlog_dump_end.inc
#
# The slave is to run with --log-slave-updates.
# Connections 'master' and 'slave' are as set up by include/master-slave.inc;
# 'master' is left as the current one.

--source include/sync_slave_sql_with_master.inc

--connection master
FLUSH NO_WRITE_TO_BINLOG BINARY LOGS;
--let $dump_datadir= `SELECT @@datadir`
--let $dump_binlog= query_get_value(SHOW MASTER STATUS, File, 1)
--let $dump_master_binlog= $dump_datadir/$dump_binlog

--connection slave
FLUSH NO_WRITE_TO_BINLOG BINARY LOGS;
--let $dump_datadir= `SELECT @@datadir`
--let $dump_binlog= query_get_value(SHOW MASTER STATUS, File, 1)
--let $dump_slave_binlog= $dump_datadir/$dump_binlog

--connection master
