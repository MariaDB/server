--echo #
--echo # MDEV-30048 Prefix keys for CHAR work differently for MyISAM vs InnoDB
--echo # 

SET NAMES utf8mb3;

#
# Engines have different conditions based on the column size
# determining when to use trailing space compressions in key values,
# so let's test different column sizes for better coverage.
#


#
# CHAR(10)
#

CREATE TABLE t1 (a CHAR(10) COLLATE utf8mb3_unicode_nopad_ci, UNIQUE KEY(a));
SHOW CREATE TABLE t1;
INSERT INTO t1 VALUES ('ss'),('ß');
DROP TABLE t1;

CREATE TABLE t1 (a CHAR(10) COLLATE utf8mb3_unicode_nopad_ci, UNIQUE KEY(a(2)));
SHOW CREATE TABLE t1;
INSERT INTO t1 VALUES ('ss'),('ß');
DROP TABLE t1;

#
# CHAR(120)
#

CREATE TABLE t1 (a CHAR(120) COLLATE utf8mb3_unicode_nopad_ci, UNIQUE KEY(a));
SHOW CREATE TABLE t1;
INSERT INTO t1 VALUES ('ss'),('ß');
DROP TABLE t1;

CREATE TABLE t1 (a CHAR(120) COLLATE utf8mb3_unicode_nopad_ci, UNIQUE KEY(a(100)));
SHOW CREATE TABLE t1;
INSERT INTO t1 VALUES ('ss'),('ß');
DROP TABLE t1;

--echo #
--echo # MDEV-30050 Inconsistent results of DISTINCT with NOPAD
--echo #

CREATE TABLE t1 (c CHAR(100) COLLATE utf8mb3_unicode_nopad_ci);
SHOW CREATE TABLE t1;
INSERT INTO t1 VALUES ('ss'),('ß');
SET big_tables=0;
SELECT DISTINCT c FROM t1;
SET big_tables=1;
SELECT DISTINCT c FROM t1;
DROP TABLE t1;
SET big_tables=DEFAULT;


--echo #
--echo # MDEV-41698: Wrong result from index lookup on CHAR(n)
--echo #

SET NAMES utf8mb4;

CREATE TABLE t1 (
  v CHAR(1) CHARACTER SET utf8mb4
    COLLATE utf8mb4_german2_ci,
  KEY(v) USING BTREE
);

INSERT INTO t1 VALUES ('ß'), ('s'), ('x'), (NULL);

SET @mdev41698_saved_note_verbosity=@@session.note_verbosity;
SET note_verbosity=unusable_keys;
SELECT HEX(v) FROM t1 WHERE v = 'ss';
SET note_verbosity=@mdev41698_saved_note_verbosity;
SELECT HEX(v) FROM t1 FORCE INDEX(v) WHERE v = 'ss';
SELECT HEX(v) FROM t1 IGNORE INDEX(v) WHERE v = 'ss';
SELECT HEX(v) FROM t1 WHERE v <=> 'ss';

--sorted_result
SELECT HEX(v) FROM t1 WHERE v = 'ss' OR v = 'x';

--sorted_result
SELECT HEX(v) FROM t1 WHERE v IN ('ss', 'x');

SELECT HEX(v) FROM t1 WHERE v = 's';
SELECT HEX(v) FROM t1 WHERE v = 'ß';

DROP TABLE t1;

CREATE TABLE t1 (
  v VARCHAR(1) CHARACTER SET utf8mb4
    COLLATE utf8mb4_german2_ci,
  KEY(v) USING BTREE
);

INSERT INTO t1 VALUES ('ß'), ('s'), ('x');

SELECT HEX(v) FROM t1 WHERE v = 'ss';
SELECT HEX(v) FROM t1 IGNORE INDEX(v) WHERE v = 'ss';

DROP TABLE t1;

CREATE TABLE t1 (
  v CHAR(2) CHARACTER SET utf8mb4
    COLLATE utf8mb4_german2_ci,
  KEY(v) USING BTREE
);

INSERT INTO t1 VALUES ('ß'), ('s'), ('ss');

--sorted_result
SELECT HEX(v) FROM t1 WHERE v = 'ss';

DROP TABLE t1;

CREATE TABLE t1 (
  v CHAR(1) CHARACTER SET utf8mb4
    COLLATE utf8mb4_bin,
  KEY(v) USING BTREE
);

INSERT INTO t1 VALUES ('ß'), ('s'), ('x');

SELECT COUNT(*) FROM t1 WHERE v = 'ss';

DROP TABLE t1;

CREATE TABLE t1 (
  v CHAR(1) CHARACTER SET utf8mb4
    COLLATE utf8mb4_german2_ci,
  KEY(v) USING BTREE
);

CREATE TABLE t2 (
  v CHAR(2) CHARACTER SET utf8mb4
    COLLATE utf8mb4_german2_ci,
  KEY(v) USING BTREE
);

INSERT INTO t1 VALUES ('ß'), ('s'), ('x');
INSERT INTO t2 VALUES ('ß'), ('ss'), ('s'), ('x');

--replace_column 9 #
EXPLAIN SELECT v FROM t1 WHERE v = 's ';

SELECT HEX(v) FROM t1 WHERE v = 's ';

--replace_column 9 #
EXPLAIN SELECT v FROM t1 WHERE v = 'ß ';

SELECT HEX(v) FROM t1 WHERE v = 'ß ';

PREPARE stmt FROM 'SELECT HEX(v) FROM t1 WHERE v = ?';

SET @p = 'ss';
EXECUTE stmt USING @p;

SET @p = 's';
EXECUTE stmt USING @p;

SET @p = 's ';
EXECUTE stmt USING @p;

SET @p = 'ss';
EXECUTE stmt USING @p;

DEALLOCATE PREPARE stmt;

--sorted_result
SELECT HEX(t2.v), HEX(t1.v)
FROM t2 STRAIGHT_JOIN t1 ON t1.v = t2.v;

DROP TABLE t1, t2;

CREATE TABLE t1 (
  v VARCHAR(1) CHARACTER SET utf8mb4
    COLLATE utf8mb4_unicode_nopad_ci,
  KEY(v) USING BTREE
);

INSERT INTO t1 VALUES ('ß'), ('s'), ('x');

SELECT HEX(v) FROM t1 WHERE v = 'ss';
SELECT COUNT(*) FROM t1 WHERE v = 's ';

DROP TABLE t1;

SET NAMES utf8mb3;
