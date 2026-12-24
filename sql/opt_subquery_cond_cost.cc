/*
   Copyright (c) 2026, MariaDB

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335  USA */

/**
  @file

  Cost of correlated subqueries in the conditions attached to tables
*/

#include "mariadb.h"
#include "sql_priv.h"
#include "sql_select.h"
#include "opt_trace.h"
#include "opt_subquery_cond_cost.h"


/*
  @brief
    Get a lower bound of the cost of executing a subquery once

  @details
    The subquery is not optimized yet, so the bound is one index lookup
    into the first table of each of its SELECTs. A SELECT without tables
    costs nothing.
*/

static double subquery_eval_cost(Item_subselect *subq)
{
  double cost= 0.0;
  for (SELECT_LEX *sl= subq->unit->first_select(); sl; sl= sl->next_select())
  {
    List_iterator_fast<TABLE_LIST> it(sl->leaf_tables);
    TABLE_LIST *tl;

    while ((tl= it++))
    {
      if (tl->table)
      {
        const OPTIMIZER_COSTS *costs= tl->table->file->costs;
        cost+= (costs->key_lookup_cost + costs->row_lookup_cost +
                costs->row_copy_cost);
        break;
      }
    }
  }
  return cost;
}


/*
  Collects the conjuncts of WHERE and ON conditions that contain subqueries
  executed for the rows of a join into JOIN::subquery_where_cond_costs and
  JOIN::subquery_on_cond_costs
*/

class Subquery_cond_cost_collector
{
  JOIN *join;
  table_map join_tables;
  /* Subqueries of the conjunct being added */
  Subquery_ptrs found;
  /* Subqueries with the subquery cache that are charged already */
  Subquery_ptrs charged;

  bool is_charged(Item_subselect *subq) const
  {
    for (Item_subselect *s : charged)
      if (s == subq)
        return true;
    return false;
  }

  void trace_tables(const char *name, table_map tables) const
  {
    Json_writer_array trace_arr(join->thd, name);
    for (uint i= 0; i < join->table_count; i++)
    {
      if (join->join_tab[i].table->map & tables)
        trace_arr.add_table_name(&join->join_tab[i]);
    }
  }

  /* Print the collected conjuncts to the optimizer trace */
  void trace() const
  {
    THD *thd= join->thd;
    Json_writer_object trace_wrapper(thd);
    Json_writer_array trace_costs(thd, "collected_subquery_cond_costs");

    for (const JOIN::Subquery_where_cond_cost &c :
         join->subquery_where_cond_costs)
    {
      Json_writer_object trace_cost(thd);
      trace_cost.add("condition", c.cond);
      trace_tables("used_tables", c.used_tables);
      trace_cost.add("cost", c.cost);
    }
    for (const JOIN::Subquery_on_cond_cost &c : join->subquery_on_cond_costs)
    {
      Json_writer_object trace_cost(thd);
      trace_cost.add("condition", c.cond);
      trace_tables("used_tables", c.used_tables);
      trace_tables("outer_join_inner_tables", c.inner_tables);
      trace_cost.add("cost", c.cost);
    }
  }

  /*
    Whether the subquery is executed again on every evaluation of its
    conjunct while this join runs
  */
  bool reexecuted(THD *thd, Item_subselect *subq)
  {
    uint8 uncacheable= subq->engine->uncacheable() & ~UNCACHEABLE_EXPLAIN;
    /* A cacheable subquery is executed once and its result is reused */
    if (!uncacheable)
      return false;
    /*
      The subquery cache returns the stored result while the parameters
      are constant, which they are in this join without its tables
    */
    return !subq->expr_cache_is_needed(thd) ||
           (subq->used_tables() & join_tables);
  }

  /**
    @param conj                    conjunct to add
    @param outer_join_inner_tables non-const inner tables of the outer join
                                   if the conjunct is part of its ON condition,
                                   or 0 if it is part of WHERE

    @return false                  success
            true                   out-of-memory
  */

