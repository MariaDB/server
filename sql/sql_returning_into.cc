/*
   Copyright (c) 2026, MariaDB plc.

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

#include "mariadb.h"
#include "sql_priv.h"
#include "sql_returning_into.h"
#include "sql_update.h"                         // class Sql_cmd_update
#include "sql_base.h"                           // unique_table()
#include "sql_table.h"                          // build_table_filename()
#include "datadict.h"                           // dd_frm_is_view()
#include "item_subselect.h"
#include "item_cmpfunc.h"
#include "sql_select.h"
#include "sp_rcontext.h"                        // sp_rcontext


/**
  @brief  Check if a subquery predicate can make the statement multi-table

  A single-table UPDATE becomes a multi-table UPDATE if the optimizer
  converts an IN subquery to a semi-join. This is the only such conversion
  of a subquery that is known now, and the conditions are the ones of
  check_and_do_in_subquery_rewrites() that can be told before the statement
  is prepared: an IN or an =ANY predicate, not a UNION, with tables or
  a table value constructor, and no aggregate functions without GROUP BY
  and HAVING (window functions do not prevent the conversion). The other
  conditions are not checked, so this can reject a statement that the
  optimizer would not convert. If the optimizer gets another way to make
  an UPDATE multi-table because of a subquery, it has to be checked here
  as well.
*/

static bool subquery_may_make_multitable(Item_subselect *subs)
{
  Item_subselect::subs_type type= subs->substype();
  if (type != Item_subselect::IN_SUBS && type != Item_subselect::ANY_SUBS)
    return false;
  SELECT_LEX *select= subs->get_select_lex();
  /*
    - A single table value constructor (IN (VALUES (1),(2))) is a unit
      operation without tables, but it is wrapped into a SELECT from
      a derived table when the subquery is prepared.
    - A window function sets with_sum_func, but the optimizer converts
      such a subquery, so it is not a reason to reject the conversion.
  */
  const bool single_tvc= select->tvc && !select->next_select();
  return (!subs->unit->is_unit_op() || single_tvc) &&
         (select->table_list.elements || single_tvc) &&
         !(select->with_sum_func && !select->have_window_funcs() &&
           !select->group_list.elements && !select->having);
}


/**
  @brief  Check if a condition has a subquery that can make the statement
          multi-table

  Only the AND-top-level of the condition is checked, as the optimizer
  converts only such subqueries.
*/

static bool cond_may_make_multitable(Item *cond)
{
  if (!cond)
    return false;
  switch (cond->type()) {
  case Item::COND_ITEM:
  {
    Item_cond *cond_item= static_cast<Item_cond*>(cond);
    if (cond_item->functype() != Item_func::COND_AND_FUNC)
      return false;
    List_iterator_fast<Item> it(*cond_item->argument_list());
    for (Item *item; (item= it++); )
    {
      if (cond_may_make_multitable(item))
        return true;
    }
    return false;
  }
  case Item::SUBSELECT_ITEM:
    return subquery_may_make_multitable(static_cast<Item_subselect*>(cond));
  case Item::FUNC_ITEM:
    /*
      Item_in_optimizer wraps an IN or =ANY subquery when the statement is
      executed for the first time. Such a statement is executed again as
      a prepared statement or in a stored routine. The subquery is not
      checked again: a subquery that can make the statement multi-table
      is rejected when the statement is prepared, so it cannot be
      executed and wrapped. The wrapped ones are those that the rule does
      not match, e.g. an aggregate function without GROUP BY.
    */
    return false;
  default:
    return false;
  }
}


bool Returning_into::where_may_make_multitable(THD *thd) const
{
  /*
    optimizer_switch is not checked: the statement can be written to
    the binary log as the text, and a replica can have a different value.
  */
  return cond_may_make_multitable(thd->lex->first_select_lex()->where);
}


/**
  @brief  Get the number of the columns that RETURNING * has

  @param target      the table or the view that the statement updates
  @param table_list  the table that is opened
  @param table       the opened TABLE of table_list
  @param[out] columns  the number of the columns

  The number is told from the updated table, or from the definition of
  the view, if the opened table is the only table of the view. The field
  translation of the view is not set yet, when the tables are opened.

  @returns false if the number cannot be told from the opened table
*/

static bool returning_into_wildcard_columns(const TABLE_LIST *target,
                                            const TABLE_LIST *table_list,
                                            const TABLE *table,
                                            uint *columns)
{
  if (table_list == target && !target->is_view())
  {
    *columns= 0;
    for (uint i= 0; i < table->s->fields; i++)
    {
      if (table->s->field[i]->invisible == VISIBLE)
        (*columns)++;
    }
    return true;
  }
  if (target && target->is_view() &&
      table_list->belong_to_view == target &&
      target->view->first_select_lex()->table_list.elements == 1 &&
      !target->view->first_select_lex()->with_wild)
  {
    *columns= target->view->first_select_lex()->item_list.elements;
    return true;
  }
  return false;
}


