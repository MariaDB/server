/* Copyright (c) 2000, 2016, Oracle and/or its affiliates.
   Copyright (c) 2011, 2022, MariaDB

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA */


/*
  Single table and multi table updates of tables.
  Multi-table updates were introduced by Sinisa & Monty
*/

#include "mariadb.h"                          /* NO_EMBEDDED_ACCESS_CHECKS */
#include "sql_priv.h"
#include "sql_update.h"
#include "sql_cache.h"                          // query_cache_*
#include "sql_base.h"                       // close_tables_for_reopen
#include "sql_parse.h"                          // cleanup_items
#include "sql_partition.h"                   // partition_key_modified
#include "sql_select.h"
#include "opt_plan_refinement.h"
#include "sql_view.h"                           // check_key_in_view
#include "sp_head.h"
#include "sql_trigger.h"
#include "sql_statistics.h"
#include "probes_mysql.h"
#include "debug_sync.h"
#include "key.h"                                // is_key_used
#include "records.h"                            // init_read_record,
                                                // end_read_record
#include "filesort.h"                           // filesort
#include "sql_derived.h" // mysql_derived_prepare,
                         // mysql_handle_derived,
                         // mysql_derived_filling


#include "sql_insert.h"  // For vers_insert_history_row() that may be
                         //   needed for System Versioning.
#ifdef WITH_WSREP
#include "wsrep_mysqld.h"
#endif

#ifdef WITH_WSREP
#include "wsrep_mysqld.h" // wsrep_max_ws_rows, wsrep_max_ws_size
#include "wsrep_binlog.h" // WSREP_MAX_WS_SIZE
#endif

/**
   True if the table's input and output record buffers are comparable using
   compare_record(TABLE*).
 */
bool records_are_comparable(const TABLE *table) {
  /*
    A versioned table is comparable if the statement does not write
    the versioning columns, i.e. it updates only WITHOUT SYSTEM VERSIONING
    columns (see TABLE::vers_check_update()).
  */
  return !table->versioned_write() &&
          (((table->file->ha_table_flags() & HA_PARTIAL_COLUMN_READ) == 0) ||
           bitmap_is_subset(table->write_set, table->read_set));
}


/**
   Compares the input and output record buffers of the table to see if a row
   has changed.

   @return true if row has changed.
   @return false otherwise.
*/

bool compare_record(const TABLE *table)
{
  DBUG_ASSERT(records_are_comparable(table));

  if (table->file->ha_table_flags() & HA_PARTIAL_COLUMN_READ ||
      table->s->has_update_default_function)
  {
    /*
      Storage engine may not have read all columns of the record.  Fields
      (including NULL bits) not in the write_set may not have been read and
      can therefore not be compared.
      Or ON UPDATE DEFAULT NOW() could've changed field values, including
      NULL bits.
    */ 
    for (Field **ptr= table->field ; *ptr != NULL; ptr++)
    {
      Field *field= *ptr;
      if (field->has_explicit_value() && !field->vcol_info)
      {
        if (field->real_maybe_null())
        {
          uchar null_byte_index= (uchar)(field->null_ptr - table->record[0]);
          uchar null_in_new= (table->record[0][null_byte_index]) &
                             field->null_bit;
          uchar null_in_old= (table->record[1][null_byte_index]) &
                             field->null_bit;
          if (null_in_new != null_in_old)
            return TRUE;
          /*
            The data of a NULL field is not significant: the engine can fill
            it from the default record, and an assignment can leave it
            zeroed (MDEV-39563, UPDATE..RETURNING..INTO decides if a row is
            changed using this function).
          */
          if (null_in_new)
            continue;
        }
        if (field->cmp_binary_offset(table->s->rec_buff_length))
          return TRUE;
      }
    }
    return FALSE;
  }
  
  /* 
     The storage engine has read all columns, so it's safe to compare all bits
     including those not in the write_set. This is cheaper than the
     field-by-field comparison done above.
  */ 
  if (table->s->can_cmp_whole_record)
    return table->cmp_record_ignoring_null_data();
  /* Compare null bits */
  if (memcmp(table->null_flags,
	     table->null_flags+table->s->rec_buff_length,
	     table->s->null_bytes_for_compare))
    return TRUE;				// Diff in NULL value
  /* Compare updated fields */
  for (Field **ptr= table->field ; *ptr ; ptr++)
  {
    Field *field= *ptr;
    if (field->has_explicit_value() && !field->vcol_info &&
	field->cmp_binary_offset(table->s->rec_buff_length))
      return TRUE;
  }
  return FALSE;
}


/*
  check that all fields are real fields

  SYNOPSIS
    check_fields()
    thd             thread handler
    items           Items for check

  RETURN
    TRUE  Items can't be used in UPDATE
    FALSE Items are OK
*/

static bool check_fields(THD *thd, TABLE_LIST *table, List<Item> &items,
                         bool update_view)
{
  Item *item;
  if (update_view)
  {
    List_iterator<Item> it(items);
    Item_field *field;
    while ((item= it++))
    {
      if (!(field= item->field_for_view_update()))
      {
        /* item has name, because it comes from VIEW SELECT list */
        my_error(ER_NONUPDATEABLE_COLUMN, MYF(0), item->name.str);
        return TRUE;
      }
      /*
        we make temporary copy of Item_field, to avoid influence of changing
        result_field on Item_ref which refer on this field
      */
      thd->change_item_tree(it.ref(),
                            new (thd->mem_root) Item_field(thd, field));
    }
  }

  if (thd->variables.sql_mode & MODE_SIMULTANEOUS_ASSIGNMENT)
  {
    // Make sure that a column is updated only once
    List_iterator_fast<Item> it(items);
    while ((item= it++))
    {
      item->field_for_view_update()->field->clear_has_explicit_value();
    }
    it.rewind();
    while ((item= it++))
    {
      Field *f= item->field_for_view_update()->field;
      if (f->has_explicit_value())
      {
        my_error(ER_UPDATED_COLUMN_ONLY_ONCE, MYF(0),
                 *(f->table_name), f->field_name.str);
        return TRUE;
      }
      f->set_has_explicit_value();
    }
  }

  if (table->has_period())
  {
    if (table->is_view_or_derived())
    {
      my_error(ER_IT_IS_A_VIEW, MYF(0), table->table_name.str);
      return TRUE;
    }
    if (thd->lex->sql_command == SQLCOM_UPDATE_MULTI)
    {
      my_error(ER_NOT_SUPPORTED_YET, MYF(0),
               "updating and querying the same temporal periods table");

      return true;
    }
  }
  return FALSE;
}


bool TABLE::vers_check_update(List<Item> &items)
{
  List_iterator<Item> it(items);
  if (!versioned_write())
    return false;

  while (Item *item= it++)
  {
    if (Item_field *item_field= item->field_for_view_update())
    {
      Field *field= item_field->field;
      if (field->table == this && !field->vers_update_unversioned())
      {
        no_cache= true;
        return true;
      }
    }
  }
  /*
    Tell TRX_ID-versioning that it does not insert history row
    (see calc_row_difference()).
  */
  vers_write= false;
  return false;
}

/**
  Re-read record if more columns are needed for error message.

  If we got a duplicate key error, we want to write an error
  message containing the value of the duplicate key. If we do not have
  all fields of the key value in record[0], we need to re-read the
  record with a proper read_set.

  @param[in] error   error number
  @param[in] table   table
*/

static void prepare_record_for_error_message(int error, TABLE *table)
{
  Field **field_p;
  Field *field;
  uint keynr;
  MY_BITMAP unique_map; /* Fields in offended unique. */
  my_bitmap_map unique_map_buf[bitmap_buffer_size(MAX_FIELDS)/sizeof(my_bitmap_map)];
  DBUG_ENTER("prepare_record_for_error_message");

  /*
    Only duplicate key errors print the key value.
    If storage engine does always read all columns, we have the value already.
  */
  if ((error != HA_ERR_FOUND_DUPP_KEY) ||
      !(table->file->ha_table_flags() & HA_PARTIAL_COLUMN_READ))
    DBUG_VOID_RETURN;

  /*
    Get the number of the offended index.
    We will see MAX_KEY if the engine cannot determine the affected index.
  */
  if (unlikely((keynr= table->file->get_dup_key(error)) >= MAX_KEY))
    DBUG_VOID_RETURN;

  /* Create unique_map with all fields used by that index. */
  my_bitmap_init(&unique_map, unique_map_buf, table->s->fields);
  table->mark_index_columns(keynr, &unique_map);

  /* Subtract read_set and write_set. */
  bitmap_subtract(&unique_map, table->read_set);
  bitmap_subtract(&unique_map, table->write_set);

  /*
    If the unique index uses columns that are neither in read_set
    nor in write_set, we must re-read the record.
    Otherwise no need to do anything.
  */
  if (bitmap_is_clear_all(&unique_map))
    DBUG_VOID_RETURN;

  /* Get identifier of last read record into table->file->ref. */
  table->file->position(table->record[0]);
  /* Add all fields used by unique index to read_set. */
  bitmap_union(table->read_set, &unique_map);
  /* Tell the engine about the new set. */
  table->file->column_bitmaps_signal(false);

  if ((error= table->file->ha_index_or_rnd_end()) ||
      (error= table->file->ha_rnd_init(0)))
  {
    table->file->print_error(error, MYF(0));
    DBUG_VOID_RETURN;
  }

  store_record(table, record[1]);
  /* Read record that is identified by table->file->ref. */
  (void) table->file->ha_rnd_pos(table->record[0], table->file->ref);
  /* Copy the modified values into the record. */
  for (field_p= table->field; (field= *field_p); field_p++)
    if (bitmap_is_set(table->write_set, field->field_index))
      field->copy_from_tmp(table->s->rec_buff_length);

  DBUG_VOID_RETURN;
}


static
int cut_fields_for_portion_of_time(THD *thd, TABLE *table,
                                   const vers_select_conds_t &period_conds)
{
  bool lcond= period_conds.field_start->val_datetime_packed(thd)
              < period_conds.start.item->val_datetime_packed(thd);
  bool rcond= period_conds.field_end->val_datetime_packed(thd)
              > period_conds.end.item->val_datetime_packed(thd);

  Field *start_field= table->field[table->s->period.start_fieldno];
  Field *end_field= table->field[table->s->period.end_fieldno];

  int res= 0;
  if (lcond)
  {
    res= period_conds.start.item->save_in_field(start_field, true);
    start_field->set_has_explicit_value();
  }

  if (likely(!res) && rcond)
  {
    res= period_conds.end.item->save_in_field(end_field, true);
    end_field->set_has_explicit_value();
  }

  return res;
}

/**
  @brief  Append the error of a failed INTO assignment to the logged text

  A statement of a stored routine is written to the binary log with
  INTO NULL instead of the INTO targets, see Item_returning_into_clause,
  and INTO is the last clause of the statement. If the assignment to a target
  failed on the master (e.g. 300 for a TINYINT variable), the slave cannot
  fail the same way, as it has no targets. SET MYSQL_ERRNO=N makes it raise
  the same error for the first row, see select_dumpvar::send_data().

  @returns true on error, or if the text does not end with INTO NULL
*/

static bool append_replay_error(String *dst, const char *query, size_t length,
                                uint errnum)
{
  static const LEX_CSTRING tail= { STRING_WITH_LEN("INTO NULL") };
  if (length < tail.length ||
      my_strnncoll(&my_charset_latin1,
                   (const uchar*) query + length - tail.length, tail.length,
                   (const uchar*) tail.str, tail.length))
    return true;
  return dst->append(query, length) ||
         dst->append(STRING_WITH_LEN(" SET MYSQL_ERRNO=")) ||
         dst->append_ulonglong(errnum);
}


/**
  @brief Special handling of single-table updates after prepare phase

  @param thd  global context the processed statement
  @returns false on success, true on error
*/