  bool add_conjunct(Item *conj, table_map outer_join_inner_tables)
  {
    THD *thd= join->thd;
    table_map used_tables= conj->used_tables() & join_tables;
    double cost= 0.0;

    if (!conj->with_subquery())
      return false;
    if (!used_tables)
    {
      // The conjunct refers to none of the non-const tables of this join

      if ((conj->used_tables() & ~OUTER_REF_TABLE_BIT) != RAND_TABLE_BIT)
      {
        /*
          A deterministic conjunct of WHERE is checked once per execution
          of the join, before any table is read: it does not affect the
          choice of the plan
        */
        return false;
      }
      /*
        A non-deterministic conjunct goes to the last table, or to the last
        inner table of its outer join (see make_join_select()).
        Subquery_cond_penalty::init() charges a conjunct at the table that
        completes its 'used_tables', so set them to those tables.
      */
      used_tables= (outer_join_inner_tables ? outer_join_inner_tables :
                    join_tables);
    }
    found.clear();
    if (conj->walk(&Item::collect_subquery_processor, &found, 0))
      return true;
    for (Item_subselect *subq : found)
    {
      if (!reexecuted(thd, subq) || is_charged(subq))
        continue;
      cost+= subquery_eval_cost(subq);
      /*
        With the subquery cache, we charge the subquery only once.
        Other evaluations reuse its result. We store the pointer in
        the 'charged' array, so next iterations will skip the subquery
        after checking 'is_charged()'.
      */
      if (subq->expr_cache_is_needed(thd) && charged.push_back(subq))
        return true;
    }
    if (cost == 0.0)
      return false;
    if (outer_join_inner_tables)
    {
      JOIN::Subquery_on_cond_cost entry;
      entry.cond= conj;
      entry.used_tables= used_tables;
      entry.inner_tables= outer_join_inner_tables;
      entry.cost= cost;
      return join->subquery_on_cond_costs.push_back(entry);
    }
    JOIN::Subquery_where_cond_cost entry;
    entry.cond= conj;
    entry.used_tables= used_tables;
    entry.cost= cost;
    return join->subquery_where_cond_costs.push_back(entry);
  }

  /**
    Collect the conjuncts with subqueries of a WHERE or ON condition

    @param cond                    WHERE condition of the JOIN, or the ON
                                   condition of an outer join
    @param outer_join_inner_tables for an ON condition, its outer join's
                                   inner tables that are not const (never
                                   0), or 0 for WHERE

    @return false                  success
            true                   out-of-memory
  */
  bool add_cond(Item *cond, table_map outer_join_inner_tables)
  {
    if (cond->type() == Item::COND_ITEM &&
        ((Item_cond *) cond)->functype() == Item_func::COND_AND_FUNC)
    {
      List_iterator_fast<Item> it(*((Item_cond *) cond)->argument_list());
      Item *item;
      while ((item= it++))
      {
        if (add_conjunct(item, outer_join_inner_tables))
          return true;
      }
      return false;
    }
    return add_conjunct(cond, outer_join_inner_tables);
  }

  /**
    Collect the conjuncts with subqueries of the ON conditions in a join list
    and in all nests inside it

    @param join_list  the tables and nests of one level of the join: the
                      top level join list of the JOIN, or the join list of
                      a nest on the recursive calls

    @return false                  success
            true                   out-of-memory
  */
  bool add_on_exprs(List<TABLE_LIST> *join_list)
  {
    List_iterator_fast<TABLE_LIST> it(*join_list);
    TABLE_LIST *tbl;
    while ((tbl= it++))
    {
      if (tbl->on_expr)
      {
        /*
          tbl->on_expr is set only if it's the inner side of a LEFT outer join
          (RIGHT joins are already converted to LEFT joins
          in simplify_joins()). The inner side has two possible shapes:
          - a nest, e.g. t1 LEFT JOIN (t2, t3) ON …. The nest's
            nested_join->used_tables is the map of tables inside it (t2, t3).
          - a single base table, e.g. t1 LEFT JOIN t2 ON ….
            Its own table->map is used (t2).
        */
        table_map outer_join_inner_tables=
          (tbl->nested_join ? tbl->nested_join->used_tables : tbl->table->map);
        if ((outer_join_inner_tables&= join_tables) &&
            add_cond(tbl->on_expr, outer_join_inner_tables))
          return true;
      }
      if (tbl->nested_join && add_on_exprs(&tbl->nested_join->join_list))
        return true;
    }
    return false;
  }

public:
  Subquery_cond_cost_collector(JOIN *join_arg, table_map join_tables_arg)
    : join(join_arg), join_tables(join_tables_arg),
      found(join_arg->thd->mem_root), charged(join_arg->thd->mem_root)
  {}

