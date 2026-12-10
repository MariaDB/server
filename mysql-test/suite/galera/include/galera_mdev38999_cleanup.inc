# MDEV-38999 fixture: common teardown shared by the galera_MDEV-38999* tests.
#
# Expects: $wsrep_provider_options_orig, $tx_isolation_orig_node_1 and
# $tx_isolation_orig_node_2 set by galera_mdev38999_init.inc.

--connection node_2
--disable_query_log
--eval SET GLOBAL wsrep_provider_options = "$wsrep_provider_options_orig"
SET SESSION wsrep_sync_wait = 0;
--eval SET SESSION tx_isolation = '$tx_isolation_orig_node_2'
--enable_query_log

--connection node_1
--disable_query_log
--eval SET SESSION tx_isolation = '$tx_isolation_orig_node_1'
--enable_query_log
DROP TABLE t1;

--disconnect node_2a
