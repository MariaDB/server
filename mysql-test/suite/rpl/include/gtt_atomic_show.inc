# ==== Purpose ====
#
# Show the table "target" on the primary and on the replica.
#
# The rows are only shown for a base table, or on the primary when the
# connection has a GTT instance. Reading a GTT without an instance would
# create one and change what the next test sees.
#

--connection master
let $target_type= `SELECT IFNULL(GROUP_CONCAT(table_type ORDER BY table_type),
                   'no table') FROM information_schema.tables
                   WHERE table_schema='test' AND table_name='target'`;
--echo # Primary: $target_type
if ($target_type != 'no table')
{
  show create table target;
}
if ($target_type == 'BASE TABLE')
{
  select * from target;
}
if ($target_type == 'GLOBAL TEMPORARY,GLOBAL TEMPORARY')
{
  select * from target;
}

--sync_slave_with_master
let $target_type= `SELECT IFNULL(GROUP_CONCAT(table_type ORDER BY table_type),
                   'no table') FROM information_schema.tables
                   WHERE table_schema='test' AND table_name='target'`;
--echo # Replica: $target_type
if ($target_type != 'no table')
{
  show create table target;
}
if ($target_type == 'BASE TABLE')
{
  select * from target;
}
--connection master
