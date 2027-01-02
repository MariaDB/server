# Test replicating from an additional connection of semi-sync mode `$mode2`
# does not interfere with the active connection of mode `$mode1`.
#
# Pre-Conditions:
# * On connection `slave`.
# * CHANGE MASTER `master1` and `master2` set up to
#   replicate from the connection with the same name.
# * None of the replication threads are running.
# * User variables `$mode1` and `$mode2` contain
#   corresponding `@@rpl_semi_sync_slave_enabled` values.
#
# Post-Conditions:
# * On connection `slave`.
# * None of the replication threads are running.
# * @@default_master_connection   = 'master1',
#   @@rpl_semi_sync_slave_enabled =   $mode2

--let $status_var= Rpl_semi_sync_master_clients
--let $status_var_value= 1


# Start `master1`
SET @@SESSION.default_master_connection= 'master1';
--eval SET @@GLOBAL.rpl_semi_sync_slave_enabled= $mode1
--source include/start_slave.inc

# Start `master2`
SET @@SESSION.default_master_connection= 'master2';
--eval SET @@GLOBAL.rpl_semi_sync_slave_enabled= $mode2
--source include/start_slave.inc


# TODO MDEV-40941:
# `Rpl_semi_sync_slave_status` does not refer to `@@default_master_connection`,
# but rather the most recent START SLAVE (`$mode2` in this case).
SHOW STATUS LIKE 'Rpl_semi_sync_slave_status';
SET @@SESSION.default_master_connection= 'master1';
SHOW STATUS LIKE 'Rpl_semi_sync_slave_status';


# Verify `master2`
--connection master2
  if ($mode2)
  {
    --source include/wait_for_status_var.inc
  }
  CREATE TABLE t2 (a INT);
  DROP TABLE t2;
  --save_master_pos
--connection slave
--sync_with_master 0, master2

# Verify `master1`
--connection master1
  if ($mode1)
  {
    --source include/wait_for_status_var.inc
  }
  CREATE TABLE t1 (a INT);
  --save_master_pos
--connection slave
--sync_with_master 0, master1
# The slave counts an ACK only after it has sent it, so the master, and
# thereby this test, can be ahead of the counter. Wait for the ACKs sent so
# far: two on the connection to `master2` (CREATE and DROP of `t2`) and one
# on the connection to `master1` (CREATE of `t1`), each only if semi-sync.
# `>=` lets an unexpected extra ACK show up in the result, not time out.
--let $status_var= Rpl_semi_sync_slave_send_ack
--let $status_var_value= `SELECT 2 * $mode2 + $mode1`
--let $status_var_comparsion= >=
--source include/wait_for_status_var.inc
--let $status_var_comparsion=
SHOW STATUS LIKE 'Rpl_semi_sync_slave_send_ack';


# Stop `master2`
SET @@SESSION.default_master_connection= 'master2';
--source include/stop_slave.inc
# TODO MDEV-40941:
# `Rpl_semi_sync_slave_status` shows OFF after STOP SLAVE on any connection.
SHOW STATUS LIKE 'Rpl_semi_sync_slave_status';

# Verify `master1`
--connection master1
  DROP TABLE t1;
  SHOW STATUS LIKE 'Rpl_semi_sync_master_clients';
  --save_master_pos
--connection slave
--sync_with_master 0, master1
# Same wait: the connection to `master1` has now sent a second ACK (DROP of
# `t1`) if it is semi-sync. STOP SLAVE does not reset the counter, only
# START SLAVE does, so the ACKs of `master2` are still counted.
--let $status_var= Rpl_semi_sync_slave_send_ack
--let $status_var_value= `SELECT 2 * $mode2 + 2 * $mode1`
--let $status_var_comparsion= >=
--source include/wait_for_status_var.inc
--let $status_var_comparsion=
SHOW STATUS LIKE 'Rpl_semi_sync_slave_send_ack';

# Stop `master1`
SET @@SESSION.default_master_connection= 'master1';
--source include/stop_slave.inc
