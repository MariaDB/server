# Run $query without and with the cost of subqueries in table conditions.
# Show the plan and Handler_read_key, which counts the subquery executions.
# Leaves new_mode= @new_mode_on.

SET new_mode= @new_mode_off;
--replace_column 9 #
eval EXPLAIN $query;
FLUSH STATUS;
eval $query;
SHOW STATUS LIKE 'Handler_read_key';

SET new_mode= @new_mode_on;
--replace_column 9 #
eval EXPLAIN $query;
FLUSH STATUS;
eval $query;
SHOW STATUS LIKE 'Handler_read_key';
