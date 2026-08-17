# Run one statement on a table with automatically created partitions, and
# compare the master with the slave.
#
# Parameters:
#   $kind    h: PARTITION BY SYSTEM_TIME INTERVAL .. AUTO, r: RANGE COLUMNS
#            .. INTERVAL
#   $stmt    the statement to run when a partition is due
#   $label   the name of the case
#
# The table is created at 2000-01-01 and the statement is run later, so that
# some partitions are due. The partitions with the numbers of their rows,
# and the data must be the same on the master and on the slave, and
# the slave SQL thread must keep running.

--connection master
SET timestamp= UNIX_TIMESTAMP('2000-01-01 00:00:00');
--let $is_h= `SELECT '$kind' = 'h'`
if ($is_h)
{
  CREATE TABLE h (a INT) ENGINE=InnoDB WITH SYSTEM VERSIONING
    PARTITION BY SYSTEM_TIME INTERVAL 1 HOUR AUTO;
  INSERT INTO h VALUES (1);
  SET timestamp= UNIX_TIMESTAMP('2000-01-01 05:30:00');
  --let $t= h
  --let $q= SELECT GROUP_CONCAT(a ORDER BY a) FROM h FOR SYSTEM_TIME ALL
}
if (!$is_h)
{
  CREATE TABLE r (c DATE, a INT) ENGINE=InnoDB
    PARTITION BY RANGE COLUMNS (c) INTERVAL 1 DAY
    (PARTITION p0 VALUES LESS THAN ('2000-01-01'));
  INSERT INTO r VALUES ('1999-12-30', 1);
  SET timestamp= UNIX_TIMESTAMP('2000-01-05 00:00:00');
  --let $t= r
  --let $q= SELECT GROUP_CONCAT(a ORDER BY a) FROM r
}
--disable_warnings
--disable_result_log
--eval $stmt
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
