# Restart the server with the error log $error_log_name, a buffer of
# 1024 bytes and rotation above 2048 bytes, and log 60 failed logins,
# about 6000 bytes
--let $restart_parameters= --log-error=$error_log_name --log-error-file-buffer-size=1024 --log-error-file-rotate-size=2048 --log-error-file-rotations=2 --log-warnings=2
--source include/restart_mysqld.inc

--disable_query_log
--disable_result_log
--let $i= 0
while ($i < 60)
{
  --error ER_ACCESS_DENIED_ERROR
  --connect (con_bad_$i,localhost,no_such_user_$i,wrong_password,test)
  --inc $i
}
--enable_result_log
--enable_query_log
--connection default
FLUSH ERROR LOGS;
