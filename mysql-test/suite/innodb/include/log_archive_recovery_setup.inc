--source include/have_innodb.inc
--source include/have_debug.inc
--source include/have_sequence.inc
--source include/not_embedded.inc

--echo #
--echo # MDEV-42350 innodb_log_archive=ON recovery fails
--echo # at the end of the log file
--echo #

--let $archive=`SELECT @@innodb_log_archive`
SET GLOBAL innodb_max_purge_lag_wait=0, innodb_log_archive=OFF;
# A previous test may have shrunk the log file.
--disable_query_log
--let $log_file_size=`SELECT @@innodb_log_file_size`
SET GLOBAL innodb_log_file_size=16777216;
--enable_query_log
SELECT @@GLOBAL.innodb_encrypt_log `OFF`;

# We want just a FILE_CHECKPOINT record with no FILE_MODIFY.
SET GLOBAL innodb_file_per_table=OFF;

CREATE TABLE t1(a BIGINT PRIMARY KEY, b CHAR(255) NOT NULL)
ENGINE=InnoDB DEFAULT CHARSET latin1 STATS_PERSISTENT=0
SELECT seq a, '' b FROM seq_1_to_14100;

SET GLOBAL innodb_max_purge_lag_wait=0, innodb_log_checkpoint_now=ON;
SET @save_dbug= @@GLOBAL.debug_dbug;

--perl
open(my $f, '<', "$ENV{MARIADB_DATADIR}/ib_logfile0") or die "ib_logfile0: $!";
read($f, my $h, 16);
open(my $o, '>', "$ENV{MYSQLTEST_VARDIR}/tmp/first_lsn.inc") or die "inc: $!";
(my $hi,$lo)=unpack('x8NN', $h);
printf $o "--let FIRST_LSN= %08x%08x\n", $hi, $lo;
print $o "--let \$capacity= ", (-s $f) - 12288, "\n";
close($f);
EOF
--source $MYSQLTEST_VARDIR/tmp/first_lsn.inc
--remove_file $MYSQLTEST_VARDIR/tmp/first_lsn.inc

# A previous test may have recreated the file recently. Ensure that at
# least 4 MiB of log has been written since the start of the current
# lap, so that the log archive file will be large enough.
--let $lsn= query_get_value(SHOW GLOBAL STATUS LIKE 'Innodb_lsn_current', Value, 1)
--let $lap= `SELECT 0x$FIRST_LSN + ($lsn - 0x$FIRST_LSN) DIV $capacity * $capacity`
--let $pad= 0
--disable_query_log
while (`SELECT $lsn - $lap < 4194304 + 65536`)
{
  inc $pad;
  eval UPDATE t1 SET b=REPEAT(CHAR(64+$pad MOD 60),255) WHERE a<=1000;
  --let $lsn= query_get_value(SHOW GLOBAL STATUS LIKE 'Innodb_lsn_current', Value, 1)
  --let $lap= `SELECT 0x$FIRST_LSN + ($lsn - 0x$FIRST_LSN) DIV $capacity * $capacity`
}
if ($pad)
{
  SET GLOBAL innodb_max_purge_lag_wait=0, innodb_log_checkpoint_now=ON;
}
--enable_query_log

SET GLOBAL innodb_log_archive=ON;
SET GLOBAL debug_dbug='+d,ib_log_checkpoint_avoid';

# WRITE records of $n bytes (page 0) and $n+1 bytes (page 128 to 16511),
# $n=10+8*innodb_encrypt_log,
# will advance the LSN so that the 16-byte FILE_CHECKPOINT record of the next
# checkpoint ends at a multiple of 4096 bytes in the log file.

--let $big= query_get_value(SELECT MIN(PAGE_NUMBER) AS p FROM information_schema.INNODB_BUFFER_PAGE WHERE SPACE=0 AND PAGE_NUMBER >= 128, p, 1)
if ($big < 128)
{
  --die Wrong page number: $big<128;
}
if ($big > 16511)
{
  --die Wrong page number: $big>16511;
}
SET debug_dbug='+d,skip_page_checksum';
SET GLOBAL innodb_saved_page_number_debug=0;
--let $lsn0= query_get_value(SHOW GLOBAL STATUS LIKE 'Innodb_lsn_current', Value, 1)
SET GLOBAL innodb_fil_make_page_dirty_debug=0;
--let $lsn= query_get_value(SHOW GLOBAL STATUS LIKE 'Innodb_lsn_current', Value, 1)
let $n=`SELECT $lsn - $lsn0`;
if (`SELECT $n NOT IN (10,18)`)
{
  --die Test setup failed: $n not in (10,18)
}
# size of a checkpoint
--let $cp=`SELECT $n+6`

--let $lap= `SELECT 0x$FIRST_LSN + ($lsn - 0x$FIRST_LSN) DIV $capacity * $capacity`
# The archive file is named after the start of the current lap
--let FIRST_LSN= `SELECT LPAD(LOWER(HEX($lap)), 16, '0')`
--let $end= `SELECT $lap + ($lsn + $cp + $n * $n - $lap + 4095) DIV 4096 * 4096`
--let SIZE= `SELECT $end - $lap + 12288`
if (`SELECT $SIZE < 4194304`)
{
  --die Test setup failed: $SIZE < 4 MiB of log since LSN $lap
}
--let $long= `SELECT ($end - $cp - $lsn) MOD $n`
--let $short= `SELECT ($end - $cp - $lsn - ($n + 1) * $long) DIV $n`
--disable_query_log
while ($short)
{
  SET GLOBAL innodb_fil_make_page_dirty_debug=0;
  dec $short;
}
--enable_query_log
evalp SET GLOBAL innodb_saved_page_number_debug=$big;
--disable_query_log
while ($long)
{
  SET GLOBAL innodb_fil_make_page_dirty_debug=0;
  dec $long;
}
--enable_query_log
SET debug_dbug=@save_dbug;
SET GLOBAL innodb_log_checkpoint_now=ON;
SET GLOBAL debug_dbug='+d,ib_log_checkpoint_avoid';
--let $lsn= query_get_value(SHOW GLOBAL STATUS LIKE 'Innodb_lsn_current', Value, 1)
--let NEXT_LSN= `SELECT LPAD(LOWER(HEX($lsn)), 16, '0')`
if ($lsn != $end)
{
  --die Test setup failed: the log ends at LSN $lsn instead of $end
}
