#
# Wait until node_4, an async slave of the cluster, has all transactions
# of node_1, and show the number of rows in t1 and t2 on node_4. Stop
# the test if the slave has an error or the number of rows is not the
# same as on node_1.
#
# No transactions may run on any node.
#

--let $check_connection = $CURRENT_CONNECTION
--disable_query_log
--disable_connect_log
--connection node_1
--let $check_state = `SELECT @@GLOBAL.gtid_binlog_state`
--let $check_t1 = `SELECT COUNT(*) FROM t1`
--let $check_t2 = `SELECT COUNT(*) FROM t2`
--connection node_4
let $wait_condition =
  SELECT @@GLOBAL.gtid_binlog_state = '$check_state' OR
  (SELECT COUNT(*) = 0 FROM information_schema.processlist
   WHERE command = 'Slave_SQL');
--source include/wait_condition.inc
--let $check_error = query_get_value(SHOW SLAVE STATUS, Last_SQL_Error, 1)
--let $check_count = `SELECT COUNT(*) FROM t1`
--echo # node_4: t1 has $check_count rows
if ($check_count != $check_t1)
{
  --die Wrong number of rows in t1 on node_4: $check_error
}
--let $check_count = `SELECT COUNT(*) FROM t2`
--echo # node_4: t2 has $check_count rows
if ($check_count != $check_t2)
{
  --die Wrong number of rows in t2 on node_4: $check_error
}
--connection $check_connection
--enable_connect_log
--enable_query_log
