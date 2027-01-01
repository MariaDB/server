#
# Part of galera_inconsistency_vote_ddl.test. node_3 has lost the vote on
# the DDL of the round. Wait until it has left the cluster, restart it,
# and wait until it is back in the cluster.
#

# node_1 and node_2 stay in a Primary cluster of 2 nodes.
--let $_node = 2
while ($_node)
{
  --connection node_$_node
  SET SESSION wsrep_sync_wait=0;
  --let $wait_condition = SELECT VARIABLE_VALUE = 2 FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_cluster_size'
  --source include/wait_condition.inc
  if (!$success)
  {
    --die node_3 did not leave the cluster of node_$_node
  }
  --let $wait_condition = SELECT VARIABLE_VALUE = 'Primary' FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_cluster_status'
  --source include/wait_condition.inc
  if (!$success)
  {
    --die node_$_node is not in a Primary cluster
  }
  SET SESSION wsrep_sync_wait=DEFAULT;
  --dec $_node
}

# A node outside the cluster cannot do a causality check.
--connection node_3
SET SESSION wsrep_sync_wait=0;
--let $wait_condition = SELECT VARIABLE_VALUE = 'Disconnected' FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_cluster_status'
--source include/wait_condition.inc
if (!$success)
{
  --die node_3 did not leave the cluster
}

# The test schema is missing on node_3 after round 1, so connect to mysql.
--disconnect node_3
--connect node_3, 127.0.0.1, root, , mysql, $NODE_MYPORT_3
SET SESSION wsrep_sync_wait=0;
--source include/kill_galera.inc
# node_3 rejoins the cluster by SST. start_mysqld.inc waits until node_3
# is ready, so the longer limit must be set before it.
--let $galera_wait_ready_timeout = 180
--source include/start_mysqld.inc
--let $galera_wait_ready_timeout =

--connection node_1
--let $wait_condition = SELECT VARIABLE_VALUE = 3 FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_cluster_size'
--source include/wait_condition.inc
if (!$success)
{
  --die node_3 did not rejoin the cluster
}
