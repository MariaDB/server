# ==== Purpose ====
#
# Count the Table_map events of table test.$tm_table in the binary log dumps
# made by rpl_binlog_dump_end.inc, the master's and the slave's.
#
# ==== Usage ====
#
# --let $tm_table= t1
# --source suite/rpl/include/rpl_count_table_map.inc

--let SEARCH_PATTERN= Table_map: .test.\..$tm_table. mapped
--let SEARCH_FILE= $MYSQL_TMP_DIR/mysqlbinlog_master.out
--source include/search_pattern_in_file.inc
--let SEARCH_FILE= $MYSQL_TMP_DIR/mysqlbinlog_slave.out
--source include/search_pattern_in_file.inc
