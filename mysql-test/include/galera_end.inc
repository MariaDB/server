# galera_end.inc
# ==============
#
# Description
# -----------
# Ends a test that started with include/galera_cluster.inc, so that the
# next test on the same servers starts with the same cluster state. For
# each node, in one pass, it does three things, in this order:
#
# 1. Waits until the node runs no more applier threads than its
#    wsrep_slave_threads asks for. After wsrep_slave_threads is lowered,
#    an extra applier thread exits only after it applies one more write
#    set that another node replicated. While the node has extra applier
#    threads, another node replicates one DROP TABLE IF EXISTS at a time,
#    and this file waits until the node has applied it. An applier thread
#    that has already decided to exit can still apply one more write set,
#    so a write set does not always end a thread.
#
# 2. Restores the auto_increment_offset of the node, if
#    include/galera_cluster.inc saved it. With
#    wsrep_auto_increment_control, a node gets its auto_increment_offset
#    from its index in the cluster view, and a node that restarts can get
#    another index. The check after the test compares the global
#    variables with the values before the test, so a changed
#    auto_increment_offset makes the test fail.
#
# 3. Closes the connection node_N opened via include/galera_init.inc.
#
# Steps 1 and 2 use their own connections, so the state the test left in
# its sessions does not matter, and they write nothing to the result
# file.
#
# Parameters
# ----------
# $galera_cluster_size
#   Number of nodes in the cluster.
# $galera_auto_increment_offsets
#   Set by include/galera_cluster.inc.
#

--let $_galera_end_query_log= $ENABLED_QUERY_LOG
--let $_galera_end_result_log= $ENABLED_RESULT_LOG
--let $_galera_end_warnings= $ENABLED_WARNINGS
--disable_query_log
--disable_result_log
--disable_warnings

--let $_galera_node= $galera_cluster_size
while ($_galera_node)
{
  # The node that replicates the write sets that make the extra applier
  # threads of this node exit.
  --let $_galera_end_source= 1
  if ($_galera_node == 1)
  {
    --let $_galera_end_source= 2
  }

  --let $_galera_end_port= \$NODE_MYPORT_$_galera_end_source
  --connect(galera_end_source,127.0.0.1,root,,test,$_galera_end_port,)
  SET SESSION wsrep_sync_wait= 0;

  --let $_galera_end_port= \$NODE_MYPORT_$_galera_node
  --connect(galera_end_node,127.0.0.1,root,,test,$_galera_end_port,)
  SET SESSION wsrep_sync_wait= 0;

  # Step 1: wait until the node has no extra applier threads.
  --let $_galera_end_extra_query= SELECT VARIABLE_VALUE - @@GLOBAL.wsrep_slave_threads FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_applier_thread_count'
  --let $_galera_end_extra= `$_galera_end_extra_query`
  # Each extra thread exits after at most two write sets.
  --let $_galera_end_limit= `SELECT 2 * GREATEST($_galera_end_extra, 0)`
  while ($_galera_end_extra > 0)
  {
    if (!$_galera_end_limit)
    {
      --die galera_end.inc: node_$_galera_node still runs $_galera_end_extra applier threads more than wsrep_slave_threads
    }
    --dec $_galera_end_limit

    # DROP TABLE IF EXISTS replicates as TOI even when the table does not
    # exist, and changes nothing.
    --connection galera_end_source
    DROP TABLE IF EXISTS test.galera_end;
    --let $_galera_end_seqno= `SELECT VARIABLE_VALUE FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_last_committed'`

    --connection galera_end_node
    --let $wait_condition= SELECT VARIABLE_VALUE >= $_galera_end_seqno FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_last_committed'
    --source include/wait_condition.inc
    --disable_query_log
    --let $_galera_end_extra= `$_galera_end_extra_query`
  }

  # Step 2: restore the auto_increment_offset that
  # include/galera_cluster.inc saved for the node. The saved list has one
  # entry and one comma for each node.
  --let $_galera_end_offset= `SELECT IF(LENGTH('$galera_auto_increment_offsets') - LENGTH(REPLACE('$galera_auto_increment_offsets', ',', '')) >= $_galera_node, SUBSTRING_INDEX(SUBSTRING_INDEX('$galera_auto_increment_offsets', ',', $_galera_node), ',', -1), 0)`
  if ($_galera_end_offset)
  {
    --eval SET GLOBAL auto_increment_offset= $_galera_end_offset
  }

  --disconnect galera_end_node
  --disconnect galera_end_source

  # Step 3: close node_N. The test's query log setting decides whether
  # the disconnect is written to the result file.
  if ($_galera_end_query_log)
  {
    --enable_query_log
  }
  if ($galera_debug)
  {
    --echo Disconnecting node_$_galera_node
  }
  --disconnect node_$_galera_node
  --disable_query_log

  --dec $_galera_node
}

if ($_galera_end_warnings)
{
  --enable_warnings
}
if ($_galera_end_result_log)
{
  --enable_result_log
}
if ($_galera_end_query_log)
{
  --enable_query_log
}
