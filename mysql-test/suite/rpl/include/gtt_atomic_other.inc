# ==== Purpose ====
#
# Replace the GTT "target" while the connection con1 has an instance
# of it. con1 keeps using the old instance until TRUNCATE.
#
# ==== Usage ====
#
# --let $statement= CREATE OR REPLACE ... target ...
# --let $error= 0                           (or the expected error)
# --source include/gtt_atomic_other.inc
#

--echo #
--connection master
create global temporary table target (old int) on commit preserve rows;
--connection con1
insert into target values (10),(11);
--connection master
--error $error
eval $statement;
--connection con1
show create table target;
select * from target;
truncate table target;
show create table target;
--source include/gtt_atomic_show.inc
drop table if exists target;
