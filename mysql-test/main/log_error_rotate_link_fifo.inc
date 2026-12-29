# Restart the server with the error log $error_log_name, a buffer of
# 10240 bytes and rotation at 1 MB, and log 20000 failed logins, about
# 2.2 MB
--let $restart_parameters= --log-error=$error_log_name --log-error-file-buffer-size=10240 --log-error-file-rotate-size=1M --log-error-file-rotations=2 --log-warnings=2
--source include/restart_mysqld.inc

--disable_query_log
--disable_result_log
--let $i= 0
while ($i < 20000)
{
  --error ER_ACCESS_DENIED_ERROR
  --connect (con_bad_$i,localhost,no_such_user_$i,wrong_password,test)
  --inc $i
}
--enable_result_log
--enable_query_log
--connection default
FLUSH ERROR LOGS;
