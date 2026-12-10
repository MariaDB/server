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
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

/*
  Early scan termination for implicit-group queries whose HAVING has a
  conjunct on an aggregate that can no longer become true.
*/

#include "mariadb.h"
#include "sql_select.h"
#include "sql_class.h"
#include "item_sum.h"
#include "sql_lex.h"
#include "opt_trace.h"
#include "my_json_writer.h"


/*
  Check if the item is a constant whose value is the same at every row.

  We can't use const_item() alone: While user variable "@v" may be a const,
  a stored function in WHERE may change it later in the query.
  So a <cache> of a constant expression is accepted only if the expression
  has no user variables, stored functions, subqueries, etc.
  (check_vcol_func_processor() flags those).
  Item_cache::basic_const_item() already covers a cache of a literal.
*/

static bool is_shortcut_const(Item *item)
{
  if (item->basic_const_item())
    return true;
  if (item->type() != Item::CACHE_ITEM)
    return false;
  Item *example= static_cast<Item_cache*>(item)->get_example();
  Item::vcol_func_processor_result res;
  return example && example->const_item() &&
         !example->walk(&Item::check_vcol_func_processor, &res, 0) &&
         !res.errors;
}


/**
  @brief
    Check if cond has form "AGGR_FUNC cmp_op CONST", with eligible cmp_op.

  @details
    The eligible cmp_op is one of =,<,<=,>,>= which does a numeric comparison.

  @param cond             Condition to check
  @param[out] sum         AGGR_FUNC part
  @param[out] const_expr  CONST part
  @param[out] op          The comparison operation, normalized to have the
                          aggregate func on the left
*/

static bool is_aggr_cmp_const(Item *cond,
                              Item_sum **sum, Item **const_expr,
                              scalar_comparison_op *op)
{
  /* Check if the comparison operation is one of supported ones */
  if (cond->type() != Item::FUNC_ITEM)
    return false;
  Item_func *func= static_cast<Item_func*>(cond);
  switch (func->functype()) {
  case Item_func::EQ_FUNC:
  case Item_func::LT_FUNC:
  case Item_func::LE_FUNC:
  case Item_func::GT_FUNC:
  case Item_func::GE_FUNC:
    break;
  default:
    return false;
  }
  Item_bool_func2_with_rev *cmp= static_cast<Item_bool_func2_with_rev*>(func);

  /*
    Only numeric comparison is monotonic in the aggregate value. E.g. a
    count compared with a DATE is converted to a date, which is not.
  */
  switch (cmp->compare_type_handler()->cmp_type()) {
  case INT_RESULT:
  case REAL_RESULT:
  case DECIMAL_RESULT:
    break;
  default:
    return false;
  }

  /*
    Only accept constants whose value cannot change during the scan: literals
    and bound PS parameters (basic_const_item()), or a constant expression
    the comparator wrapped in a <cache> (see is_shortcut_const()).
    Do not accept SQL NULLs: the condition would be NULL, not FALSE, so it
    cannot stop the scan.
  */
  Item *left= func->arguments()[0]->real_item();
  Item *right= func->arguments()[1]->real_item();
  if (left->type() == Item::SUM_FUNC_ITEM && is_shortcut_const(right) &&
      !right->is_null())
  {
    *sum= static_cast<Item_sum*>(left);
    *const_expr= right;
    *op= Item_func::functype_to_scalar_comparison_op(func->functype());
  }
  else if (right->type() == Item::SUM_FUNC_ITEM && is_shortcut_const(left) &&
           !left->is_null())
  {
    *sum= static_cast<Item_sum*>(right);
    *const_expr= left;
    *op= Item_func::functype_to_scalar_comparison_op(cmp->rev_functype());
  }
  else
    return false;

  /*
    The comparison is numeric, but the constant itself may be a string
    (COUNT(*) < '10abc'). Evaluating it for every row would raise a warning
    for every row, so don't use it.
  */
  switch ((*const_expr)->cmp_type()) {
  case INT_RESULT:
  case REAL_RESULT:
  case DECIMAL_RESULT:
    return true;
  default:
    return false;
  }
}


#ifndef DBUG_OFF
static bool is_in_sum_funcs(JOIN *join, Item_sum *sum)
{
  for (Item_sum **sp= join->sum_funcs; *sp; sp++)
  {
    if (*sp == sum)
      return true;
  }
  return false;
}
#endif


/*
  @brief
    Check if this condition can be computed for partial GROUP BY group,
    and getting FALSE means it will compute to FALSE for the whole GROUP BY
    group.

  @details
    We target these conditions (and their equivalent forms):
      COUNT(...) <  const
      COUNT(...) <= const
      COUNT(...) = 0

  @return
     true    yes
     false   no
*/

