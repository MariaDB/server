--source include/have_symlink.inc
--source include/master-slave.inc

#
# Test create or replace involving GTT tables
#

# Expectations:
# - If the create or replace fails, the original table is still there
# - In the binary log, if the source table is a temporary table or a gtt
#   instance then the new table definition should be generated. Otherwise
#   under statement replication the original query should be replicated. 

--echo #
--echo # Test CREATE LIKE
--echo #

# In the replication log, all CREATE event should have CREATE
# in capital letters !

connection default;
CREATE or replace global temporary table gtt (a int) on commit preserve rows;
# The following create should be replicated as "create ... like"
CREATE or replace table t2 like gtt;
show create table t2;
insert into gtt values(2);
# The following create should be replicated as "create table t2 (a int)"
create or replace table t2 like gtt;
show create table t2;
select * from gtt;
--connect (con1,localhost,root,,)
CREATE or replace global temporary table gtt (b int) on commit preserve rows;
--connection default
select * from gtt;
# The following create should be replicated as "create table t2 (a int)"
create or replace table t2 like gtt;
show create table t2;
truncate table gtt;
# The following create should be replicated as "create ... like"
CREATE or replace table t2 like gtt;
show create table t2;
drop table gtt,t2;
disconnect con1;

# Check that slave could handle the commands
sync_slave_with_master;
connection master;

--source include/show_binlog_events.inc

#
# The tests below replace the table "target" and check it on the
# primary and on the replica, see include/gtt_atomic_case.inc.
#
# A CREATE OR REPLACE that fails keeps the old table. Like any DDL,
# it drops the GTT instance of the connection, also when it fails.
# ER_TABLE_IN_USE (the instance is a source of the statement) is given
# before anything is dropped.
#
# Ways to make the CREATE fail:
# - A duplicate column name fails before the old table is touched.
# - A DATA DIRECTORY that does not exist fails in the storage engine
#   after the old table is renamed away. The error is 1
#   (EE_CANTCREATEFILE).
# - A duplicate key in ... SELECT fails after the new table is
#   created and the old table is renamed away.
#
# Crashes during CREATE OR REPLACE ... SELECT are tested in
# atomic.create_replace_fail.
#

create table base_unique (a int);
insert into base_unique values (1),(2);
create table base_duplicates (a int);
insert into base_duplicates values (1),(1);

--let $old_base= create table target (old int)
--let $old_gtt= create global temporary table target (old int) on commit preserve rows
--let $fill_old= insert into target values (10),(11)
--let $create_gtt= create or replace global temporary table target (new int) on commit preserve rows
--let $create_gtt_dup_column= create or replace global temporary table target (new int, new int) on commit preserve rows
--let $create_gtt_bad_dir= create or replace global temporary table target (new int) on commit preserve rows data directory='/no_such_dir'
--let $create_gtt_select= create or replace global temporary table target (new int) on commit preserve rows select a as new from base_unique
--let $create_gtt_select_dup= create or replace global temporary table target (new int primary key) on commit preserve rows select a as new from base_duplicates
--let $create_base_select= create or replace table target (new int) select a as new from base_unique
--let $create_base_select_dup= create or replace table target (new int primary key) select a as new from base_duplicates

--echo #
--echo # CREATE OR REPLACE GLOBAL TEMPORARY TABLE (definition only)
--echo #

--let $binlog_start= query_get_value(SHOW MASTER STATUS, Position, 1)

--echo # No old table
--let $old_table=
--let $fill=
--let $statement= $create_gtt
--let $error= 0
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_bad_dir
--let $error= 1
--source include/gtt_atomic_case.inc

--echo # Replace a base table
--let $old_table= $old_base
--let $fill= $fill_old
--let $statement= $create_gtt
--let $error= 0
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_dup_column
--let $error= ER_DUP_FIELDNAME
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_bad_dir
--let $error= 1
--source include/gtt_atomic_case.inc

--echo # Replace a GTT without an instance
--let $old_table= $old_gtt
--let $fill=
--let $statement= $create_gtt
--let $error= 0
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_dup_column
--let $error= ER_DUP_FIELDNAME
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_bad_dir
--let $error= 1
--source include/gtt_atomic_case.inc

--echo # Replace a GTT with an instance
--let $old_table= $old_gtt
--let $fill= $fill_old
--let $statement= $create_gtt
--let $error= 0
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_dup_column
--let $error= ER_DUP_FIELDNAME
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_bad_dir
--let $error= 1
--source include/gtt_atomic_case.inc

--source include/show_binlog_events.inc

--echo #
--echo # CREATE OR REPLACE GLOBAL TEMPORARY TABLE ... SELECT
--echo #

--let $binlog_start= query_get_value(SHOW MASTER STATUS, Position, 1)

--echo # No old table
--let $old_table=
--let $fill=
--let $statement= $create_gtt_select
--let $error= 0
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_select_dup
--let $error= ER_DUP_ENTRY
--source include/gtt_atomic_case.inc