bool Sql_cmd_update::update_single_table(THD *thd)
{
  SELECT_LEX_UNIT *unit = &lex->unit;
  SELECT_LEX *select_lex= unit->first_select();
  TABLE_LIST *const table_list = select_lex->get_table_list();
  List<Item> *fields= &select_lex->item_list;
  List<Item> *values= &lex->value_list;
  COND *conds= select_lex->where_cond_after_prepare;
  ORDER *order= select_lex->order_list.first;
  ha_rows limit= unit->lim.get_select_limit();
  bool ignore= lex->ignore;

  bool		using_limit= limit != HA_POS_ERROR;
  bool          safe_update= (thd->variables.option_bits & OPTION_SAFE_UPDATES)
                             && !thd->lex->describe;
  bool          used_key_is_modified= FALSE, transactional_table;
  bool          will_batch= FALSE;
  bool		can_compare_record;
  bool          binlogged= 0;
  int           res;
  int		error, loc_error;
  ha_rows       dup_key_found;
  bool          need_sort= TRUE;
  bool          reverse= FALSE;
  ha_rows	updated_or_same;
  key_map	old_covering_keys;
  TABLE		*table;
  SQL_SELECT	*select= NULL;
  SORT_INFO     *file_sort= 0;
  READ_RECORD	info;
  ulonglong     id;
  List<Item> all_fields;
  killed_state killed_status= NOT_KILLED;
  bool has_triggers, binlog_is_row, do_direct_update= FALSE;
  /*
    TRUE if we are after the call to
    select_lex->optimize_unflattened_subqueries(true) and before the
    call to select_lex->optimize_unflattened_subqueries(false), to
    ensure a call to
    select_lex->optimize_unflattened_subqueries(false) happens which
    avoid 2nd ps mem leaks when e.g. the first execution produces
    empty result and the second execution produces a non-empty set
  */
  bool need_to_optimize= FALSE;
  Update_plan query_plan(thd->mem_root);
  Explain_update *explain;
  query_plan.index= MAX_KEY;
  query_plan.using_filesort= FALSE;
  bool record_was_same, need_update, trg_skip_row;

  // For System Versioning (may need to insert new fields to a table).
  ha_rows rows_inserted= 0;

  DBUG_ENTER("Sql_cmd_update::update_single_table");

  THD_STAGE_INFO(thd, stage_init_update);

  thd->table_map_for_update= 0;

  if (table_list->handle_derived(thd->lex, DT_MERGE_FOR_INSERT))
    DBUG_RETURN(1);
  if (table_list->handle_derived(thd->lex, DT_PREPARE))
    DBUG_RETURN(1);

  if (setup_ftfuncs(select_lex))
    DBUG_RETURN(1);

  table= table_list->table;

  if (!table_list->single_table_updatable())
  {
    my_error(ER_NON_UPDATABLE_TABLE, MYF(0), table_list->alias.str, "UPDATE");
    DBUG_RETURN(1);
  }
  
  /*
    UPDATE IGNORE..RETURNING..INTO is rejected in
    Sql_cmd_update::set_returning_into_result(), when it is parsed.
  */
  DBUG_ASSERT(!(ignore && with_returning_into()));

  table->opt_range_keys.clear_all();

  query_plan.select_lex= thd->lex->first_select_lex();
  query_plan.table= table;
  thd->lex->promote_select_describe_flag_if_needed();

  old_covering_keys= table->covering_keys;		// Keys used in WHERE

  bool has_vers_fields= table->vers_check_update(*fields);

  if (table->default_field)
    table->mark_default_fields_for_write(false);

  switch_to_nullable_trigger_fields(*fields, table);
  if (!(thd->variables.sql_mode & MODE_SIMULTANEOUS_ASSIGNMENT))
    switch_to_nullable_trigger_fields(*values, table);

  /*
    Apply the IN=>EXISTS and other transformations to all subqueries and
    optimize them.

    Constant subqueries are treated in a special way here: they can be
    evaluated even in EXPLAIN statement, so their query plan must be
    fully initialized for computation.
  */
  if (select_lex->optimize_constant_subqueries())
    DBUG_RETURN(TRUE);

  need_to_optimize= TRUE;

  if (conds)
  {
    Item::cond_result cond_value;
    conds= conds->remove_eq_conds(thd, &cond_value, true);
    if (cond_value == Item::COND_FALSE)
    {
      limit= 0;                                   // Impossible WHERE
      query_plan.set_impossible_where();
      if (thd->lex->describe || thd->lex->analyze_stmt)
        goto produce_explain_and_leave;
    }
  }
  if (conds && thd->lex->are_date_funcs_used())
  {
    /* Rewrite datetime comparison conditions into sargable */
    conds= conds->top_level_transform(thd, &Item::date_conds_transformer,
                                      (uchar *) 0);
  }

  if (conds && optimizer_flag(thd, OPTIMIZER_SWITCH_SARGABLE_CASEFOLD))
  {
    conds= conds->top_level_transform(thd, &Item::varchar_upper_cmp_transformer,
                                          (uchar *) 0);
  }

  if ((conds || order) && substitute_indexed_vcols_for_table(table, conds,
                                                             order, select_lex))
    DBUG_RETURN(1); // Fatal error

  // Don't count on usage of 'only index' when calculating which key to use
  table->covering_keys.clear_all();
  transactional_table= table->file->has_transactions_and_rollback();

#ifdef WITH_PARTITION_STORAGE_ENGINE
  if (prune_partitions(thd, table, conds))
  {
    if (need_to_optimize && select_lex->optimize_unflattened_subqueries(false))
      DBUG_RETURN(TRUE);
    need_to_optimize= FALSE;
    free_underlaid_joins(thd, select_lex);

    query_plan.set_no_partitions();
    if (thd->lex->describe || thd->lex->analyze_stmt)
      goto produce_explain_and_leave;
    if (thd->is_error())
      DBUG_RETURN(1);

    if (thd->binlog_for_noop_dml(transactional_table))
      DBUG_RETURN(1);

    if (!thd->lex->current_select->leaf_tables_saved)
    {
      thd->lex->current_select->save_leaf_tables(thd);
      thd->lex->current_select->leaf_tables_saved= true;
      thd->lex->current_select->first_cond_optimization= 0;
    }

    DBUG_RETURN(send_ok_no_matching_records(thd));
  }
#endif
  /* Update the table->file->stats.records number */
  table->file->info(HA_STATUS_VARIABLE | HA_STATUS_NO_LOCK);
  set_statistics_for_table(thd, table);

  select= make_select(table, 0, 0, conds, (SORT_INFO*) 0, 0, &error);
  if (error || !limit || thd->is_error() || table->stat_records() == 0 ||
      (select && select->check_quick(thd, safe_update, limit,
                                      Item_func::BITMAP_ALL)))
  {
    query_plan.set_impossible_where();
    if (thd->lex->describe || thd->lex->analyze_stmt)
      goto produce_explain_and_leave;

    delete select;
    if (need_to_optimize && select_lex->optimize_unflattened_subqueries(false))
      DBUG_RETURN(TRUE);
    need_to_optimize= FALSE;
    free_underlaid_joins(thd, select_lex);
    /*
      There was an error or the error was already sent by
      the quick select evaluation.
      TODO: Add error code output parameter to Item::val_xxx() methods.
      Currently they rely on the user checking DA for
      errors when unwinding the stack after calling Item::val_xxx().
    */
    if (error || thd->is_error())
    {
      DBUG_RETURN(1);				// Error in where
    }

    if (thd->binlog_for_noop_dml(transactional_table))
      DBUG_RETURN(1);

    if (!thd->lex->current_select->leaf_tables_saved)
    {
      thd->lex->current_select->save_leaf_tables(thd);
      thd->lex->current_select->leaf_tables_saved= true;
      thd->lex->current_select->first_cond_optimization= 0;
    }

    DBUG_RETURN(send_ok_no_matching_records(thd));
  }

  /* If running in safe sql mode, don't allow updates without keys */
  if (!select || !select->quick)
  {
    thd->set_status_no_index_used();
    if (safe_update && !using_limit)
    {
      my_message(ER_UPDATE_WITHOUT_KEY_IN_SAFE_MODE,
		 ER_THD(thd, ER_UPDATE_WITHOUT_KEY_IN_SAFE_MODE), MYF(0));
      goto err;
    }
  }
  if (unlikely(init_ftfuncs(thd, select_lex, 1)))
    goto err;

  if (table_list->has_period())
  {
    table->use_all_columns();
    table->rpl_write_set= table->write_set;
  }
  else
  {
    table->mark_columns_needed_for_update();
  }

  /*
    RETURNING..INTO raises ER_TOO_MANY_ROWS before ha_update_row(), so an
    unchanged row must be told from a changed one by compare_record().
    Make the engine read all updated columns (MDEV-42212).
    This is done here, before any scan is initialized (init_read_record(),
    filesort), because an engine can choose the columns to read when
    a scan is started.
  */
  if (with_returning_into() &&
      (table->file->ha_table_flags() & HA_PARTIAL_COLUMN_READ))
  {
    bitmap_union(table->read_set, table->write_set);
    table->file->column_bitmaps_signal(true);
  }

  table->update_const_key_parts(conds);
  order= simple_remove_const(order, conds);

  /*
    Estimate the number of scanned rows and have it accessible in
    JOIN::choose_subquery_plan() from the outer join through
    JOIN::sql_cmd_dml
  */
  scanned_rows= query_plan.scanned_rows= select ?
    select->records : table->file->stats.records;
  select_lex->join->sql_cmd_dml= this;
  DBUG_ASSERT(need_to_optimize);
  if (select_lex->optimize_unflattened_subqueries(false))
    DBUG_RETURN(TRUE);
  need_to_optimize= FALSE;

  if (select && select->quick && select->quick->unique_key_range())
  {
    /* Single row select (always "ordered"): Ok to use with key field UPDATE */
    need_sort= FALSE;
    query_plan.index= MAX_KEY;
    used_key_is_modified= FALSE;
  }
  else
  {
    ha_rows scanned_limit= query_plan.scanned_rows;
    table->no_keyread= 1;
    query_plan.index= get_index_for_order(order, table, select, limit,
                                          &scanned_limit, &need_sort,
                                          &reverse);
    table->no_keyread= 0;
    if (!need_sort)
      query_plan.scanned_rows= scanned_limit;

    if (select && select->quick)
    {
      DBUG_ASSERT(need_sort || query_plan.index == select->quick->index);
      used_key_is_modified= (!select->quick->unique_key_range() &&
                             select->quick->is_keys_used(table->write_set));
    }
    else
    {
      if (need_sort)
      {
        /* Assign table scan index to check below for modified key fields: */
        query_plan.index= table->file->key_used_on_scan;
      }
      if (query_plan.index != MAX_KEY)
      {
        /* Check if we are modifying a key that we are used to search with: */
        used_key_is_modified= is_key_used(table, query_plan.index,
                                          table->write_set);
      }
    }
  }

  /* Done after range analysis, which depends on the order of conjuncts */
  if (select && select->cond)
  {
    move_expensive_args_last(thd, select->cond);
    if (thd->is_error())
      goto err;
  }

  /* 
    Query optimization is finished at this point.
     - Save the decisions in the query plan
     - if we're running EXPLAIN UPDATE, get out
  */
  query_plan.select= select;
  query_plan.possible_keys= select? select->possible_keys: key_map(0);
  
  if (used_key_is_modified || order ||
      partition_key_modified(table, table->write_set))
  {
    if (order && need_sort)
      query_plan.using_filesort= true;
    else
      query_plan.using_io_buffer= true;
  }

  /*
    Ok, we have generated a query plan for the UPDATE.
     - if we're running EXPLAIN UPDATE, goto produce explain output 
     - otherwise, execute the query plan
  */
  if (thd->lex->describe)
    goto produce_explain_and_leave;
  if (!(explain= query_plan.save_explain_update_data(thd, query_plan.mem_root)))
    goto err;

  ANALYZE_START_TRACKING(thd, &explain->command_tracker);

  DBUG_EXECUTE_IF("show_explain_probe_update_exec_start", 
                  dbug_serve_apcs(thd, 1););

  has_triggers= (table->triggers &&
                 (table->triggers->has_triggers(TRG_EVENT_UPDATE,
                                                TRG_ACTION_BEFORE) ||
                  table->triggers->has_triggers(TRG_EVENT_UPDATE,
                                                TRG_ACTION_AFTER)) &&
                 table->triggers->match_updatable_columns(fields));

  if (table_list->has_period())
    has_triggers= table->triggers &&
                  (table->triggers->has_triggers(TRG_EVENT_INSERT,
                                                 TRG_ACTION_BEFORE)
                   || table->triggers->has_triggers(TRG_EVENT_INSERT,
                                                    TRG_ACTION_AFTER)
                   || has_triggers);
  DBUG_PRINT("info", ("has_triggers: %s", has_triggers ? "TRUE" : "FALSE"));
  binlog_is_row= thd->is_current_stmt_binlog_format_row();
  DBUG_PRINT("info", ("binlog_is_row: %s", binlog_is_row ? "TRUE" : "FALSE"));

  if (!(select && select->quick))
    status_var_increment(thd->status_var.update_scan_count);

  /*
    We can use direct update (update that is done silently in the handler)
    if none of the following conditions are true:
    - There are triggers
    - There is binary logging
    - using_io_buffer
      - This means that the partition changed or the key we want
        to use for scanning the table is changed
    - ignore is set
      - Direct updates don't return the number of ignored rows
    - There is a virtual not stored column in the WHERE clause
    - Changing a field used by a stored virtual column, which
      would require the column to be recalculated.
    - ORDER BY or LIMIT
      - As this requires the rows to be updated in a specific order
      - Note that Spider can handle ORDER BY and LIMIT in a cluster with
        one data node.  These conditions are therefore checked in
        direct_update_rows_init().
    - Update fields include a unique timestamp field
      - The storage engine may not be able to avoid false duplicate key
        errors.  This condition is checked in direct_update_rows_init().

    Direct update does not require a WHERE clause

    Later we also ensure that we are only using one table (no sub queries)
  */
  DBUG_PRINT("info", ("HA_CAN_DIRECT_UPDATE_AND_DELETE: %s", (table->file->ha_table_flags() & HA_CAN_DIRECT_UPDATE_AND_DELETE) ? "TRUE" : "FALSE"));
  DBUG_PRINT("info", ("using_io_buffer: %s", query_plan.using_io_buffer ? "TRUE" : "FALSE"));
  DBUG_PRINT("info", ("ignore: %s", ignore ? "TRUE" : "FALSE"));
  DBUG_PRINT("info", ("virtual_columns_marked_for_read: %s", table->check_virtual_columns_marked_for_read() ? "TRUE" : "FALSE"));
  DBUG_PRINT("info", ("virtual_columns_marked_for_write: %s", table->check_virtual_columns_marked_for_write() ? "TRUE" : "FALSE"));
  if ((table->file->ha_table_flags() & HA_CAN_DIRECT_UPDATE_AND_DELETE) &&
      !has_triggers && !binlog_is_row && !thd->lex->has_returning() &&
      !query_plan.using_io_buffer && !ignore &&
      !table->check_virtual_columns_marked_for_read() &&
      !table->check_virtual_columns_marked_for_write())
  {
    DBUG_PRINT("info", ("Trying direct update"));
    bool use_direct_update= !select || !select->cond;
    if (!use_direct_update &&
        (select->cond->used_tables() & ~RAND_TABLE_BIT) == table->map)
    {
      DBUG_ASSERT(!table->file->pushed_cond);
      if (!table->file->cond_push(select->cond))
      {
        use_direct_update= TRUE;
        table->file->pushed_cond= select->cond;
      }
    }

    if (use_direct_update &&
        !table->file->info_push(INFO_KIND_UPDATE_FIELDS, fields) &&
        !table->file->info_push(INFO_KIND_UPDATE_VALUES, values) &&
        !table->file->direct_update_rows_init(fields))
    {
      do_direct_update= TRUE;

      /* Direct update is not using_filesort and is not using_io_buffer */
      goto update_begin;
    }
  }

  if (query_plan.using_filesort || query_plan.using_io_buffer)
  {
    /*
      We can't update table directly;  We must first search after all
      matching rows before updating the table!

      note: We avoid sorting if we sort on the used index
    */
    if (query_plan.using_filesort)
    {
      /*
	Doing an ORDER BY;  Let filesort find and sort the rows we are going
	to update
        NOTE: filesort will call table->prepare_for_position()
      */
      Filesort fsort(order, limit, true, select);

      Filesort_tracker *fs_tracker= 
        thd->lex->explain->get_upd_del_plan()->filesort_tracker;

      if (!(file_sort= filesort(thd, table, &fsort, fs_tracker)))
	goto err;

      /*
	Filesort has already found and selected the rows we want to update,
	so we don't need the where clause
      */
      delete select;
      select= 0;
    }
    else
    {
      MY_BITMAP *save_read_set= table->read_set;
      MY_BITMAP *save_write_set= table->write_set;

      if (query_plan.index < MAX_KEY && old_covering_keys.is_set(query_plan.index))
        table->prepare_for_keyread(query_plan.index);
      else
        table->use_all_columns();

      /*
        We are doing a search on a key that is updated. In this case
        we go trough the matching rows, save a pointer to them and
        update these in a separate loop based on the pointer.
      */
      explain->buf_tracker.on_scan_init();
      IO_CACHE tempfile;
      if (open_cached_file(&tempfile, mysql_tmpdir,TEMP_PREFIX,
                           DISK_CHUNK_SIZE,
                           MYF(MY_WME | MY_TRACK_WITH_LIMIT)))
        goto err;

      /* If quick select is used, initialize it before retrieving rows. */
      if (select && select->quick && select->quick->reset())
      {
        close_cached_file(&tempfile);
        goto err;
      }

      table->file->try_semi_consistent_read(1);

      /*
        When we get here, we have one of the following options:
        A. query_plan.index == MAX_KEY
           This means we should use full table scan, and start it with
           init_read_record call
        B. query_plan.index != MAX_KEY
           B.1 quick select is used, start the scan with init_read_record
           B.2 quick select is not used, this is full index scan (with LIMIT)
           Full index scan must be started with init_read_record_idx
      */

      init_table_full_scan_if_needed(table, conds, limit);

      if (query_plan.index == MAX_KEY || (select && select->quick))
        error= init_read_record(&info, thd, table, select, NULL, 0, 1, FALSE);
      else
        error= init_read_record_idx(&info, thd, table, 1, query_plan.index,
                                    reverse);

      if (unlikely(error))
      {
        close_cached_file(&tempfile);
        goto err;
      }

      THD_STAGE_INFO(thd, stage_searching_rows_for_update);
      ha_rows tmp_limit= limit;

      while (likely(!(error=info.read_record())) && likely(!thd->killed))
      {
        explain->buf_tracker.on_record_read();
        thd->inc_examined_row_count();
	if (!select || (error= select->skip_record(thd)) > 0)
	{
          if (table->file->ha_was_semi_consistent_read())
	    continue;  /* repeat the read of the same row if it still exists */

          explain->buf_tracker.on_record_after_where();
	  table->file->position(table->record[0]);
	  if (unlikely(my_b_write(&tempfile,table->file->ref,
                                  table->file->ref_length)))
	  {
	    error=1; /* purecov: inspected */
	    break; /* purecov: inspected */
	  }
	  if (!--limit && using_limit)
	  {
	    error= -1;
	    break;
	  }
	}
	else
        {
          /*
            Don't try unlocking the row if skip_record reported an
            error since in this case the transaction might have been
            rolled back already.
          */
          if (unlikely(error < 0))
          {
            /* Fatal error from select->skip_record() */
            error= 1;
            break;
          }
          else
            table->file->unlock_row();
        }
      }
      if (unlikely(thd->killed) && !error)
	error= 1;				// Aborted
      limit= tmp_limit;
      table->file->try_semi_consistent_read(0);
      end_read_record(&info);
     
      /* Change select to use tempfile */
      if (select)
      {
	delete select->quick;
	if (select->free_cond)
	  delete select->cond;
	select->quick=0;
	select->cond=0;
      }
      else
      {
	if (!(select= new SQL_SELECT))
          goto err;
	select->head=table;
      }

      if (unlikely(reinit_io_cache(&tempfile,READ_CACHE,0L,0,0)))
	error= 1; /* purecov: inspected */
      select->file= tempfile;			// Read row ptrs from this file
       if (unlikely(error >= 0))
	goto err;

      table->file->ha_end_keyread();
      table->column_bitmaps_set(save_read_set, save_write_set);
    }
  }

update_begin:
  if (ignore)
    table->file->extra(HA_EXTRA_IGNORE_DUP_KEY);
  
  if (select && select->quick && select->quick->reset())
    goto err;
  table->file->try_semi_consistent_read(1);
  init_table_full_scan_if_needed(table, conds, limit);
  if (init_read_record(&info, thd, table, select, file_sort, 0, 1, FALSE))
    goto err;

  updated= updated_or_same= found= 0;
  /*
    Generate an error (in TRADITIONAL mode) or warning
    when trying to set a NOT NULL field to NULL.
  */
  thd->count_cuted_fields= CHECK_FIELD_WARN;
  thd->cuted_fields=0L;

  thd->abort_on_warning= !ignore && thd->is_strict_mode();

  if (do_direct_update)
  {
    /* Direct updating is supported */
    ha_rows update_rows= 0, found_rows= 0;
    DBUG_PRINT("info", ("Using direct update"));
    table->reset_default_fields();
    if (unlikely(!(error= table->file->ha_direct_update_rows(&update_rows,
                                                             &found_rows))))
      error= -1;
    updated= update_rows;
    found= found_rows;
    if (found < updated)
      found= updated;
    goto update_end;
  }

  if (!table->prepare_triggers_for_update_stmt_or_event() &&
      !thd->lex->with_rownum &&
      table->file->ha_table_flags() & HA_CAN_FORCE_BULK_UPDATE)
    will_batch= !table->file->start_bulk_update();

  /*
    Assure that we can use position()
    if we need to create an error message.
  */
  if (table->file->ha_table_flags() & HA_PARTIAL_COLUMN_READ)
    table->prepare_for_position();

  table->reset_default_fields();

  /*
    We can use compare_record() to optimize away updates if
    the table handler is returning all columns OR if
    if all updated columns are read
  */
  can_compare_record= records_are_comparable(table);
  explain->tracker.on_scan_init();

  table->file->prepare_for_modify(true, true);
  DBUG_ASSERT(table->file->inited != handler::NONE);

  THD_STAGE_INFO(thd, stage_updating);
  fix_rownum_pointers(thd, thd->lex->current_select, &updated_or_same);
  thd->get_stmt_da()->reset_current_row_for_warning(1);

  if (thd->lex->has_returning())
  {
    if (unlikely(returning_result->send_result_set_metadata(
                            thd->lex->returning()->returning_list,
                            Protocol::SEND_NUM_ROWS | Protocol::SEND_EOF)))
      goto error;
  }

  while (!(error=info.read_record()) && !thd->killed)
  {
    /*
      No initializer: the goto above jumps into this block.
      It is set for every row below.
    */
    bool send_returning_row;
    explain->tracker.on_record_read();
    thd->inc_examined_row_count();
    if (!select || select->skip_record(thd) > 0)
    {
      if (table->file->ha_was_semi_consistent_read())
        continue;  /* repeat the read of the same row if it still exists */

      explain->tracker.on_record_after_where();
      store_record(table,record[1]);

      if (table_list->has_period())
        cut_fields_for_portion_of_time(thd, table,
                                       table_list->period_conditions);

      send_returning_row= false;
      trg_skip_row= false;
      if (fill_record_n_invoke_before_triggers(thd, table, *fields, *values, 0,
                                               TRG_EVENT_UPDATE,
                                               &trg_skip_row))
        break; /* purecov: inspected */
      if (trg_skip_row)
      {
        updated_or_same++;
        thd->get_stmt_da()->inc_current_row_for_warning();

        continue;
      }

      found++;

      record_was_same= false;
      need_update= !can_compare_record || compare_record(table);

      if (need_update)
      {
        if (table->versioned(VERS_TIMESTAMP) &&
            thd->lex->sql_command == SQLCOM_DELETE)
          table->vers_update_end();

        if ((res= table_list->view_check_option(thd, ignore)) !=
            VIEW_CHECK_OK)
        {
          found--;
          if (res == VIEW_CHECK_SKIP)
            continue;
          else if (res == VIEW_CHECK_ERROR)
          {
            error= 1;
            break;
          }
        }
        if (updated == 1 && with_returning_into())
        {
          /*
            RETURNING..INTO accepts only one row.
            A second changed row has been found.
            Raise the error and break without updating the second record.
          */
          error= 1;
          my_error(ER_TOO_MANY_ROWS, MYF(0));
          break;
        }
        if (will_batch)
        {
          /*
            Typically a batched handler can execute the batched jobs when:
            1) When specifically told to do so
            2) When it is not a good idea to batch anymore
            3) When it is necessary to send batch for other reasons
               (One such reason is when READ's must be performed)

            1) is covered by exec_bulk_update calls.
            2) and 3) is handled by the bulk_update_row method.
            
            bulk_update_row can execute the updates including the one
            defined in the bulk_update_row or not including the row
            in the call. This is up to the handler implementation and can
            vary from call to call.

            The dup_key_found reports the number of duplicate keys found
            in those updates actually executed. It only reports those if
            the extra call with HA_EXTRA_IGNORE_DUP_KEY have been issued.
            If this hasn't been issued it returns an error code and can
            ignore this number. Thus any handler that implements batching
            for UPDATE IGNORE must also handle this extra call properly.

            If a duplicate key is found on the record included in this
            call then it should be included in the count of dup_key_found
            and error should be set to 0 (only if these errors are ignored).
          */
          DBUG_PRINT("info", ("Batched update"));
          error= table->file->ha_bulk_update_row(table->record[1],
                                                 table->record[0],
                                                 &dup_key_found);
          limit+= dup_key_found;
          updated-= dup_key_found;
        }
        else
        {
          /* Non-batched update */
          error= table->file->ha_update_row(table->record[1],
                                            table->record[0]);
        }

        /*
          The RETURNING row is sent below, after the row change is
          completely processed (the counters, the history row, the
          FOR PORTION OF remainders and the AFTER triggers), see MDEV-42715.
        */
        send_returning_row= likely(!error) && thd->lex->has_returning();

        record_was_same= error == HA_ERR_RECORD_IS_THE_SAME;
        if (unlikely(record_was_same))
        {
          error= 0;
          updated_or_same++;
        }
        else if (likely(!error))
        {
          if (has_vers_fields && table->versioned(VERS_TRX_ID))
            rows_inserted++;
          updated++;
          updated_or_same++;
        }

        if (likely(!error) && !record_was_same && table_list->has_period())
        {
          store_record(table, record[2]);
          restore_record(table, record[1]);
          error= table->insert_portion_of_time(thd,
                                               table_list->period_conditions,
                                               &rows_inserted);
          restore_record(table, record[2]);
        }

        if (unlikely(error) &&
            (!ignore || table->file->is_fatal_error(error, HA_CHECK_ALL)))
        {
          goto error;
        }
      }
      else
        updated_or_same++;

      if (likely(!error) && has_vers_fields && table->versioned(VERS_TIMESTAMP))
      {
        store_record(table, record[2]);
        table->mark_columns_per_binlog_row_image();
        error= vers_insert_history_row(table);
        restore_record(table, record[2]);
        if (unlikely(error))
        {
error:
          /*
            If (ignore && error is ignorable) we don't have to
            do anything; otherwise...
          */
          myf flags= 0;

          if (table->file->is_fatal_error(error, HA_CHECK_ALL))
            flags|= ME_FATAL; /* Other handler errors are fatal */

          prepare_record_for_error_message(error, table);
          table->file->print_error(error,MYF(flags));
          error= 1;
          break;
        }
        rows_inserted++;
      }

      if (table->triggers &&
          unlikely(table->triggers->process_triggers(thd, TRG_EVENT_UPDATE,
                                                     TRG_ACTION_AFTER, true,
                                                     nullptr,
                                                     fields)))
      {
        error= 1;

        break;
      }

      /*
        send_data() returns 0 on success, 1 on error (e.g. a failed
        assignment to an INTO target, or an error in the RETURNING list),
        and -1 if the row is ignored. On error the row is already updated,
        and the history row, the remainders and the triggers are done.
      */
      if (send_returning_row)
      {
        /*
          ROWNUM() reads updated_or_same, which is already incremented
          for this row. Make it return the same number as it returns
          when evaluated before the row change (see MDEV-42795).
        */
        updated_or_same--;
        int send_res= returning_result->send_data(
                        thd->lex->returning()->returning_list);
        updated_or_same++;
        if (send_res != 0)
        {
          error= 1;
          break;
        }
      }

      if (!--limit && using_limit)
      {
        /*
          We have reached end-of-file in most common situations where no
          batching has occurred and if batching was supposed to occur but
          no updates were made and finally when the batch execution was
          performed without error and without finding any duplicate keys.
          If the batched updates were performed with errors we need to
          check and if no error but duplicate key's found we need to
          continue since those are not counted for in limit.
        */
        if (will_batch &&
            ((error= table->file->exec_bulk_update(&dup_key_found)) ||
             dup_key_found))
        {
 	  if (error)
          {
            /* purecov: begin inspected */
            /*
              The handler should not report error of duplicate keys if they
              are ignored. This is a requirement on batching handlers.
            */
            prepare_record_for_error_message(error, table);
            table->file->print_error(error,MYF(0));
            error= 1;
            break;
            /* purecov: end */
          }
          /*
            Either an error was found and we are ignoring errors or there
            were duplicate keys found. In both cases we need to correct
            the counters and continue the loop.
          */
          limit= dup_key_found; //limit is 0 when we get here so need to +
          updated-= dup_key_found;
        }
        else
        {
	  error= -1;				// Simulate end of file
	  break;
        }
      }
    }
    /*
      Don't try unlocking the row if skip_record reported an error since in
      this case the transaction might have been rolled back already.
    */
    else if (likely(!thd->is_error()))
      table->file->unlock_row();
    else
    {
      error= 1;
      break;
    }
    thd->get_stmt_da()->inc_current_row_for_warning();
    if (unlikely(thd->is_error()))
    {
      error= 1;
      break;
    }
  }
  ANALYZE_STOP_TRACKING(thd, &explain->command_tracker);
  table->auto_increment_field_not_null= FALSE;
  dup_key_found= 0;
  /*
    Caching the killed status to pass as the arg to query event constuctor;
    The cached value can not change whereas the killed status can
    (externally) since this point and change of the latter won't affect
    binlogging.
    It's assumed that if an error was set in combination with an effective 
    killed status then the error is due to killing.
  */
  killed_status= thd->killed; // get the status of the volatile 
  // simulated killing after the loop must be ineffective for binlogging
  DBUG_EXECUTE_IF("simulate_kill_bug27571",
                  {
                    thd->set_killed(KILL_QUERY);
                  };);
  error= (killed_status == NOT_KILLED)?  error : 1;
  
  if (likely(error) &&
      will_batch &&
      (loc_error= table->file->exec_bulk_update(&dup_key_found)))
    /*
      An error has occurred when a batched update was performed and returned
      an error indication. It cannot be an allowed duplicate key error since
      we require the batching handler to treat this as a normal behavior.

      Otherwise we simply remove the number of duplicate keys records found
      in the batched update.
    */
  {
    /* purecov: begin inspected */
    prepare_record_for_error_message(loc_error, table);
    table->file->print_error(loc_error,MYF(ME_FATAL));
    error= 1;
    /* purecov: end */
  }
  else
    updated-= dup_key_found;
  if (will_batch)
    table->file->end_bulk_update();

update_end:
  table->file->try_semi_consistent_read(0);

  if (!transactional_table && updated > 0)
    thd->transaction->stmt.modified_non_trans_table= TRUE;

  end_read_record(&info);
  delete select;
  select= NULL;
  THD_STAGE_INFO(thd, stage_end);
  if (table_list->has_period())
    table->file->ha_release_auto_increment();
  (void) table->file->extra(HA_EXTRA_NO_IGNORE_DUP_KEY);

  /*
    Invalidate the table in the query cache if something changed.
    This must be before binlog writing and ha_autocommit_...
  */
  if (updated)
  {
    query_cache_invalidate3(thd, table_list, 1);
  }
  
  if (thd->transaction->stmt.modified_non_trans_table)
      thd->transaction->all.modified_non_trans_table= TRUE;
  thd->transaction->all.m_unsafe_rollback_flags|=
    (thd->transaction->stmt.m_unsafe_rollback_flags & THD_TRANS::DID_WAIT);

  /*
    error < 0 means really no error at all: we processed all rows until the
    last one without error. error > 0 means an error (e.g. unique key
    violation and no IGNORE or REPLACE). error == 0 is also an error (if
    preparing the record or invoking before triggers fails). See
    ha_autocommit_or_rollback(error>=0) and DBUG_RETURN(error>=0) below.
    Sometimes we want to binlog even if we updated no rows, in case user used
    it to be sure master and slave are in same state.
  */
  if (likely(error < 0) || thd->transaction->stmt.modified_non_trans_table ||
      thd->log_current_statement())
  {
    if ((WSREP_EMULATE_BINLOG(thd) || mysql_bin_log.is_open()) &&
        table->s->using_binlog())
    {
      int errcode= 0;
      if (likely(error < 0))
        thd->clear_error();
      else
        errcode= query_error_code(thd, killed_status == NOT_KILLED);

      bool stmt_format= table->versioned(VERS_TRX_ID) ||
                        thd->binlog_need_stmt_format(transactional_table);
      StatementBinlog stmt_binlog(thd, stmt_format);
      String replay_query;
      const char *log_query= thd->query();
      size_t log_query_length= thd->query_length();
      /* A failed assignment to an INTO target is an error of the statement */
      DBUG_ASSERT(!with_returning_into() ||
                  !m_returning_into->m_assign_errno || error > 0);
      if (with_returning_into() && m_returning_into->m_assign_errno &&
          !append_replay_error(&replay_query, log_query, log_query_length,
                               m_returning_into->m_assign_errno))
      {
        log_query= replay_query.ptr();
        log_query_length= replay_query.length();
      }
      if (thd->binlog_query(THD::ROW_QUERY_TYPE,
                            log_query, log_query_length,
                            transactional_table, false, false,
                            errcode) > 0)
      {
        error=1;				// Rollback update
      }
      binlogged= 1;
    }
  }
  if (!binlogged)
    table->mark_as_not_binlogged();
  DBUG_ASSERT(transactional_table || !updated || thd->transaction->stmt.modified_non_trans_table);

  if (unlikely(thd->lex->analyze_stmt))
    goto send_nothing_and_leave;

  free_underlaid_joins(thd, select_lex);
  delete file_sort;
  if (table->file->pushed_cond)
  {
    table->file->pushed_cond= 0;
    table->file->cond_pop();
  }

  /* If LAST_INSERT_ID(X) was used, report X */
  id= thd->arg_of_last_insert_id_function ?
    thd->first_successful_insert_id_in_prev_stmt : 0;

  if (likely(error < 0))
  {
    char buff[MYSQL_ERRMSG_SIZE];
    bool returning_eof_error= false;
    if (thd->lex->has_returning())
    {
      /*
        With no rows to process, RETURNING..INTO raises a warning
        (and not an error), even in the strict mode. It is raised
        before the info message is built, to be counted in it.
        For RETURNING without INTO, send_eof() ends the result set.
        For RETURNING..INTO it does not send OK, it is sent below.
      */
      thd->abort_on_warning= 0;
      returning_eof_error= returning_result->send_eof();
    }
    if (!table->versioned(VERS_TIMESTAMP) && !table_list->has_period())
      my_snprintf(buff, sizeof(buff), ER_THD(thd, ER_UPDATE_INFO), (ulong) found,
                  (ulong) updated,
                  (ulong) thd->get_stmt_da()->current_statement_warn_count());
    else
      my_snprintf(buff, sizeof(buff),
                  ER_THD(thd, ER_UPDATE_INFO_WITH_SYSTEM_VERSIONING),
                  (ulong) found, (ulong) updated, (ulong) rows_inserted,
                  (ulong) thd->get_stmt_da()->current_statement_warn_count());
    thd->collect_unit_results(
            id,
            (thd->client_capabilities & CLIENT_FOUND_ROWS) ? found : updated);

    /*
      The plain RETURNING has sent its result set. OK is sent for UPDATE
      without RETURNING, and for RETURNING..INTO, unless send_eof() failed.
      send_eof() fails only if an error is already set (or, for the plain
      RETURNING, if a wsrep transaction is being aborted). No error is
      expected here, as the warning of RETURNING..INTO is not an error,
      so this check only guards against sending OK on top of an error.
    */
    if ((!thd->lex->has_returning() || with_returning_into()) &&
        !returning_eof_error)
      my_ok(thd, (thd->client_capabilities & CLIENT_FOUND_ROWS) ?
                  found : updated, id, buff);

    if (thd->get_stmt_da()->is_bulk_op() && !thd->in_bulk_sub_stmt())
    {
      /*
        Update the diagnostics message sent to a client with number of actual
        rows update by the statement. For bulk UPDATE operation it should be
        done after returning from my_ok() since the final number of updated
        rows be knows on finishing the entire bulk update statement.
      */
      my_snprintf(buff, sizeof(buff), ER_THD(thd, ER_UPDATE_INFO),
                  (ulong) thd->get_stmt_da()->affected_rows(),
                  (ulong) thd->get_stmt_da()->affected_rows(),
                  (ulong) thd->get_stmt_da()->current_statement_warn_count());
      thd->get_stmt_da()->set_message(buff);
    }
    DBUG_PRINT("info",("%ld records updated", (long) updated));
  }
  thd->count_cuted_fields= CHECK_FIELD_IGNORE;		/* calc cuted fields */
  thd->abort_on_warning= 0;
  if (!thd->lex->current_select->leaf_tables_saved)
  {
    thd->lex->current_select->save_leaf_tables(thd);
    thd->lex->current_select->leaf_tables_saved= true;
    thd->lex->current_select->first_cond_optimization= 0;
  }
  ((multi_update *)result)->set_found(found);
  ((multi_update *)result)->set_updated(updated);

  DBUG_RETURN((error >= 0 || thd->is_error()) ? 1 : 0);

send_nothing_and_leave:
err:
  delete select;
  delete file_sort;
  if (!thd->is_error() && need_to_optimize &&
      select_lex->optimize_unflattened_subqueries(false))
    DBUG_RETURN(TRUE);
  free_underlaid_joins(thd, select_lex);
  table->file->ha_end_keyread();
  if (table->file->pushed_cond)
    table->file->cond_pop();
  thd->abort_on_warning= 0;
  DBUG_RETURN((error >= 0 || thd->is_error()) ? 1 : 0);

produce_explain_and_leave:
  /* 
    We come here for various "degenerate" query plans: impossible WHERE,
    no-partitions-used, impossible-range, etc.
  */
  if (unlikely(!query_plan.save_explain_update_data(thd, query_plan.mem_root)))
    goto err;

  if (!thd->is_error() && need_to_optimize &&
      select_lex->optimize_unflattened_subqueries(false))
    DBUG_RETURN(TRUE);

  delete select;
  free_underlaid_joins(thd, select_lex);
  DBUG_RETURN((thd->is_error()) ? 1 : 0);
}


