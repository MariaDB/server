#
# Change the storage engine of mysql.gtid_slave_pos on node_1 and node_2.
# A default installation uses InnoDB, but mtr uses Aria. With InnoDB the
# slave position is part of the transaction.
#
# Parameters:
#   $gtid_pos_engine  InnoDB, or Aria to restore the table
#

--let $gtid_pos_connection = $CURRENT_CONNECTION
--let $gtid_pos_options =
if ($gtid_pos_engine == Aria)
{
  --let $gtid_pos_options = TRANSACTIONAL=0
}
--disable_query_log
--disable_connect_log
--let $gtid_pos_node = 1
while ($gtid_pos_node < 3)
{
  --connection node_$gtid_pos_node
  SET @wsrep_on_orig = @@SESSION.wsrep_on;
  SET SESSION wsrep_on = OFF;
  SET SESSION sql_log_bin = OFF;
  eval ALTER TABLE mysql.gtid_slave_pos ENGINE=$gtid_pos_engine
    $gtid_pos_options;
  SET SESSION sql_log_bin = ON;
  SET SESSION wsrep_on = @wsrep_on_orig;
  --inc $gtid_pos_node
}
--connection $gtid_pos_connection
--enable_connect_log
--enable_query_log
--echo # mysql.gtid_slave_pos uses $gtid_pos_engine