--echo # Replace a base table
--let $old_table= $old_base
--let $fill= $fill_old
--let $statement= $create_gtt_select
--let $error= 0
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_select_dup
--let $error= ER_DUP_ENTRY
--source include/gtt_atomic_case.inc

--echo # Replace a GTT without an instance
--let $old_table= $old_gtt
--let $fill=
--let $statement= $create_gtt_select
--let $error= 0
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_select_dup
--let $error= ER_DUP_ENTRY
--source include/gtt_atomic_case.inc

--echo # Replace a GTT with an instance
--let $old_table= $old_gtt
--let $fill= $fill_old
--let $statement= $create_gtt_select
--let $error= 0
--source include/gtt_atomic_case.inc
--let $statement= $create_gtt_select_dup
--let $error= ER_DUP_ENTRY
--source include/gtt_atomic_case.inc

--echo # The instance of this connection is the source
--let $statement= create or replace global temporary table target (new int) on commit preserve rows select old as new from target
--let $error= ER_TABLE_IN_USE
--source include/gtt_atomic_case.inc

--source include/show_binlog_events.inc

--echo #
--echo # CREATE OR REPLACE TABLE replacing a GTT with an instance
--echo #

--let $binlog_start= query_get_value(SHOW MASTER STATUS, Position, 1)

--let $old_table= $old_gtt
--let $fill= $fill_old
--let $statement= create or replace table target (new int)
--let $error= 0
--source include/gtt_atomic_case.inc
--let $statement= create or replace table target (new int) data directory='/no_such_dir'
--let $error= 1
--source include/gtt_atomic_case.inc
--let $statement= $create_base_select
--let $error= 0
--source include/gtt_atomic_case.inc
--let $statement= $create_base_select_dup
--let $error= ER_DUP_ENTRY
--source include/gtt_atomic_case.inc

--source include/show_binlog_events.inc

--echo #
--echo # Replace a GTT while another connection has an instance
--echo #

--let $binlog_start= query_get_value(SHOW MASTER STATUS, Position, 1)

--connect (con1,localhost,root,,)
--let $error= 0
--let $statement= $create_gtt
--source include/gtt_atomic_other.inc
--let $statement= $create_gtt_select
--source include/gtt_atomic_other.inc
--let $statement= $create_base_select
--source include/gtt_atomic_other.inc
--let $error= ER_DUP_ENTRY
--let $statement= $create_gtt_select_dup
--source include/gtt_atomic_other.inc
--disconnect con1
--connection master

--source include/show_binlog_events.inc

--echo #
--echo # LOCK TABLES
--echo #

--let $binlog_start= query_get_value(SHOW MASTER STATUS, Position, 1)

--echo # Replace a base table that is locked for write.
--echo # The new GTT is not locked, but it can be used.
eval $old_base;
eval $fill_old;
lock tables target write, base_unique read;
eval $create_gtt;
insert into target values (20);
select * from target;
unlock tables;
--source include/gtt_atomic_show.inc
drop table target;

eval $old_base;
lock tables target write, base_unique read;
eval $create_gtt_select;
select * from target;
unlock tables;
--source include/gtt_atomic_show.inc
drop table target;

--echo # A failure keeps the base table locked
eval $old_base;
eval $fill_old;
lock tables target write, base_duplicates read;
--error ER_DUP_FIELDNAME
eval $create_gtt_dup_column;
--error 1
eval $create_gtt_bad_dir;
--error ER_DUP_ENTRY
eval $create_gtt_select_dup;
--error ER_DUP_ENTRY
eval $create_base_select_dup;
insert into target values (12);
select * from target;
unlock tables;
--source include/gtt_atomic_show.inc
drop table target;

--echo # LOCK TABLES of a GTT locks only the instance, so DDL on the
--echo # definition fails
eval $old_gtt;
eval $fill_old;
lock tables target write, base_unique read;
--error ER_TABLE_NOT_LOCKED
eval $create_gtt;
--error ER_TABLE_NOT_LOCKED
eval $create_gtt_select;
--error ER_TABLE_NOT_LOCKED
eval $create_base_select;
select * from target;
unlock tables;
--source include/gtt_atomic_show.inc
drop table target;

--echo # The table is not in the LOCK TABLES list
eval $old_base;
lock tables base_unique read;
--error ER_TABLE_NOT_LOCKED
eval $create_gtt;
--error ER_TABLE_NOT_LOCKED
eval $create_gtt_select;
unlock tables;
--source include/gtt_atomic_show.inc
drop table target;

eval $old_gtt;
eval $fill_old;
lock tables base_unique read;
--error ER_TABLE_NOT_LOCKED
eval $create_gtt;
--error ER_TABLE_NOT_LOCKED
eval $create_gtt_select;
--error ER_TABLE_NOT_LOCKED
eval $create_base_select;
select * from target;
unlock tables;
--source include/gtt_atomic_show.inc
drop table target;

--source include/show_binlog_events.inc

drop table base_unique, base_duplicates;
--source include/rpl_end.inc
