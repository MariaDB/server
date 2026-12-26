--echo # $type $extra, row_format=$row_format
eval CREATE TABLE t1 (id INT, a INT NOT NULL, c $type NULL $extra)
  ENGINE=Aria ROW_FORMAT=$row_format;
INSERT INTO t1 (id, a, c) VALUES (1, 1, NULL), (2, 2, NULL);
--enable_info
--echo # NULL to NULL
UPDATE t1 SET c= NULL;
--echo # NULL to the default of the column
UPDATE t1 SET c= DEFAULT;
--echo # The default to NULL
UPDATE t1 SET c= NULL;
--echo # NULL to NULL again
UPDATE t1 SET c= NULL;
--disable_info
DROP TABLE t1;
