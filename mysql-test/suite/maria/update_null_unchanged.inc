--echo # $type $extra, row_format=$row_format
eval create table t1 (id int, a int not null, c $type null $extra)
  engine=aria row_format=$row_format;
insert into t1 (id, a, c) values (1, 1, null), (2, 2, null);
--enable_info
--echo # NULL to NULL
update t1 set c= null;
--echo # NULL to the default of the column
update t1 set c= default;
--echo # The default to NULL
update t1 set c= null;
--echo # NULL to NULL again
update t1 set c= null;
--disable_info
drop table t1;
