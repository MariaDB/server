# MDEV-38999 fixture: release node_2's applier paused by
# galera_mdev38999_pause_applier.inc and let it catch up.
#
# RESET clears the *global* signal set (debug_sync_reset() in
# sql/debug_sync.cc), not just this connection's own state. Issuing it right
# after SIGNAL can race ahead of the applier thread waking from its WAIT_FOR
# and clear "signal.wsrep_apply_cb" before the applier ever observes it - the
# applier then sleeps until the unrelated debug-sync-timeout, well past this
# test's own wait_condition.inc timeout (MDEV-42946). Wait until no thread is
# still parked in the sync point before resetting.

--connection node_2a
SET GLOBAL debug_dbug = "";
SET DEBUG_SYNC = "now SIGNAL signal.wsrep_apply_cb";
--let $wait_condition = SELECT COUNT(*) = 0 FROM information_schema.processlist WHERE state = "debug sync point: now"
--source include/wait_condition.inc
SET DEBUG_SYNC = "RESET";
