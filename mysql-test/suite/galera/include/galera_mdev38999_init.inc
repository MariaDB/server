# MDEV-38999 fixture: common setup shared by the galera_MDEV-38999* tests.
#
# Expects: --connection node_2 already active, t1 already created on node_1.
# Leaves: node_2a connected, wsrep_provider_options saved in
# $wsrep_provider_options_orig, repl.causal_read_timeout shortened to 1s so
# a stuck causal wait fails fast instead of hanging for its default 90s.
# Both nodes' isolation level is pinned to REPEATABLE READ: these tests check
# wsrep causal-wait/locking-read bookkeeping, not MVCC visibility, and must
# behave the same regardless of the server's default isolation level. The
# original level of each node is saved here and restored by
# galera_mdev38999_cleanup.inc.

--let $wsrep_provider_options_orig = `SELECT @@wsrep_provider_options`
SET GLOBAL wsrep_provider_options = "repl.causal_read_timeout=PT1S";
--connect node_2a, 127.0.0.1, root, , test, $NODE_MYPORT_2

--connection node_1
--let $tx_isolation_orig_node_1 = `SELECT @@session.tx_isolation`
SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ;

--connection node_2
--let $tx_isolation_orig_node_2 = `SELECT @@session.tx_isolation`
SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ;
