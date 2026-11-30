# Run by mdev-42549.test via a separate mysqltest process,
# to get more than the default 64 connections.
--disable_query_log
--disable_result_log
let $i= 501;
while ($i)
{
  --connect (c$i,localhost,root,,test,,,connect_timeout=60)
  --send SELECT GET_LOCK('a', 300)
  --dec $i
}
--connection default
--let $wait_condition= SELECT VARIABLE_VALUE > 500 FROM information_schema.GLOBAL_STATUS WHERE VARIABLE_NAME='Threadpool_threads'
--source include/wait_condition.inc
--echo # pool has more than 500 threads
