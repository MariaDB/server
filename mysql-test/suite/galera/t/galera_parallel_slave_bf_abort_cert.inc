#
# Body of galera_parallel_slave_bf_abort_cert and
# galera_parallel_slave_bf_abort_cert_nobinlog.
#
# Requires: connection node_2a to node 2, include/galera_cluster.inc done,
# current connection node_1.
#

ALTER TABLE mysql.gtid_slave_pos ENGINE=InnoDB;

--connect node_3, 127.0.0.1, root, , test, $NODE_MYPORT_3
--connection node_3
RESET MASTER;

--connection node_2a
--disable_query_log
--eval CHANGE MASTER TO MASTER_HOST='127.0.0.1', MASTER_USER='root', MASTER_SSL_VERIFY_SERVER_CERT=0, MASTER_PORT=$NODE_MYPORT_3;
--enable_query_log
START SLAVE;

--connection node_3
CREATE TABLE t1 (f1 INTEGER PRIMARY KEY, f2 CHAR(1)) ENGINE=InnoDB;
INSERT INTO t1 VALUES (1, 'a');

--connection node_2a
--let $wait_condition = SELECT COUNT(*) = 1 FROM test.t1;
--source include/wait_condition.inc

--connection node_1
--let $wait_condition = SELECT COUNT(*) = 1 FROM test.t1;
--source include/wait_condition.inc

#
# The async master updates row 1. The worker of node 2 applies the update
# and the group-ending event, and stops before certification. It holds the
# lock of row 1, and its write set is not sent.
#
--connection node_2a
SET SESSION wsrep_sync_wait = 0;
--let $bf_aborts = `SELECT VARIABLE_VALUE FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_local_bf_aborts'`
SET GLOBAL debug_dbug = "d,sync.wsrep_before_local_cert_applier";

--connection node_3
UPDATE t1 SET f2 = 'c' WHERE f1 = 1;

--connection node_2a
SET DEBUG_SYNC = "now WAIT_FOR sync.wsrep_before_local_cert_applier_reached";
SET GLOBAL debug_dbug = "";

#
# Node 1 updates the same row. The applier of node 2 conflicts with the lock
# of the worker and BF aborts it.
#
--connection node_1
UPDATE t1 SET f2 = 'b' WHERE f1 = 1;

--connection node_2a
--let $wait_condition = SELECT VARIABLE_VALUE > $bf_aborts FROM INFORMATION_SCHEMA.GLOBAL_STATUS WHERE VARIABLE_NAME = 'wsrep_local_bf_aborts'
--source include/wait_condition.inc

#
# The BF abort can end the debug sync wait of the worker. The signal then
# stays set until DEBUG_SYNC RESET; debug_dbug is clear, so no thread waits
# for it again.
#
SET DEBUG_SYNC = "now SIGNAL signal.wsrep_before_local_cert_applier";

#
# The worker rolls back and retries. Both nodes end with the value of the
# async master.
#
--let $wait_condition = SELECT COUNT(*) = 1 FROM test.t1 WHERE f2 = 'c';
--source include/wait_condition.inc

--connection node_1
SET SESSION wsrep_sync_wait = 15;
SELECT * FROM t1;

--connection node_2a
SET DEBUG_SYNC = "RESET";
STOP SLAVE;
RESET SLAVE;
SET GLOBAL gtid_slave_pos = "";

DROP TABLE t1;

--connection node_3
DROP TABLE t1;
--source include/kill_binlog_dump_threads.inc
--source include/reset_master_slave.inc

--connection node_1
--disconnect node_2a
--disconnect node_3
