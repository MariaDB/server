# Wait until every thread parked in a DEBUG_SYNC wait on the current server
# has woken up. Source it after the last "SET DEBUG_SYNC = 'now SIGNAL ...'"
# and before "SET DEBUG_SYNC = 'RESET'".
#
# Why: RESET clears the server-wide set of signals. A waiter woken by SIGNAL
# re-checks that set only after it has re-acquired the debug sync mutex, and
# if RESET gets there first the waiter finds no signal and goes back to sleep
# until debug_sync_timeout (300 s under MTR). When the waiter is an applier,
# an SST donor thread or a connection whose result is reaped only after the
# RESET, the test then hangs or is aborted by --testcase-timeout.
#
# Requirements:
# - Every waiter must already be inside its sync point (for example after
#   WAIT_FOR <point>_reached), otherwise there is nothing to wait for.
# - No thread may be meant to stay parked in a DEBUG_SYNC wait at this point,
#   the include waits for all of them to leave.
# - The include is silent and leaves the connection state as it found it.
#   It runs with wsrep_sync_wait=0, a causal read here would block behind the
#   very applier that is being released.

--disable_query_log
SET @galera_debug_sync_wait_resumed_orig = @@SESSION.wsrep_sync_wait;
SET SESSION wsrep_sync_wait = 0;
--let $wait_condition = SELECT COUNT(*) = 0 FROM INFORMATION_SCHEMA.PROCESSLIST WHERE STATE LIKE 'debug sync point%'
--source include/wait_condition.inc
# wait_condition.inc turns the query log back on
--disable_query_log
SET SESSION wsrep_sync_wait = @galera_debug_sync_wait_resumed_orig;
--enable_query_log