bool Sql_cmd_update::send_ok_no_matching_records(THD *thd)
{
  if (with_returning_into())
  {
    /*
      UPDATE..RETURNING..INTO with no rows to process: the INTO targets
      are not changed. send_eof() raises a warning ("No data").
      The warning must not be an error, even in the strict mode, so do not
      depend on the caller having reset abort_on_warning.
      The OK packet sent below has no "Rows matched" info, as for a plain
      UPDATE with no records to read.
    */
    thd->abort_on_warning= 0;
    // send_eof() fails only if an error is already set: do not send OK then
    if (returning_result->send_eof())
      return true;
  }
  my_ok(thd);
  return false;
}


/**
  Check that we are not using table that we are updating in a sub select

  @param thd             Thread handle
  @param table_list      List of table with first to check

  @retval TRUE  Error
  @retval FALSE OK
*/
bool check_unique_table(THD *thd, TABLE_LIST *table_list)
{
  TABLE_LIST *duplicate;
  DBUG_ENTER("check_unique_table");
  if ((duplicate= unique_table(thd, table_list, table_list->next_global, 0)))
  {
    update_non_unique_table_error(table_list, "UPDATE", duplicate);
    DBUG_RETURN(TRUE);
  }
  DBUG_RETURN(FALSE);
}