static bool table_belongs_to_view(const TABLE_LIST *table,
                                 const TABLE_LIST *view)
{
  for (const TABLE_LIST *tl= table; tl; tl= tl->belong_to_view)
  {
    if (tl == view)
      return true;
  }
  return false;
}


/*
  The offsets are remembered in the runtime context of the routine that
  executes the statement: it is the one that has rewritten the text of
  the statement (see subst_spvars()).
*/
bool Returning_into::append_for_log(THD *thd, String *str)
{
  DBUG_ASSERT(thd->spcont);
  thd->spcont->returning_into_log.into_offset= str->length();
  if (m_null_per_target)
  {
    /* INTO is replaced only if a blank has to be added after it */
    return len_in_query && str->append(STRING_WITH_LEN("INTO "));
  }
  return str->append(STRING_WITH_LEN("INTO NULL"));
}


/*
  A target is replaced with NULL if the targets are replaced one by one,
  see Returning_into::m_null_per_target.
*/
bool my_var::append_for_log(THD *thd, String *str)
{
  DBUG_ASSERT(thd->spcont);
  if (str->append(STRING_WITH_LEN("NULL")))
    return true;
  /* The targets are in the order of the text: the last one is the end */
  thd->spcont->returning_into_log.list_end_offset= str->length();
  return false;
}


void Returning_into::raise_multitable_not_supported()
{
  my_error(ER_NOT_SUPPORTED_YET, MYF(0),
           "multi-table UPDATE..RETURNING..INTO");
}


/**
  @brief  Check the number of the INTO targets before a partition is created

  The number of the columns of RETURNING * is known only when the table is
  open, and the definition of an SP variable (a ROW variable) is known only
  when the statement is executed. But opening the table can create AUTO
  partitions. If the statement then fails on a mismatch, nothing is written
  to the binary log, and the partitions exist on the primary only. So this
  is called when the table is already open but the partitions are not
  created yet.
  The statements that become a multi-table UPDATE are rejected here, as in
  prepare_inner(): a view over several tables, a subquery on the updated
  table (unique_table()), and a WHERE subquery that can be converted to
  a semi-join (where_may_make_multitable()). So none of their tables gets
  a partition.
  The number of the targets is not checked here if the number of the columns
  cannot be told from the opened table: a wildcard qualified with another
  name, a view defined with *, or an opened table that is not the updated
  one. Such a statement is checked later, in select_dumpvar::prepare()
  (a wildcard with another name fails on the unknown table instead).

  @returns true (and raises an error) on a mismatch, or if the statement
           is rejected as a multi-table UPDATE
*/
bool Returning_into::check_before_partition_creation(
       THD *thd, TABLE_LIST *table_list, const TABLE *table) const
{
  if (!m_result)
    return false;
  LEX *lex= thd->lex;
  /* The table that the statement updates: a table or a view */
  TABLE_LIST *target= lex->first_select_lex()->table_list.first;
  if (target && target->is_multitable_view())
  {
    /*
      A view over several tables makes the statement a multi-table UPDATE,
      which does not support RETURNING..INTO, see prepare_inner(). Raise
      the same error before a partition of any of the tables is created.
    */
    raise_multitable_not_supported();
    return true;
  }
  if (target &&
      !Sql_cmd_update::processing_as_multitable_update_prohibited(thd))
  {
    /*
      The same checks as in prepare_inner(): the statement would become
      a multi-table UPDATE, which does not support RETURNING..INTO.
    */
    /*
      If the target is a view, it is not expanded yet, and the search by its
      name would not find a table that the view refers to. So search for
      the table that is opened now, which the view refers to.
    */
    TABLE_LIST *updated= table_belongs_to_view(table_list, target) ?
                         table_list : target;
    if (TABLE_LIST *dup= unique_table(thd, updated, updated->next_global, 0))
    {
      update_non_unique_table_error(target, "UPDATE", dup);
      return true;
    }
    if (where_may_make_multitable(thd))
    {
      raise_multitable_not_supported();
      return true;
    }
  }
  uint visible, count= 0;
  if (!returning_into_wildcard_columns(target, table_list, table, &visible))
    return false;
  List_iterator_fast<Item> it(lex->returning()->returning_list);
  for (Item *item; (item= it++); )
  {
    if (item->type() == Item::FIELD_ITEM &&
        static_cast<Item_field*>(item)->field_name.str == star_clex_str.str &&
        !static_cast<Item_field*>(item)->field)
    {
      /*
        A qualified wildcard (t1.*, db.t1.*) is the updated table if its
        name is the alias of the table. Otherwise the statement fails on
        the name, and the late check decides.
      */
      const Item_field *star= static_cast<Item_field*>(item);
      if (star->table_name.str &&
          (!target->alias.streq(star->table_name) ||
           (star->db_name.str && !target->db.streq(star->db_name))))
        return false;
      count+= visible;
    }
    else
      count++;
  }
  return m_result->check_target_count_early(count, true);
}


