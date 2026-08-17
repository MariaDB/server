# Run one statement as a prepared statement on a table with automatically
# created partitions, and compare the master with the slave.
#
# PREPARE creates the partitions that are due without writing them to
# the binary log (MDEV-43149), so no partition is due here: the statement is
# prepared and executed at the time when the table is created. The same
# statement runs in rpl_returning_into_case.inc with the partitions due.
#
# Parameters:
#   $kind    h: PARTITION BY SYSTEM_TIME INTERVAL .. AUTO, r: RANGE COLUMNS
#            .. INTERVAL
#   $stmt    the statement to prepare and to execute twice
#   $label   the name of the case
#
# The partitions with the numbers of their rows, and the data must be
# the same on the master and on the slave, and the slave SQL thread must keep
# running.

--connection master
--let $is_h= `SELECT '$kind' = 'h'`
if ($is_h)
{
  SET timestamp= UNIX_TIMESTAMP('2000-01-01 00:00:00');
  CREATE TABLE h (a INT) ENGINE=InnoDB WITH SYSTEM VERSIONING
    PARTITION BY SYSTEM_TIME INTERVAL 1 HOUR AUTO;
  INSERT INTO h VALUES (1);
  --let $t= h
  --let $q= SELECT GROUP_CONCAT(a ORDER BY a) FROM h FOR SYSTEM_TIME ALL
}
if (!$is_h)
{
  SET timestamp= UNIX_TIMESTAMP('1999-12-31 00:00:00');
  CREATE TABLE r (c DATE, a INT) ENGINE=InnoDB
    PARTITION BY RANGE COLUMNS (c) INTERVAL 1 DAY
    (PARTITION p0 VALUES LESS THAN ('2000-01-01'));
  INSERT INTO r VALUES ('1999-12-30', 1);
  --let $t= r
  --let $q= SELECT GROUP_CONCAT(a ORDER BY a) FROM r
}
--disable_warnings
--disable_result_log
--eval PREPARE stmt_case FROM '$stmt'
EXECUTE stmt_case;
EXECUTE stmt_case;
DEALLOCATE PREPARE stmt_case;
--enable_result_log
--enable_warnings
SET timestamp= DEFAULT;

--let $m_parts= `SELECT GROUP_CONCAT(partition_name, ':', table_rows ORDER BY partition_ordinal_position) FROM information_schema.partitions WHERE table_name='$t'`
--let $m_data= `$q`
--sync_slave_with_master
--connection slave
--let $s_parts= `SELECT GROUP_CONCAT(partition_name, ':', table_rows ORDER BY partition_ordinal_position) FROM information_schema.partitions WHERE table_name='$t'`
--let $s_data= `$q`
--connection master
--let $same= `SELECT '$m_parts|$m_data' = '$s_parts|$s_data'`
if ($same)
{
  --echo # $label: the same
  --echo #   $m_parts | $m_data
}
if (!$same)
{
  --echo # $label: DIFFERENT
  --echo #   master: $m_parts | $m_data
  --echo #   slave:  $s_parts | $s_data
}
--eval DROP TABLE $t