/***************************************************************************
  Update multiple tables from join 
***************************************************************************/

/*
  Get table map for list of Item_field
*/

static table_map get_table_map(List<Item> *items)
{
  List_iterator_fast<Item> item_it(*items);
  Item_field *item;
  table_map map= 0;

  while ((item= (Item_field *) item_it++))
    map|= item->all_used_tables();
  DBUG_PRINT("info", ("table_map: 0x%08lx", (long) map));
  return map;
}

/**
  If one row is updated through two different aliases and the first
  update physically moves the row, the second update will error
  because the row is no longer located where expected. This function
  checks if the multiple-table update is about to do that and if so
  returns with an error.

  The following update operations physically moves rows:
    1) Update of a column in a clustered primary key
    2) Update of a column used to calculate which partition the row belongs to

  This function returns with an error if both of the following are
  true:

    a) A table in the multiple-table update statement is updated
       through multiple aliases (including views)
    b) At least one of the updates on the table from a) may physically
       moves the row. Note: Updating a column used to calculate which
       partition a row belongs to does not necessarily mean that the
       row is moved. The new value may or may not belong to the same
       partition.

  @param leaves               First leaf table
  @param tables_for_update    Map of tables that are updated

  @return
    true   if the update is unsafe, in which case an error message is also set,
    false  otherwise.
*/
static
bool unsafe_key_update(List<TABLE_LIST> leaves, table_map tables_for_update)
{
  List_iterator_fast<TABLE_LIST> it(leaves), it2(leaves);
  TABLE_LIST *tl, *tl2;

  while ((tl= it++))
  {
    if (!tl->is_jtbm() && (tl->table->map & tables_for_update))
    {
      TABLE *table1= tl->table;
      bool primkey_clustered= (table1->file->
                               pk_is_clustering_key(table1->s->primary_key));

      bool table_partitioned= false;
#ifdef WITH_PARTITION_STORAGE_ENGINE
      table_partitioned= (table1->part_info != NULL);
#endif

      if (!table_partitioned && !primkey_clustered)
        continue;

      it2.rewind();
      while ((tl2= it2++))
      {
        if (tl2->is_jtbm())
          continue;
        /*
          Look at "next" tables only since all previous tables have
          already been checked
        */
        TABLE *table2= tl2->table;
        if (tl2 != tl &&
            table2->map & tables_for_update && table1->s == table2->s)
        {
          // A table is updated through two aliases
          if (table_partitioned &&
              (partition_key_modified(table1, table1->write_set) ||
               partition_key_modified(table2, table2->write_set)))
          {
            // Partitioned key is updated
            my_error(ER_MULTI_UPDATE_KEY_CONFLICT, MYF(0),
                     tl->top_table()->alias.str,
                     tl2->top_table()->alias.str);
            return true;
          }

          if (primkey_clustered)
          {
            // The primary key can cover multiple columns
            KEY key_info= table1->key_info[table1->s->primary_key];
            KEY_PART_INFO *key_part= key_info.key_part;
            KEY_PART_INFO *key_part_end= key_part + key_info.user_defined_key_parts;

            for (;key_part != key_part_end; ++key_part)
            {
              if (bitmap_is_set(table1->write_set, key_part->fieldnr-1) ||
                  bitmap_is_set(table2->write_set, key_part->fieldnr-1))
              {
                // Clustered primary key is updated
                my_error(ER_MULTI_UPDATE_KEY_CONFLICT, MYF(0),
                         tl->top_table()->alias.str,
                         tl2->top_table()->alias.str);
                return true;
              }
            }
          }
        }
      }
    }
  }
  return false;
}

/**
  Check if there is enough privilege on specific table used by the
  main select list of multi-update directly or indirectly (through
  a view).

  @param[in]      thd                Thread context.
  @param[in]      table              Table list element for the table.
  @param[in]      tables_for_update  Bitmap with tables being updated.
  @param[in/out]  updated_arg        Set to true if table in question is
                                     updated, also set to true if it is
                                     a view and one of its underlying
                                     tables is updated. Should be
                                     initialized to false by the caller
                                     before a sequence of calls to this
                                     function.

  @note To determine which tables/views are updated we have to go from
        leaves to root since tables_for_update contains map of leaf
        tables being updated and doesn't include non-leaf tables
        (fields are already resolved to leaf tables).

  @retval false - Success, all necessary privileges on all tables are
                  present or might be present on column-level.
  @retval true  - Failure, some necessary privilege on some table is
                  missing.
*/

static bool multi_update_check_table_access(THD *thd, TABLE_LIST *table,
                                            table_map tables_for_update,
                                            bool *updated_arg)
{
  if (table->view)
  {
    bool updated= false;
    /*
      If it is a mergeable view then we need to check privileges on its
      underlying tables being merged (including views). We also need to
      check if any of them is updated in order to find if this view is
      updated.
      If it is a non-mergeable view then it can't be updated.
    */
    DBUG_ASSERT(table->merge_underlying_list ||
                (!table->updatable &&
                 !(table->table->map & tables_for_update)));

    for (TABLE_LIST *tbl= table->merge_underlying_list; tbl;
         tbl= tbl->next_local)
    {
      if (multi_update_check_table_access(thd, tbl, tables_for_update,
                                          &updated))
      {
        tbl->replace_view_error_with_generic(thd);
        return true;
      }
    }
    if (check_table_access(thd, updated ? UPDATE_ACL: SELECT_ACL, table,
                           FALSE, 1, FALSE))
      return true;
    *updated_arg|= updated;
    /* We only need SELECT privilege for columns in the values list. */
    table->grant.want_privilege= SELECT_ACL & ~table->grant.privilege;
  }
  else
  {
    /* Must be a base or derived table. */
    /*
      Derived tables do not need the check below.
      Besides one have take into account that for mergeable derived tables
      TABLE_LIST::TABLE is set to NULL after the first execution of the query.
    */
    if (table->is_derived())
      return false;

    const bool updated= table->table->map & tables_for_update;
    if (check_table_access(thd, updated ? UPDATE_ACL : SELECT_ACL, table,
                           FALSE, 1, FALSE))
      return true;
    *updated_arg|= updated;
    /* We only need SELECT privilege for columns in the values list. */
    if (!table->derived)
    {
      table->grant.want_privilege= SELECT_ACL & ~table->grant.privilege;
      table->table->grant.want_privilege= (SELECT_ACL &
                                           ~table->table->grant.privilege);
    }
  }
  return false;
}


void Multiupdate_prelocking_strategy::reset(THD *thd)
{
  done= false;
  has_prelocking_list= thd->lex->requires_prelocking();
}