bool Returning_into::check_views_with_auto_partitions(
       THD *thd, const TABLE_LIST *table_list) const
{
  if (!m_result)
    return false;
  /* The table that the statement updates: a table or a view */
  const TABLE_LIST *target= thd->lex->first_select_lex()->table_list.first;
  if (!target || !table_belongs_to_view(table_list, target))
    return false;
  for (const TABLE_LIST *tl= target->next_global; tl; tl= tl->next_global)
  {
    if (table_belongs_to_view(tl, target))
      continue;                              // a table of the updated view
    bool is_view= tl->view != NULL;
    if (!is_view && !tl->derived && !tl->with && !tl->schema_table &&
        !tl->table_function && tl->db.str && tl->table_name.str &&
        !(thd->has_temporary_tables() &&
          thd->find_tmp_table_share(tl, TMP_TABLE_LOCAL_OR_GLOBAL)))
    {
      /* A table that is not opened yet: check the type of its .frm file */
      char path[FN_REFLEN + 1];
      build_table_filename(path, sizeof(path) - 1, tl->db.str,
                           tl->table_name.str, reg_ext, 0);
      is_view= dd_frm_is_view(thd, path);
    }
    if (is_view)
    {
      my_error(ER_NOT_SUPPORTED_YET, MYF(0),
               "a view in a subquery of UPDATE..RETURNING..INTO "
               "of a table with AUTO partitions");
      return true;
    }
  }
  return false;
}


void Returning_into::set_text_to_replace(THD *thd, sp_head *sphead,
                                         const char *into_start,
                                         const char *into_end,
                                         uint exec_comment_events_now)
{
  DBUG_ASSERT(m_result);
  if (m_result->all_targets_are_user_vars())
    return;
  const Query_fragment into_pos(thd, sphead, into_start, into_start);
  const uint targets_end= m_result->last_target_end();
  /* Every target has its position, and the targets are after INTO */
  DBUG_ASSERT(targets_end >= into_pos.pos());
  if (!exec_comment_may_be_in_clause(exec_comment_events_now))
  {
    set_position(into_pos.pos(), targets_end - into_pos.pos());
    return;
  }
  /*
    An executable comment can have only one end in the clause, and the
    replaced text would be not correct. Every target is replaced on its own,
    and the rest of the text is not changed. INTO is remembered, but not
    replaced, unless the first target is just after INTO: then the keyword is
    replaced to add a blank after it.
  */
  m_null_per_target= true;
  const Query_fragment first(thd, sphead, into_end, into_end);
  const bool no_blank= m_result->var_list.elements &&
    m_result->var_list.head()->pos_in_query == my_ptrdiff_t(first.pos());
  set_position(into_pos.pos(), no_blank ? (uint) (into_end - into_start) : 0);
}


bool Returning_into::check_targets_not_read(THD *thd,
                                            const List<Item> &returning_items)
                                            const
{
  DBUG_ASSERT(m_result);
  uint target_index= 0;
  List_iterator_fast<my_var> targets(m_result->var_list);
  for (my_var *target; (target= targets++); target_index++)
  {
    const my_var_sp *sp_target= target->get_my_var_sp();
    if (!sp_target)
      continue;
    for (Item *item= thd->free_list; item; item= item->next)
    {
      if (!item->reads_variable(*sp_target))
        continue;
      /*
        The position (from 0) in the RETURNING list of the item that has the
        read. It is -1 if no RETURNING item has it, i.e. the read is in
        another part of the statement: WHERE, SET, ORDER BY, or a subquery
        of them.
      */
      int item_index= -1, index= 0;
      List_iterator_fast<Item> it(const_cast<List<Item>&>(returning_items));
      for (Item *ritem; (ritem= it++); index++)
      {
        if (ritem->walk(&Item::find_item_processor, (void*) item,
                        WALK_SUBQUERY))
        {
          item_index= index;
          break;
        }
      }
      /*
        Item N is assigned to target N right after it is evaluated. The read
        sees the old value, as in the binary log, only if it is in the item
        of this target or in an earlier item. It sees the new value if it is
        outside RETURNING (WHERE, SET, ORDER BY, a subquery: evaluated for
        the next rows) or in a later item.
      */
      if (item_index < 0 || item_index > int(target_index))
      {
        my_error(ER_NOT_SUPPORTED_YET, MYF(0),
                 "an SP variable that is an INTO target and is read by "
                 "the statement after it is assigned");
        return true;
      }
    }
  }
  return false;
}
