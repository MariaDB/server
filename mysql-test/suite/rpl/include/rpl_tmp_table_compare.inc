# ==== Purpose ====
#
# Check that a temporary table has the same content on the primary and
# on the replica, then drop it. After the drop, create and drop a
# temporary table with the same name. With slave_ddl_exec_mode=STRICT
# the create fails on the replica if the replica still has a copy of
# the table.
#
# Nothing is written to the result file.
#
# ==== Usage ====
#
# --connection master
# --let $tmp_table= tmp_local_1
# --source suite/rpl/include/rpl_tmp_table_compare.inc
#
# Parameters:
#   $tmp_table
#     Temporary table to compare and drop. Must exist on the current
#     primary connection.

--disable_query_log
--let $_rttc_connection= $CURRENT_CONNECTION
--eval create table base_compare select * from $tmp_table
--sync_slave_with_master
--connection $_rttc_connection
--let $keep_include_silent= 1
--let $diff_tables= $_rttc_connection:base_compare, slave:base_compare
--source include/diff_tables.inc
--let $keep_include_silent= 0
--connection $_rttc_connection
drop table base_compare;
--eval drop temporary table $tmp_table
--eval create temporary table $tmp_table (a int)
--eval drop temporary table $tmp_table
--sync_slave_with_master
--connection $_rttc_connection
--enable_query_log
