# Show the subquery executions charged to the LooseScan strategy of $query:
# the difference of its cost with and without the subquery cost, divided by
# the cost of one execution (@exec_cost).

SET optimizer_trace='enabled=on';
SET new_mode= @new_mode_off;
--disable_result_log
eval EXPLAIN $query;
--enable_result_log
SELECT MAX(jt.cost) INTO @ls_cost_off FROM information_schema.optimizer_trace,
  JSON_TABLE(JSON_EXTRACT(trace, '$**.semijoin_strategy_choice'), '$[*][*]'
    COLUMNS (strategy VARCHAR(32) PATH '$.strategy',
             cost DOUBLE PATH '$.cost')) AS jt
  WHERE jt.strategy = 'LooseScan';
SET new_mode= @new_mode_on;
--disable_result_log
eval EXPLAIN $query;
--enable_result_log
SELECT MAX(jt.cost) INTO @ls_cost_on FROM information_schema.optimizer_trace,
  JSON_TABLE(JSON_EXTRACT(trace, '$**.semijoin_strategy_choice'), '$[*][*]'
    COLUMNS (strategy VARCHAR(32) PATH '$.strategy',
             cost DOUBLE PATH '$.cost')) AS jt
  WHERE jt.strategy = 'LooseScan';
SET optimizer_trace= @save_optimizer_trace;
SELECT ROUND((@ls_cost_on - @ls_cost_off) / @exec_cost)
  AS loosescan_charged_executions;
