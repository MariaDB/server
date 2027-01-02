#
# Check that node_1 and node_2 are both in the cluster and have the same
# GTIDs. Wait until each node
#  - is synced, in a cluster of two nodes,
#  - has the last GTID of the async master node_3 in its binary log,
#  - has that GTID as its slave position,
# and until gtid_binlog_state is the same on both nodes.
#
# No transactions may run on any node.
#
# Parameters:
#   $check_no_slave_pos  Set to 1 to skip the check of the slave position.
#                        The include file resets it.
#

--let $check_connection = $CURRENT_CONNECTION
--disable_query_log
--disable_connect_log
--connection node_3
--let $check_pos = `SELECT @@GLOBAL.gtid_binlog_pos`
--let $check_node = 1
while ($check_node < 3)
{
  --connection node_$check_node
  let $wait_condition =
    SELECT COUNT(*) = 2 FROM information_schema.global_status
    WHERE (variable_name = 'wsrep_cluster_size' AND variable_value = '2')
    OR (variable_name = 'wsrep_local_state_comment' AND
        variable_value = 'Synced');
  --source include/wait_condition.inc
  let $wait_condition =
    SELECT FIND_IN_SET('$check_pos', @@GLOBAL.gtid_binlog_state) > 0;
  --source include/wait_condition.inc
  if (!$check_no_slave_pos)
  {
    let $wait_condition =
      SELECT @@GLOBAL.gtid_slave_pos = '$check_pos';
    --source include/wait_condition.inc
  }
  --inc $check_node
}
--connection node_2
--let $check_state = `SELECT @@GLOBAL.gtid_binlog_state`
--connection node_1
let $wait_condition =
  SELECT @@GLOBAL.gtid_binlog_state = '$check_state';
--source include/wait_condition.inc
--disable_query_log
eval SELECT @@GLOBAL.gtid_binlog_state = '$check_state'
  AS nodes_have_same_gtids;
if (!$check_no_slave_pos)
{
  --let $check_node = 1
  while ($check_node < 3)
  {
    --connection node_$check_node
    --let $check_slave_pos = `SELECT @@GLOBAL.gtid_slave_pos`
    --echo # node_$check_node: gtid_slave_pos is $check_slave_pos
    --inc $check_node
  }
}
--let $check_no_slave_pos =
--connection $check_connection
--enable_connect_log
--enable_query_log
