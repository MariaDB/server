# MDEV-38999 fixture: release node_2's applier paused by
# galera_mdev38999_pause_applier.inc and let it catch up.

--connection node_2a
SET GLOBAL debug_dbug = "";
SET DEBUG_SYNC = "now SIGNAL signal.wsrep_apply_cb";

# Do not RESET right away: RESET clears the global debug sync signal set, and
# a waiter woken by the SIGNAL above re-checks that set only after it has
# re-acquired the debug sync mutex. If RESET gets there first the waiter finds
# no signal and goes back to sleep until debug_sync_timeout (300s under MTR).
# So wait until the applier has actually left the sync point.
# node_2a must not do a causal wait here: the applier is not through yet.
--disable_query_log
SET SESSION wsrep_sync_wait = 0;
--let $wait_condition = SELECT COUNT(*) = 0 FROM INFORMATION_SCHEMA.PROCESSLIST WHERE STATE = 'debug sync point: now'
--source include/wait_condition.inc
--enable_query_log

SET DEBUG_SYNC = "RESET";
