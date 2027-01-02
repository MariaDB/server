#
# Wait until a table has the expected number of rows on all nodes, and
# show the number of rows on each node.
#
# Parameters:
#   $check_table       Table to check
#   $check_rows        Expected number of rows on node_1 and node_2
#   $check_async_rows  Expected number of rows on the async master node_3.
#                      Empty if the table does not exist there. The
#                      include file resets it.
#

--let $check_connection = $CURRENT_CONNECTION
--disable_query_log
--disable_connect_log
--let $check_node = 1
while ($check_node < 3)
{
  --connection node_$check_node
  let $wait_condition =
    SELECT COUNT(*) = 1 FROM information_schema.tables
    WHERE table_schema = 'test' AND table_name = '$check_table';
  --source include/wait_condition.inc
  --let $wait_condition = SELECT COUNT(*) = $check_rows FROM $check_table
  --source include/wait_condition.inc
  --let $check_count = `SELECT COUNT(*) FROM $check_table`
  --echo # node_$check_node: $check_table has $check_count rows
  --inc $check_node
}
if ($check_async_rows)
{
  --connection node_3
  --let $check_count = `SELECT COUNT(*) FROM $check_table`
  --echo # node_3: $check_table has $check_count rows
  if ($check_count != $check_async_rows)
  {
    --die Wrong number of rows on node_3
  }
}
--let $check_async_rows =
--connection $check_connection
--enable_connect_log
--enable_query_log
