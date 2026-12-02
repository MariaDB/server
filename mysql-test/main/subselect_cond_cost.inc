# Run $query. Show the plan and Handler_read_key, which counts the subquery
# executions.

--replace_column 9 #
eval EXPLAIN $query;
FLUSH STATUS;
eval $query;
SHOW STATUS LIKE 'Handler_read_key';
