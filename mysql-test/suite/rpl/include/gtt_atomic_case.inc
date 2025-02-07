# ==== Purpose ====
#
# Run one CREATE OR REPLACE on the table "target", show the result on
# the primary and on the replica, and drop "target".
#
# ==== Usage ====
#
# --let $old_table= CREATE ... target ...   (empty: no old table)
# --let $fill= INSERT INTO target ...       (empty: no rows)
# --let $statement= CREATE OR REPLACE ... target ...
# --let $error= 0                           (or the expected error)
# --source include/gtt_atomic_case.inc
#
# $fill on a GTT creates the instance of this connection.
#

--echo #
if ($old_table)
{
  eval $old_table;
}
if ($fill)
{
  eval $fill;
}
--error $error
eval $statement;
--source include/gtt_atomic_show.inc
drop table if exists target;