static bool is_having_shortcut_cond(JOIN *join, Item *cond)
{
  Item_sum *sum;
  Item *const_expr;
  scalar_comparison_op op;
  if (!is_aggr_cmp_const(cond, &sum, &const_expr, &op) ||
      sum->aggr_sel != join->select_lex ||
      sum->const_item() ||      // e.g. COUNT(*) replaced by opt_sum_query()
      !sum->is_having_shortcut_cmp(op, const_expr))
    return false;

  /* The aggregate must be one that this JOIN accumulates itself */
  DBUG_ASSERT(is_in_sum_funcs(join, sum));
  return true;
}


/**
  Find the AND-parts of HAVING that stay FALSE once they become
  FALSE for a part of the group (see Item_sum::is_having_shortcut_cmp()).
  If any are found, setup_end_select_func() uses check_having_shortcut_conds()
  instead of end_send_group(). It checks them after each row and stops the
  scan once one is FALSE (not NULL).

  Only done with implicit grouping, where there is a single group and the
  sums are accumulated directly by end_send_group().

  @return true on error (OOM, or an error already raised), false otherwise
*/

bool JOIN::setup_having_shortcut_conds()
{
  having_shortcut_conds.empty();
  /*
    Don't stop early if:
    (1) There is no HAVING,
    (2) Or there is no single implicit group, or the groups are not
        accumulated by end_send_group() (GROUP BY, temporary table,
        ROLLUP, window functions, a procedure, loose index scan),
    (3) Or GROUP BY was optimized away (implicit_grouping is then only set
        artificially, so stay conservative),
    (4) Or HAVING refers to an outer query (is correlated),
    (5) Or there are no sum functions that this JOIN accumulates,
    (6) Or there are no tables to scan, or only constant tables.
  */
  if (!having ||                                                  // (1)
      !implicit_grouping || group_list || need_tmp ||             // (2)
      aggr_tables || rollup.state != ROLLUP::STATE_NONE ||        // (2)
      procedure || select_lex->have_window_funcs() ||             // (2)
      tmp_table_param.precomputed_group_by ||                     // (2)
      group_optimized_away ||                                     // (3)
      having_is_correlated ||                                     // (4)
      !sum_funcs ||                                               // (5)
      !tables_list || only_const_tables())                        // (6)
    return false;

  /* Handle HAVING being an AND that includes shortcut conditions. */
  if (having->type() == Item::COND_ITEM &&
      static_cast<Item_cond*>(having)->functype() == Item_func::COND_AND_FUNC)
  {
    Item *cond;
    List_iterator_fast<Item> li(*static_cast<Item_cond*>(having)->
                                argument_list());
    while ((cond= li++))
    {
      if (is_having_shortcut_cond(this, cond) &&
          having_shortcut_conds.push_back(cond, thd->mem_root))
        return true;
    }
  }
  else
  {
    /* Handle HAVING being a single condition */
    if (is_having_shortcut_cond(this, having) &&
        having_shortcut_conds.push_back(having, thd->mem_root))
    return true;
  }

  if (thd->is_error())          // e.g. from val_real() of the constant
    return true;

  if (!having_shortcut_conds.is_empty() && unlikely(thd->trace_started()))
  {
    Json_writer_object trace_wrapper(thd);
    Json_writer_object trace_shortcut(thd, "having_shortcut");
    Json_writer_array trace_conds(thd, "stop_conditions");
    List_iterator_fast<Item> it(having_shortcut_conds);
    Item *cond;
    while ((cond= it++))
      trace_conds.add(cond);
  }
  return false;
}


/**
  next_select function used instead of end_send_group() when
  JOIN::having_shortcut_conds is not empty (see setup_end_select_func()).

  Calls end_send_group(), then, unless this is the end-of-records call or
  the scan is already stopping, checks JOIN::having_shortcut_conds.

  @retval NESTED_LOOP_QUERY_LIMIT  a stop condition is FALSE (not NULL), so
                                   HAVING can no longer be TRUE
  @retval NESTED_LOOP_ERROR        end_send_group() or evaluating a
                                   condition failed
  @retval other                    what end_send_group() returned (e.g. a
                                   cursor limit state)
*/

enum_nested_loop_state
check_having_shortcut_conds(JOIN *join, JOIN_TAB *join_tab, bool end_of_records)
{
  enum_nested_loop_state rc= end_send_group(join, join_tab, end_of_records);
  if (end_of_records ||
      (rc != NESTED_LOOP_OK && rc != NESTED_LOOP_CURSOR_LIMIT))
    return rc;

  DBUG_ASSERT(!join->having_shortcut_conds.is_empty());
  List_iterator_fast<Item> it(join->having_shortcut_conds);
  Item *cond;
  while ((cond= it++))
  {
    bool res= cond->val_bool();
    if (join->thd->is_error())
      return NESTED_LOOP_ERROR;
    if (!res && !cond->null_value)
      return NESTED_LOOP_QUERY_LIMIT;
  }
  return rc;
}
