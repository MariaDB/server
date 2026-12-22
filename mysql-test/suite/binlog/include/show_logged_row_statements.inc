# ==== Purpose ====
#
# Show the statements that were logged to the binary log since a position,
# one line for each, or a line that says that nothing was logged. A
# statement is shown by its Annotate_rows event, so this works for the
# row binlog format only (the test is skipped for another format).
# Other events, which differ between the storage engines, are not shown.
#
# ==== Usage ====
#
# --let $pos= query_get_value(SHOW MASTER STATUS, Position, 1)
# <statements>
# --source include/show_logged_row_statements.inc
#
# Parameters:
#   $pos
#     The position in the current binary log to start from.

--source include/have_binlog_format_row.inc

--let $_logged= 0
--let $_i= 1
--let $_type= query_get_value(SHOW BINLOG EVENTS FROM $pos, Event_type, $_i)
while ($_type != 'No such row')
{
  if ($_type == 'Annotate_rows')
  {
    --let $_stmt= query_get_value(SHOW BINLOG EVENTS FROM $pos, Info, $_i)
    --echo # Logged: $_stmt
    --inc $_logged
  }
  --inc $_i
  --let $_type= query_get_value(SHOW BINLOG EVENTS FROM $pos, Event_type, $_i)
}
if (!$_logged)
{
  --echo # Nothing is logged
}