/**
  Determine what tables could be updated in the multi-update

  For these tables we'll need to open triggers and continue prelocking
  until all is open.
*/
bool Multiupdate_prelocking_strategy::handle_end(THD *thd)
{
  DBUG_ENTER("Multiupdate_prelocking_strategy::handle_end");
  if (done)
    DBUG_RETURN(0);

  LEX *lex= thd->lex;
  SELECT_LEX *select_lex= lex->first_select_lex();
  TABLE_LIST *table_list= lex->query_tables, *tl;

  done= true;

  if (mysql_handle_derived(lex, DT_INIT) ||
      mysql_handle_derived(lex, DT_MERGE_FOR_INSERT) ||
      mysql_handle_derived(lex, DT_PREPARE))
    DBUG_RETURN(1);

  if (table_list->has_period() && table_list->is_view_or_derived())
  {
    my_error(ER_IT_IS_A_VIEW, MYF(0), table_list->table_name.str);
    DBUG_RETURN(TRUE);
  }

   /*
    setup_tables() need for VIEWs. JOIN::prepare() will call setup_tables()
    second time, but this call will do nothing (there are check for second
    call in setup_tables()).
  */

  if (setup_tables_and_check_access(thd, &select_lex->context,
      &select_lex->top_join_list, table_list, select_lex->leaf_tables,
      false, UPDATE_ACL, SELECT_ACL, true))
    DBUG_RETURN(1);

  if (table_list->has_period() &&
      select_lex->period_setup_conds(thd, table_list))
    DBUG_RETURN(true);

  List<Item> *fields= &lex->first_select_lex()->item_list;
  if (setup_fields_with_no_wrap(thd, Ref_ptr_array(), *fields,
                                MARK_COLUMNS_WRITE, 0, 0, THD_WHERE::SET_LIST))
    DBUG_RETURN(1);

  if (thd->lex->has_returning() &&
      setup_returning_fields(thd, select_lex->get_table_list()))
    DBUG_RETURN(1);

  // Check if we have a view in the list ...
  for (tl= table_list; tl ; tl= tl->next_local)
    if (tl->view)
      break;
  // ... and pass this knowledge in check_fields call
  if (check_fields(thd, table_list, *fields, tl != NULL ))
    DBUG_RETURN(1);

  table_map tables_for_update= thd->table_map_for_update= get_table_map(fields);

  if (unsafe_key_update(select_lex->leaf_tables, tables_for_update))
    DBUG_RETURN(1);

  /*
    Setup timestamp handling and locking mode
  */
  List_iterator<TABLE_LIST> ti(lex->first_select_lex()->leaf_tables);
  const bool using_lock_tables= thd->locked_tables_mode != LTM_NONE;
  while ((tl= ti++))
  {
    TABLE *table= tl->table;

    if (tl->is_jtbm())
      continue;

    /* if table will be updated then check that it is unique */
    if (table->map & tables_for_update)
    {
      if (!tl->single_table_updatable() || check_key_in_view(thd, tl))
      {
        my_error(ER_NON_UPDATABLE_TABLE, MYF(0),
                 tl->top_table()->alias.str, "UPDATE");
        DBUG_RETURN(1);
      }

      DBUG_PRINT("info",("setting table `%s` for update",
                         tl->top_table()->alias.str));
      /*
        If table will be updated we should not downgrade lock for it and
        leave it as is.
      */
      tl->updating= 1;
      if (tl->belong_to_view)
        tl->belong_to_view->updating= 1;
      if (extend_table_list(thd, tl, this, has_prelocking_list))
        DBUG_RETURN(1);
    }
    else
    {
      DBUG_PRINT("info",("setting table `%s` for read-only", tl->alias.str));
      /*
        If we are using the binary log, we need TL_READ_NO_INSERT to get
        correct order of statements. Otherwise, we use a TL_READ lock to
        improve performance.
        We don't downgrade metadata lock from SW to SR in this case as
        there is no guarantee that the same ticket is not used by
        another table instance used by this statement which is going to
        be write-locked (for example, trigger to be invoked might try
        to update this table).
        Last argument routine_modifies_data for read_lock_type_for_table()
        is ignored, as prelocking placeholder will never be set here.
      */
      DBUG_ASSERT(tl->prelocking_placeholder == false);
      thr_lock_type lock_type= read_lock_type_for_table(thd, lex, tl, true);
      if (using_lock_tables)
        tl->lock_type= lock_type;
      else
        tl->set_lock_type(thd, lock_type);
    }
  }

  /*
    Check access privileges for tables being updated or read.
    Note that unlike in the above loop we need to iterate here not only
    through all leaf tables but also through all view hierarchy.
  */

  for (tl= table_list; tl; tl= tl->next_local)
  {
    bool not_used= false;
    if (tl->is_jtbm())
      continue;
    if (multi_update_check_table_access(thd, tl, tables_for_update, &not_used))
      DBUG_RETURN(TRUE);
  }

  /* check single table update for view compound from several tables */
  for (tl= table_list; tl; tl= tl->next_local)
  {
    TABLE_LIST *for_update= 0;
    if (tl->is_jtbm())
      continue;
    if (tl->is_merged_derived() &&
        tl->check_single_table(&for_update, tables_for_update, tl))
    {
      my_error(ER_VIEW_MULTIUPDATE, MYF(0), tl->view_db.str, tl->view_name.str);
      DBUG_RETURN(1);
    }
  }

  DBUG_RETURN(0);
}


multi_update::multi_update(THD *thd_arg, TABLE_LIST *table_list,
                           List<TABLE_LIST> *leaves_list,
                           List<Item> *field_list,
                           List<Item> *value_list,
                           enum enum_duplicates handle_duplicates_arg,
                           bool ignore_arg)
  : select_result_interceptor(thd_arg),
    all_tables(table_list),
    leaves(leaves_list),
    update_tables(0),
    tmp_tables(0),
    updated(0),
    found(0),
    fields(field_list),
    values(value_list),
    table_count(0),
    copy_field(0),
    handle_duplicates(handle_duplicates_arg),
    do_update(1),
    trans_safe(1),
    transactional_tables(0),
    ignore(ignore_arg),
    error_handled(0),
    direct_dml_done(0),
    prepared(0),
    updated_sys_ver(0),
    tables_to_update(get_table_map(fields))
{
  // Defer error reporting to multi_update::init when tables_to_update is zero
  // because we don't have exceptions and we can't return values from a constructor.
}


bool multi_update::init(THD *thd)
{
  if (!tables_to_update)
  {
    my_message(ER_NO_TABLES_USED, ER_THD(thd, ER_NO_TABLES_USED), MYF(0));
    return true;
  }

  List_iterator_fast<TABLE_LIST> li(*leaves);
  TABLE_LIST *tbl;
  while ((tbl =li++))
  {
    if (tbl->is_jtbm())
      continue;
    if (!(tbl->table->map & tables_to_update))
      continue;
    if (updated_leaves.push_back(tbl, thd->mem_root))
      return true;
  }

  List_iterator<TABLE_LIST> updated_leaves_iter(updated_leaves);
  TABLE_LIST *table_ref;
  while ((table_ref= updated_leaves_iter++))
  {
    /* TODO: add support of view of join support */
    if (table_ref->is_jtbm())
      continue;

    TABLE *table= table_ref->table;
    if (tables_to_update & table->map)
      update_targets.push_back(table_ref);
  }
  table_count= update_targets.elements;
  tmp_tables = thd->calloc<TABLE*>(table_count);
  tmp_table_param = thd->calloc<TMP_TABLE_PARAM>(table_count);
  fields_for_table= thd->alloc<List_item*>(table_count);
  values_for_table= thd->alloc<List_item*>(table_count);
  return false;
}


bool multi_update::init_for_single_table(THD *thd)
{
  List_iterator_fast<TABLE_LIST> li(*leaves);
  TABLE_LIST *tbl;
  while ((tbl =li++))
  {
    if (updated_leaves.push_back(tbl, thd->mem_root))
      return true;
  }
  return false;
}


/*
  Connect fields with tables and create list of tables that are updated
*/

int multi_update::prepare(List<Item> &not_used_values,
			  SELECT_LEX_UNIT *lex_unit)

{
  TABLE_LIST *table_ref;
  SQL_I_List<TABLE_LIST> update_list;
  Item *item;
  List_iterator_fast<Item> field_it(*fields);
  List_iterator_fast<Item> value_it(*values);
  uint i, max_fields;
  uint leaf_table_count= 0;
  List_iterator<TABLE_LIST> update_targets_iter(update_targets);
  DBUG_ENTER("multi_update::prepare");

  if (prepared)
    DBUG_RETURN(0);
  prepared= true;

  thd->count_cuted_fields= CHECK_FIELD_WARN;
  thd->cuted_fields=0L;
  THD_STAGE_INFO(thd, stage_updating_main_table);

#ifdef WITH_WSREP
  if (WSREP(thd) &&
      (wsrep_max_ws_rows || wsrep_max_ws_size != WSREP_MAX_WS_SIZE))
  {
    int trans{0};
    while (TABLE_LIST *tablel= update_targets_iter++)
      trans|= 1 << tablel->table->file->has_transactions_and_rollback();
    update_targets_iter.rewind();
    /* In multi-table update Galera does not support update to both
       transactional and non-transactional engines if write-set
       size is limited. */
    if (trans == 3)
    {
      my_error(ER_GALERA_REPLICATION_NOT_SUPPORTED, MYF(0));
      push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN,
                          ER_GALERA_REPLICATION_NOT_SUPPORTED,
                          "Galera does not support multi-table update"
                          " to both transactional and non-transactional engines"
                          " if write-set size is limited.");
      DBUG_RETURN(1);
    }
  }
#endif /* WITH_WSREP */

  /*
    We gather the set of columns read during evaluation of SET expression in
    TABLE::tmp_set by pointing TABLE::read_set to it and then restore it after
    setup_fields().
  */
  while ((table_ref= update_targets_iter++))
  {
    TABLE *table= table_ref->table;
    DBUG_ASSERT(table->read_set == &table->def_read_set);
    table->read_set= &table->tmp_set;
    bitmap_clear_all(table->read_set);
  }

  /*
    We have to check values after setup_tables to get covering_keys right in
    reference tables
  */
  int error= setup_fields(thd, Ref_ptr_array(),
                          *values, MARK_COLUMNS_READ, 0, NULL, 0) ||
             TABLE::check_assignability_explicit_fields(*fields, *values,
                                                        ignore);
  if (unlikely(error))
    DBUG_RETURN(1);

  /*
    Restore TABLE::tmp_set as we promised just before setup_tables.
   */
  update_targets_iter.rewind();
  while ((table_ref= update_targets_iter++))
  {
    TABLE *table= table_ref->table;
    table->read_set= &table->def_read_set;
    bitmap_union(table->read_set, &table->tmp_set);
  }

  /*
    Save tables that we will update into update_list.
    table_ref->shared links this table to its corresponding temporary table
    for collecting row ids.
    Don't use key read on tables that are updated.
  */
  update_list.empty();
  update_targets_iter.rewind();
  for (uint index= 0; (table_ref= update_targets_iter++);)
  {
    TABLE *table=table_ref->table;
    leaf_table_count++;
    TABLE_LIST *tl= (TABLE_LIST*) thd->memdup(table_ref,
					sizeof(*tl));
    if (!tl)
      DBUG_RETURN(1);
    update_list.insert(tl, &tl->next_local);
    table_ref->shared= tl->shared= index++;
    table->no_keyread=1;
    table->covering_keys.clear_all();
    table->prepare_triggers_for_update_stmt_or_event();
    table->reset_default_fields();
  }

  update_tables= update_list.first;

  if (unlikely(thd->is_fatal_error))
    DBUG_RETURN(1);
  for (i=0 ; i < table_count ; i++)
  {
    fields_for_table[i]= new List_item;
    values_for_table[i]= new List_item;
  }
  if (unlikely(thd->is_fatal_error))
    DBUG_RETURN(1);

  /* Split fields into fields_for_table[] and values_by_table[] */

  while ((item= field_it++))
  {
    Item_field *item_field= (Item_field *)item->real_item();
    Item *value= value_it++;
    uint offset= item_field->field->table->pos_in_table_list->shared;

    if (value->associate_with_target_field(thd, item_field))
      DBUG_RETURN(1);

    fields_for_table[offset]->push_back(item_field, thd->mem_root);
    values_for_table[offset]->push_back(value, thd->mem_root);
  }
  if (unlikely(thd->is_fatal_error))
    DBUG_RETURN(1);

  /* Allocate copy fields */
  max_fields=0;
  for (i=0 ; i < table_count ; i++)
  {
    set_if_bigger(max_fields, fields_for_table[i]->elements + leaf_table_count);
    if (fields_for_table[i]->elements)
    {
      TABLE *table= ((Item_field*)(fields_for_table[i]->head()))->field->table;
      switch_to_nullable_trigger_fields(*fields_for_table[i], table);
      if (!(thd->variables.sql_mode & MODE_SIMULTANEOUS_ASSIGNMENT))
        switch_to_nullable_trigger_fields(*values_for_table[i], table);
    }
  }
  copy_field= new (thd->mem_root) Copy_field[max_fields];
  DBUG_RETURN(thd->is_fatal_error != 0);
}

void multi_update::update_used_tables()
{
  Item *item;
  List_iterator_fast<Item> it(*values);
  while ((item= it++))
  {
    item->update_used_tables();
  }
}

void multi_update::prepare_to_read_rows()
{
  /*
    update column maps now. it cannot be done in ::prepare() before the
    optimizer, because the optimize might reset them (in
    SELECT_LEX::update_used_tables()), it cannot be done in
    ::initialize_tables() after the optimizer, because the optimizer
    might read rows from const tables
  */

  for (TABLE_LIST *tl= update_tables; tl; tl= tl->next_local)
    tl->table->mark_columns_needed_for_update();
}


/*
  Check if table is safe to update on fly

  SYNOPSIS
    safe_update_on_fly()
    thd                 Thread handler
    join_tab            How table is used in join
    all_tables          List of tables

  NOTES
    We can update the first table in join on the fly if we know that
    a row in this table will never be read twice. This is true under
    the following conditions:

    - No column is both written to and read in SET expressions.

    - We are doing a table scan and the data is in a separate file (MyISAM) or
      if we don't update a clustered key.

    - We are doing a range scan and we don't update the scan key or
      the primary key for a clustered table handler.

    - Table is not joined to itself.

    This function gets information about fields to be updated from
    the TABLE::write_set bitmap.

  WARNING
    This code is a bit dependent of how make_join_readinfo() works.

    The field table->tmp_set is used for keeping track of which fields are
    read during evaluation of the SET expression. See multi_update::prepare.

  RETURN
    0		Not safe to update
    1		Safe to update
*/

static bool safe_update_on_fly(THD *thd, JOIN_TAB *join_tab,
                               TABLE_LIST *table_ref, TABLE_LIST *all_tables)
{
  TABLE *table= join_tab->table;
  if (unique_table(thd, table_ref, all_tables, 0))
    return 0;
  if (join_tab->join->order) // FIXME this is probably too strong
    return 0;
  switch (join_tab->type) {
  case JT_SYSTEM:
  case JT_CONST:
  case JT_EQ_REF:
    return TRUE;				// At most one matching row
  case JT_REF:
  case JT_REF_OR_NULL:
    return !is_key_used(table, join_tab->ref.key, table->write_set);
  case JT_RANGE:
  case JT_ALL:
    if (bitmap_is_overlapping(&table->tmp_set, table->write_set))
      return FALSE;
    /* If range search on index */
    if (join_tab->quick)
      return !join_tab->quick->is_keys_used(table->write_set);
    /* If scanning in clustered key */
    if ((table->file->ha_table_flags() & HA_PRIMARY_KEY_IN_READ_INDEX) &&
	table->s->primary_key < MAX_KEY)
      return !is_key_used(table, table->s->primary_key, table->write_set);
    return TRUE;
  default:
    break;					// Avoid compiler warning
  }
  return FALSE;

}


/*
  Initialize table for multi table

  IMPLEMENTATION
    - Update first table in join on the fly, if possible
    - Create temporary tables to store changed values for all other tables
      that are updated (and main_table if the above doesn't hold).
*/

