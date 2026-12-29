# Show the conjuncts with subqueries collected for $query: the
# subquery_cond_costs step of the optimizer trace, one array per JOIN that
# has such conjuncts.

SET optimizer_trace='enabled=on';
--disable_result_log
eval EXPLAIN $query;
--enable_result_log
SELECT JSON_DETAILED(JSON_EXTRACT(trace, '$**.collected_subquery_cond_costs'))
  AS collected_subquery_cond_costs FROM information_schema.optimizer_trace;
SET optimizer_trace= @save_optimizer_trace;
