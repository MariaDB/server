# Show the plan of $query, the subquery executions charged to b by the
# optimizer and the executions measured. $other_lookups is the number of
# index lookups that are not subquery executions.

SET optimizer_trace='enabled=on';
--replace_column 9 #
eval EXPLAIN $query;
SELECT ROUND(JSON_VALUE(JSON_EXTRACT(trace,
               '$**.best_access_path.subquery_cond_cost'), '$[last]') /
             @exec_cost)
INTO @charged FROM information_schema.optimizer_trace;
SET optimizer_trace=DEFAULT;
FLUSH STATUS;
eval $query;
eval SELECT VARIABLE_VALUE - $other_lookups INTO @measured
FROM information_schema.SESSION_STATUS
WHERE VARIABLE_NAME = 'HANDLER_READ_KEY';
SELECT @charged AS charged_executions, @measured AS measured_executions;
