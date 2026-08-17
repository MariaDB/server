# Run a query on the master and on the slave, and compare the results.
#
# Parameters:
#   $q      the query, it returns one value
#   $label  the name of the check
#
# The slave is synchronized with the master first. The check fails
# visibly, when the results are different.

--connection master
--let $cmp_m= `$q`
--sync_slave_with_master
--connection slave
--let $cmp_s= `$q`
--connection master
--let $cmp_same= `SELECT '$cmp_m' = '$cmp_s'`
if ($cmp_same)
{
  --echo # $label: $cmp_m
}
if (!$cmp_same)
{
  --echo # $label: DIFFERENT, master: $cmp_m, slave: $cmp_s
}
