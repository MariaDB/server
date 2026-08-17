# Used by binlog_update_returning_into_unsafe.test, with the storage engine
# in $engine.

--echo #
--echo # Storage engine: $engine
--echo #

--eval CREATE TABLE t1 (a INT) ENGINE=$engine
--eval CREATE TEMPORARY TABLE t2 (a INT) ENGINE=$engine
INSERT INTO t1 VALUES (1),(2);
INSERT INTO t2 VALUES (1),(2);
RESET MASTER;

--echo # A table
--error ER_TOO_MANY_ROWS
UPDATE t1 SET a=a+10 RETURNING a INTO @x;
SHOW WARNINGS;
SELECT * FROM t1 ORDER BY a;

--echo # A temporary table
--error ER_TOO_MANY_ROWS
UPDATE t2 SET a=a+10 RETURNING a INTO @x;
SHOW WARNINGS;
SELECT * FROM t2 ORDER BY a;

--echo # The statements that are written to the binary log
--source include/show_binlog_events.inc

DROP TEMPORARY TABLE t2;
DROP TABLE t1;
