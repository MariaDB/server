# include/galera_backup_unlock_resume.inc
#
# The unlocking statement on node_1 is held at its sync point after the
# resume, and the INSERT on node_1a waits for the backup lock. Print
# whether the unlocking statement still holds its backup lock, let it
# continue, then print the outcome of the INSERT.
#
# Parameters:
#   $unlock_stmt  the unlocking statement, for the output
#   $holder_id    connection ID of node_1
#
# Connections: node_1b runs this include.
#

--disable_query_log
SET DEBUG_SYNC= 'now WAIT_FOR resumed';
if (`SELECT COUNT(*) = 0 FROM INFORMATION_SCHEMA.METADATA_LOCK_INFO WHERE THREAD_ID = $holder_id AND LOCK_TYPE = 'Backup lock'`)
{
  --echo BUG: $unlock_stmt released the backup lock before it resumed the provider
}
if (`SELECT COUNT(*) > 0 FROM INFORMATION_SCHEMA.METADATA_LOCK_INFO WHERE THREAD_ID = $holder_id AND LOCK_TYPE = 'Backup lock'`)
{
  --echo $unlock_stmt holds the backup lock after the resume
}
SET DEBUG_SYNC= 'now SIGNAL go';
--connection node_1
--reap
--connection node_1a
--disable_result_log
--error 0, ER_UNKNOWN_COM_ERROR
--reap
--enable_result_log
if ($mysql_errno)
{
  --echo BUG: the INSERT failed with ER_UNKNOWN_COM_ERROR
}
if (!$mysql_errno)
{
  --echo INSERT committed
}
--enable_query_log
