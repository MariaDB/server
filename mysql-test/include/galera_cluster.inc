# galera_cluster.inc
# ==================
#
# Description
# -----------
# Configure galera cluster with $galera_cluster_size (default: 2) nodes:
# opens the connections node_1 ... node_N via include/galera_init.inc and
# waits until every node is ready.
#
# Then saves the auto_increment_offset of every node in
# $galera_auto_increment_offsets, a comma separated list in node order.
# include/galera_end.inc restores these values at the end of the test,
# because with wsrep_auto_increment_control a node that restarts can get
# another auto_increment_offset. Saving writes nothing to the result
# file.
#
# Parameters
# ----------
# $galera_cluster_size
#   Number of nodes in the cluster. Default 2.
#

if (!$galera_cluster_size)
{
#  --die ERROR IN TEST: $galera_cluster_size variable must be set
  --let $galera_cluster_size = 2
}

--source include/galera_init.inc
--source include/have_innodb.inc
--source include/galera_wait_ready.inc


--let $_galera_node= $galera_cluster_size

while ($_galera_node != 1)
{
  --connection node_$_galera_node
  --source include/galera_wait_ready.inc
  --source include/have_innodb.inc

  --dec $_galera_node
}

--connection node_1

--let $_galera_query_log= $ENABLED_QUERY_LOG
--disable_query_log
--let $galera_auto_increment_offsets=
--let $_galera_node= 1
while ($_galera_node <= $galera_cluster_size)
{
  --connection node_$_galera_node
  --let $_galera_offset= `SELECT @@GLOBAL.auto_increment_offset`
  --let $galera_auto_increment_offsets= $galera_auto_increment_offsets$_galera_offset,
  --inc $_galera_node
}
--connection node_1
if ($_galera_query_log)
{
  --enable_query_log
}
