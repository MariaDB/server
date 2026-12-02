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
  executed for the rows of a join into JOIN::subquery_cond_costs
*/

class Subquery_cond_cost_collector
{
  JOIN *join;
  table_map join_tables;
  Item_subselect **subqueries;
  uint n_subqueries;
  uint n_conjuncts;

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

  void add_conjunct(Item *conj, table_map nest_tables)
  {
    table_map used_tables= conj->used_tables() & join_tables;
    double cost= 0.0;

    if (!conj->with_subquery())
      return;
    if (!join->subquery_cond_costs)
    {
      /* The first pass only counts the conjuncts */
      n_conjuncts++;
      return;
    }
    if (!used_tables)
    {
      /*
        Without fields, it is checked once per execution of the join,
        except a non-deterministic one: it goes to the last table, or to
        the last inner table of an outer join (see make_cond_for_table())
      */
      if ((conj->used_tables() & ~OUTER_REF_TABLE_BIT) != RAND_TABLE_BIT)
        return;
      used_tables= nest_tables ? nest_tables : join_tables;
    }
    for (uint i= 0; i < n_subqueries; i++)
    {
      if (subqueries[i] &&
          conj->walk(&Item::find_item_processor, false, subqueries[i]))
      {
        cost+= subquery_eval_cost(subqueries[i]);
        if (subqueries[i]->expr_cache_is_needed(join->thd))
        {
          /*
            With the subquery cache, we charge the subquery only once.
            Other conjuncts reuse its result.
          */
          subqueries[i]= NULL;
        }
      }
    }
    if (cost > 0.0)
    {
      JOIN::Subquery_cond_cost *entry=
        &join->subquery_cond_costs[join->subquery_cond_cost_count++];
      entry->used_tables= used_tables;
      entry->nest_tables= nest_tables;
      entry->cost= cost;
    }
  }

  void add_cond(Item *cond, table_map nest_tables)
  {
    if (cond->type() == Item::COND_ITEM &&
        ((Item_cond *) cond)->functype() == Item_func::COND_AND_FUNC)
    {
      List_iterator_fast<Item> it(*((Item_cond *) cond)->argument_list());
      Item *item;
      while ((item= it++))
        add_conjunct(item, nest_tables);
    }
    else
      add_conjunct(cond, nest_tables);
  }

  void add_on_exprs(List<TABLE_LIST> *join_list)
  {
    List_iterator_fast<TABLE_LIST> it(*join_list);
    TABLE_LIST *tbl;
    while ((tbl= it++))
    {
      if (tbl->on_expr)
      {
        table_map nest_tables= (tbl->nested_join ?
                                tbl->nested_join->used_tables :
                                (tbl->table ? tbl->table->map : 0));
        if ((nest_tables&= join_tables))
          add_cond(tbl->on_expr, nest_tables);
      }
      if (tbl->nested_join)
        add_on_exprs(&tbl->nested_join->join_list);
    }
  }

  void add_conds()
  {
    if (join->conds)
      add_cond(join->conds, 0);
    add_on_exprs(join->join_list);
  }

public:
  Subquery_cond_cost_collector(JOIN *join_arg, table_map join_tables_arg)
    : join(join_arg), join_tables(join_tables_arg), subqueries(NULL),
      n_subqueries(0), n_conjuncts(0)
  {}

  /* @return true on out-of-memory */
  bool collect()
  {
    THD *thd= join->thd;
    uint n_units= 0;

    join->subquery_cond_costs= NULL;
    join->subquery_cond_cost_count= 0;

    if (!TEST_NEW_MODE_FLAG(thd, NEW_MODE_FIX_SUBQUERY_COND_COST))
      return false;

    for (SELECT_LEX_UNIT *unit= join->select_lex->first_inner_unit();
         unit; unit= unit->next_unit())
      n_units++;
    if (!n_units)
      return false;
    if (!(subqueries= thd->alloc<Item_subselect *>(n_units)))
      return true;
    for (SELECT_LEX_UNIT *unit= join->select_lex->first_inner_unit();
         unit; unit= unit->next_unit())
    {
      Item_subselect *subq= unit->item;
      if (subq && reexecuted(thd, subq))
        subqueries[n_subqueries++]= subq;
    }
    if (!n_subqueries)
      return false;

    /* The first pass counts the conjuncts with subqueries */
    add_conds();
    if (!n_conjuncts)
      return false;
    if (!(join->subquery_cond_costs=
            thd->alloc<JOIN::Subquery_cond_cost>(n_conjuncts)))
      return true;
    add_conds();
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

  for (uint i= 0; i < join->subquery_cond_cost_count; i++)
  {
    const JOIN::Subquery_cond_cost *c= &join->subquery_cond_costs[i];
    if ((c->used_tables & later_tables) ||
        (c->nest_tables && !(c->nest_tables & map)))
      continue;
    if (c->used_tables & map)
    {
      /* The scan filter of an inner table is made from the ON condition */
      if (c->used_tables == map &&
          MY_TEST(c->nest_tables) == is_inner_of_outer_join)
        scan_filter_cost+= c->cost;
    }
    else if (c->nest_tables && !(c->nest_tables & ~remaining_tables))
    {
      /*
        An ON conjunct on outer tables only, and s is the first inner table.
        It is also added to the attached condition of s.
      */
      precond_cost+= c->cost;
    }
    else
      continue;
    attached_cost+= c->cost;
    if (c->nest_tables)
    {
      rechecked_cost+= c->cost;
      if (!(c->nest_tables & later_tables))
        last_inner_rechecked_cost+= c->cost;
    }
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
  double first_match_cost= rechecked_cost;
  double total_cost= prefix_rows * precond_cost;
  if (use_join_buffer)
  {
    total_cost+= refills * filtered_rows * scan_filter_cost;
    /* Except for outer joins, the join condition skips the scan filter */
    if (!is_inner_of_outer_join)
      cost_per_row-= scan_filter_cost;
    /* The join buffer of the last inner table rechecks every match */
    cost_per_row+= last_inner_rechecked_cost;
    first_match_cost-= last_inner_rechecked_cost;
  }
  return (total_cost + prefix_rows * MY_MIN(fanout, 1.0) * first_match_cost +
          prefix_rows * fanout * cost_per_row);
}