bool
multi_update::initialize_tables(JOIN *join)
{
  TABLE_LIST *table_ref;
  DBUG_ENTER("initialize_tables");

  if (unlikely((thd->variables.option_bits & OPTION_SAFE_UPDATES) &&
               error_if_full_join(join)))
    DBUG_RETURN(1);
  if (join->implicit_grouping ||
      join->select_lex->have_window_funcs())
  {
    my_error(ER_INVALID_GROUP_FUNC_USE, MYF(0));
    DBUG_RETURN(1);
  }
  main_table=join->join_tab->table;
  table_to_update= 0;

  /* Any update has at least one pair (field, value) */
  DBUG_ASSERT(fields->elements);
  /*
   Only one table may be modified by UPDATE of an updatable view.
   For an updatable view first_table_for_update indicates this
   table.
   For a regular multi-update it refers to some updated table.
  */ 
  TABLE *first_table_for_update= ((Item_field *) fields->head())->field->table;

  /* Create a temporary table for keys to all tables, except main table */
  for (table_ref= update_tables; table_ref; table_ref= table_ref->next_local)
  {
    TABLE *table=table_ref->table;
    uint index= table_ref->shared;
    List<Item> temp_fields;
    TMP_TABLE_PARAM *tmp_param;
    ORDER *group= (ORDER*) alloc_root(thd->mem_root, sizeof(*group));
    if (!group)
      DBUG_RETURN(1);

    table->file->prepare_for_modify(true, true);

    if (ignore)
      table->file->extra(HA_EXTRA_IGNORE_DUP_KEY);
    if (table == main_table)			// First table in join
    {
      if (safe_update_on_fly(thd, join->join_tab, table_ref, all_tables))
      {
	table_to_update= table;			// Update table on the fly
        has_vers_fields= table->vers_check_update(*fields);
	continue;
      }
    }
    table->prepare_for_position();
    join->map2table[table->tablenr]->keep_current_rowid= true;

    /*
      enable uncacheable flag if we update a view with check option
      and check option has a subselect, otherwise, the check option
      can be evaluated after the subselect was freed as independent
      (See full_local in JOIN::join_free()).
    */
    if (table_ref->check_option && !join->select_lex->uncacheable)
    {
      SELECT_LEX_UNIT *tmp_unit;
      SELECT_LEX *sl;
      for (tmp_unit= join->select_lex->first_inner_unit();
           tmp_unit;
           tmp_unit= tmp_unit->next_unit())
      {
        for (sl= tmp_unit->first_select(); sl; sl= sl->next_select())
        {
          if (sl->master_unit()->item)
          {
            join->select_lex->uncacheable|= UNCACHEABLE_CHECKOPTION;
            goto loop_end;
          }
        }
      }
    }
loop_end:

    if (table == first_table_for_update && table_ref->check_option)
    {
      table_map unupdated_tables= table_ref->check_option->used_tables() &
                                  ~first_table_for_update->map;
      List_iterator<TABLE_LIST> ti(*leaves);
      TABLE_LIST *tbl_ref;
      while ((tbl_ref= ti++) && unupdated_tables)
      {
        if (unupdated_tables & tbl_ref->table->map)
          unupdated_tables&= ~tbl_ref->table->map;
        else
          continue;
        if (unupdated_check_opt_tables.push_back(tbl_ref->table))
          DBUG_RETURN(1);
      }
    }

    /*
      Create a temporary table to store all fields that are changed for this
      table. The first field in the temporary table is a pointer to the
      original row so that we can find and update it. For the updatable
      VIEW a few following fields are rowids of tables used in the CHECK
      OPTION condition.
    */

    List_iterator_fast<TABLE> tbl_it(unupdated_check_opt_tables);
    TABLE *tbl= table;
    do
    {
      /*
        Signal each table (including tables referenced by WITH CHECK OPTION
        clause) for which we will store row position in the temporary table
        that we need a position to be read first.
      */
      tbl->prepare_for_position();
      join->map2table[tbl->tablenr]->keep_current_rowid= true;

      Item_temptable_rowid *item=
        new (thd->mem_root) Item_temptable_rowid(tbl);
      if (!item)
         DBUG_RETURN(1);
      item->fix_fields(thd, 0);
      if (temp_fields.push_back(item, thd->mem_root))
        DBUG_RETURN(1);
    } while ((tbl= tbl_it++));

    temp_fields.append(fields_for_table[index]);

    /* Make an unique key over the first field to avoid duplicated updates */
    bzero((char*) group, sizeof(*group));
    group->direction= ORDER::ORDER_ASC;
    group->item= (Item**) temp_fields.head_ref();

    tmp_param= &tmp_table_param[index];
    tmp_param->init();
    tmp_param->tmp_name="update";
    tmp_param->field_count= temp_fields.elements;
    tmp_param->func_count=  temp_fields.elements - 1;
    calc_group_buffer(tmp_param, group);
    tmp_tables[index]=create_tmp_table(thd, tmp_param, temp_fields,
                                     (ORDER*) group, 0, 0,
                                     TMP_TABLE_ALL_COLUMNS, HA_POS_ERROR,
                                     &empty_clex_str);
    if (!tmp_tables[index])
      DBUG_RETURN(1);
    tmp_tables[index]->file->extra(HA_EXTRA_WRITE_CACHE);
  }
  join->tmp_table_keep_current_rowid= TRUE;
  DBUG_RETURN(0);
}


static TABLE *item_rowid_table(Item *item)
{
  if (item->type() != Item::FUNC_ITEM)
    return NULL;
  Item_func *func= (Item_func *)item;
  if (func->functype() != Item_func::TEMPTABLE_ROWID)
    return NULL;
  Item_temptable_rowid *itr= (Item_temptable_rowid *)func;
  return itr->table;
}


/*
  multi_update stores a rowid and new field values for every updated row in a
  temporary table (one temporary table per updated table).  These rowids are
  obtained via Item_temptable_rowid's by calling handler::position().  But if
  the join is resolved via a temp table, rowids cannot be obtained from
  handler::position() in the multi_update::send_data().  So, they're stored in
  the join's temp table (JOIN::add_fields_for_current_rowid()) and here we
  replace Item_temptable_rowid's (that would've done handler::position()) with
  Item_field's (that will simply take the corresponding field value from the
  temp table).
*/
int multi_update::prepare2(JOIN *join)
{
  if (!join->need_tmp || !join->tmp_table_keep_current_rowid)
    return 0;

  // there cannot be many tmp tables in multi-update
  JOIN_TAB *tmptab= join->join_tab + join->exec_join_tab_cnt();

  for (Item **it= tmptab->tmp_table_param->items_to_copy; *it ; it++)
  {
    TABLE *tbl= item_rowid_table(*it);
    if (!tbl)
      continue;
    for (uint i= 0; i < table_count; i++)
    {
      for (Item **it2= tmp_table_param[i].items_to_copy; *it2; it2++)
      {
        if (item_rowid_table(*it2) != tbl)
          continue;
        Item_field *fld= new (thd->mem_root)
                             Item_field(thd, (*it)->get_tmp_table_field());
        if (!fld)
          return 1;
        fld->result_field= (*it2)->get_tmp_table_field();
        *it2= fld;
      }
    }
  }
  return 0;
}


multi_update::~multi_update()
{
  TABLE_LIST *table;
  for (table= update_tables ; table; table= table->next_local)
  {
    table->table->no_keyread= 0;
    if (ignore)
      table->table->file->extra(HA_EXTRA_NO_IGNORE_DUP_KEY);
  }

  if (tmp_tables)
  {
    for (uint cnt = 0; cnt < table_count; cnt++)
    {
      if (tmp_tables[cnt])
      {
	free_tmp_table(thd, tmp_tables[cnt]);
	tmp_table_param[cnt].cleanup();
      }
    }
  }
  if (copy_field)
    delete [] copy_field;
  thd->count_cuted_fields= CHECK_FIELD_IGNORE;		// Restore this setting
  DBUG_ASSERT(trans_safe || !updated || 
              thd->transaction->all.modified_non_trans_table);
}


int multi_update::send_data(List<Item> &not_used_values)
{
  TABLE_LIST *cur_table;
  DBUG_ENTER("multi_update::send_data");

  for (cur_table= update_tables; cur_table; cur_table= cur_table->next_local)
  {
    int error= 0;
    TABLE *table= cur_table->table;
    uint offset= cur_table->shared;
    /*
      Check if we are using outer join and we didn't find the row
      or if we have already updated this row in the previous call to this
      function.

      The same row may be presented here several times in a join of type
      UPDATE t1 FROM t1,t2 SET t1.a=t2.a

      In this case we will do the update for the first found row combination.
      The join algorithm guarantees that we will not find the a row in
      t1 several times.
    */
    if (table->status & (STATUS_NULL_ROW | STATUS_UPDATED))
      continue;

    if (table == table_to_update)
    {
      /*
        We can use compare_record() to optimize away updates if
        the table handler is returning all columns OR if
        if all updated columns are read
      */
      bool can_compare_record;
      can_compare_record= records_are_comparable(table);

      table->status|= STATUS_UPDATED;
      store_record(table,record[1]);

      bool trg_skip_row= false;
      if (fill_record_n_invoke_before_triggers(thd, table,
                                               *fields_for_table[offset],
                                               *values_for_table[offset], 0,
                                               TRG_EVENT_UPDATE,
                                               &trg_skip_row))
	DBUG_RETURN(1);

      if (trg_skip_row)
        continue;

      /*
        Reset the table->auto_increment_field_not_null as it is valid for
        only one row.
      */
      table->auto_increment_field_not_null= FALSE;
      found++;
      if (!can_compare_record || compare_record(table))
      {

        if ((error= cur_table->view_check_option(thd, ignore)) !=
            VIEW_CHECK_OK)
        {
          found--;
          if (error == VIEW_CHECK_SKIP)
            continue;
          else if (unlikely(error == VIEW_CHECK_ERROR))
            DBUG_RETURN(1);
        }
        if (unlikely(!updated++))
        {
          /*
            Inform the main table that we are going to update the table even
            while we may be scanning it.  This will flush the read cache
            if it's used.
          */
          main_table->file->extra(HA_EXTRA_PREPARE_FOR_UPDATE);
        }
        if (unlikely((error=table->file->ha_update_row(table->record[1],
                                                       table->record[0]))) &&
            error != HA_ERR_RECORD_IS_THE_SAME)
        {
          updated--;
          if (!ignore ||
              table->file->is_fatal_error(error, HA_CHECK_ALL))
            goto error;
        }
        else
        {
          if (unlikely(error == HA_ERR_RECORD_IS_THE_SAME))
          {
            error= 0;
            updated--;
          }
          else if (has_vers_fields && table->versioned(VERS_TRX_ID))
          {
            updated_sys_ver++;
          }
          /* non-transactional or transactional table got modified   */
          /* either multi_update class' flag is raised in its branch */
          if (table->file->has_transactions_and_rollback())
            transactional_tables= TRUE;
          else
          {
            trans_safe= FALSE;
            thd->transaction->stmt.modified_non_trans_table= TRUE;
          }
        }
      }
      if (has_vers_fields && table->versioned(VERS_TIMESTAMP))
      {
        store_record(table, record[2]);
        if (unlikely(error= vers_insert_history_row(table)))
        {
          restore_record(table, record[2]);
          goto error;
        }
        restore_record(table, record[2]);
        updated_sys_ver++;
      }
      if (table->triggers &&
          unlikely(table->triggers->process_triggers(thd, TRG_EVENT_UPDATE,
                                                     TRG_ACTION_AFTER, true,
                                                     nullptr,
                                                     fields_for_table[offset])))
        DBUG_RETURN(1);
    }
    else
    {
      TABLE *tmp_table= tmp_tables[offset];
      if (copy_funcs(tmp_table_param[offset].items_to_copy, thd))
        DBUG_RETURN(1);
      /* rowid field is NULL if join tmp table has null row from outer join */
      if (tmp_table->field[0]->is_null())
        continue;
      /* Store regular updated fields in the row. */
      DBUG_ASSERT(1 + unupdated_check_opt_tables.elements ==
                  tmp_table_param[offset].func_count);
      fill_record(thd, tmp_table,
                  tmp_table->field + 1 + unupdated_check_opt_tables.elements,
                  *values_for_table[offset], true, false, false);

      /* Write row, ignoring duplicated updates to a row */
      error= tmp_table->file->ha_write_tmp_row(tmp_table->record[0]);
      found++;
      if (unlikely(error))
      {
        found--;
        if (error != HA_ERR_FOUND_DUPP_KEY &&
            error != HA_ERR_FOUND_DUPP_UNIQUE)
        {
          bool is_duplicate;
          if (create_internal_tmp_table_from_heap(thd, tmp_table,
                                                  tmp_table_param[offset].start_recinfo,
                                                  &tmp_table_param[offset].recinfo,
                                                  error, 1, &is_duplicate, NULL))
          {
            do_update= 0;
            DBUG_RETURN(1);			// Not a table_is_full error
          }
          found++;
        }
      }
    }
    continue;
error:
    DBUG_ASSERT(error > 0);
    /*
      If (ignore && error == is ignorable) we don't have to
      do anything; otherwise...
    */
    myf flags= 0;

    if (table->file->is_fatal_error(error, HA_CHECK_ALL))
      flags|= ME_FATAL; /* Other handler errors are fatal */

    prepare_record_for_error_message(error, table);
    table->file->print_error(error,MYF(flags));
    DBUG_RETURN(1);
  } // for (cur_table)
  DBUG_RETURN(0);
}


void multi_update::abort_result_set()
{
  TABLE_LIST *cur_table;

  /* the error was handled or nothing deleted and no side effects return */
  if (unlikely(error_handled ||
               (!thd->transaction->stmt.modified_non_trans_table && !updated)))
    goto end;

  /****************************************************************************

    NOTE: if you change here be aware that almost the same code is in
     multi_update::send_eof().

  ***************************************************************************/

  /* Something already updated so we have to invalidate cache */
  if (updated)
    query_cache_invalidate3(thd, update_tables, 1);
  /*
    If all tables that has been updated are trans safe then just do rollback.
    If not attempt to do remaining updates.
  */

  if (! trans_safe)
  {
    DBUG_ASSERT(thd->transaction->stmt.modified_non_trans_table);
    if (do_update && table_count > 1 && !direct_dml_done)
    {
      /* Add warning here */
      (void) do_updates();
    }
  }
  if (thd->transaction->stmt.modified_non_trans_table ||
      thd->log_current_statement())
  {
    /*
      The query has to binlog because there's a modified non-transactional table
      either from the query's list or via a stored routine: bug#13270,23333
    */
    if (WSREP_EMULATE_BINLOG(thd) || mysql_bin_log.is_open())
    {
      StatementBinlog stmt_binlog(thd, thd->binlog_need_stmt_format(transactional_tables));
      /*
        THD::killed status might not have been set ON at time of an error
        got caught and if happens later the killed error is written
        into repl event.
      */
      int errcode= query_error_code(thd, thd->killed == NOT_KILLED);
      /* the error of binary logging is ignored */
      (void)thd->binlog_query(THD::ROW_QUERY_TYPE,
                        thd->query(), thd->query_length(),
                        transactional_tables, FALSE, FALSE, errcode);
    }
    thd->transaction->all.modified_non_trans_table= TRUE;
  }
  thd->transaction->all.m_unsafe_rollback_flags|=
    (thd->transaction->stmt.m_unsafe_rollback_flags & THD_TRANS::DID_WAIT);
  DBUG_ASSERT(trans_safe || !updated || thd->transaction->stmt.modified_non_trans_table);

end:
  /*
    Mark all temporay tables as not completely binlogged
    All future usage of these tables will enforce row level logging, which
    ensures that all future usage of them enforces row level logging.
  */
  for (cur_table= update_tables; cur_table; cur_table= cur_table->next_local)
    cur_table->table->mark_as_not_binlogged();
}