  /**
    Collect the conjuncts with subqueries of WHERE and of all ON conditions
    of the JOIN into JOIN::subquery_where_cond_costs and
    JOIN::subquery_on_cond_costs, replacing what they held

    @return false                  success
            true                   out-of-memory
  */
  bool collect()
  {
    THD *thd= join->thd;
    join->subquery_where_cond_costs.clear();
    join->subquery_on_cond_costs.clear();
    if ((join->conds && add_cond(join->conds, 0)) ||
        add_on_exprs(join->join_list))
      return true;
    if (thd->trace_started() &&
        (join->subquery_where_cond_costs.size() ||
         join->subquery_on_cond_costs.size()))
      trace();
    return false;
  }
};


bool collect_subquery_cond_costs(JOIN *join, table_map join_tables)
{
  return Subquery_cond_cost_collector(join, join_tables).collect();
}


bool Subquery_cond_penalty::init(JOIN *join, JOIN_TAB *s,
                                 table_map remaining_tables,
                                 double prefix_rows_arg,
                                 uint use_cond_selectivity)
{
  table_map map= s->table->map;
  table_map later_tables= remaining_tables & ~map;

  attached_cost= scan_filter_cost= rechecked_cost= 0.0;
  last_inner_rechecked_cost= precond_cost= 0.0;
  is_inner_of_outer_join= MY_TEST(map & join->outer_join);
  prefix_rows= prefix_rows_arg;

  for (const JOIN::Subquery_where_cond_cost &c :
       join->subquery_where_cond_costs)
  {
    if (!(c.used_tables & map) || (c.used_tables & later_tables))
      continue;
    attached_cost+= c.cost;
    /* The scan filter of an inner table is made from the ON condition */
    if (c.used_tables == map && !is_inner_of_outer_join)
      scan_filter_cost+= c.cost;
  }

  for (const JOIN::Subquery_on_cond_cost &c : join->subquery_on_cond_costs)
  {
    if (!(c.inner_tables & map) || (c.used_tables & later_tables))
      continue;
    if (c.used_tables & map)
    {
      if (c.used_tables == map)
        scan_filter_cost+= c.cost;
    }
    else if (!(c.inner_tables & ~remaining_tables))
    {
      /*
        An ON conjunct on outer tables only, and s is the first inner table.
        It is also added to the attached condition of s.
      */
      precond_cost+= c.cost;
    }
    else
      continue;
    attached_cost+= c.cost;
    rechecked_cost+= c.cost;
    if (!(c.inner_tables & later_tables))
      last_inner_rechecked_cost+= c.cost;
  }
  if (attached_cost == 0.0)
    return false;
  filtered_rows= apply_selectivity_for_table(s, use_cond_selectivity);
  filtered_selectivity= (s->records ?
                         MY_MIN(filtered_rows / rows2double(s->records), 1.0) :
                         1.0);
  return true;
}


double Subquery_cond_penalty::cost(bool use_join_buffer, double refills,
                                   double fanout) const
{
  double cost_per_row= attached_cost;
  double outer_join_recheck_cost= rechecked_cost;
  double total_cost= prefix_rows * precond_cost;
  if (use_join_buffer)
  {
    total_cost+= refills * filtered_rows * scan_filter_cost;
    /* Except for outer joins, the join condition skips the scan filter */
    if (!is_inner_of_outer_join)
      cost_per_row-= scan_filter_cost;
    /* The join buffer of the last inner table rechecks every match */
    cost_per_row+= last_inner_rechecked_cost;
    outer_join_recheck_cost-= last_inner_rechecked_cost;
  }
  return (total_cost +
          prefix_rows * MY_MIN(fanout, 1.0) * outer_join_recheck_cost +
          prefix_rows * fanout * cost_per_row);
}
