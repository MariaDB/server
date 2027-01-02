#
# Helper for MDEV-41907: assert that $pattern is not present in the error logs
# of both nodes (since the start of the test).
#
# Parameters:
#   $pattern - perl regular expression to look for
#

--let SEARCH_PATTERN = $pattern
--let SEARCH_FILE = $MYSQLTEST_VARDIR/log/mysqld.1.err
--source include/search_pattern_in_file.inc
--let SEARCH_FILE = $MYSQLTEST_VARDIR/log/mysqld.2.err
--source include/search_pattern_in_file.inc