int multi_update::do_updates()
{
  TABLE_LIST *cur_table;
  int local_error= 0;
  ha_rows org_updated;
  TABLE *table, *tmp_table, *err_table;
  List_iterator_fast<TABLE> check_opt_it(unupdated_check_opt_tables);
  DBUG_ENTER("multi_update::do_updates");

  do_update= 0;					// Don't retry this function
  if (!found)
    DBUG_RETURN(0);

  /*
    Update read_set to include all fields that virtual columns may depend on.
    Usually they're already in the read_set, but if the previous access
    method was keyread, only the virtual column itself will be in read_set,
    not its dependencies
  */
  while(TABLE *tbl= check_opt_it++)
    if (Field **vf= tbl->vfield)
      for (; *vf; vf++)
        if (bitmap_is_set(tbl->read_set, (*vf)->field_index))
          (*vf)->vcol_info->expr->walk(&Item::register_field_in_read_map,
                                       0, WALK_SUBQUERY);

  for (cur_table= update_tables; cur_table; cur_table= cur_table->next_local)
  {
    bool can_compare_record;
    uint offset= cur_table->shared;

    table = cur_table->table;
    if (table == table_to_update)
      continue;					// Already updated
    org_updated= updated;
    tmp_table= tmp_tables[cur_table->shared];
    tmp_table->file->extra(HA_EXTRA_CACHE);	// Change to read cache
    if (unlikely((local_error= table->file->ha_rnd_init(0))))
    {
      err_table= table;
      goto err;
    }
    table->file->extra(HA_EXTRA_NO_CACHE);
    /*
      We have to clear the base record, if we have virtual indexed
      blob fields, as some storage engines will access the blob fields
      to calculate the keys to see if they have changed. Without
      clearing the blob pointers will contain random values which can
      cause a crash.
      This is a workaround for engines that access columns not present in
      either read or write set.
    */
    if (table->vfield)
      empty_record(table);

    has_vers_fields= table->vers_check_update(*fields);

    check_opt_it.rewind();
    while(TABLE *tbl= check_opt_it++)
    {
      if (unlikely((local_error= tbl->file->ha_rnd_init(0))))
      {
        err_table= tbl;
        goto err;
      }
      tbl->file->extra(HA_EXTRA_CACHE);
    }

    /*
      Setup copy functions to copy fields from temporary table
    */
    List_iterator_fast<Item> field_it(*fields_for_table[offset]);
    Field **field;
    Copy_field *copy_field_ptr= copy_field, *copy_field_end;

    /* Skip row pointers */
    field= tmp_table->field + 1 + unupdated_check_opt_tables.elements;
    for ( ; *field ; field++)
    {
      Item_field *item= (Item_field* ) field_it++;
      (copy_field_ptr++)->set(item->field, *field, 0);
    }
    copy_field_end=copy_field_ptr;

    if (unlikely((local_error= tmp_table->file->ha_rnd_init(1))))
    {
      err_table= tmp_table;
      goto err;
    }

    can_compare_record= records_are_comparable(table);

    for (;;)
    {
      if (thd->killed && trans_safe)
      {
        thd->fatal_error();
	goto err2;
      }
      if (unlikely((local_error=
                    tmp_table->file->ha_rnd_next(tmp_table->record[0]))))
      {
	if (local_error == HA_ERR_END_OF_FILE)
	  break;
        err_table= tmp_table;
	goto err;
      }

      /* call rnd_pos() using rowids from temporary table */
      check_opt_it.rewind();
      TABLE *tbl= table;
      uint field_num= 0;
      do
      {
        DBUG_ASSERT(!tmp_table->field[field_num]->is_null());
        String rowid;
        tmp_table->field[field_num]->val_str(&rowid);
        if (unlikely((local_error= tbl->file->ha_rnd_pos(tbl->record[0],
                                                         (uchar*)rowid.ptr()))))
        {
          err_table= tbl;
          goto err;
        }
        field_num++;
      } while ((tbl= check_opt_it++));

      if (table->vfield &&
          unlikely(table->update_virtual_fields(table->file,
                                                VCOL_UPDATE_INDEXED_FOR_UPDATE)))
        goto err2;

      table->status|= STATUS_UPDATED;
      store_record(table,record[1]);

      /* Copy data from temporary table to current table */
      for (copy_field_ptr=copy_field;
	         copy_field_ptr != copy_field_end;
	         copy_field_ptr++)
      {
      	(*copy_field_ptr->do_copy)(copy_field_ptr);
        if (thd->is_error())
          goto err2;
        copy_field_ptr->to_field->set_has_explicit_value();
      }

      table->evaluate_update_default_function();
      if (table->vfield &&
          table->update_virtual_fields(table->file, VCOL_UPDATE_FOR_WRITE))
        goto err2;

      bool trg_skip_row= false;
      if (table->triggers &&
          table->triggers->process_triggers(thd, TRG_EVENT_UPDATE,
                                            TRG_ACTION_BEFORE, true,
                                            &trg_skip_row,
                                            fields_for_table[offset]))
        goto err2;

      if (trg_skip_row)
        continue;

      if (!can_compare_record || compare_record(table))
      {
        int error;
        if ((error= cur_table->view_check_option(thd, ignore)) !=
            VIEW_CHECK_OK)
        {
          if (error == VIEW_CHECK_SKIP)
            continue;
          else if (unlikely(error == VIEW_CHECK_ERROR))
          {
            thd->fatal_error();
            goto err2;
          }
        }
        /*
          Virtual fields are computed again because they may depend on the
          system fields, which are set only after compare_record().
        */
        if (has_vers_fields && table->versioned() &&
            table->vers_update_fields_vcols())
          goto err2;

        if (unlikely((local_error=
                      table->file->ha_update_row(table->record[1],
                                                 table->record[0]))) &&
            local_error != HA_ERR_RECORD_IS_THE_SAME)
	{
	  if (!ignore ||
              table->file->is_fatal_error(local_error, HA_CHECK_ALL))
          {
            err_table= table;
            goto err;
          }
        }
        if (local_error != HA_ERR_RECORD_IS_THE_SAME)
        {
          updated++;

          if (has_vers_fields && table->versioned())
          {
            if (table->versioned(VERS_TIMESTAMP))
            {
              store_record(table, record[2]);
              if ((local_error= vers_insert_history_row(table)))
              {
                restore_record(table, record[2]);
                err_table = table;
                goto err;
              }
              restore_record(table, record[2]);
            }
            updated_sys_ver++;
          }
        }
        else
        {
          local_error= 0;
        }
      }

      if (table->triggers &&
          unlikely(table->triggers->process_triggers(thd, TRG_EVENT_UPDATE,
                                                     TRG_ACTION_AFTER, true,
                                                     nullptr,
                                                     fields_for_table[offset])))
        goto err2;
    }

    if (updated != org_updated)
    {
      if (table->file->has_transactions_and_rollback())
        transactional_tables= TRUE;
      else
      {
        trans_safe= FALSE;				// Can't do safe rollback
        thd->transaction->stmt.modified_non_trans_table= TRUE;
      }
    }
    (void) table->file->ha_rnd_end();
    (void) tmp_table->file->ha_rnd_end();
    check_opt_it.rewind();
    while (TABLE *tbl= check_opt_it++)
      tbl->file->ha_rnd_end();
  }
  DBUG_RETURN(0);

err:
  {
    prepare_record_for_error_message(local_error, err_table);
    err_table->file->print_error(local_error,MYF(ME_FATAL));
  }

err2:
  if (table->file->inited)
    (void) table->file->ha_rnd_end();
  if (tmp_table->file->inited)
    (void) tmp_table->file->ha_rnd_end();
  check_opt_it.rewind();
  while (TABLE *tbl= check_opt_it++)
  {
    if (tbl->file->inited)
      (void) tbl->file->ha_rnd_end();
  }

  if (updated != org_updated)
  {
    if (table->file->has_transactions_and_rollback())
      transactional_tables= TRUE;
    else
    {
      trans_safe= FALSE;
      thd->transaction->stmt.modified_non_trans_table= TRUE;
    }
  }
  DBUG_RETURN(1);
}


/*
  The engine has performed the whole multi-table UPDATE on its own, the
  statement was pushed down through the select_handler interface. Remember
  the row counts reported by the engine and check whether modified tables
  were transactional. send_eof() will need this info to binlog the statement
  correctly.
*/

void multi_update::direct_update_delete_done(ha_rows found_rows,
                                             ha_rows affected_rows)
{
  DBUG_ENTER("multi_update::direct_update_delete_done");

  found= found_rows;
  updated= affected_rows;
  direct_dml_done= true;

  /*
    Do the same as multi_update::do_updates() does:
    walk the tables that were updated and check if they were transactional
  */
  for (TABLE_LIST *cur_table= update_tables; cur_table;
       cur_table= cur_table->next_local)
  {
    TABLE *table= cur_table->table;
    if (!table)
      continue;
    if (table->file->has_transactions_and_rollback())
      transactional_tables= TRUE;
    else if (updated)
    {
      trans_safe= FALSE;
      thd->transaction->stmt.modified_non_trans_table= TRUE;
    }
  }
  DBUG_VOID_RETURN;
}


/* out: 1 if error, 0 if success */

bool multi_update::send_eof()
{
  char buff[STRING_BUFFER_USUAL_SIZE];
  ulonglong id;
  killed_state killed_status= NOT_KILLED;
  DBUG_ENTER("multi_update::send_eof");
  THD_STAGE_INFO(thd, stage_updating_reference_tables);

  /*
     Does updates for the last n - 1 tables, returns 0 if ok;
     error takes into account killed status gained in do_updates()
  */
  int local_error= thd->is_error();
  if (likely(!local_error))
    local_error= (table_count && !direct_dml_done) ? do_updates() : 0;
  /*
    if local_error is not set ON until after do_updates() then
    later carried out killing should not affect binlogging.
  */
  killed_status= (local_error == 0) ? NOT_KILLED : thd->killed;
  THD_STAGE_INFO(thd, stage_end);

  /****************************************************************************

    NOTE: if you change here be aware that almost the same code is in
     multi_update::abort_result_set().

  ***************************************************************************/

  /* We must invalidate the query cache before binlog writing and
  ha_autocommit_... */

  if (updated)
  {
    query_cache_invalidate3(thd, update_tables, 1);
  }
  /*
    Write the SQL statement to the binlog if we updated
    rows and we succeeded or if we updated some non
    transactional tables.
    
    The query has to binlog because there's a modified non-transactional table
    either from the query's list or via a stored routine: bug#13270,23333
  */

  if (thd->transaction->stmt.modified_non_trans_table)
    thd->transaction->all.modified_non_trans_table= TRUE;
  thd->transaction->all.m_unsafe_rollback_flags|=
    (thd->transaction->stmt.m_unsafe_rollback_flags & THD_TRANS::DID_WAIT);

  if (likely(local_error == 0 ||
             thd->transaction->stmt.modified_non_trans_table) ||
      thd->log_current_statement())
  {
    if (WSREP_EMULATE_BINLOG(thd) || mysql_bin_log.is_open())
    {
      int errcode= 0;
      if (likely(local_error == 0))
        thd->clear_error();
      else
        errcode= query_error_code(thd, killed_status == NOT_KILLED);

      /*
        When the engine has performed the whole UPDATE on its own no row
        events were produced, so the statement must be binlogged in statement
        format regardless of binlog_format, otherwise the change would not be
        replicated.
      */
      bool force_stmt= direct_dml_done ||
                       thd->binlog_need_stmt_format(transactional_tables);
      if (!force_stmt)
        for (TABLE *table= all_tables->table; table; table= table->next)
        {
          if (table->versioned(VERS_TRX_ID))
          {
            force_stmt= true;
            break;
          }
        }
      StatementBinlog stmt_binlog(thd, force_stmt);
      if (thd->binlog_query(THD::ROW_QUERY_TYPE, thd->query(),
                            thd->query_length(), transactional_tables, FALSE,
                            FALSE, errcode) > 0)
	local_error= 1;				// Rollback update
    }
  }
  DBUG_ASSERT(trans_safe || !updated ||
              thd->transaction->stmt.modified_non_trans_table);

  if (unlikely(local_error))
  {
    error_handled= TRUE; // to force early leave from ::abort_result_set()
    if (thd->killed == NOT_KILLED && !thd->get_stmt_da()->is_set())
    {
      /*
        No error message was sent and query was not killed (in which case
        mysql_execute_command() will send the error mesage).
      */
      my_message(ER_UNKNOWN_ERROR, "An error occurred in multi-table update",
                 MYF(0));
    }
    DBUG_RETURN(TRUE);
  }

  if (!thd->lex->analyze_stmt)
  {
    id= thd->arg_of_last_insert_id_function ?
    thd->first_successful_insert_id_in_prev_stmt : 0;
    my_snprintf(buff, sizeof(buff), ER_THD(thd, ER_UPDATE_INFO),
                (ulong) found, (ulong) updated, (ulong) thd->cuted_fields);
    ::my_ok(thd, (thd->client_capabilities & CLIENT_FOUND_ROWS) ? found : updated,
            id, buff);
  }
  DBUG_RETURN(FALSE);
}


/**
  @brief    Set the RETURNING..INTO target list
  @returns  true on error, false on success
*/
bool Sql_cmd_update::set_returning_into_result(select_dumpvar *res)
{
  /*
    Due to the implementation, OLD_VALUE() in the RETURNING list would
    return the new value into the INTO target (not the old value), because
    the old value is read only when the row is sent to the client.
    Disallow it.
  */
  if (m_with_old_value_items)
  {
    my_error(ER_WRONG_USAGE, MYF(0), "OLD_VALUE(..)", "RETURNING..INTO");
    return true;
  }
  if (lex->ignore)
  {
    /*
      A row rejected by the engine is ignored, so it is not known before
      ha_update_row() if the row is a second changed row. It is rejected
      when the statement is parsed, and not after the table is opened,
      which can create an AUTO partition that is not written to the binary
      log if the statement then fails.
    */
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "UPDATE IGNORE..RETURNING..INTO");
    return true;
  }
  m_returning_into= res;
  /*
    The OK packet is sent by this class, as for a plain UPDATE (with
    the "Rows matched" info, except when there are no records to read).
    select_dumpvar::send_eof() only raises the warning if there was no data.
  */
  res->disable_my_ok_calls();
  return false;
}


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
    Item_cond *cond_item= (Item_cond*) cond;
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
    return subquery_may_make_multitable((Item_subselect*) cond);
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


