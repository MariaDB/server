# MDEV-38999 fixture: release node_2's applier paused by
# galera_mdev38999_pause_applier.inc and let it catch up.

--connection node_2a
SET GLOBAL debug_dbug = "";
SET DEBUG_SYNC = "now SIGNAL signal.wsrep_apply_cb";

# Do not RESET right away, wait until the applier has left the sync point.
--source include/galera_debug_sync_wait_resumed.inc

SET DEBUG_SYNC = "RESET";
