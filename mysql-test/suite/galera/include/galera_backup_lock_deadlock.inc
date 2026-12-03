# include/galera_backup_lock_deadlock.inc
#
# Check for a deadlock between a backup lock statement on node 1 and a
# write in the provider order on node 1: the lock statement holds its
# backup lock and waits for the provider pause, the pause waits for the
# write, and the write waits for the backup lock. Print one line:
#
#   BUG: <name>: deadlock: ...
#   <name>: no deadlock, lock statement errno: <errno>
#
# Without a deadlock, reap the lock statement, run $dl_unlock, and reap
# the write.
#
# Only a kill of node 1 ends a deadlock. Then kill node 1 and start it
# again. Connections other than node_1 and node_2 to node 1 are lost. The
# result differs, so mtr restarts the servers after the test.
#
# Parameters:
#   $dl_name        label to print
#   $dl_lock_conn   connection that runs the backup lock statement
#   $dl_lock_id     its connection ID
#   $dl_unlock      statement that releases the backup lock
#   $dl_write       PROCESSLIST condition that selects the write
#   $dl_write_conn  connection that runs the write, empty for an applier
#

--disable_query_log
--connection node_1
SET SESSION wsrep_sync_wait= 0;
--let $dl_lock_waits= ID = $dl_lock_id AND COMMAND = 'Query' AND STATE <> 'Waiting for backup lock'
--let $dl_write_waits= ($dl_write) AND STATE = 'Waiting for backup lock'
--let $dl_paused= SELECT VARIABLE_VALUE <> 'Synced' FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_local_state_comment'
--let $dl_deadlock= SELECT ($dl_paused) AND (SELECT COUNT(*) = 1 FROM INFORMATION_SCHEMA.PROCESSLIST WHERE $dl_lock_waits) AND (SELECT COUNT(*) > 0 FROM INFORMATION_SCHEMA.PROCESSLIST WHERE $dl_write_waits)
--let $dl_lock_ended= SELECT COUNT(*) = 1 FROM INFORMATION_SCHEMA.PROCESSLIST WHERE ID = $dl_lock_id AND COMMAND <> 'Query'
--let $wait_condition= SELECT ($dl_deadlock) OR ($dl_lock_ended)
--source include/wait_condition.inc
--disable_query_log
--let $dl_found= `$dl_deadlock`

if (!$dl_found)
{
  --connection $dl_lock_conn
  --disable_result_log
  --error 0, ER_BACKUP_STAGE_FAILED
  --reap
  --enable_result_log
  --echo $dl_name: no deadlock, lock statement errno: $mysql_errno
  --eval $dl_unlock
  if ($dl_write_conn)
  {
    --connection $dl_write_conn
    --reap
  }
}

if ($dl_found)
{
  --echo BUG: $dl_name: deadlock: the lock statement waits for the provider pause, the pause waits for the write, the write waits for the backup lock
  --source include/kill_galera.inc

  --connection node_2
  --let $wait_condition= SELECT VARIABLE_VALUE = 'non-Primary' FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_cluster_status'
  --source include/wait_condition.inc

  # Node 1 is not safe to bootstrap after the kill. It joins node 2.
  --connection node_1
  --let $start_mysqld_params= --wsrep-cluster-address=gcomm://127.0.0.1:$NODE_GALERAPORT_2
  --source include/start_mysqld.inc
  --let $start_mysqld_params=

  --connection node_2
  --let $wait_condition= SELECT VARIABLE_VALUE = 2 FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_cluster_size'
  --source include/wait_condition.inc
  --let $wait_condition= SELECT VARIABLE_VALUE = 'Synced' FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_local_state_comment'
  --source include/wait_condition.inc
}
--enable_query_log