bool Sql_cmd_update::returning_into_where_may_make_multitable(THD *thd) const
{
  /*
    optimizer_switch is not checked: the statement can be written to
    the binary log as the text, and a replica can have a different value.
  */
  return cond_may_make_multitable(lex->first_select_lex()->where);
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


/**
  @brief  Check the number of the INTO targets before a partition is created

  The number of the columns of RETURNING * is known only when the table is
  open, and the definition of an SP variable (a ROW variable) is known only
  when the statement is executed. But opening the table can create AUTO
  partitions. If the statement then fails on a mismatch, nothing is written
  to the binary log, and the partitions exist on the primary only. So this
  is called when the table is already open but the partitions are not
  created yet.
  A view over several tables is rejected here as a multi-table UPDATE, as
  in prepare_inner(), so none of its tables gets a partition.
  The mismatch is not checked here if the number of the columns cannot be
  told from the opened table: a wildcard qualified with another name. Such
  a statement fails on the unknown table, not on the number of the columns.

  @returns true (and raises an error) on a mismatch or on a multi-table
           view
*/
bool Sql_cmd_update::check_returning_into_before_partition_creation(
       THD *thd, TABLE_LIST *table_list, const TABLE *table)
{
  if (!m_returning_into)
    return false;
  /* The table that the statement updates: a table or a view */
  TABLE_LIST *target= lex->first_select_lex()->table_list.first;
  if (target && target->is_multi_table_view())
  {
    /*
      A view over several tables makes the statement a multi-table UPDATE,
      which does not support RETURNING..INTO, see prepare_inner(). Raise
      the same error before a partition of any of the tables is created.
    */
    my_error(ER_NOT_SUPPORTED_YET, MYF(0),
             "multi-table UPDATE..RETURNING..INTO");
    return true;
  }
  if (target && !processing_as_multitable_update_prohibited(thd))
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
    if (returning_into_where_may_make_multitable(thd))
    {
      my_error(ER_NOT_SUPPORTED_YET, MYF(0),
               "multi-table UPDATE..RETURNING..INTO");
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
  return m_returning_into->check_target_count_early(count, true);
}


bool Sql_cmd_update::check_returning_into_views_with_auto_partitions(
       THD *thd, const TABLE_LIST *table_list)
{
  if (!m_returning_into)
    return false;
  /* The table that the statement updates: a table or a view */
  const TABLE_LIST *target= lex->first_select_lex()->table_list.first;
  if (!target || !table_belongs_to_view(table_list, target))
    return false;
  for (const TABLE_LIST *tl= target->next_global; tl; tl= tl->next_global)
  {
    if (table_belongs_to_view(tl, target))
      continue;                              // a table of the updated view
    bool is_view= tl->view != NULL;
    if (!is_view && !tl->derived && !tl->with && !tl->schema_table &&
        !tl->table_function && tl->db.str && tl->table_name.str &&
        !(thd->has_temporary_tables() && thd->find_tmp_table_share(tl)))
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


/**
  @brief Check if this UPDATE statement returns a result set
*/
bool Sql_cmd_update::returns_result_set() const
{
  DBUG_ASSERT(lex->m_sql_cmd == this);
  if (lex->describe || lex->analyze_stmt)
    return true; // E.g. EXPLAIN UPDATE t1 SET a=a+1;

  if (!lex->has_returning())
    return false; // e.g. UPDATE t1 SET a=a+1;

  if (with_returning_into())
    return false; // e.g. UPDATE t1 SET a=a+1 RETURNING a INTO @a;

  return true; // e.g. UPDATE t1 SET a=a+1 RETURNING a;
}

/**
  @brief Check whether conversion to multi-table update is prohibited

  @param thd  global context the processed statement
  @returns true if conversion is prohibited, false otherwise

  @todo
  Introduce handler level flag for storage engines that would prohibit
  such conversion for any single-table update.
*/

bool Sql_cmd_update::processing_as_multitable_update_prohibited(THD *thd)
{
  SELECT_LEX *const select_lex = thd->lex->first_select_lex();
  return
    ((select_lex->order_list.elements &&
      select_lex->limit_params.select_limit) ||
     thd->lex->period_conditions.is_set());
}


/**
  @brief Perform precheck of table privileges for update statements

  @param thd  global context the processed statement
  @returns false on success, true on error
*/

bool Sql_cmd_update::precheck(THD *thd)
{
  if (!multitable)
  {
    if (update_precheck(thd, lex->query_tables))
      return true;
  }
  else
  {
    if (multi_update_precheck(thd, lex->query_tables))
      return true;
  }

#ifdef WITH_WSREP
  WSREP_SYNC_WAIT(thd, WSREP_SYNC_WAIT_BEFORE_UPDATE_DELETE);
#endif

  return false;

#ifdef WITH_WSREP
wsrep_error_label:
#endif
  return true;
}


/**
  @brief Perform context analysis for update statements

  @param thd  global context the processed statement
  @returns false on success, true on error

  @note
  The main bulk of the context analysis actions for and update statement
  is performed by a call of JOIN::prepare().
*/

bool Sql_cmd_update::prepare_inner(THD *thd)
{
  JOIN *join;
  int err= 0;
  SELECT_LEX *const select_lex = thd->lex->first_select_lex();
  TABLE_LIST *const table_list = select_lex->get_table_list();
  ulonglong select_options= select_lex->options;
  bool free_join= 1;
  DBUG_ENTER("Sql_cmd_update::prepare_inner");

  (void) read_statistics_for_tables_if_needed(thd, table_list);

  THD_STAGE_INFO(thd, stage_init_update);

  if (!multitable)
  {
    if (mysql_handle_derived(lex, DT_INIT))
      DBUG_RETURN(TRUE);
  }

  if (table_list->has_period() && table_list->is_view_or_derived())
  {
     my_error(ER_IT_IS_A_VIEW, MYF(0), table_list->table_name.str);
     DBUG_RETURN(TRUE);
  }

  if (!multitable)
  {
    TABLE_LIST *update_source_table= 0;

    if (((update_source_table=unique_table(thd, table_list,
                                          table_list->next_global, 0)) ||
        table_list->is_multitable()))
    {
      DBUG_ASSERT(update_source_table || table_list->view != 0);
      if (thd->lex->period_conditions.is_set())
      {
        my_error(ER_NOT_SUPPORTED_YET, MYF(0),
                 "updating and querying the same temporal periods table");
        DBUG_RETURN(TRUE);
      }
      if (!table_list->is_multitable() &&
          !processing_as_multitable_update_prohibited(thd))
      {
        /*
          The statement would be converted to a multi-table UPDATE,
          which does not support RETURNING..INTO. The reason is that
          the updated table is also used as a source of data. Raise the
          error of a plain UPDATE in such a case, as it names the cause.
          The other conversions are rejected as "not supported yet"
          in execute_inner().
        */
        if (with_returning_into())
        {
          DBUG_ASSERT(update_source_table);
          update_non_unique_table_error(table_list, "UPDATE",
                                        update_source_table);
          DBUG_RETURN(true);
        }
        multitable= true;
      }
    }
  }

  if (!multitable && with_returning_into() &&
      !processing_as_multitable_update_prohibited(thd) &&
      returning_into_where_may_make_multitable(thd))
  {
    /*
      A subquery can be converted to a semi-join, which makes the statement
      a multi-table UPDATE. It is rejected as soon as it is found, as it is
      in check_returning_into_before_partition_creation().
    */
    my_error(ER_NOT_SUPPORTED_YET, MYF(0),
             "multi-table UPDATE..RETURNING..INTO");
    DBUG_RETURN(TRUE);
  }

  if(!multitable)
  {
    if (table_list->is_view_or_derived() &&
        select_lex->leaf_tables.elements > 1)
      multitable = true;
  }

  if (!multitable)
  {
    if (lex->ignore)
      lex->set_stmt_unsafe(LEX::BINLOG_STMT_UNSAFE_UPDATE_IGNORE);
  }

  if (!(result= new (thd->mem_root) multi_update(thd, table_list,
                                                 &select_lex->leaf_tables,
                                                 &select_lex->item_list,
                                                 &lex->value_list,
                                                 lex->duplicates,
                                                 lex->ignore)))
  {
    DBUG_RETURN(TRUE);
  }

  if (((multi_update *)result)->init(thd))
    DBUG_RETURN(TRUE);

  if (setup_tables(thd, &select_lex->context, &select_lex->top_join_list,
                   table_list, select_lex->leaf_tables, false, false))
    DBUG_RETURN(TRUE);

  if (select_lex->vers_setup_conds(thd, table_list))
    DBUG_RETURN(TRUE);

  {
    if (thd->lex->describe)
      select_options|= SELECT_DESCRIBE;

    /*
      When in EXPLAIN, delay deleting the joins so that they are still
      available when we're producing EXPLAIN EXTENDED warning text.
    */
    if (select_options & SELECT_DESCRIBE)
      free_join= 0;

    select_options|=
      SELECT_NO_JOIN_CACHE | SELECT_NO_UNLOCK | OPTION_SETUP_TABLES_DONE;

    if (!(join= new (thd->mem_root) JOIN(thd, select_lex->item_list,
                                         select_options, result)))
	DBUG_RETURN(TRUE);
    THD_STAGE_INFO(thd, stage_init);
    select_lex->join= join;
    thd->lex->used_tables=0;
    select_lex->item_list_usage= MARK_COLUMNS_WRITE;
    if ((err= join->prepare(table_list, select_lex->where,
                            select_lex->order_list.elements,
                            select_lex->order_list.first,
                            false, NULL, NULL, NULL,
                            select_lex, &lex->unit)))
    {
      goto err;
    }
    if (!multitable &&
        select_lex->sj_subselects.elements)
      multitable= true;
  }

  if (table_list->has_period())
  {
    Item *item;
    for (List_iterator_fast<Item> it(select_lex->item_list); (item=it++);)
    {
      Field *f= item->field_for_view_update()->field;
      vers_select_conds_t &period= table_list->period_conditions;
      if (period.field_start->field == f || period.field_end->field == f)
      {
        my_error(ER_PERIOD_COLUMNS_UPDATED, MYF(0),
                 item->name.str, period.name.str);
        DBUG_RETURN(true);
      }
    }

    if (!table_list->period_conditions.start.item->const_item()
        || !table_list->period_conditions.end.item->const_item())
    {
      my_error(ER_NOT_CONSTANT_EXPRESSION, MYF(0), "FOR PORTION OF");
      DBUG_RETURN(true);
    }
    table_list->table->no_cache= true;
  }

  {
    List_iterator_fast<Item> fs(select_lex->item_list), vs(lex->value_list);
    while (Item *f= fs++)
    {
      /*
        note that if `f` is a non-updatable view field, it may be not
        inherited from Item_field, and the cast below will essentially
        produce garbage. But ER_NONUPDATEABLE_COLUMN will happen before it's
        ever dereferenced.
      */
#ifndef DBUG_OFF
      if (!dynamic_cast<Item_field*>(f)) f= (Item_field*)0x01; // let it crash
#endif
      vs++->associate_with_target_field(thd, reinterpret_cast<Item_field*>(f));
    }
  }

  free_join= false;

err:

  if (free_join)
  {
    THD_STAGE_INFO(thd, stage_end);
    err|= (int)(select_lex->cleanup());
    DBUG_RETURN(err || thd->is_error());
  }
  DBUG_RETURN(err);

}


/**
  @brief Perform optimization and execution actions needed for updates

  @param thd  global context the processed statement
  @returns false on success, true on error
*/

bool Sql_cmd_update::execute_inner(THD *thd)
{
  bool res= 0;
  Running_stmt_guard guard(thd, active_dml_stmt::UPDATING_STMT);

  if (!multitable)
  {
    if (lex->has_returning())
    {
      /*
        This is UPDATE ... RETURNING. Without INTO it returns the output
        to the client, with INTO it assigns the INTO targets.
      */
      if (thd->lex->analyze_stmt)
      {
        /*
          Queries with INTO clause like:
            ANALYZE UPDATE t1 SET a=a+1 RETURNING a INTO @a;
          are rejected earlier, in LEX::set_returning_into_result().
        */
        DBUG_ASSERT(!m_returning_into);
        if (!(returning_result= new (thd->mem_root) select_send_analyze(thd)))
        {
          return true;
        }
        save_protocol= thd->protocol;
        thd->protocol= new Protocol_discard(thd);
        // select_send_analyze::prepare() cannot fail
        (void) returning_result->prepare(thd->lex->returning()->returning_list,
                                         NULL);
      }
      else
      {
        if (!m_returning_into)
        {
          // UPDATE t1 SET a=a+1 RETURNING a;
          if (!(returning_result= new (thd->mem_root) select_send(thd)))
            return true;
          // select_send::prepare() cannot fail
          (void) returning_result->prepare(
                                         thd->lex->returning()->returning_list,
                                         NULL);
        }
        else
        {
          // UPDATE t1 SET a=a+1 RETURNING a INTO @a;
          // UPDATE t1 SET a=a+1 RETURNING a INTO spvar;
          DBUG_ASSERT(!lex->describe); // EXPLAIN - rejected earlier
          returning_result= m_returning_into;
          /*
            A statement like:
              UPDATE t1 SET a=a+1 RETURNING a INTO spvar; -- notice SP variable
            is written to the binary log with INTO NULL instead of
            'INTO spvar', as a slave has no such variable, see
            Item_returning_into_clause. A user variable (@a) is written as is.
          */
          /*
            The below call can fail e.g. in case of a mismatch between the
            number of columns (i.e. N!=M) in:
              UPDATE..RETURNING <N expressions> INTO <M targets>
          */
          if (returning_result->prepare(thd->lex->returning()->returning_list,
                                        NULL))
            return true;
        }
      }
    }
  }
  else
  {
    // RETURNING INTO is not supported for multi-table UPDATEs
    if (with_returning_into())
    {
      my_error(ER_NOT_SUPPORTED_YET, MYF(0),
               "multi-table UPDATE..RETURNING..INTO");
      return true;
    }
  }

  thd->get_stmt_da()->reset_current_row_for_warning(1);
  if (!multitable)
    res= update_single_table(thd);
  else
  {
    thd->abort_on_warning= !thd->lex->ignore && thd->is_strict_mode();
    res= Sql_cmd_dml::execute_inner(thd);
  }

  res|= thd->is_error();

  if (save_protocol)
  {
    delete thd->protocol;
    thd->protocol= save_protocol;
    save_protocol= nullptr;
  }
  if (unlikely(res))
  {
    if (multitable)
      result->abort_result_set();
  }
  else
  {
    if (thd->lex->describe || thd->lex->analyze_stmt)
    {
      bool extended= thd->lex->describe & DESCRIBE_EXTENDED;
      res= thd->lex->explain->send_explain(thd, extended);
    }
  }

  /*
    returning_result is valid only during an execution: it can point to
    a select_send or select_send_analyze instance created above.
  */
  returning_result= nullptr;

  if (result)
  {
    /* In single table case, this->updated set by update_single_table */
    if (res && multitable)
    {
      found= ((multi_update*)get_result())->num_found();
      updated= ((multi_update*)get_result())->num_updated();
    }

    res= false;
    delete result;
  }

  status_var_add(thd->status_var.rows_sent, thd->get_sent_row_count());
  return res;
}
