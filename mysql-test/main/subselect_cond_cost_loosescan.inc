# Show the subquery executions charged to the LooseScan strategy of $query:
# the difference of its cost with that of $query_base, the same query
# without the conjunct with the subquery, divided by the cost of one
# execution (@exec_cost).

SET optimizer_trace='enabled=on';
--disable_result_log
eval EXPLAIN $query_base;
--enable_result_log
SELECT MAX(jt.cost) INTO @ls_cost_base FROM information_schema.optimizer_trace,
  JSON_TABLE(JSON_EXTRACT(trace, '$**.semijoin_strategy_choice'), '$[*][*]'
    COLUMNS (strategy VARCHAR(32) PATH '$.strategy',
             cost DOUBLE PATH '$.cost')) AS jt
  WHERE jt.strategy = 'LooseScan';
--disable_result_log
eval EXPLAIN $query;
--enable_result_log
SELECT MAX(jt.cost) INTO @ls_cost FROM information_schema.optimizer_trace,
  JSON_TABLE(JSON_EXTRACT(trace, '$**.semijoin_strategy_choice'), '$[*][*]'
    COLUMNS (strategy VARCHAR(32) PATH '$.strategy',
             cost DOUBLE PATH '$.cost')) AS jt
  WHERE jt.strategy = 'LooseScan';
SET optimizer_trace= @save_optimizer_trace;
SELECT ROUND((@ls_cost - @ls_cost_base) / @exec_cost)
  AS loosescan_charged_executions;
