# Runs UPDATEs on t1 that set NULL fields to NULL, and checks that they
# change no row, and that a real change is counted.
# t1 must be empty and have the columns id INT, d DECIMAL(8,3) NULL,
# t TIME NULL, dt DATETIME NULL and b BINARY(5) NULL.

INSERT INTO t1 (id) VALUES (1), (2), (3), (4), (5), (6);
--enable_info
UPDATE t1 SET d= NULL, t= NULL, dt= NULL, b= NULL;
--echo # A change is counted
UPDATE t1 SET d= 1 WHERE id <= 3;
UPDATE t1 SET d= NULL;
UPDATE t1 SET d= NULL;
--disable_info
