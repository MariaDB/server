# Failed logins while writes to the error log fail: more messages than
# the buffer holds, so that some are lost
SET @save_global_dbug= @@global.debug_dbug;
SET GLOBAL debug_dbug= '+d,simulate_file_write_error';
--disable_query_log
--disable_result_log
--let $i= 0
while ($i < 200)
{
  --error ER_ACCESS_DENIED_ERROR
  --connect (bad,localhost,lost_user,wrong,test)
  --inc $i
}
--connection default
--enable_result_log
--enable_query_log
SET GLOBAL debug_dbug= @save_global_dbug;
