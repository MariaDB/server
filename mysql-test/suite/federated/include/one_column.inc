#
# Run $query, which has to fail with $error, on the master, with the slave
# sending only one column in the result set of its SELECT.
#
# SHOW TABLE STATUS, that the master can send first, is not blocked by
# the table lock and returns all columns.
#
connection slave;
lock tables federated.t1 write;
connection master;
--send_eval $query
connection slave;
let $wait_condition= select count(*)=1 from information_schema.processlist
  where state='Waiting for table metadata lock';
--source include/wait_condition.inc
set global debug_dbug='+d,send_one_column';
unlock tables;
connection master;
--error $error
reap;
connection slave;
set global debug_dbug=@old_dbug;
connection master;
