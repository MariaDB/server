# ==== Purpose ====
#
# Run one statement on the master and report how it was logged, whether the
# slave could apply it, and whether master and slave have the same data.
# It does not abort when something is wrong, so that each case in the test
# reports its own result.
#
# ==== Usage ====
#
# --let $stmt= <statement to run on the master>
# --let $check= <query returning one value, compared on master and slave>
# --source suite/rpl/include/rpl_vcol_nondet.inc

--connection master
--let $_pos= query_get_value(SHOW MASTER STATUS, Position, 1)
--echo $stmt;
--disable_query_log
--disable_result_log
--eval $stmt
--enable_result_log
--let $_master_data= `$check`

--let $_format= STATEMENT
--let $_i= 1
--let $_event= query_get_value(SHOW BINLOG EVENTS FROM $_pos, Event_type, 1)
while ($_event != No such row)
{
  if (`SELECT '$_event' REGEXP '^(Write|Update|Delete)_rows'`)
  {
    --let $_format= ROW
  }
  --inc $_i
  --let $_event= query_get_value(SHOW BINLOG EVENTS FROM $_pos, Event_type, $_i)
}
--echo # logged as: $_format

--let $_file= query_get_value(SHOW MASTER STATUS, File, 1)
--let $_pos= query_get_value(SHOW MASTER STATUS, Position, 1)
--connection slave
--disable_query_log
# Returns NULL if the slave SQL thread stops
--let $_wait= `SELECT IFNULL(MASTER_POS_WAIT('$_file', $_pos, 60), 'stopped')`
--let $_errno= query_get_value(SHOW SLAVE STATUS, Last_SQL_Errno, 1)
--echo # slave error: $_errno
--let $_slave_data= `$check`
--let $_same= `SELECT '$_master_data' = '$_slave_data'`
--echo # same data on master and slave: $_same
if ($_wait == stopped)
{
  # Skip the failed event to go on with the next case
  --disable_warnings
  STOP SLAVE;
  SET GLOBAL sql_slave_skip_counter= 1;
  START SLAVE;
  --enable_warnings
}
--connection master
--enable_query_log
