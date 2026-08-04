/*
   Copyright (c) 2000, 2016, Oracle and/or its affiliates.
   Copyright (c) 2010, 2022, MariaDB Corporation

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA
*/

/* Insert of records */

/*
  INSERT DELAYED

  Insert delayed is distinguished from a normal insert by lock_type ==
  TL_WRITE_DELAYED instead of TL_WRITE. It first tries to open a
  "delayed" table (delayed_get_table()), but falls back to
  open_and_lock_tables() on error and proceeds as normal insert then.

  Opening a "delayed" table means to find a delayed insert thread that
  has the table open already. If this fails, a new thread is created and
  waited for to open and lock the table.

  If accessing the thread succeeded, in
  Delayed_insert::get_local_table() the table of the thread is copied
  for local use. A copy is required because the normal insert logic
  works on a target table, but the other threads table object must not
  be used. The insert logic uses the record buffer to create a record.
  And the delayed insert thread uses the record buffer to pass the
  record to the table handler. So there must be different objects. Also
  the copied table is not included in the lock, so that the statement
  can proceed even if the real table cannot be accessed at this moment.

  Copying a table object is not a trivial operation. Besides the TABLE
  object there are the field pointer array, the field objects and the
  record buffer. After copying the field objects, their pointers into
  the record must be "moved" to point to the new record buffer.

  After this setup the normal insert logic is used. Only that for
  delayed inserts write_delayed() is called instead of write_record().
  It inserts the rows into a queue and signals the delayed insert thread
  instead of writing directly to the table.

  The delayed insert thread awakes from the signal. It locks the table,
  inserts the rows from the queue, unlocks the table, and waits for the
  next signal. It does normally live until a FLUSH TABLES or SHUTDOWN.

*/

#include "mariadb.h"                 /* NO_EMBEDDED_ACCESS_CHECKS */
#include "sql_list.h"
#include "sql_priv.h"
#include "sql_insert.h"
#include "sql_update.h"                         // compare_record
#include "sql_base.h"                           // close_thread_tables
#include "sql_cache.h"                          // query_cache_*
#include "key.h"                                // key_copy
#include "lock.h"                               // mysql_unlock_tables
#include "sp_head.h"
#include "sql_view.h"         // check_key_in_view, insert_view_fields
#include "sql_table.h"        // mysql_create_table_no_lock
#include "sql_trigger.h"
#include "sql_select.h"
#include "sql_show.h"
#include "slave.h"
#include "sql_parse.h"                          // end_active_trans
#include "rpl_mi.h"
#include "transaction.h"
#include "sql_audit.h"
#include "sql_derived.h"                        // mysql_handle_derived
#include "sql_prepare.h"
#include "debug_sync.h"                         // DEBUG_SYNC
#include "debug.h"                              // debug_crash_here
#include <my_bit.h>
#include "rpl_rli.h"
#include "scope.h"
#include "temporary_tables.h"                   // is_gtt_instance()

#ifdef WITH_WSREP
#include "wsrep_mysqld.h" /* wsrep_append_table_keys() */
#include "wsrep_trans_observer.h" /* wsrep_start_transction() */
#endif /* WITH_WSREP */

const LEX_CSTRING generated_for_hidden_create=
{ STRING_WITH_LEN(" /* generated to handle hidden create */") };


#ifndef EMBEDDED_LIBRARY
static bool delayed_get_table(THD *thd, MDL_ticket *grl_protection_ticket,
                              TABLE_LIST *table_list);
static int write_delayed(THD *thd, TABLE *table, enum_duplicates duplic,
                         LEX_STRING query, bool ignore, bool log_on);
static void end_delayed_insert(THD *thd);
pthread_handler_t handle_delayed_insert(void *arg);
static void unlink_blobs(TABLE *table);
#endif
static bool check_view_insertability(THD *thd, TABLE_LIST *view,
                                     List<Item> &fields);

/*
  Check that insert/update fields are from the same single table of a view.

  @param fields            The insert/update fields to be checked.
  @param values            The insert/update values to be checked, NULL if
  checking is not wanted.
  @param view              The view for insert.
  @param map     [in/out]  The insert table map.

  This function is called in 2 cases:
    1. to check insert fields. In this case *map will be set to 0.
       Insert fields are checked to be all from the same single underlying
       table of the given view. Otherwise the error is thrown. Found table
       map is returned in the map parameter.
    2. to check update fields of the ON DUPLICATE KEY UPDATE clause.
       In this case *map contains table_map found on the previous call of
       the function to check insert fields. Update fields are checked to be
       from the same table as the insert fields.

  @returns false if success.
*/

static bool check_view_single_update(List<Item> &fields, List<Item> *values,
                                     TABLE_LIST *view, table_map *map,
                                     bool insert)
{
  /* it is join view => we need to find the table for update */
  List_iterator_fast<Item> it(fields);
  Item *item;
  TABLE_LIST *tbl= 0;            // reset for call to check_single_table()
  table_map tables= 0;

  while ((item= it++))
    tables|= item->used_tables();

  /*
    Check that table is only one
    (we can not rely on check_single_table because it skips some
    types of tables)
  */
  if (my_count_bits(tables) > 1)
    goto error;

  if (values)
  {
    it.init(*values);
    while ((item= it++))
      tables|= item->view_used_tables(view);
  }

  /* Convert to real table bits */
  tables&= ~PSEUDO_TABLE_BITS;

  /* Check found map against provided map */
  if (*map)
  {
    if (tables != *map)
      goto error;
    return FALSE;
  }

  if (view->check_single_table(&tbl, tables, view) || tbl == 0)
    goto error;

  /* view->table should have been set in mysql_derived_merge_for_insert */
  DBUG_ASSERT(view->table);

  /*
    Use buffer for the insert values that was allocated for the merged view.
  */
  tbl->table->insert_values= view->table->insert_values;
  view->table= tbl->table;
  if (!tbl->single_table_updatable())
  {
    if (insert)
      my_error(ER_NON_INSERTABLE_TABLE, MYF(0), view->alias.str, "INSERT");
    else
      my_error(ER_NON_UPDATABLE_TABLE, MYF(0), view->alias.str, "UPDATE");
    return TRUE;
  }
  *map= tables;

  return FALSE;

error:
  my_error(ER_VIEW_MULTIUPDATE, MYF(0),
           view->view_db.str, view->view_name.str);
  return TRUE;
}


/*
  Check if insert fields are correct.

  @param thd            The current thread.
  @param table_list     The table we are inserting into (may be view)
  @param fields         The insert fields.
  @param values         The insert values.
  @param check_unique   If duplicate values should be rejected.
  @param fields_and_values_from_different_maps If 'values' are allowed to
  refer to other tables than those of 'fields'
  @param map            See check_view_single_update
  
  @returns 0 if success, -1 if error
*/

static int check_insert_fields(THD *thd, TABLE_LIST *table_list,
                               List<Item> &fields, List<Item> &values,
                               bool check_unique,
                               bool fields_and_values_from_different_maps,
                               table_map *map)
{
  TABLE *table= table_list->table;
  DBUG_ENTER("check_insert_fields");

  if (!table_list->single_table_updatable())
  {
    my_error(ER_NON_INSERTABLE_TABLE, MYF(0), table_list->alias.str, "INSERT");
    DBUG_RETURN(-1);
  }

  if (fields.elements == 0 && values.elements != 0)
  {
    if (!table)
    {
      my_error(ER_VIEW_NO_INSERT_FIELD_LIST, MYF(0),
               table_list->view_db.str, table_list->view_name.str);
      DBUG_RETURN(-1);
    }
    if (values.elements != table->s->visible_fields)
    {
      thd->get_stmt_da()->reset_current_row_for_warning(1);
      my_error(ER_WRONG_VALUE_COUNT_ON_ROW, MYF(0), 1L);
      DBUG_RETURN(-1);
    }
#ifndef NO_EMBEDDED_ACCESS_CHECKS
    Field_iterator_table_ref field_it;
    field_it.set(table_list);
    if (check_grant_all_columns(thd, INSERT_ACL, &field_it))
      DBUG_RETURN(-1);
#endif
    /*
      No fields are provided so all fields must be provided in the values.
      Thus we set all bits in the write set.
    */
    bitmap_set_all(table->write_set);
  }
  else
  {						// Part field list
    SELECT_LEX *select_lex= thd->lex->first_select_lex();
    Name_resolution_context *context= &select_lex->context;
    Name_resolution_context_state ctx_state;
    int res;

    if (fields.elements != values.elements)
    {
      thd->get_stmt_da()->reset_current_row_for_warning(1);
      my_error(ER_WRONG_VALUE_COUNT_ON_ROW, MYF(0), 1L);
      DBUG_RETURN(-1);
    }

    thd->dup_field= 0;
    select_lex->no_wrap_view_item= TRUE;

    /* Save the state of the current name resolution context. */
    ctx_state.save_state(context, table_list);

    /*
      Perform name resolution only in the first table - 'table_list',
      which is the table that is inserted into.
    */
    table_list->next_local= 0;
    context->resolve_in_table_list_only(table_list);
    /* 'Unfix' fields to allow correct marking by the setup_fields function. */
    if (table_list->is_view())
      unfix_fields(fields);

    res= setup_fields(thd, Ref_ptr_array(),
                      fields, MARK_COLUMNS_WRITE, 0, NULL, 0,
                      THD_WHERE::INSERT_LIST);

    /* Restore the current context. */
    ctx_state.restore_state(context, table_list);
    thd->lex->first_select_lex()->no_wrap_view_item= FALSE;

    if (res)
      DBUG_RETURN(-1);

    if (table_list->is_view() && table_list->is_merged_derived())
    {
      if (check_view_single_update(fields,
                                   fields_and_values_from_different_maps ?
                                   (List<Item>*) 0 : &values,
                                   table_list, map, true))
        DBUG_RETURN(-1);
      table= table_list->table;
    }

    if (check_unique && thd->dup_field)
    {
      my_error(ER_FIELD_SPECIFIED_TWICE, MYF(0),
               thd->dup_field->field_name.str);
      DBUG_RETURN(-1);
    }
  }
  // For the values we need select_priv
#ifndef NO_EMBEDDED_ACCESS_CHECKS
  table->grant.want_privilege= (SELECT_ACL & ~table->grant.privilege);
#endif

  if (check_key_in_view(thd, table_list) ||
      (table_list->view &&
       check_view_insertability(thd, table_list, fields)))
  {
    my_error(ER_NON_INSERTABLE_TABLE, MYF(0), table_list->alias.str, "INSERT");
    DBUG_RETURN(-1);
  }

  DBUG_RETURN(0);
}

static bool has_no_default_value(THD *thd, Field *field, TABLE_LIST *table_list)
{
  if ((field->flags & (NO_DEFAULT_VALUE_FLAG | VERS_ROW_START | VERS_ROW_END))
       == NO_DEFAULT_VALUE_FLAG && field->real_type() != MYSQL_TYPE_ENUM)
  {
    bool view= false;
    if (table_list)
    {
      table_list= table_list->top_table();
      view= table_list->view != NULL;
    }
    if (view)
    {
      push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_NO_DEFAULT_FOR_VIEW_FIELD,
                          ER_THD(thd, ER_NO_DEFAULT_FOR_VIEW_FIELD),
                          table_list->view_db.str, table_list->view_name.str);
    }
    else
    {
      push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_NO_DEFAULT_FOR_FIELD,
                          ER_THD(thd, ER_NO_DEFAULT_FOR_FIELD),
                          field->field_name.str);
    }
    return thd->really_abort_on_warning();
  }
  return false;
}


/**
  Check if update fields are correct.

  @param thd                  The current thread.
  @param insert_table_list    The table we are inserting into (may be view)
  @param update_fields        The update fields.
  @param update_values        The update values.
  @param fields_and_values_from_different_maps If 'update_values' are allowed to
  refer to other tables than those of 'update_fields'
  @param map                  See check_view_single_update

  @note
  If the update fields include an autoinc field, set the
  table->next_number_field_updated flag.

  @returns 0 if success, -1 if error
*/

static int check_update_fields(THD *thd, TABLE_LIST *insert_table_list,
                               List<Item> &update_fields,
                               List<Item> &update_values,
                               bool fields_and_values_from_different_maps,
                               table_map *map)
{
  TABLE *table= insert_table_list->table;
  my_bool UNINIT_VAR(autoinc_mark);

  table->next_number_field_updated= FALSE;

  if (table->found_next_number_field)
  {
    /*
      Unmark the auto_increment field so that we can check if this is modified
      by update_fields
    */
    autoinc_mark= bitmap_test_and_clear(table->write_set,
                                        table->found_next_number_field->
                                        field_index);
  }

  /* Check the fields we are going to modify */
  {
    SCOPE_VALUE(thd->lex->sql_command, SQLCOM_UPDATE);
    SCOPE_VALUE(table->grant.want_privilege,
                UPDATE_ACL & ~table->grant.privilege);

    if (setup_fields(thd, Ref_ptr_array(),
                     update_fields, MARK_COLUMNS_WRITE, 0, NULL, 0,
                     THD_WHERE::UPDATE_CLAUSE))
      return -1;
  }

  if (insert_table_list->is_view() &&
      insert_table_list->is_merged_derived() &&
      check_view_single_update(update_fields,
                               fields_and_values_from_different_maps ?
                               (List<Item>*) 0 : &update_values,
                               insert_table_list, map, false))
    return -1;

  if (table->default_field)
    table->mark_default_fields_for_write(FALSE);

  if (table->found_next_number_field)
  {
    if (bitmap_is_set(table->write_set,
                      table->found_next_number_field->field_index))
      table->next_number_field_updated= TRUE;

    if (autoinc_mark)
      bitmap_set_bit(table->write_set,
                     table->found_next_number_field->field_index);
  }

  return 0;
}

/**
  Upgrade table-level lock of INSERT statement to TL_WRITE if
  a more concurrent lock is infeasible for some reason. This is
  necessary for engines without internal locking support (MyISAM).
  An engine with internal locking implementation might later
  downgrade the lock in handler::store_lock() method.
*/

static
void upgrade_lock_type(THD *thd, thr_lock_type *lock_type,
                       enum_duplicates duplic)
{
  if (duplic == DUP_UPDATE ||
      (duplic == DUP_REPLACE && *lock_type == TL_WRITE_CONCURRENT_INSERT))
  {
    *lock_type= TL_WRITE_DEFAULT;
    return;
  }

  if (*lock_type == TL_WRITE_DELAYED)
  {
    /*
      We do not use delayed threads if:
      - we're running in the safe mode or skip-new mode -- the
        feature is disabled in these modes
      - we're executing this statement on a replication slave --
        we need to ensure serial execution of queries on the
        slave
      - it is INSERT .. ON DUPLICATE KEY UPDATE - in this case the
        insert cannot be concurrent
      - this statement is directly or indirectly invoked from
        a stored function or trigger (under pre-locking) - to
        avoid deadlocks, since INSERT DELAYED involves a lock
        upgrade (TL_WRITE_DELAYED -> TL_WRITE) which we should not
        attempt while keeping other table level locks.
      - this statement itself may require pre-locking.
        We should upgrade the lock even though in most cases
        delayed functionality may work. Unfortunately, we can't
        easily identify whether the subject table is not used in
        the statement indirectly via a stored function or trigger:
        if it is used, that will lead to a deadlock between the
        client connection and the delayed thread.
      - client explicitly ask to retrieve unitary changes
    */
    if (specialflag & (SPECIAL_NO_NEW_FUNC | SPECIAL_SAFE_MODE) ||
        thd->variables.max_insert_delayed_threads == 0 ||
        thd->locked_tables_mode > LTM_LOCK_TABLES ||
        thd->lex->uses_stored_routines() /*||
        thd->lex->describe*/)
    {
      *lock_type= TL_WRITE;
      return;
    }

    /* client explicitly asked to retrieved each affected rows and insert ids */
    if (thd->need_report_unit_results())
    {
      *lock_type= TL_WRITE;
      return;
    }

    if (thd->slave_thread)
    {
      /* Try concurrent insert */
      *lock_type= (duplic == DUP_UPDATE || duplic == DUP_REPLACE) ?
                  TL_WRITE : TL_WRITE_CONCURRENT_INSERT;
      return;
    }

    bool log_on= thd->binlog_ready_no_wsrep();
    if (log_on &&
        (thd->wsrep_binlog_format(global_system_variables.binlog_format) ==
         BINLOG_FORMAT_STMT))
    {
      /*
        Statement-based binary logging does not work in this case, because:
        a) two concurrent statements may have their rows intermixed in the
        queue, leading to autoincrement replication problems on slave (because
        the values generated used for one statement don't depend only on the
        value generated for the first row of this statement, so are not
        replicable)
        b) if first row of the statement has an error the full statement is
        not binlogged, while next rows of the statement may be inserted.
        c) if first row succeeds, statement is binlogged immediately with a
        zero error code (i.e. "no error"), if then second row fails, query
        will fail on slave too and slave will stop (wrongly believing that the
        master got no error).
        So we fallback to non-delayed INSERT.
        Note that to be fully correct, we should test the "binlog format which
        the delayed thread is going to use for this row". But in the common case
        where the global binlog format is not changed and the session binlog
        format may be changed, that is equal to the global binlog format.
        We test it without mutex for speed reasons (condition rarely true), and
        in the common case (global not changed) it is as good as without mutex;
        if global value is changed, anyway there is uncertainty as the delayed
        thread may be old and use the before-the-change value.
      */
      *lock_type= TL_WRITE;
    }
  }
}


/*
  Check if INSERT DELAYED has to be done as a normal insert because the
  statement uses a temporary table (local or GTT) or a view

  The delayed insert thread can't see the temporary tables of the
  connection. With statement based logging, it logs the query, which a
  replica can't run with the same data if the query reads a GTT.

  Called before the tables are opened, where local temporary tables
  and existing GTT instances are pre-opened by mysql_execute_command(),
  and by PREPARE after the tables are opened. A GTT definition without
  an instance and a view that are not opened are found with
  ha_table_exists().

  @param tables  All tables of the statement, linked with next_global

  @return true   Use a normal insert
  @return false  INSERT DELAYED can be used
*/

bool delayed_needs_normal_insert(THD *thd, TABLE_LIST *tables)
{
  for (TABLE_LIST *tl= tables; tl; tl= tl->next_global)
  {
    Table_type type;

    if (tl->view)
      return true;
    if (tl->table)
    {
      TABLE_SHARE *share= tl->table->s;
      /*
        A local temporary table, a GTT instance or a GTT definition.
        INFORMATION_SCHEMA and derived tables are also temporary tables
        and are allowed.
      */
      if (share->tmp_table == NON_TRANSACTIONAL_TMP_TABLE ||
          share->tmp_table == TRANSACTIONAL_TMP_TABLE || share->is_gtt())
        return true;
      continue;
    }
    /*
      Derived and INFORMATION_SCHEMA tables can't be a GTT or a view.
      This only avoids pointless calls to ha_table_exists().
    */
    if (tl->derived || tl->schema_table)
      continue;
    /*
      db.str is not set for a table name without a database in a
      statement with a WITH clause when there is no current database.
      The name may be a CTE, which is resolved later, see
      add_table_to_list() and MDEV-18460.
    */
    if (!tl->db.str)
      continue;
    type= ha_table_exists(thd, &tl->db, &tl->table_name);
    if (type == TABLE_TYPE_GLOBAL_TEMPORARY || type == TABLE_TYPE_VIEW)
      return true;
  }
  return false;
}


#ifndef EMBEDDED_LIBRARY
/*
  True if an opened table in the list is a GTT instance

  Only a GTT instance can appear here after delayed_needs_normal_insert()
  returned false: another connection replaced a table with a GTT. Other
  temporary tables, like INFORMATION_SCHEMA tables, are allowed.
*/

static bool uses_gtt_instance(TABLE_LIST *tables)
{
  for (TABLE_LIST *tl= tables; tl; tl= tl->next_global)
  {
    if (is_gtt_instance(tl))
      return true;
  }
  return false;
}
#endif /* EMBEDDED_LIBRARY */


/**
  Find or create a delayed insert thread for the first table in
  the table list, then open and lock the remaining tables.
  If a table can not be used with insert delayed, upgrade the lock
  and open and lock all tables using the standard mechanism.

  @param thd         thread context
  @param table_list  list of "descriptors" for tables referenced
                     directly in statement SQL text.
                     The first element in the list corresponds to
                     the destination table for inserts, remaining
                     tables, if any, are usually tables referenced
                     by sub-queries in the right part of the
                     INSERT.

  @return Status of the operation. In case of success 'table'
  member of every table_list element points to an instance of
  class TABLE.

  @sa open_and_lock_tables for more information about MySQL table
  level locking
*/

static
bool open_and_lock_for_insert_delayed(THD *thd, TABLE_LIST *table_list)
{
#ifndef EMBEDDED_LIBRARY
  bool error= FALSE;
#endif
  DBUG_ENTER("open_and_lock_for_insert_delayed");

#ifndef EMBEDDED_LIBRARY
  /* INSERT DELAYED is not allowed in a read only transaction. */
  if (thd->tx_read_only)
  {
    my_error(ER_CANT_EXECUTE_IN_READ_ONLY_TRANSACTION, MYF(0));
    DBUG_RETURN(true);
  }

  if (delayed_needs_normal_insert(thd, table_list))
    goto normal_insert;

  /*
    In order for the deadlock detector to be able to find any deadlocks
    caused by the handler thread waiting for GRL or this table, we acquire
    protection against GRL (global IX metadata lock) and metadata lock on
    table to being inserted into inside the connection thread.
    If this goes ok, the tickets are cloned and added to the list of granted
    locks held by the handler thread.
  */
  if (thd->has_read_only_protection())
    DBUG_RETURN(TRUE);

  MDL_ticket *protection_ticket;
  if (!(protection_ticket= thd->mdl_context.MDL_ACQUIRE_LOCK(
          MDL_key::BACKUP, "", "",
          MDL_BACKUP_DML, MDL_STATEMENT,
          thd->variables.lock_wait_timeout)))
    DBUG_RETURN(TRUE);

  if (thd->mdl_context.acquire_lock(&table_list->mdl_request,
                                    thd->variables.lock_wait_timeout))
  {
    /*
      If a lock can't be acquired, it makes no sense to try normal insert.
      Therefore we just abort the statement.
    */
    DBUG_RETURN(TRUE);
  }

  if (delayed_get_table(thd, protection_ticket, table_list))
    error= TRUE;
  else if (table_list->table)
  {
    /*
      Open tables used for sub-selects or in stored functions, will also
      cache these functions.
    */
    if (table_list->next_global &&
        open_and_lock_tables(thd, table_list->next_global, TRUE,
                             MYSQL_OPEN_IGNORE_ENGINE_STATS))
    {
      end_delayed_insert(thd);
      error= TRUE;
    }
    else if (uses_gtt_instance(table_list->next_global))
    {
      /*
        Another connection replaced a table with a GTT after
        delayed_needs_normal_insert() was called
      */
      my_error(ER_TABLE_DEF_CHANGED, MYF(0));
      end_delayed_insert(thd);
      error= TRUE;
    }
    else
    {
      /*
        First table was not processed by open_and_lock_tables(),
        we need to set updatability flag "by hand".
      */
      if (!table_list->derived && !table_list->view)
        table_list->updatable= 1;  // usual table
    }
  }

  /*
    We can't release protection against GRL and metadata lock on the table
    being inserted into here. These locks might be required, for example,
    because this INSERT DELAYED calls functions which may try to update
    this or another tables (updating the same table is of course illegal,
    but such an attempt can be discovered only later during statement
    execution).
  */

  /*
    Reset the ticket in case we end up having to use normal insert and
    therefore will reopen the table and reacquire the metadata lock.
  */
  table_list->mdl_request.ticket= NULL;

  if (error || table_list->table)
    DBUG_RETURN(error);

normal_insert:
#endif
  /*
    * This is embedded library and we don't have auxiliary
    threads OR
    * a lock upgrade was requested inside delayed_get_table
      because
      - there are too many delayed insert threads OR
      - the table has triggers OR
    * the statement uses a temporary table or a view, see
      delayed_needs_normal_insert().
    Use a normal insert.
  */
  table_list->lock_type= TL_WRITE;
  DBUG_RETURN(open_and_lock_tables(thd, table_list, TRUE, 0));
}


/**
  Create a new query string for removing DELAYED keyword for
  multi INSERT DELAYED statement.

  @param[in] thd                 Thread handler
  @param[in] buf                 Query string

  @return
             0           ok
             1           error
*/
static int
create_insert_stmt_from_insert_delayed(THD *thd, String *buf)
{
  /* Make a copy of thd->query() and then remove the "DELAYED" keyword */
  if (buf->append(thd->query(), thd->query_length()) ||
      buf->replace(thd->lex->keyword_delayed_begin_offset,
                   thd->lex->keyword_delayed_end_offset -
                   thd->lex->keyword_delayed_begin_offset, NULL, 0))
    return 1;
  return 0;
}


static void save_insert_query_plan(THD* thd, TABLE_LIST *table_list)
{
  Explain_insert* explain= new (thd->mem_root) Explain_insert(thd->mem_root);
  explain->table_name.append(table_list->table->alias);

  thd->lex->explain->add_insert_plan(explain);
  
  /* Save subquery children */
  for (SELECT_LEX_UNIT *unit= thd->lex->first_select_lex()->first_inner_unit();
       unit;
       unit= unit->next_unit())
  {
    if (unit->explainable())
      explain->add_child(unit->first_select()->select_number);
  }
}


Field **TABLE::field_to_fill()
{
  return triggers && triggers->nullable_fields() ? triggers->nullable_fields() : field;
}

int prepare_for_replace(TABLE *table, enum_duplicates handle_duplicates,
                        bool ignore)
{
  bool create_lookup_handler= handle_duplicates != DUP_ERROR;
  if (ignore || handle_duplicates != DUP_ERROR)
  {
    create_lookup_handler= true;
    table->file->extra(HA_EXTRA_IGNORE_DUP_KEY);
    if (table->file->ha_table_flags() & HA_DUPLICATE_POS)
    {
      if (table->file->ha_rnd_init_with_error(false))
        return 1;
    }
  }
  return table->file->prepare_for_modify(true, create_lookup_handler);
}

int finalize_replace(TABLE *table, enum_duplicates handle_duplicates,
                      bool ignore)
{
  return table->file->inited ? table->file->ha_rnd_end() : 0;
}


/**
  INSERT statement implementation

  SYNOPSIS
  mysql_insert()
  result    NULL if the insert is not outputing results
            via 'RETURNING' clause.

  @note Like implementations of other DDL/DML in MySQL, this function
  relies on the caller to close the thread tables. This is done in the
  end of dispatch_command().
*/
bool mysql_insert(THD *thd, TABLE_LIST *table_list,
                  List<Item> &fields, List<List_item> &values_list,
                  List<Item> &update_fields, List<Item> &update_values,
                  enum_duplicates duplic, bool ignore, select_result *result)
{
  bool retval= true;
  int error, res;
  bool transactional_table, joins_freed= FALSE;
  bool changed;
  const bool was_insert_delayed= (table_list->lock_type ==  TL_WRITE_DELAYED);
  bool using_bulk_insert= 0;
  uint value_count;
  /* counter of iteration in bulk PS operation*/
  ulonglong iteration= 0;
  ulonglong last_affected_rows= 0;
  ulonglong id;
  COPY_INFO info;
  TABLE *table= 0;
  List_iterator_fast<List_item> its(values_list);
  List_item *values;
  Name_resolution_context *context;
  Name_resolution_context_state ctx_state;
  SELECT_LEX *returning= thd->lex->has_returning() ? thd->lex->returning() : 0;
  unsigned char *readbuff= NULL;
  Running_stmt_guard guard(thd, active_dml_stmt::INSERTING_STMT);

  List<List_item> insert_values_cache;
  bool cache_insert_values= FALSE;

#ifndef EMBEDDED_LIBRARY
  /*
    The delayed insert thread finds the first row of a statement by its
    query string, see Delayed_insert::handle_inserts(). An empty string
    is used if the statement has no query, for example a statement
    generated inside the server.
  */
  char *query= thd->query() ? thd->query() : (char*) "";
  /*
    log_on is about delayed inserts only.
    By default, both logs are enabled (this won't cause problems if the server
    runs without --log-bin).
  */
  bool log_on= thd->binlog_ready();
#endif
  thr_lock_type lock_type;
  Item *unused_conds= 0;
  DBUG_ENTER("mysql_insert");

  bzero((char*) &info,sizeof(info));
  create_explain_query(thd->lex, thd->mem_root);
  /*
    Upgrade lock type if the requested lock is incompatible with
    the current connection mode or table operation.
  */
  upgrade_lock_type(thd, &table_list->lock_type, duplic);

  /*
    We can't write-delayed into a table locked with LOCK TABLES:
    this will lead to a deadlock, since the delayed thread will
    never be able to get a lock on the table.
  */
  if (table_list->lock_type == TL_WRITE_DELAYED && thd->locked_tables_mode &&
      find_locked_table(thd->open_tables, table_list->db.str,
                        table_list->table_name.str))
  {
    my_error(ER_DELAYED_INSERT_TABLE_LOCKED, MYF(0),
             table_list->table_name.str);
    DBUG_RETURN(TRUE);
  }

  if (table_list->lock_type == TL_WRITE_DELAYED)
  {
    if (open_and_lock_for_insert_delayed(thd, table_list))
      DBUG_RETURN(TRUE);
  }
  else
  {
    if (open_and_lock_tables(thd, table_list, TRUE, 0))
      DBUG_RETURN(TRUE);
  }

  THD_STAGE_INFO(thd, stage_init_update);
  lock_type= table_list->lock_type;
  thd->lex->used_tables=0;
  values= its++;
  if (bulk_parameters_set(thd))
    DBUG_RETURN(TRUE);
  value_count= values->elements;

  Write_record write;

  if ((res= mysql_prepare_insert(thd, table_list, fields, values,
                                 update_fields, update_values, duplic, ignore,
                                 &unused_conds, FALSE, &cache_insert_values)))
  {
    retval= thd->is_error();
    if (res < 0)
    {
      /*
        Insert should be ignored but we have to log the query in statement
        format in the binary log
      */
      if (thd->binlog_current_query_unfiltered())
        retval= 1;
    }
    goto abort;
  }
  /* mysql_prepare_insert sets table_list->table if it was not set */
  table= table_list->table;

  /* Prepares LEX::returning_list if it is not empty */
  if (returning)
  {
    result->prepare(thd->lex->returning()->returning_list, NULL);
    if (thd->is_bulk_op() && !bulk_execution_per_row(thd))
    {
      /*
        It is RETURNING which needs network buffer to write result set and
        it is array binding which needs a network buffer to read parameters
        (unless they are read by Prepared_statement::execute_bulk_loop()).
        So we allocate yet another network buffer.
        The old buffer will be freed at the end of operation.
      */
      DBUG_ASSERT(thd->protocol == &thd->protocol_binary);
      readbuff= thd->net.buff; // old buffer
      if (net_allocate_new_packet(&thd->net, thd, MYF(MY_THREAD_SPECIFIC)))
      {
        readbuff= NULL; // failure, net_allocate_new_packet keeps old buffer
        goto abort;
      }
    }
  }

  context= &thd->lex->first_select_lex()->context;
  /*
    These three asserts test the hypothesis that the resetting of the name
    resolution context below is not necessary at all since the list of local
    tables for INSERT always consists of one table.
  */
  DBUG_ASSERT(!table_list->next_local);
  DBUG_ASSERT(!context->table_list->next_local);
  DBUG_ASSERT(!context->first_name_resolution_table->next_name_resolution_table);

  /* Save the state of the current name resolution context. */
  ctx_state.save_state(context, table_list);

  /*
    Perform name resolution only in the first table - 'table_list',
    which is the table that is inserted into.
  */
  table_list->next_local= 0;
  context->resolve_in_table_list_only(table_list);
  switch_to_nullable_trigger_fields(*values, table);

  /*
    Check assignability for the leftmost () in VALUES:
      INSERT INTO t1 (a,b) VALUES (1,2), (3,4);
    This checks if the values (1,2) can be assigned to fields (a,b).
    The further values, e.g. (3,4) are not checked - they will be
    checked during the execution time (when processing actual rows).
    This is to preserve the "insert until the very first error"-style
    behaviour for non-transactional tables.
  */
  if (values->elements &&
      table_list->table->check_assignability_opt_fields(fields, *values,
                                                        ignore))
    goto abort;

  while ((values= its++))
  {
    thd->get_stmt_da()->inc_current_row_for_warning();
    if (values->elements != value_count)
    {
      my_error(ER_WRONG_VALUE_COUNT_ON_ROW, MYF(0),
               thd->get_stmt_da()->current_row_for_warning());
      goto abort;
    }
    if (setup_fields(thd, Ref_ptr_array(),
                     *values, MARK_COLUMNS_READ, 0, NULL, 0))
      goto abort;
    switch_to_nullable_trigger_fields(*values, table);
  }
  its.rewind ();
  thd->get_stmt_da()->reset_current_row_for_warning(0);

  /* Restore the current context. */
  ctx_state.restore_state(context, table_list);
  
  if (thd->lex->unit.first_select()->optimize_unflattened_subqueries(false))
  {
    goto abort;
  }
  save_insert_query_plan(thd, table_list);
  if (thd->lex->describe)
  {
    bool extended= thd->lex->describe & DESCRIBE_EXTENDED;
    retval= thd->lex->explain->send_explain(thd, extended);
    goto abort;
  }

  /*
    Fill in the given fields and dump it to the table file
  */
  info.ignore= ignore;
  info.handle_duplicates=duplic;
  info.update_fields= &update_fields;
  info.update_values= &update_values;
  info.view= (table_list->view ? table_list : 0);
  info.table_list= table_list;

  /*
    Count warnings for all inserts.
    For single line insert, generate an error if try to set a NOT NULL field
    to NULL.
  */
  thd->count_cuted_fields= (values_list.elements == 1 && !ignore)
                           ? CHECK_FIELD_ERROR_FOR_NULL : CHECK_FIELD_WARN;
  thd->cuted_fields = 0L;
  table->next_number_field=table->found_next_number_field;

#ifdef HAVE_REPLICATION
  if (thd->rgi_slave &&
      (info.handle_duplicates == DUP_UPDATE) &&
      (table->next_number_field != NULL) &&
      rpl_master_has_bug(thd->rgi_slave->rli, RPL_BUG_MYSQL_24432,
                         TRUE, NULL, NULL))
    goto abort;
#endif

  error=0;
  if (duplic == DUP_REPLACE &&
      (!table->triggers || !table->triggers->has_delete_triggers()))
    table->file->extra(HA_EXTRA_WRITE_CAN_REPLACE);
  if (duplic == DUP_UPDATE)
    table->file->extra(HA_EXTRA_INSERT_WITH_UPDATE);

  thd->abort_on_warning= !ignore && thd->is_strict_mode();

  table->reset_default_fields();
  table->prepare_triggers_for_insert_stmt_or_event();
  table->mark_columns_needed_for_insert();

  /*
    let's *try* to start bulk inserts. It won't necessary
    start them as values_list.elements should be greater than
    some - handler dependent - threshold.
    We should not start bulk inserts if this statement uses
    functions or invokes triggers since they may access
    to the same table and therefore should not see its
    inconsistent state created by this optimization.
    So we call start_bulk_insert to perform necessary checks on
    values_list.elements, and - if nothing else - to initialize
    the code to make the call of end_bulk_insert() below safe.
  */
#ifndef EMBEDDED_LIBRARY
  if (lock_type != TL_WRITE_DELAYED)
#endif /* EMBEDDED_LIBRARY */
  {
    if (prepare_for_replace(table, info.handle_duplicates, info.ignore))
      goto abort;
    
    /**
      This is a simple check for the case when the table has a trigger
      that reads from it, or when the statement invokes a stored function
      that reads from the table being inserted to.
      Engines can't handle a bulk insert in parallel with a read form the
      same table in the same connection.
    */
    if (thd->locked_tables_mode <= LTM_LOCK_TABLES &&
        !table->s->long_unique_table && values_list.elements > 1)
    {
      using_bulk_insert= 1;
      table->file->ha_start_bulk_insert(values_list.elements);
    }
    else
      table->file->ha_reset_copy_info();
  }

  if (fields.elements || !value_count || table_list->view != 0)
  {
    if (table->field != table->field_to_fill())
    {
      /* BEFORE INSERT triggers exist, the check will be done later, per row */
    }
    else if (check_that_all_fields_are_given_values(thd, table, table_list))
    {
      error= 1;
      goto values_loop_end;
    }
  }

  if (table_list->prepare_where(thd, 0, TRUE) ||
      table_list->prepare_check_option(thd))
    error= 1;

  switch_to_nullable_trigger_fields(fields, table);
  switch_to_nullable_trigger_fields(update_fields, table);
  switch_to_nullable_trigger_fields(update_values, table);

  if (fields.elements || !value_count)
  {
    /*
      There are possibly some default values:
      INSERT INTO t1 (fields) VALUES ...
      INSERT INTO t1 VALUES ()
    */
    if (table->validate_default_values_of_unset_fields(thd))
    {
      error= 1;
      goto values_loop_end;
    }
  }
  /*
    If statement returns result set, we need to send the result set metadata
    to the client so that it knows that it has to expect an EOF or ERROR.
    At this point we have all the required information to send the result set
    metadata.
    In non-optimized array binding execution
    thd->get_stmt_da()->is_set() means it is not the first iteration, and
    metadata was already sent.
  */
  if (returning &&
      !(bulk_execution_per_row(thd) && thd->get_stmt_da()->is_set()) &&
      result->send_result_set_metadata(thd->lex->returning()->returning_list,
                                       Protocol::SEND_NUM_ROWS |
                                       Protocol::SEND_EOF))
    goto values_loop_end;

  THD_STAGE_INFO(thd, stage_update);


  new (&write) Write_record(thd, table, &info, result);

  if  (duplic == DUP_UPDATE)
  {
    restore_record(table,s->default_values);	// Get empty record
    thd->reconsider_logging_format_for_iodup(table);
  }
  fix_rownum_pointers(thd, thd->lex->current_select, &info.accepted_rows);
  if (returning)
    fix_rownum_pointers(thd, thd->lex->returning(), &info.accepted_rows);

  if (cache_insert_values)
  {
    insert_values_cache.empty();
    while ((values= its++))
    {
      List<Item> *caches= new (thd->mem_root) List_item;
      List_iterator_fast<Item> iv(*values);
      Item *item;
      if (caches == 0)
      {
        error= 1;
        goto values_loop_end;
      }
      caches->empty();
      while((item= iv++))
      {
        Item_cache *cache= item->get_cache(thd);
        if (!cache)
        {
          error= 1;
          goto values_loop_end;
        }
        cache->setup(thd, item);
        caches->push_back(cache);
      }
      insert_values_cache.push_back(caches);
    }
    its.rewind();
  }

  do
  {
    List_iterator_fast<List_item> itc(insert_values_cache);
    List_iterator_fast<List_item> *itr;

    DBUG_PRINT("info", ("iteration %llu", iteration));
    if (iteration && bulk_parameters_set(thd))
    {
      error= 1;
      goto values_loop_end;
    }

    if (cache_insert_values)
    {
      List_item *caches;
      while ((caches= itc++))
      {
        List_iterator_fast<Item> ic(*caches);
        Item_cache *cache;
        while((cache= (Item_cache*) ic++))
        {
          cache->cache_value();
        }
      }
      itc.rewind();
      itr= &itc;
    }
    else
      itr= &its;
    while ((values= (*itr)++))
    {
      bool trg_skip_row= false;

      thd->get_stmt_da()->inc_current_row_for_warning();
      if (fields.elements || !value_count)
      {
        /*
          There are possibly some default values:
          INSERT INTO t1 (fields) VALUES ...
          INSERT INTO t1 VALUES ()
        */
        restore_default_record_for_insert(table);
        table->reset_default_fields();

        if (unlikely(fill_record_n_invoke_before_triggers(thd, table, fields,
                                                          *values, 0,
                                                          TRG_EVENT_INSERT,
                                                          &trg_skip_row)))
        {
          if (values_list.elements != 1 && ! thd->is_error())
          {
            info.records++;
            continue;
          }
          /*
            TODO: set thd->abort_on_warning if values_list.elements == 1
	    and check that all items return warning in case of problem with
	    storing field.
          */
	  error=1;
	  break;
        }
      }
      else
      {
        /*
          No field list, all fields are set explicitly:
          INSERT INTO t1 VALUES (values)
        */
        if (thd->lex->used_tables || // Column used in values()
            table->s->visible_fields != table->s->fields)
          restore_default_record_for_insert(table);
        else
        {
          TABLE_SHARE *share= table->s;

          /*
            Fix delete marker. No need to restore rest of record since it will
            be overwritten by fill_record() anyway (and fill_record() does not
            use default values in this case).
          */
          table->record[0][0]= share->default_values[0];

          /* Fix undefined null_bits. */
          if (share->null_bytes > 1 && share->last_null_bit_pos)
          {
            table->record[0][share->null_bytes - 1]=
              share->default_values[share->null_bytes - 1];
          }
        }
        table->reset_default_fields();

        if (unlikely(fill_record_n_invoke_before_triggers(thd, table,
                                                          table->
                                                          field_to_fill(),
                                                          *values, 0,
                                                          TRG_EVENT_INSERT,
                                                          &trg_skip_row)))
        {
          if (values_list.elements != 1 && ! thd->is_error())
	  {
	    info.records++;
	    continue;
	  }
	  error=1;
	  break;
        }
      }

      if (trg_skip_row)
        continue;

      if ((res= table_list->view_check_option(thd, ignore)) == VIEW_CHECK_SKIP)
        continue;
      else if (res == VIEW_CHECK_ERROR)
      {
        error= 1;
        break;
      }

#ifndef EMBEDDED_LIBRARY
      if (lock_type == TL_WRITE_DELAYED)
      {
        LEX_STRING const st_query = { query, thd->query_length() };
        DEBUG_SYNC(thd, "before_write_delayed");
        error=write_delayed(thd, table, duplic, st_query, ignore, log_on);
        DEBUG_SYNC(thd, "after_write_delayed");
        query=0;
      }
      else
#endif
        error= write.write_record();
      if (unlikely(error))
        break;
      info.accepted_rows++;
    }
    itr->rewind();
    iteration++;

    /*
      Save affected rows and insert id when collecting using results
    */
    ulonglong new_affected_rows= info.copied + info.deleted +
            ((thd->client_capabilities & CLIENT_FOUND_ROWS) ?
            info.touched : info.updated);
    thd->collect_unit_results(
            table->file->insert_id_for_cur_row,
            new_affected_rows - last_affected_rows);
    last_affected_rows = new_affected_rows;
  } while (bulk_parameters_iterations(thd));

values_loop_end:
  free_underlaid_joins(thd, thd->lex->first_select_lex());
  joins_freed= TRUE;

  /*
    Now all rows are inserted. Time to update logs and sends response to
    user
  */
#ifndef EMBEDDED_LIBRARY
  if (unlikely(lock_type == TL_WRITE_DELAYED))
  {
    if (likely(!error))
    {
      info.copied=values_list.elements;
      end_delayed_insert(thd);
    }
  }
  else
#endif
  {
    /*
      Do not do this release if this is a delayed insert, it would steal
      auto_inc values from the delayed_insert thread as they share TABLE.
    */
    table->file->ha_release_auto_increment();
    if (using_bulk_insert)
    {
      /*
        if my_error() wasn't called yet on some specific row, end_bulk_insert()
        can still do it, but the error shouldn't be for any specific row number
      */
      if (!error)
        thd->get_stmt_da()->reset_current_row_for_warning(0);
      if (unlikely(table->file->ha_end_bulk_insert()) && !error)
      {
        table->file->print_error(my_errno,MYF(0));
        error=1;
      }
    }
    /* Get better status from handler if handler supports it */
    if (table->file->copy_info.records)
    {
      DBUG_ASSERT(info.copied >= table->file->copy_info.copied);
      info.touched= table->file->copy_info.touched;
      info.copied=  table->file->copy_info.copied;
      info.deleted= table->file->copy_info.deleted;
      info.updated= table->file->copy_info.updated;
    }
    if (duplic != DUP_ERROR || ignore)
    {
      table->file->extra(HA_EXTRA_NO_IGNORE_DUP_KEY);
      finalize_replace(table, duplic, ignore);
    }

    transactional_table= table->file->has_transactions_and_rollback();

    if (likely(changed= (info.copied || info.deleted || info.updated)))
    {
      /*
        Invalidate the table in the query cache if something changed.
        For the transactional algorithm to work the invalidation must be
        before binlog writing and ha_autocommit_or_rollback
      */
      query_cache_invalidate3(thd, table_list, 1);
    }

    if (thd->transaction->stmt.modified_non_trans_table)
      thd->transaction->all.modified_non_trans_table= TRUE;
    thd->transaction->all.m_unsafe_rollback_flags|=
      (thd->transaction->stmt.m_unsafe_rollback_flags & THD_TRANS::DID_WAIT);

    if (error <= 0 ||
        thd->transaction->stmt.modified_non_trans_table ||
        thd->log_current_statement() ||
	was_insert_delayed)
    {
      bool binlogged= 0;
      if (thd->binlog_ready_or_union() && table->s->using_binlog())
      {
        int errcode= 0, skip_binlog= 0;
        String log_query;
	if (error <= 0)
        {
	  /*
	    [Guilhem wrote] Temporary errors may have filled
	    thd->net.last_error/errno.  For example if there has
	    been a disk full error when writing the row, and it was
	    MyISAM, then thd->net.last_error/errno will be set to
            "disk full"... and the mysql_file_pwrite() will wait until free
	    space appears, and so when it finishes then the
	    write_row() was entirely successful
	  */
	  /* todo: consider removing */
	  thd->clear_error();
	}
        else
          errcode= query_error_code(thd, thd->killed == NOT_KILLED);

        StatementBinlog stmt_binlog(thd, table->versioned(VERS_TRX_ID) ||
                                         thd->binlog_need_stmt_format(transactional_table));
       /* bug#22725:

	A query which per-row-loop can not be interrupted with
	KILLED, like INSERT, and that does not invoke stored
	routines can be binlogged with neglecting the KILLED error.
        
	If there was no error (error == zero) until after the end of
	inserting loop the KILLED flag that appeared later can be
	disregarded since previously possible invocation of stored
	routines did not result in any error due to the KILLED.  In
	such case the flag is ignored for constructing binlog event.
	*/
	DBUG_ASSERT(thd->killed != KILL_BAD_DATA || error > 0);
        if (was_insert_delayed && table_list->lock_type == TL_WRITE)
        {
          /* Binlog INSERT DELAYED as INSERT without DELAYED. */
          if (create_insert_stmt_from_insert_delayed(thd, &log_query))
          {
            sql_print_error("Event Error: An error occurred while creating query string"
                            "for INSERT DELAYED stmt, before writing it into binary log.");

            skip_binlog= error= 1;
          }
        }
        else
          log_query.set(thd->query(), thd->query_length(), log_query.charset());

        if (!skip_binlog)
        {
          int binlog_error;
          binlog_error= thd->binlog_query(THD::ROW_QUERY_TYPE,
                                          log_query.c_ptr(),
                                          log_query.length(),
                                          transactional_table, FALSE, FALSE,
                                          errcode);
          if (likely(binlog_error == 0))
            binlogged= 1;
          else if (binlog_error > 0)
            error= 1;
        }
      }
      if (changed)
      {
        if (!binlogged)
          table->mark_as_not_binlogged();
      }
      else
        thd->tmp_table_binlog_handled= 1;     // Temp table not changed
    }
    else
      thd->tmp_table_binlog_handled= 1;       // Temp table not changed

    DBUG_ASSERT(transactional_table || !changed || 
                thd->transaction->stmt.modified_non_trans_table);
  }
  THD_STAGE_INFO(thd, stage_end);
  /*
    We'll report to the client this id:
    - if the table contains an autoincrement column and we successfully
    inserted an autogenerated value, the autogenerated value.
    - if the table contains no autoincrement column and LAST_INSERT_ID(X) was
    called, X.
    - if the table contains an autoincrement column, and some rows were
    inserted, the id of the last "inserted" row (if IGNORE, that value may not
    have been really inserted but ignored).
  */
  id= (thd->first_successful_insert_id_in_cur_stmt > 0) ?
    thd->first_successful_insert_id_in_cur_stmt :
    (thd->arg_of_last_insert_id_function ?
     thd->first_successful_insert_id_in_prev_stmt :
     ((table->next_number_field && info.copied) ?
     table->next_number_field->val_int() : 0));
  table->next_number_field=0;
  thd->count_cuted_fields= CHECK_FIELD_IGNORE;
  table->auto_increment_field_not_null= FALSE;
  if (duplic == DUP_REPLACE &&
      (!table->triggers || !table->triggers->has_delete_triggers()))
    table->file->extra(HA_EXTRA_WRITE_CANNOT_REPLACE);

  if (unlikely(error))
    goto abort;
  if (thd->lex->analyze_stmt)
  {
    retval= 0;
    goto abort;
  }
  DBUG_PRINT("info", ("touched: %llu  copied: %llu  updated: %llu  deleted: %llu",
                      (ulonglong) info.touched, (ulonglong) info.copied,
                      (ulonglong) info.updated, (ulonglong) info.deleted));

  if ((iteration * values_list.elements) == 1 &&
      (!(thd->variables.option_bits & OPTION_WARNINGS) || !thd->cuted_fields))
  {
    /*
      Client expects an EOF/OK packet if result set metadata was sent. If
      LEX::has_returning and the statement returns result set
      we send EOF which is the indicator of the end of the row stream.
      Otherwise we send an OK packet i.e when the statement returns only the
      status information
    */
   if (returning)
      result->send_eof();
   else if (!(thd->in_sub_stmt & SUB_STMT_TRIGGER))
     /*
       Set the status and the number of affected rows in Diagnostics_area
       only in case the INSERT statement is not processed as part of a trigger
       invoked by some other DML statement. Else we would result in incorrect
       number of affected rows for bulk DML operations, e.g. the UPDATE
       statement (called via PS protocol). It would happen since the data
       member Diagnostics_area::m_affected_rows modified twice per DML
       statement - first time at the end of handling the INSERT statement
       invoking by a trigger fired on handling the original DML statement,
       and the second time at the end of handling the original DML statement.
     */
      my_ok(thd, info.copied + info.deleted +
               ((thd->client_capabilities & CLIENT_FOUND_ROWS) ?
                info.touched : info.updated), id);
  }
  else
  {
    char buff[160];
    ha_rows updated=((thd->client_capabilities & CLIENT_FOUND_ROWS) ?
                     info.touched : info.updated);

    if (ignore)
      snprintf(buff, sizeof(buff), ER_THD(thd, ER_INSERT_INFO), (ulong) info.records,
               (lock_type == TL_WRITE_DELAYED) ? (ulong) 0 :
               (ulong) (info.records - info.copied),
               (long) thd->get_stmt_da()->current_statement_warn_count());
    else
      snprintf(buff, sizeof(buff), ER_THD(thd, ER_INSERT_INFO), (ulong) info.records,
               (ulong) (info.deleted + updated),
               (long) thd->get_stmt_da()->current_statement_warn_count());
    if (returning)
      result->send_eof();
    else if (!(thd->in_sub_stmt & SUB_STMT_TRIGGER))
      /*
        Set the status and the number of affected rows in Diagnostics_area
        only in case the INSERT statement is not processed as part of a trigger
        invoked by some other DML statement. Else we would result in incorrect
        number of affected rows for bulk DML operations, e.g. the UPDATE
        statement (called via PS protocol). It would happen since the data
        member Diagnostics_area::m_affected_rows modified twice per DML
        statement - first time at the end of handling the INSERT statement
        invoking by a trigger fired on handling the original DML statement,
        and the second time at the end of handling the original DML statement.
      */
      ::my_ok(thd, info.copied + info.deleted + updated, id, buff);
  }
  thd->abort_on_warning= 0;
  if (!thd->lex->current_select->leaf_tables_saved)
  {
    thd->lex->current_select->save_leaf_tables(thd);
    thd->lex->current_select->leaf_tables_saved= true;
  }

  thd->push_final_warnings();
  my_free(readbuff);
#ifndef EMBEDDED_LIBRARY
  if (lock_type == TL_WRITE_DELAYED && table->expr_arena)
    table->expr_arena->free_items();
#endif
  DBUG_RETURN(FALSE);

abort:
#ifndef EMBEDDED_LIBRARY
  if (lock_type == TL_WRITE_DELAYED)
  {
    end_delayed_insert(thd);
    /*
      In case of an error (e.g. data truncation), the data type specific data
      in fields (e.g. Field_blob::value) was not taken over
      by the delayed writer thread. All fields in table_list->table
      will be freed by free_root() soon. We need to free the specific
      data before free_root() to avoid a memory leak.
    */
    for (Field **ptr= table_list->table->field ; *ptr ; ptr++)
      (*ptr)->free();
    if (table_list->table->expr_arena)
      table_list->table->expr_arena->free_items();
  }
#endif
  if (table != NULL)
    table->file->ha_release_auto_increment();

  if (!joins_freed)
    free_underlaid_joins(thd, thd->lex->first_select_lex());
  thd->abort_on_warning= 0;
  if (readbuff)
    my_free(readbuff);
  status_var_add(thd->status_var.rows_sent, thd->get_sent_row_count());
  DBUG_RETURN(retval);
}


/*
  Additional check for insertability for VIEW

  SYNOPSIS
    check_view_insertability()
    thd     - thread handler
    view    - reference on VIEW
    fields  - fields used in insert

  IMPLEMENTATION
    A view is insertable if the followings are true:
    - All columns in the view are columns from a table
    - All not used columns in table have a default values
    - All field in view are unique (not referring to the same column)

  RETURN
    FALSE - OK
      view->contain_auto_increment is 1 if and only if the view contains an
      auto_increment field

    TRUE  - can't be used for insert
*/

static bool check_view_insertability(THD *thd, TABLE_LIST *view,
                                     List<Item> &fields)
{
  uint num= view->view->first_select_lex()->item_list.elements;
  TABLE *table= view->table;
  Field_translator *trans_start= view->field_translation,
		   *trans_end= trans_start + num;
  Field_translator *trans;
  uint used_fields_buff_size= bitmap_buffer_size(table->s->fields);
  my_bitmap_map *used_fields_buff= (my_bitmap_map*)thd->alloc(used_fields_buff_size);
  MY_BITMAP used_fields;
  enum_column_usage saved_column_usage= thd->column_usage;
  List_iterator_fast<Item> it(fields);
  Item *ex;
  DBUG_ENTER("check_key_in_view");

  if (!used_fields_buff)
    DBUG_RETURN(TRUE);  // EOM

  DBUG_ASSERT(view->table != 0 && view->field_translation != 0);

  (void) my_bitmap_init(&used_fields, used_fields_buff, table->s->fields);
  bitmap_clear_all(&used_fields);

  view->contain_auto_increment= 0;
  /* 
    we must not set query_id for fields as they're not 
    really used in this context
  */
  thd->column_usage= COLUMNS_WRITE;
  /* check simplicity and prepare unique test of view */
  for (trans= trans_start; trans != trans_end; trans++)
  {
    if (trans->item->fix_fields_if_needed(thd, &trans->item))
    {
      thd->column_usage= saved_column_usage;
      DBUG_RETURN(TRUE);
    }
    Item_field *field;
    /* simple SELECT list entry (field without expression) */
    if (!(field= trans->item->field_for_view_update()))
    {
      // Do not check fields which we are not inserting into
      while((ex= it++))
      {
        // The field used in the INSERT
        if (ex->real_item()->field_for_view_update() ==
            trans->item->field_for_view_update())
          break;
      }
      it.rewind();
      if (!ex)
        continue;
      thd->column_usage= saved_column_usage;
      DBUG_RETURN(TRUE);
    }
    if (field->field->unireg_check == Field::NEXT_NUMBER)
      view->contain_auto_increment= 1;
    /* prepare unique test */
    /*
      remove collation (or other transparent for update function) if we have
      it
    */
    trans->item= field;
  }
  thd->column_usage= saved_column_usage;
  /* unique test */
  while((ex= it++))
  {
    /* Thanks to test above, we know that all columns are of type Item_field */
    DBUG_ASSERT(ex->real_item()->field_for_view_update()->type() ==
                Item::FIELD_ITEM);
    Item_field *field= (Item_field *)ex->real_item()->field_for_view_update();
    if (field->field->table == table &&
        bitmap_fast_test_and_set(&used_fields, field->field->field_index))
      DBUG_RETURN(TRUE);
  }

  DBUG_RETURN(FALSE);
}


/**
  TODO remove when MDEV-17395 will be closed

  Checks if REPLACE or ON DUPLICATE UPDATE was executed on table containing
  WITHOUT OVERLAPS key.

  @return
  0 if no error
  ER_NOT_SUPPORTED_YET if the above condition was met
 */
int check_duplic_insert_without_overlaps(THD *thd, TABLE *table,
                                         enum_duplicates duplic)
{
  if (duplic == DUP_REPLACE || duplic == DUP_UPDATE)
  {
    for (uint k = 0; k < table->s->keys; k++)
    {
      if (table->key_info[k].without_overlaps)
      {
        my_error(ER_NOT_SUPPORTED_YET, MYF(0), "WITHOUT OVERLAPS");
        return ER_NOT_SUPPORTED_YET;
      }
    }
  }
  return 0;
}

/*
  Check if table can be updated

  SYNOPSIS
     mysql_prepare_insert_check_table()
     thd		Thread handle
     table_list		Table list
     fields		List of fields to be updated
     where		Pointer to where clause
     select_insert      Check is making for SELECT ... INSERT

   RETURN
     FALSE ok
     TRUE  ERROR
*/

static bool mysql_prepare_insert_check_table(THD *thd, TABLE_LIST *table_list,
                                             List<Item> &fields,
                                             bool select_insert)
{
  bool insert_into_view= (table_list->view != 0);
  DBUG_ENTER("mysql_prepare_insert_check_table");

  if (!table_list->single_table_updatable())
  {
    my_error(ER_NON_INSERTABLE_TABLE, MYF(0), table_list->alias.str, "INSERT");
    DBUG_RETURN(TRUE);
  }
  /*
     first table in list is the one we'll INSERT into, requires INSERT_ACL.
     all others require SELECT_ACL only. the ACL requirement below is for
     new leaves only anyway (view-constituents), so check for SELECT rather
     than INSERT.
  */

  if (setup_tables_and_check_access(thd,
                                    &thd->lex->first_select_lex()->context,
                                    &thd->lex->first_select_lex()->
                                      top_join_list,
                                    table_list,
                                    thd->lex->first_select_lex()->leaf_tables,
                                    select_insert, INSERT_ACL, SELECT_ACL,
                                    true))
    DBUG_RETURN(TRUE);

  if (insert_into_view && !fields.elements)
  {
    thd->lex->empty_field_list_on_rset= 1;
    if (!thd->lex->first_select_lex()->leaf_tables.head()->table ||
        table_list->is_multitable())
    {
      my_error(ER_VIEW_NO_INSERT_FIELD_LIST, MYF(0),
               table_list->view_db.str, table_list->view_name.str);
      DBUG_RETURN(TRUE);
    }
    DBUG_RETURN(insert_view_fields(thd, &fields, table_list));
  }

  if (table_list->table->check_sequence_privileges(thd))
    DBUG_RETURN(TRUE);

  DBUG_RETURN(FALSE);
}


/*
  Get extra info for tables we insert into

  @param table     table(TABLE object) we insert into,
                   might be NULL in case of view
  @param           table(TABLE_LIST object) or view we insert into
*/

static void prepare_for_positional_update(TABLE *table, TABLE_LIST *tables)
{
  if (table)
  {
    if(table->reginfo.lock_type != TL_WRITE_DELAYED)
      table->prepare_for_position();
    return;
  }

  DBUG_ASSERT(tables->view);
  List_iterator<TABLE_LIST> it(*tables->view_tables);
  TABLE_LIST *tbl;
  while ((tbl= it++))
    prepare_for_positional_update(tbl->table, tbl);

  return;
}


/*
  Prepare items in INSERT statement

  SYNOPSIS
    mysql_prepare_insert()
    thd                 Thread handler
    table_list          Global/local table list
    where               Where clause (for insert ... select)
    select_insert       TRUE if INSERT ... SELECT statement
    cache_insert_values insert's VALUES(...) has to be pre-computed

  TODO (in far future)
    In cases of:
    INSERT INTO t1 SELECT a, sum(a) as sum1 from t2 GROUP BY a
    ON DUPLICATE KEY ...
    we should be able to refer to sum1 in the ON DUPLICATE KEY part

  WARNING
    You MUST set table->insert_values to 0 after calling this function
    before releasing the table object.

  RETURN VALUE
    0  OK
    >0 error
    <0 insert should be ignored
*/

int mysql_prepare_insert(THD *thd, TABLE_LIST *table_list,
                         List<Item> &fields, List_item *values,
                         List<Item> &update_fields, List<Item> &update_values,
                         enum_duplicates duplic, bool ignore,
                         COND **where,
                         bool select_insert, bool * const cache_insert_values)
{
  SELECT_LEX *select_lex= thd->lex->first_select_lex();
  Name_resolution_context *context= &select_lex->context;
  Name_resolution_context_state ctx_state;
  bool insert_into_view= (table_list->view != 0);
  bool res= 0;
  table_map map= 0;
  TABLE *table;
  DBUG_ENTER("mysql_prepare_insert");
  DBUG_PRINT("enter", ("table_list: %p  view: %d",
		       table_list, (int) insert_into_view));
  /* INSERT should have a SELECT or VALUES clause */
  DBUG_ASSERT (!select_insert || !values);

  if (mysql_handle_derived(thd->lex, DT_INIT))
    DBUG_RETURN(1);
  if (table_list->handle_derived(thd->lex, DT_MERGE_FOR_INSERT))
    DBUG_RETURN(1);
  if (thd->lex->handle_list_of_derived(table_list, DT_PREPARE))
    DBUG_RETURN(1);

  if (duplic == DUP_UPDATE)
  {
    /* it should be allocated before Item::fix_fields() */
    if (table_list->set_insert_values(thd->mem_root))
      DBUG_RETURN(1);
  }

  table= table_list->table;

  if (table->file->check_if_updates_are_ignored("INSERT"))
    DBUG_RETURN(-1);

  if (mysql_prepare_insert_check_table(thd, table_list, fields, select_insert))
    DBUG_RETURN(1);

  /* Prepare the fields in the statement. */
  if (values)
  {
    /* if we have INSERT ... VALUES () we cannot have a GROUP BY clause */
    DBUG_ASSERT (!select_lex->group_list.elements);

    /* Save the state of the current name resolution context. */
    ctx_state.save_state(context, table_list);

    /*
      Perform name resolution only in the first table - 'table_list',
      which is the table that is inserted into.
     */
    table_list->next_local= 0;
    context->resolve_in_table_list_only(table_list);

    res= setup_returning_fields(thd, table_list) ||
         setup_fields(thd, Ref_ptr_array(), *values, MARK_COLUMNS_READ, 0,
                      NULL, 0, THD_WHERE::VALUES_CLAUSE) ||
          check_insert_fields(thd, context->table_list, fields, *values,
                              !insert_into_view, 0, &map);

    if (!res)
      res= setup_fields(thd, Ref_ptr_array(),
                        update_values, MARK_COLUMNS_READ, 0, NULL, 0);

    if (!res && duplic == DUP_UPDATE)
    {
      select_lex->no_wrap_view_item= TRUE;
      res= check_update_fields(thd, context->table_list, update_fields,
                               update_values, false, &map) ||
           /*
             Check that all col=expr pairs are compatible for assignment in
             INSERT INTO t1 VALUES (...)
               ON DUPLICATE KEY UPDATE col=expr [, col=expr];
           */
           TABLE::check_assignability_explicit_fields(update_fields,
                                                      update_values,
                                                      ignore);

      select_lex->no_wrap_view_item= FALSE;
    }

    /* Restore the current context. */
    ctx_state.restore_state(context, table_list);
  }

  thd->get_stmt_da()->reset_current_row_for_warning(1);

  if (res)
    DBUG_RETURN(res);

  if (check_duplic_insert_without_overlaps(thd, table, duplic) != 0)
    DBUG_RETURN(true);

  if (table->versioned(VERS_TIMESTAMP))
  {
    // Additional memory may be required to create historical items.
    if (duplic == DUP_REPLACE && table_list->set_insert_values(thd->mem_root))
      DBUG_RETURN(1);

    Field *row_start= table->vers_start_field();
    Field *row_end= table->vers_end_field();
    if (!fields.elements && !(row_start->invisible && row_end->invisible))
      thd->vers_insert_history(row_start); // check privileges
  }

  /*
    Check if we read from the same table we're inserting into.
    Queries like INSERT INTO t1 VALUES ((SELECT ... FROM t1...)) have
    to pre-compute the VALUES part.
    Reading from the same table in the RETURNING clause is not allowed.

    INSERT...SELECT detects this case in select_insert::prepare and also
    uses buffering to handle it correcly.
  */
  if (!select_insert)
  {
    Item *fake_conds= 0;
    TABLE_LIST *duplicate;
    if ((duplicate= unique_table(thd, table_list, table_list->next_global,
                                 CHECK_DUP_ALLOW_DIFFERENT_ALIAS)))
    {
      /*
        This is INSERT INTO ... VALUES (...) and it must pre-compute the
        values to be inserted.
      */
      (*cache_insert_values)= true;
    }
    else
      (*cache_insert_values)= false;

    select_lex->fix_prepare_information(thd, &fake_conds, &fake_conds);

    if ((*cache_insert_values) && thd->lex->has_returning())
    {
      // Check if the table we're inserting into is also in RETURNING clause
      TABLE_LIST *dup=
         unique_table_in_insert_returning_subselect(thd, table_list,
                                                    thd->lex->returning());
      if (dup)
      {
        if (dup != ERROR_TABLE)
          update_non_unique_table_error(table_list, "INSERT", duplicate);
        DBUG_RETURN(1);
      }
    }
  }
  /*
    Only call prepare_for_posistion() if we are not performing a DELAYED
    operation. It will instead be executed by delayed insert thread.
  */
  if (duplic == DUP_UPDATE || duplic == DUP_REPLACE)
    prepare_for_positional_update(table, table_list);
  DBUG_RETURN(0);
}


/* Check if there is more uniq keys after field */
static ushort get_last_unique_key(TABLE *table, KEY *key_info)
{
  for (uint key= table->s->keys; key; --key)
    if (key_info[key-1].flags & HA_NOSAME)
      return key-1;
  return MAX_KEY;
}

/**
  An update optimization can be done in REPLACE only when certain criterial met.
  In particular, if the "error key" was the last one to check. If not, there can
  be other keys that can fail the uniqueness check after we will delete the row.

  The problem arises with the order of the key checking. It is divided in two
  parts:
  1. Higher-level handler::ha_write_row goes first. It checks for long unique
  and period overlaps (the latter is not supported by REPLACE yet).
  2. Engine usual unique index check.
  However, the order of the keys in TABLE_SHARE::key_info is:
  * first, engine unique keys
  * then long unique, which is not seen by engine
  WITHOUT OVERLAPS key has no particular order
  see sort_keys in sql_table.cc

  So we need to wrap this order.
  @return last unique key to check for duplication, or MAX_KEY if none.
 */
ushort Write_record::get_last_unique_key() const
{
  if (info->handle_duplicates != DUP_REPLACE)
    return MAX_KEY; // Not used.
  if (!table->s->key_info)
    return MAX_KEY;
  /*
    When an underlying storage engine informs that the unique key
    conflicts are not reported in the ascending order by setting
    the HA_DUPLICATE_KEY_NOT_IN_ORDER flag, we cannot rely on this
    information to determine the last key conflict.

    The information about the last key conflict will be used to
    do a replace of the new row on the conflicting row, rather
    than doing a delete (of old row) + insert (of new row).

    Hence check for this flag and disable replacing the last row
    by returning MAX_KEY always. Returning MAX_KEY will result in doing
    a delete + insert always.
  */
  if (table->file->ha_table_flags() & HA_DUPLICATE_KEY_NOT_IN_ORDER)
    return MAX_KEY;

  /*
    Note, that TABLE_SHARE and TABLE see long uniques differently:
    - TABLE_SHARE sees as HA_KEY_ALG_LONG_HASH and HA_NOSAME
    - TABLE sees as usual non-unique indexes
  */
  return
       table->key_info[0].flags & HA_NOSAME ?
       /*
         We have an in-engine unique, which should be checked last.
         Go through the TABLE list, which knows nothing about long uniques.
       */
       ::get_last_unique_key(table, table->key_info) :
       /*
         We can only have long uniques.
         Go through the TABLE_SHARE list, where long uniques can be found.
       */
       ::get_last_unique_key(table, table->s->key_info);
}


/*
 Inserts one historical row to a table.

 Copies content of the row from table->record[1] to table->record[0],
 sets Sys_end to now() and calls ha_write_row(). The history row is not
 written if its lifetime is not positive (row_start >= row_end).

 The caller saves the new row into record[2] and restores it afterwards.
 This function keeps the generated blobs of the new row in
 Field_blob::value while it computes the history row.
*/

int vers_insert_history_row(TABLE *table)
{
  DBUG_ASSERT(table->versioned(VERS_TIMESTAMP));
  DBUG_ASSERT(table->vers_write);
  String *blob_storage= NULL;
  int error= 0;
  restore_record(table,record[1]);
  /*
    vers_update_end() computes generated blobs into Field_blob::value, which
    holds the generated blobs of the new row saved by the caller in record[2].
  */
  if (table->vfield)
  {
    blob_storage= (String *) alloca(sizeof(String) *
                                    table->s->virtual_fields);
    table->remember_blob_values(blob_storage, true);
  }

  // Set Sys_end to now()
  table->vers_update_end();

  Field *row_start= table->vers_start_field();
  Field *row_end= table->vers_end_field();
  if (row_start->cmp(row_start->ptr, row_end->ptr) < 0)
    error= table->file->ha_write_row(table->record[0]);

  if (blob_storage)
    table->restore_blob_values(blob_storage, true);
  return error;
}

/*
  Retrieve the old (duplicated) row into record[1] to be able to
  either update or delete the offending record.  We either:

  - use ha_rnd_pos() with a row-id (available as dup_ref) to the
    offending row, if that is possible (MyISAM and Blackhole, also long unique
    and application-time periods), or else

  - use ha_index_read_idx_map() with the key that is duplicated, to
    retrieve the offending row.
 */
int Write_record::locate_dup_record()
{
  int error= 0;
  if (table->file->ha_table_flags() & HA_DUPLICATE_POS ||
      table->file->lookup_errkey != (uint)-1)
  {
    DBUG_PRINT("info", ("Locating offending record using rnd_pos()"));

    const bool init_lookup_handler= (table->file->inited == handler::NONE);
    if (init_lookup_handler)
    {
      error= table->file->ha_rnd_init_with_error(false);
      if (error)
        return error;
    }
    error= table->file->ha_rnd_pos(table->record[1], table->file->dup_ref);
    if (init_lookup_handler)
      table->file->ha_rnd_end();
    if (unlikely(error))
    {
      DBUG_PRINT("info", ("rnd_pos() returns error %d",error));
      table->file->print_error(error, MYF(0));
    }
  }
  else
  {
    DBUG_PRINT("info",
               ("Locating offending record using ha_index_read_idx_map"));

    error= table->file->extra(HA_EXTRA_FLUSH_CACHE);
    if (unlikely(error))
    {
      DBUG_PRINT("info",("Error when setting HA_EXTRA_FLUSH_CACHE"));
      return my_errno;
    }

    if (unlikely(key == NULL))
    {
      key= (uchar *) thd->alloc(table->s->max_unique_length);
      if (key == NULL)
      {
        DBUG_PRINT("info",("Can't allocate key buffer"));
        return ENOMEM;
      }
    }

    key_copy(key, table->record[0], table->key_info + key_nr, 0);

    error= table->file->ha_index_read_idx_map(table->record[1], key_nr, key,
                                    HA_WHOLE_KEY, HA_READ_KEY_EXACT);
    if (unlikely(error))
    {
      DBUG_PRINT("info", ("index_read_idx() returns %d", error));
      table->file->print_error(error, MYF(0));
    }
  }

  if (unlikely(error))
    return error;

  if (table->vfield)
  {
    /*
      We have not yet called update_virtual_fields()
      in handler methods for the just read row in record[1].
    */
    table->move_fields(table->field, table->record[1], table->record[0]);
    error= table->update_virtual_fields(table->file, VCOL_UPDATE_FOR_REPLACE);
    table->move_fields(table->field, table->record[0], table->record[1]);
  }
  return error;
}

/**
   REPLACE is defined as either INSERT or DELETE + INSERT.  If
   possible, we can replace it with an UPDATE, but that will not
   work on InnoDB if FOREIGN KEY checks are necessary.

   Suppose that we got the duplicate key to be a key that is not
   the last unique key for the table and we perform an update:
   then there might be another key for which the unique check will
   fail, so we're better off just deleting the row and trying to insert again.

   Additionally we don't use ha_update_row in following cases:
   * when triggers should be invoked, as it may spoil the intermedite NEW_ROW
     representation
   * when we have referenced keys, as there can be different ON DELETE/ON UPDATE
     actions
*/
int Write_record::replace_row(ha_rows *inserted, ha_rows *deleted)
{
  int error;
  while (unlikely(error=table->file->ha_write_row(table->record[0])))
  {
    error= prepare_handle_duplicate(error);
    if (unlikely(error))
      return restore_on_error();

    if (incomplete_records_cb && (error= incomplete_records_cb(arg1, arg2)))
      return restore_on_error();

    if (can_optimize && key_nr == last_unique_key)
    {
      DBUG_PRINT("info", ("Updating row using ha_update_row()"));
      error= table->file->ha_update_row(table->record[1], table->record[0]);

      if (likely(!error))
      {
        ++*deleted;
        if (table->versioned() && table->vers_write)
        {
          if (versioned)
          {
            store_record(table, record[2]);
            error= vers_insert_history_row(table);
            restore_record(table, record[2]);
            if (unlikely(error))
              return on_ha_error(error);
          }
          ++*inserted;
        }
      }
      else if (error != HA_ERR_RECORD_IS_THE_SAME)
        return on_ha_error(error);
      break;
    }
    else
    {
      DBUG_PRINT("info", ("Deleting offending row and trying to write"
                          " new one again"));

      /*
        Make the DELETE triggers fired below see the DELETING clause
        set to true
      */
      Running_stmt_guard stmt_guard(thd, active_dml_stmt::DELETING_STMT);

      auto *trg = table->triggers;
      bool trg_skip_row= false;
      if (use_triggers && trg->process_triggers(table->in_use, TRG_EVENT_DELETE,
                                                TRG_ACTION_BEFORE, true,
                                                &trg_skip_row))
        return restore_on_error();

      error= table->delete_row<true>(versioned);

      if (unlikely(error))
        return on_ha_error(error);
      ++*deleted;

      if (use_triggers && !trg_skip_row)
      {
        error= trg->process_triggers(table->in_use, TRG_EVENT_DELETE,
                                     TRG_ACTION_AFTER, true, nullptr);
        if (unlikely(error))
          return restore_on_error();
      }
    }
  }

  /*
    If more than one iteration of the above loop is done, from
    the second one the row being inserted will have an explicit
    value in the autoinc field, which was set at the first call of
    handler::update_auto_increment(). This value is saved to avoid
    thd->insert_id_for_cur_row becoming 0. Use this saved autoinc
    value.
  */
  if (table->file->insert_id_for_cur_row == 0)
    table->file->insert_id_for_cur_row = insert_id_for_cur_row;

  return after_insert(inserted);
}


int Write_record::insert_on_duplicate_update(ha_rows *inserted,
                                             ha_rows *updated)
{
  int res= table->file->ha_write_row(table->record[0]);
  if (likely(!res))
    return after_insert(inserted);

  res=prepare_handle_duplicate(res);
  if (unlikely(res))
    return restore_on_error();

  ulonglong prev_insert_id_for_cur_row= 0;
  /*
    We don't check for other UNIQUE keys - the first row
    that matches, is updated. If update causes a conflict again,
    an error is returned
  */
  DBUG_ASSERT(table->insert_values != NULL);
  store_record(table,insert_values);
  restore_record(table,record[1]);
  table->reset_default_fields();

  /*
    in INSERT ... ON DUPLICATE KEY UPDATE the set of modified fields can
    change per row. Thus, we have to do reset_default_fields() per row.
    Twice (before insert and before update).
  */
  DBUG_ASSERT(info->update_fields->elements ==
              info->update_values->elements);

  /*
    Make the UPDATE triggers fired below see the UPDATING clause
    set to true
  */
  Running_stmt_guard stmt_guard(thd, active_dml_stmt::UPDATING_STMT);

  bool trg_skip_row= false;
  if (fill_record_n_invoke_before_triggers(thd, table,
                                           *info->update_fields,
                                           *info->update_values,
                                           info->ignore,
                                           TRG_EVENT_UPDATE,
                                           &trg_skip_row))
    return restore_on_error();

  if (trg_skip_row)
    return 0;

  bool different_records= (!records_are_comparable(table) ||
                           compare_record(table));
  /*
    Default fields must be updated before checking view updateability.
    This branch of INSERT is executed only when a UNIQUE key was violated
    with the ON DUPLICATE KEY UPDATE option. In this case the INSERT
    operation is transformed to an UPDATE, and the default fields must
    be updated as if this is an UPDATE.
  */
  if (different_records && table->default_field)
    table->evaluate_update_default_function();

  /* CHECK OPTION for VIEW ... ON DUPLICATE KEY UPDATE ... */
  res= info->table_list->view_check_option(table->in_use, info->ignore);
  if (unlikely(res))
  {
    if (res == VIEW_CHECK_ERROR)
      return restore_on_error();
    DBUG_ASSERT(res == VIEW_CHECK_SKIP);
    return 0;
  }

  table->file->restore_auto_increment(prev_insert_id);
  info->touched++;
  if (different_records)
  {
    int error= table->file->ha_update_row(table->record[1], table->record[0]);

    if (unlikely(error) && error != HA_ERR_RECORD_IS_THE_SAME)
    {
      if (info->ignore && !table->file->is_fatal_error(error, HA_CHECK_ALL))
      {
        if (!(thd->variables.old_behavior &
              OLD_MODE_NO_DUP_KEY_WARNINGS_WITH_IGNORE))
          table->file->print_error(error, MYF(ME_WARNING));
        return 0;
      }
      return on_ha_error(error);
    }

    if (error != HA_ERR_RECORD_IS_THE_SAME)
    {
      ++*updated;
      if (table->versioned())
      {
        if (table->vers_check_update(*info->update_fields))
        {
          if (versioned)
          {
            store_record(table, record[2]);
            error= vers_insert_history_row(table);
            restore_record(table, record[2]);
            if (unlikely(error))
              return on_ha_error(error);
          }
          ++*inserted;
        }
        /*
          INSERT will need it in the next bulk iteration
          (see vers_check_update() and MDEV-25644).
        */
        table->vers_write= true;
      }
    }
    /*
      If ON DUP KEY UPDATE updates a row instead of inserting
      one, it's like a regular UPDATE statement: it should not
      affect the value of a next SELECT LAST_INSERT_ID() or
      mysql_insert_id().  Except if LAST_INSERT_ID(#) was in the
      INSERT query, which is handled separately by
      THD::arg_of_last_insert_id_function.
    */
    prev_insert_id_for_cur_row= table->file->insert_id_for_cur_row;
    insert_id_for_cur_row= table->file->insert_id_for_cur_row= 0;

    ++*inserted; // Conforms the older behavior;
  }

  if (use_triggers &&
      table->triggers->process_triggers(thd, TRG_EVENT_UPDATE,
                                        TRG_ACTION_AFTER, true, nullptr))
    return restore_on_error();

  /*
    Only update next_insert_id if the AUTO_INCREMENT value was explicitly
    updated, so we don't update next_insert_id with the value from the
    row being updated. Otherwise reset next_insert_id to what it was
    before the duplicate key error, since that value is unused.
  */
  if (table->next_number_field_updated)
  {
    DBUG_ASSERT(table->next_number_field != NULL);

    table->file->adjust_next_insert_id_after_explicit_value(
                                           table->next_number_field->val_int());
  }
  else if (prev_insert_id_for_cur_row)
  {
    table->file->restore_auto_increment(prev_insert_id_for_cur_row);
  }

  return send_data();
}

bool Write_record::is_fatal_error(int error)
{
  return error == HA_ERR_LOCK_DEADLOCK ||
         error == HA_ERR_LOCK_WAIT_TIMEOUT ||
         table->file->is_fatal_error(error, HA_CHECK_ALL);
}

int Write_record::single_insert(ha_rows *inserted)
{
  DBUG_EXECUTE_IF("rpl_write_record_small_sleep_gtid_100_200",
  {
    uint64 seq= thd->rgi_slave ? thd->rgi_slave->current_gtid.seq_no : 0;
    if (seq == 100 || seq == 200)
      my_sleep(20000);
  });

  int error= table->file->ha_write_row(table->record[0]);
  if (unlikely(error))
  {
    DEBUG_SYNC(thd, "write_row_noreplace");
    if (!info->ignore || is_fatal_error(error))
      return on_ha_error(error);
    if (!(thd->variables.old_behavior &
          OLD_MODE_NO_DUP_KEY_WARNINGS_WITH_IGNORE))
      table->file->print_error(error, MYF(ME_WARNING));
    table->file->restore_auto_increment(prev_insert_id);
    return 0;
  }
  return after_insert(inserted);
}

/**
  Write a record to table with optional deleting of conflicting records,
  invoke proper triggers if needed.

  @note
    Once this record will be written to table after insert trigger will
    be invoked. If instead of inserting new record we will update old one
    then both on update triggers will work instead. Similarly both on
    delete triggers will be invoked if we will delete conflicting records.

    Sets thd->transaction.stmt.modified_non_trans_table to TRUE if table which
    is updated didn't have transactions.

  @return
    0     - success
    non-0 - error
*/
int Write_record::write_record()
{
  ha_rows inserted= 0, updated= 0;
  prev_insert_id= table->file->next_insert_id;
  info->records++;
  ignored_error= false;
  int res= 0;
  switch(info->handle_duplicates)
  {
  case DUP_ERROR:
    res= single_insert(&inserted);
    break;
  case DUP_UPDATE:
    res= insert_on_duplicate_update(&inserted, &updated);
    info->updated+= updated;
    break;
  case DUP_REPLACE:
    res= replace_row(&inserted, &updated);
    if (versioned)
      info->updated+= updated;
    else
      info->deleted+= updated;
  }

  info->copied+= inserted;
  if (inserted || updated)
    notify_non_trans_table_modified();
  return res;
}


int Write_record::prepare_handle_duplicate(int error)
{
  /*
    If we do more than one iteration of the replace loop, from the second one the
    row will have an explicit value in the autoinc field, which was set at
    the first call of handler::update_auto_increment(). So we must save
    the autogenerated value to avoid thd->insert_id_for_cur_row to become
    0.
  */
  if (table->file->insert_id_for_cur_row > 0)
    insert_id_for_cur_row= table->file->insert_id_for_cur_row;
  else
    table->file->insert_id_for_cur_row= insert_id_for_cur_row;

  if (is_fatal_error(error))
    return on_ha_error(error);

  bool is_duplicate_key_error=
          table->file->is_fatal_error(error, HA_CHECK_ALL & ~HA_CHECK_DUP);
  if (!is_duplicate_key_error)
  {
    /*
      We come here when we had an ignorable error which is not a duplicate
      key error. In this we ignore error if ignore flag is set, otherwise
      report error as usual. We will not do any duplicate key processing.
    */
    if (info->ignore)
    {
      table->file->print_error(error, MYF(ME_WARNING));
      ignored_error= true;
      return 1; /* Ignoring a not fatal error */
    }
    return on_ha_error(error);
  }

  key_nr = table->file->get_dup_key(error);

  if (unlikely(key_nr == std::numeric_limits<decltype(key_nr)>::max()))
    return on_ha_error(HA_ERR_FOUND_DUPP_KEY); /* Database can't find key */

  DEBUG_SYNC(thd, "write_row_replace");

  /* Read all columns for the row we are going to replace */
  table->use_all_columns();
  /*
    Don't allow REPLACE to replace a row when an auto_increment column
    was used.  This ensures that we don't get a problem when the
    whole range of the key has been used.
  */
  if (info->handle_duplicates == DUP_REPLACE && table->next_number_field &&
      key_nr == table->s->next_number_index && insert_id_for_cur_row > 0)
    return on_ha_error(error);

  error= locate_dup_record();
  if (error)
    return on_ha_error(error);

  return 0;
}

inline
void Write_record::notify_non_trans_table_modified()
{
  if (!table->file->has_transactions_and_rollback())
    thd->transaction->stmt.modified_non_trans_table= TRUE;
}

inline
int Write_record::on_ha_error(int error)
{
  info->last_errno= error;
  table->file->print_error(error,MYF(0));
  DBUG_PRINT("info", ("Returning error %d", error));
  return restore_on_error();
}

inline
int Write_record::restore_on_error()
{
  table->file->restore_auto_increment(prev_insert_id);
  return ignored_error ? 0 : 1;
}

inline
int Write_record::after_insert(ha_rows *inserted)
{
  ++*inserted;
  thd->record_first_successful_insert_id_in_cur_stmt(table->file->insert_id_for_cur_row);
  return after_ins_trg() || send_data();
}

inline
int Write_record::after_ins_trg()
{
  int res= 0;
  if (use_triggers)
    res= table->triggers->process_triggers(thd, TRG_EVENT_INSERT,
                                           TRG_ACTION_AFTER, true, nullptr);
  return res;
}

inline
int Write_record::send_data()
{
  /*
    We send the row after writing it to the table so that the
    correct values are sent to the client. Otherwise it won't show
    autoinc values (generated inside the handler::ha_write()) and
    values updated in ON DUPLICATE KEY UPDATE.
  */
  return sink ? sink->send_data(thd->lex->returning()->returning_list) < 0 : 0;
}



/******************************************************************************
  Check that there aren't any null_fields
******************************************************************************/


int check_that_all_fields_are_given_values(THD *thd, TABLE *entry, TABLE_LIST *table_list)
{
  int err= 0;
  MY_BITMAP *write_set= entry->write_set;

  for (Field **field=entry->field ; *field ; field++)
  {
    if (!bitmap_is_set(write_set, (*field)->field_index) &&
        !(*field)->vcol_info &&
        has_no_default_value(thd, *field, table_list))
      err=1;
  }
  return thd->abort_on_warning ? err : 0;
}

/*****************************************************************************
  Handling of delayed inserts
  A thread is created for each table that one uses with the DELAYED attribute.
*****************************************************************************/

#ifndef EMBEDDED_LIBRARY

class delayed_row :public ilink {
public:
  char *record;
  enum_duplicates dup;
  my_time_t start_time;
  ulong start_time_sec_part;
  sql_mode_t sql_mode;
  bool auto_increment_field_not_null;
  bool ignore, log_query;
  THD::used_t query_start_sec_part_used;
  bool stmt_depends_on_first_successful_insert_id_in_prev_stmt;
  ulonglong first_successful_insert_id_in_prev_stmt;
  ulonglong forced_insert_id;
  ulong auto_increment_increment;
  ulong auto_increment_offset;
  LEX_STRING query;
  Time_zone *time_zone;
  char *user, *host, *ip;
  query_id_t query_id;
  my_thread_id thread_id;

  delayed_row(LEX_STRING const query_arg, enum_duplicates dup_arg,
              bool ignore_arg, bool log_query_arg)
    : record(0), dup(dup_arg), ignore(ignore_arg), log_query(log_query_arg),
      forced_insert_id(0), query(query_arg), time_zone(0),
      user(0), host(0), ip(0)
    {}
  ~delayed_row() override
  {
    my_free(query.str);
    my_free(record);
  }
};

/**
  Delayed_insert - context of a thread responsible for delayed insert
  into one table. When processing delayed inserts, we create an own
  thread for every distinct table. Later on all delayed inserts directed
  into that table are handled by a dedicated thread.
*/

class Delayed_insert :public ilink {
  uint locks_in_memory;
  thr_lock_type delayed_lock;
public:
  THD thd;
  TABLE *table;
  mysql_mutex_t mutex;
  mysql_cond_t cond, cond_client;
  uint tables_in_use, stacked_inserts;
  /*
    Set to wake up the thread: when a row is queued, when a client
    wants the table locked (get_local_table()), when a client is done
    and the table can be unlocked (end_delayed_insert()), and when a
    killed thread has no more users (unlock())
  */
  volatile bool status;
  bool retry;
  /**
    When the handler thread starts, it clones a metadata lock ticket
    which protects against GRL and ticket for the table to be inserted.
    This is done to allow the deadlock detector to detect deadlocks
    resulting from these locks.
    Before this is done, the connection thread cannot safely exit
    without causing problems for clone_ticket().
    Once handler_thread_initialized has been set, it is safe for the
    connection thread to exit.
    Access to handler_thread_initialized is protected by di->mutex.
  */
  bool handler_thread_initialized;
  COPY_INFO info;
  I_List<delayed_row> rows;
  ulong group_count;
  TABLE_LIST table_list;			// Argument
  /**
    Request for IX metadata lock protecting against GRL which is
    passed from connection thread to the handler thread.
  */
  MDL_request grl_protection;
  Delayed_insert(LEX *lex)
    :locks_in_memory(0), thd(next_thread_id()),
     table(0),tables_in_use(0), stacked_inserts(0),
     status(0), retry(0), handler_thread_initialized(FALSE), group_count(0)
  {
    DBUG_ENTER("Delayed_insert constructor");
    thd.security_ctx->user=(char*) delayed_user;
    thd.security_ctx->host=(char*) my_localhost;
    thd.security_ctx->ip= NULL;
    thd.query_id= 0;
    strmake_buf(thd.security_ctx->priv_user, thd.security_ctx->user);
    thd.current_tablenr=0;
    thd.set_command(COM_DELAYED_INSERT);
    thd.lex->current_select= lex->current_select;
    thd.lex->sql_command= lex->sql_command;        // For innodb::store_lock()
    thd.lex->duplicates= lex->duplicates;
    thd.lex->vers_conditions= lex->vers_conditions; // For TABLE::delete_row()
    /*
      Prevent changes to global.lock_wait_timeout from affecting
      delayed insert threads as any timeouts in delayed inserts
      are not communicated to the client.
    */
    thd.variables.lock_wait_timeout= LONG_TIMEOUT;

    bzero((char*) &thd.net, sizeof(thd.net));		// Safety
    bzero((char*) &table_list, sizeof(table_list));	// Safety
    thd.system_thread= SYSTEM_THREAD_DELAYED_INSERT;
    thd.security_ctx->host_or_ip= "";
    bzero((char*) &info,sizeof(info));
    mysql_mutex_init(key_delayed_insert_mutex, &mutex, MY_MUTEX_INIT_FAST);
    mysql_cond_init(key_delayed_insert_cond, &cond, NULL);
    mysql_cond_init(key_delayed_insert_cond_client, &cond_client, NULL);
    mysql_mutex_lock(&LOCK_delayed_insert);
    delayed_insert_threads++;
    mysql_mutex_unlock(&LOCK_delayed_insert);
    delayed_lock= global_system_variables.low_priority_updates ?
                                          TL_WRITE_LOW_PRIORITY : TL_WRITE;
    DBUG_VOID_RETURN;
  }
  ~Delayed_insert() override
  {
    /* The following is not really needed, but just for safety */
    delayed_row *row;
    while ((row=rows.get()))
      delete row;
    if (table)
    {
      close_thread_tables(&thd);
      thd.mdl_context.release_transactional_locks(&thd);
    }
    mysql_mutex_destroy(&mutex);
    mysql_cond_destroy(&cond);
    mysql_cond_destroy(&cond_client);

    server_threads.erase(&thd);
    mysql_mutex_assert_owner(&LOCK_delayed_insert);
    delayed_insert_threads--;

    my_free(thd.query());
    thd.reset_query_inner();
    thd.security_ctx->user= 0;
    thd.security_ctx->host= 0;
  }

  /* The following is for checking when we can delete ourselves */
  inline void lock()
  {
    locks_in_memory++;				// Assume LOCK_delay_insert
  }
  void unlock()
  {
    mysql_mutex_lock(&LOCK_delayed_insert);
    if (!--locks_in_memory)
    {
      mysql_mutex_lock(&mutex);
      if (thd.killed && ! stacked_inserts && ! tables_in_use)
      {
        mysql_cond_signal(&cond);
	status=1;
      }
      mysql_mutex_unlock(&mutex);
    }
    mysql_mutex_unlock(&LOCK_delayed_insert);
  }
  inline uint lock_count() { return locks_in_memory; }

  TABLE* get_local_table(THD* client_thd);
  bool open_and_lock_table();
  bool handle_inserts(void);
};


I_List<Delayed_insert> delayed_threads;


/**
  Return an instance of delayed insert thread that can handle
  inserts into a given table, if it exists. Otherwise return NULL.
*/

static
Delayed_insert *find_handler(THD *thd, TABLE_LIST *table_list)
{
  THD_STAGE_INFO(thd, stage_waiting_for_delay_list);
  mysql_mutex_lock(&LOCK_delayed_insert);       // Protect master list
  I_List_iterator<Delayed_insert> it(delayed_threads);
  Delayed_insert *di;
  while ((di= it++))
  {
    if (!cmp(&table_list->db, &di->table_list.db) &&
	!cmp(&table_list->table_name, &di->table_list.table_name))
    {
      di->lock();
      break;
    }
  }
  mysql_mutex_unlock(&LOCK_delayed_insert); // For unlink from list
  return di;
}


/**
  Attempt to find or create a delayed insert thread to handle inserts
  into this table.

  @return In case of success, table_list->table points to a local copy
          of the delayed table or is set to NULL, which indicates a
          request for lock upgrade. In case of failure, value of
          table_list->table is undefined.
  @retval TRUE  - this thread ran out of resources OR
                - a newly created delayed insert thread ran out of
                  resources OR
                - the created thread failed to open and lock the table
                  (e.g. because it does not exist) OR
                - the table opened in the created thread turned out to
                  be a view
  @retval FALSE - table successfully opened OR
                - too many delayed insert threads OR
                - the table has triggers and we have to fall back to
                  a normal INSERT
                Two latter cases indicate a request for lock upgrade.

  LOCK_delayed_insert protects the list of delayed insert threads and
  is only held for short times. LOCK_delayed_create serializes the
  creation of a new thread, so that only one thread is created for a
  table. It is held while the new thread opens the table, which can
  take long, so lookups of existing threads must not use it. The new
  thread is added to the list only after the table is opened. The
  client must wait for this, as the thread clones the client's
  metadata lock tickets and reports open errors to the client.
  LOCK_delayed_create is global, so creating threads for different
  tables is serialized.

  locks_in_memory and tables_in_use both count the clients of a
  delayed insert thread, at different stages: locks_in_memory from
  find_handler() until get_local_table() has been called, protected
  by LOCK_delayed_insert, and tables_in_use from get_local_table()
  until end_delayed_insert(), protected by Delayed_insert::mutex.
  tables_in_use also tells the thread to lock the table. One counter
  could be enough, but it would need a common mutex which would add
  extra overhead and memory, which would defy the purpose of having
  only one counter.
*/

static
bool delayed_get_table(THD *thd, MDL_ticket *grl_protection_ticket,
                       TABLE_LIST *table_list)
{
  int error;
  Delayed_insert *di;
  DBUG_ENTER("delayed_get_table");

  /* Must be set in the parser */
  DBUG_ASSERT(table_list->db.str);

  /* Find the thread which handles this table. */
  if (!(di= find_handler(thd, table_list)))
  {
    /*
      No match. Create a new thread to handle the table, but
      no more than max_insert_delayed_threads.
    */
    if (delayed_insert_threads >= thd->variables.max_insert_delayed_threads)
      DBUG_RETURN(0);
    THD_STAGE_INFO(thd, stage_creating_delayed_handler);
    mysql_mutex_lock(&LOCK_delayed_create);
    /*
      The first search above was done without LOCK_delayed_create.
      Another thread might have created the handler in between. Search again.
    */
    if (! (di= find_handler(thd, table_list)))
    {
      if (!(di= new Delayed_insert(thd->lex)))
        goto end_create;

      /*
        Annotating delayed inserts is not supported.
      */
      di->thd.variables.binlog_annotate_row_events= 0;

      di->thd.set_db(&table_list->db);
      di->thd.set_query(my_strndup(PSI_INSTRUMENT_ME,
                                   table_list->table_name.str,
                                   table_list->table_name.length,
                                   MYF(MY_WME | ME_FATAL)),
                        table_list->table_name.length, system_charset_info);
      if (di->thd.db.str == NULL || di->thd.query() == NULL)
      {
        /* The error is reported */
	delete di;
        goto end_create;
      }
      di->table_list= *table_list;			// Needed to open table
      /* Replace volatile strings with local copies */
      di->table_list.alias.str=    di->table_list.table_name.str=    di->thd.query();
      di->table_list.alias.length= di->table_list.table_name.length= di->thd.query_length();
      di->table_list.db= Lex_ident_db(di->thd.db);
      /*
        Nulify select_lex because, if the thread that spawned the current one
        disconnects, the select_lex will point to freed memory.
      */
      di->table_list.select_lex= NULL;
      /*
        We need the tickets so that they can be cloned in
        handle_delayed_insert
      */
      MDL_REQUEST_INIT(&di->grl_protection, MDL_key::BACKUP, "", "",
                       MDL_BACKUP_DML, MDL_STATEMENT);
      di->grl_protection.ticket= grl_protection_ticket;
      init_mdl_requests(&di->table_list);
      di->table_list.mdl_request.ticket= table_list->mdl_request.ticket;

      di->lock();
      mysql_mutex_lock(&di->mutex);
      if ((error= mysql_thread_create(key_thread_delayed_insert,
                                      &di->thd.real_id, &connection_attrib,
                                      handle_delayed_insert, (void*) di)))
      {
	DBUG_PRINT("error",
		   ("Can't create thread to handle delayed insert (error %d)",
		    error));
        mysql_mutex_unlock(&di->mutex);
	di->unlock();
	delete di;
	my_error(ER_CANT_CREATE_THREAD, MYF(ME_FATAL), error);
        goto end_create;
      }

      /*
        Wait until table is open unless the handler thread or the connection
        thread has been killed. Note that we in all cases must wait until the
        handler thread has been properly initialized before exiting. Otherwise
        we risk doing clone_ticket() on a ticket that is no longer valid.
      */
      THD_STAGE_INFO(thd, stage_waiting_for_handler_open);
      while (!di->handler_thread_initialized ||
             (!di->thd.killed && !di->table && !thd->killed))
      {
        mysql_cond_wait(&di->cond_client, &di->mutex);
      }
      mysql_mutex_unlock(&di->mutex);
      THD_STAGE_INFO(thd, stage_got_old_table);
      if (thd->killed)
      {
        di->unlock();
        goto end_create;
      }
      if (di->thd.killed)
      {
        if (di->thd.is_error() && ! di->retry)
        {
          /*
            Copy the error message. Note that we don't treat fatal
            errors in the delayed thread as fatal errors in the
            main thread. If delayed thread was killed, we don't
            want to send "Server shutdown in progress" in the
            INSERT THREAD.
          */
          my_message(di->thd.get_stmt_da()->sql_errno(),
                     di->thd.get_stmt_da()->message(),
                     MYF(0));
        }
        di->unlock();
        goto end_create;
      }
      mysql_mutex_lock(&LOCK_delayed_insert);
      delayed_threads.append(di);
      mysql_mutex_unlock(&LOCK_delayed_insert);
    }
    mysql_mutex_unlock(&LOCK_delayed_create);
  }

  mysql_mutex_lock(&di->mutex);
  table_list->table= di->get_local_table(thd);
  mysql_mutex_unlock(&di->mutex);
  if (table_list->table)
  {
    DBUG_ASSERT(! thd->is_error());
    thd->di= di;
  }
  /* Unlock the delayed insert object after its last access. */
  di->unlock();
  DBUG_PRINT("exit", ("table_list->table: %p", table_list->table));
  DBUG_RETURN(thd->is_error());

end_create:
  mysql_mutex_unlock(&LOCK_delayed_create);
  DBUG_PRINT("exit", ("is_error(): %d", thd->is_error()));
  DBUG_RETURN(thd->is_error());
}

static inline
bool memdup_vcol(THD *thd, Virtual_column_info *&vcol)
{
  if (vcol)
  {
    vcol= (Virtual_column_info*)(thd->memdup(vcol, sizeof(*vcol)));
    if (!vcol)
    {
      my_error(ER_OUT_OF_RESOURCES, MYF(0));
      return true;
    }
    vcol->expr= NULL;
  }
  return false;
}

/**
  As we can't let many client threads modify the same TABLE
  structure of the dedicated delayed insert thread, we create an
  own structure for each client thread. This includes a row
  buffer to save the column values and new fields that point to
  the new row buffer. The memory is allocated in the client
  thread and is freed automatically.

  @pre This function is called from the client thread.  Delayed
       insert thread mutex must be acquired before invoking this
       function.

  @return Not-NULL table object on success. NULL in case of an error,
                    which is set in client_thd.
*/

TABLE *Delayed_insert::get_local_table(THD* client_thd)
{
  my_ptrdiff_t adjust_ptrs;
  Field **field,**org_field, *found_next_number_field;
  TABLE *copy;
  TABLE_SHARE *share;
  uchar *bitmap;
  char *copy_tmp;
  uint bitmaps_used;
  Field **default_fields, **virtual_fields;
  uchar *record;
  DBUG_ENTER("Delayed_insert::get_local_table");

  /* First request insert thread to get a lock */
  status=1;
  tables_in_use++;
  if (!thd.lock)				// Table is not locked
  {
    THD_STAGE_INFO(client_thd, stage_waiting_for_handler_lock);
    mysql_cond_signal(&cond);			// Tell handler to lock table
    while (!thd.killed && !thd.lock && ! client_thd->killed)
    {
      mysql_cond_wait(&cond_client, &mutex);
    }
    THD_STAGE_INFO(client_thd, stage_got_handler_lock);
    if (client_thd->killed)
      goto error2;
    if (thd.killed)
    {
      /*
        Check how the insert thread was killed. If it was killed
        by FLUSH TABLES which calls kill_delayed_threads_for_table(),
        then is_error is not set.
        In this case, return without setting an error,
        which means that the insert will be converted to a normal insert.
      */
      if (thd.is_error())
      {
        /*
          Copy the error message. Note that we don't treat fatal
          errors in the delayed thread as fatal errors in the
          main thread. If delayed thread was killed, we don't
          want to send "Server shutdown in progress" in the
          INSERT THREAD.

          The thread could be killed with an error message if
          di->handle_inserts() or di->open_and_lock_table() fails.
        */
        my_message(thd.get_stmt_da()->sql_errno(),
                   thd.get_stmt_da()->message(), MYF(0));
      }
      goto error2;
    }
  }
  share= table->s;

  /*
    Allocate memory for the TABLE object, the field pointers array,
    and one record buffer of reclength size.
    Normally a table has three record buffers of rec_buff_length size,
    which includes alignment bytes. Since the table copy is used for
    creating one record only, the other record buffers and alignment
    are unnecessary.
    As the table will also need to calculate default values and
    expresions, we have to allocate own version of fields. keys and key
    parts. The key and key parts are needed as parse_vcol_defs() changes
    them in case of long hash keys.
  */
  THD_STAGE_INFO(client_thd, stage_allocating_local_table);
  if (!multi_alloc_root(client_thd->mem_root,
                        &copy_tmp, sizeof(*table),
                        &field, (uint) (share->fields+1)*sizeof(Field**),
                        &default_fields,
                        (share->default_fields +
                         share->default_expressions + 1) * sizeof(Field*),
                        &virtual_fields,
                        (share->virtual_fields + 1) * sizeof(Field*),
                        &record, (uint) share->reclength,
                        &bitmap, (uint) share->column_bitmap_size*4,
                        NullS))
    goto error2;

  /* Copy the TABLE object. */
  copy= new (copy_tmp) TABLE;
  *copy= *table;
  copy->vcol_refix_list.empty();
  init_sql_alloc(key_memory_TABLE, &copy->mem_root, TABLE_ALLOC_BLOCK_SIZE, 0,
                 MYF(MY_THREAD_SPECIFIC));

  /* We don't need to change the file handler here */
  /* Assign the pointers for the field pointers array and the record. */
  copy->field= field;
  copy->record[0]= record;
  memcpy((char*) copy->record[0], (char*) table->record[0], share->reclength);
  if (share->default_fields || share->default_expressions)
    copy->default_field= default_fields;
  if (share->virtual_fields)
    copy->vfield= virtual_fields;

  copy->expr_arena= NULL;

  /* Ensure we don't use the table list of the original table */
  copy->pos_in_table_list= 0;

  /* We don't need statistics for insert delayed */
  copy->stats_cb= 0;

  /*
    Make a copy of all fields.
    The copied fields need to point into the copied record. This is done
    by copying the field objects with their old pointer values and then
    "move" the pointers by the distance between the original and copied
    records. That way we preserve the relative positions in the records.
  */
  adjust_ptrs= PTR_BYTE_DIFF(copy->record[0], table->record[0]);
  found_next_number_field= table->found_next_number_field;
  for (org_field= table->field; *org_field; org_field++, field++)
  {
    if (!(*field= (*org_field)->make_new_field(client_thd->mem_root, copy, 1,
                                               0)))
      goto error;
    (*field)->unireg_check= (*org_field)->unireg_check;
    (*field)->invisible= (*org_field)->invisible;
    (*field)->orig_table= copy;			// Remove connection
    (*field)->move_field_offset(adjust_ptrs);	// Point at copy->record[0]

    /*
      The Field* produced by Field::make_new_field is reset to a barebones
      state. Flags that are dependent on the original table need to be
      restored.
    */
    (*field)->flags|=
        ((*org_field)->flags & (LONG_UNIQUE_HASH_FIELD | ON_UPDATE_NOW_FLAG));

    (*field)->invisible= (*org_field)->invisible;
    if (memdup_vcol(client_thd, (*field)->vcol_info))
      goto error;
    if (memdup_vcol(client_thd, (*field)->default_value))
      goto error;
    if (memdup_vcol(client_thd, (*field)->check_constraint))
      goto error;
    if (*org_field == found_next_number_field)
      (*field)->table->found_next_number_field= *field;
  }
  *field=0;

  if (copy_keys_from_share(copy, client_thd->mem_root))
    goto error;

  if (share->virtual_fields || share->default_expressions ||
      share->default_fields)
  {
    bool error_reported= FALSE;
    if (unlikely(parse_vcol_defs(client_thd, client_thd->mem_root, copy,
                                 &error_reported,
                                 VCOL_INIT_DEPENDENCY_FAILURE_IS_WARNING)))
      goto error;

    copy->update_keypart_vcol_info();
  }

  switch_defaults_to_nullable_trigger_fields(copy);

  /* Adjust in_use for pointing to client thread */
  copy->in_use= client_thd;

  /* Adjust lock_count. This table object is not part of a lock. */
  copy->lock_count= 0;

  /* Adjust bitmaps */
  copy->def_read_set.bitmap= (my_bitmap_map*) bitmap;
  copy->def_write_set.bitmap= ((my_bitmap_map*)
                               (bitmap + share->column_bitmap_size));
  create_last_bit_mask(&copy->def_read_set);
  create_last_bit_mask(&copy->def_write_set);
  bitmaps_used= 2;
  if (share->default_fields || share->default_expressions)
  {
    my_bitmap_init(&copy->has_value_set,
                   (my_bitmap_map*) (bitmap +
                                     bitmaps_used*share->column_bitmap_size),
                   share->fields);
  }
  copy->tmp_set.bitmap= 0;                      // To catch errors
  bzero((char*) bitmap, share->column_bitmap_size * bitmaps_used);
  copy->read_set=  &copy->def_read_set;
  copy->write_set= &copy->def_write_set;
  move_root(client_thd->mem_root, &copy->mem_root);
  free_root(&copy->mem_root, 0);

  DBUG_RETURN(copy);

  /* Got fatal error */
 error:
  free_root(&copy->mem_root, 0);
error2:
  tables_in_use--;
  mysql_cond_signal(&cond);                     // Inform thread about abort
  DBUG_RETURN(0);
}


/* Put a question in queue */

static
int write_delayed(THD *thd, TABLE *table, enum_duplicates duplic,
                  LEX_STRING query, bool ignore, bool log_on)
{
  delayed_row *row= 0;
  Delayed_insert *di=thd->di;
  const Discrete_interval *forced_auto_inc;
  size_t user_len, host_len, ip_length;
  DBUG_ENTER("write_delayed");
  DBUG_PRINT("enter", ("query = '%s' length %lu", query.str,
                       (ulong) query.length));

  THD_STAGE_INFO(thd, stage_waiting_for_handler_insert);
  mysql_mutex_lock(&di->mutex);
  while (di->stacked_inserts >= delayed_queue_size && !thd->killed)
    mysql_cond_wait(&di->cond_client, &di->mutex);
  THD_STAGE_INFO(thd, stage_storing_row_into_queue);

  if (thd->killed)
    goto err;

  /*
    Take a copy of the query string, if there is any. The string will
    be free'ed when the row is destroyed. If there is no query string,
    we don't do anything special.
   */

  if (query.str)
  {
    char *str;
    if (!(str= my_strndup(PSI_INSTRUMENT_ME, query.str, query.length,
                          MYF(MY_WME))))
      goto err;
    query.str= str;
  }
  row= new delayed_row(query, duplic, ignore, log_on);
  if (row == NULL)
  {
    my_free(query.str);
    goto err;
  }

  user_len= host_len= ip_length= 0;
  row->user= row->host= row->ip= NULL;
  if (thd->security_ctx)
  {
    if (thd->security_ctx->user)
      user_len= strlen(thd->security_ctx->user) + 1;
    if (thd->security_ctx->host)
      host_len= strlen(thd->security_ctx->host) + 1;
    if (thd->security_ctx->ip)
      ip_length= strlen(thd->security_ctx->ip) + 1;
  }
  /* This can't be THREAD_SPECIFIC as it's freed in delayed thread */
  if (!(row->record= (char*) my_malloc(PSI_INSTRUMENT_ME,
                                       table->s->reclength +
                                       user_len + host_len + ip_length,
                                       MYF(MY_WME))))
    goto err;
  memcpy(row->record, table->record[0], table->s->reclength);

  if (thd->security_ctx)
  {
    if (thd->security_ctx->user)
    {
      row->user= row->record + table->s->reclength;
      memcpy(row->user, thd->security_ctx->user, user_len);
    }
    if (thd->security_ctx->host)
    {
      row->host= row->record + table->s->reclength + user_len;
      memcpy(row->host, thd->security_ctx->host, host_len);
    }
    if (thd->security_ctx->ip)
    {
      row->ip= row->record + table->s->reclength + user_len + host_len;
      memcpy(row->ip, thd->security_ctx->ip, ip_length);
    }
  }
  row->query_id= thd->query_id;
  row->thread_id= thd->thread_id;

  row->start_time=                thd->start_time;
  row->start_time_sec_part=       thd->start_time_sec_part;
  row->query_start_sec_part_used= thd->used & THD::QUERY_START_SEC_PART_USED;
  /*
    those are for the binlog: LAST_INSERT_ID() has been evaluated at this
    time, so record does not need it, but statement-based binlogging of the
    INSERT will need when the row is actually inserted.
    As for SET INSERT_ID, DELAYED does not honour it (BUG#20830).
  */
  row->stmt_depends_on_first_successful_insert_id_in_prev_stmt=
    thd->stmt_depends_on_first_successful_insert_id_in_prev_stmt;
  row->first_successful_insert_id_in_prev_stmt=
    thd->first_successful_insert_id_in_prev_stmt;

  /* Add session variable timezone
     Time_zone object will not be freed even the thread is ended.
     So we can get time_zone object from thread which handling delayed statement.
     See the comment of my_tz_find() for detail.
  */
  if (thd->used & THD::TIME_ZONE_USED)
  {
    row->time_zone = thd->variables.time_zone;
  }
  else
  {
    row->time_zone = NULL;
  }
  /* Copy session variables. */
  row->auto_increment_increment= thd->variables.auto_increment_increment;
  row->auto_increment_offset=    thd->variables.auto_increment_offset;
  row->sql_mode=                 thd->variables.sql_mode;
  row->auto_increment_field_not_null= table->auto_increment_field_not_null;

  /* Copy the next forced auto increment value, if any. */
  if ((forced_auto_inc= thd->auto_inc_intervals_forced.get_next()))
  {
    row->forced_insert_id= forced_auto_inc->minimum();
    DBUG_PRINT("delayed", ("transmitting auto_inc: %lu",
                           (ulong) row->forced_insert_id));
  }

  di->rows.push_back(row);
  di->stacked_inserts++;
  di->status=1;
  if (table->s->blob_fields)
    unlink_blobs(table);
  mysql_cond_signal(&di->cond);

  thread_safe_increment(delayed_rows_in_use,&LOCK_delayed_status);
  mysql_mutex_unlock(&di->mutex);
  DBUG_RETURN(0);

 err:
  delete row;
  mysql_mutex_unlock(&di->mutex);
  DBUG_RETURN(1);
}

/**
  Signal the delayed insert thread that this user connection
  is finished using it for this statement.
*/

static void end_delayed_insert(THD *thd)
{
  DBUG_ENTER("end_delayed_insert");
  Delayed_insert *di=thd->di;
  mysql_mutex_lock(&di->mutex);
  DBUG_PRINT("info",("tables in use: %d",di->tables_in_use));
  if (!--di->tables_in_use || di->thd.killed)
  {						// Unlock table
    di->status=1;
    mysql_cond_signal(&di->cond);
  }
  mysql_mutex_unlock(&di->mutex);
  DBUG_VOID_RETURN;
}


/* We kill all delayed threads when doing flush-tables */

void kill_delayed_threads(void)
{
  DBUG_ENTER("kill_delayed_threads");
  mysql_mutex_lock(&LOCK_delayed_insert); // For unlink from list

  I_List_iterator<Delayed_insert> it(delayed_threads);
  Delayed_insert *di;
  while ((di= it++))
  {
    mysql_mutex_lock(&di->thd.LOCK_thd_kill);
    if (di->thd.killed < KILL_CONNECTION)
      di->thd.set_killed_no_mutex(KILL_CONNECTION);
    di->thd.abort_current_cond_wait(false);
    mysql_mutex_unlock(&di->thd.LOCK_thd_kill);
  }
  mysql_mutex_unlock(&LOCK_delayed_insert); // For unlink from list
  DBUG_VOID_RETURN;
}


/**
  A strategy for the prelocking algorithm which prevents the
  delayed insert thread from opening tables with engines which
  do not support delayed inserts.

  Particularly it allows to abort open_tables() as soon as we
  discover that we have opened a MERGE table, without acquiring
  metadata locks on underlying tables.
*/

class Delayed_prelocking_strategy : public Prelocking_strategy
{
public:
  bool handle_routine(THD *thd, Query_tables_list *prelocking_ctx,
                              Sroutine_hash_entry *rt, sp_head *sp,
                              bool *need_prelocking) override;
  bool handle_table(THD *thd, Query_tables_list *prelocking_ctx,
                            TABLE_LIST *table_list, bool *need_prelocking) override;
  bool handle_view(THD *thd, Query_tables_list *prelocking_ctx,
                           TABLE_LIST *table_list, bool *need_prelocking) override;
};


bool Delayed_prelocking_strategy::handle_table(THD *thd,
             Query_tables_list *prelocking_ctx,
             TABLE_LIST *table_list, bool *need_prelocking)
{
  DBUG_ASSERT(table_list->lock_type == TL_WRITE_DELAYED);

  if (!(table_list->table->file->ha_table_flags() & HA_CAN_INSERT_DELAYED) ||
      table_list->table->s->tmp_table)
  {
    my_error(ER_DELAYED_NOT_SUPPORTED, MYF(0), table_list->table_name.str);
    return TRUE;
  }
  return FALSE;
}


bool Delayed_prelocking_strategy::handle_routine(THD *thd,
               Query_tables_list *prelocking_ctx, Sroutine_hash_entry *rt,
               sp_head *sp, bool *need_prelocking)
{
  /* LEX used by the delayed insert thread has no routines. */
  DBUG_ASSERT(0);
  return FALSE;
}


bool Delayed_prelocking_strategy::
handle_view(THD *thd, Query_tables_list *prelocking_ctx,
            TABLE_LIST *table_list, bool *need_prelocking)
{
  /* We don't open views in the delayed insert thread. */
  DBUG_ASSERT(0);
  return FALSE;
}


/**
   Open and lock table for use by delayed thread and check that
   this table is suitable for delayed inserts.

   @retval FALSE - Success.
   @retval TRUE  - Failure.
*/

bool Delayed_insert::open_and_lock_table()
{
  Delayed_prelocking_strategy prelocking_strategy;

  /*
    Use special prelocking strategy to get ER_DELAYED_NOT_SUPPORTED
    error for tables with engines which don't support delayed inserts.

    We can't do auto-repair in insert delayed thread, as it would hang
    when trying to an exclusive MDL_LOCK on the table during repair
    as the connection thread has a SHARED_WRITE lock.
  */
  if (!(table= open_n_lock_single_table(&thd, &table_list,
                                        TL_WRITE_DELAYED,
                                        MYSQL_OPEN_IGNORE_GLOBAL_READ_LOCK |
                                        MYSQL_OPEN_IGNORE_REPAIR,
                                        &prelocking_strategy)))
  {
    /* If table was crashed, then upper level should retry open+repair */
    retry= table_list.crashed;
    thd.fatal_error();                      // Abort waiting inserts
    return TRUE;
  }

  if (table->triggers || table->check_constraints || table->internal_tables)
  {
    /*
      Table uses triggers, check constraints or sequences. This is not an error,
      but we do not support these with delayed insert. Terminate the delayed
      thread without an error and thus request lock upgrade.
    */
    return TRUE;
  }
  table->copy_blobs= 1;

  table->file->prepare_for_row_logging();
  return FALSE;
}


/*
 * Create a new delayed insert thread
*/

pthread_handler_t handle_delayed_insert(void *arg)
{
  Delayed_insert *di=(Delayed_insert*) arg;
  THD *thd= &di->thd;

  pthread_detach_this_thread();
  /* Add thread to THD list so that's it's visible in 'show processlist' */
  thd->set_start_time();
  server_threads.insert(thd);
  if (abort_loop)
    thd->set_killed(KILL_CONNECTION);
  else
    thd->reset_killed();

  mysql_thread_set_psi_id(thd->thread_id);

  /*
    Wait until the client runs into mysql_cond_wait(),
    where we free it after the table is opened and di linked in the list.
    If we did not wait here, the client might detect the opened table
    before it is linked to the list. It would release LOCK_delayed_create
    and allow another thread to create another handler for the same table,
    since it does not find one in the list.
  */
  mysql_mutex_lock(&di->mutex);
  if (my_thread_init())
  {
    /* Can't use my_error since store_globals has not yet been called */
    thd->get_stmt_da()->set_error_status(ER_OUT_OF_RESOURCES);
    di->handler_thread_initialized= TRUE;
  }
  else
  {
    DBUG_ENTER("handle_delayed_insert");
    if (init_thr_lock())
    {
      thd->get_stmt_da()->set_error_status(ER_OUT_OF_RESOURCES);
      di->handler_thread_initialized= TRUE;
      thd->fatal_error();
      goto err;
    }

    thd->store_globals();

    thd->lex->sql_command= SQLCOM_INSERT;        // For innodb::store_lock()

    /*
      INSERT DELAYED has to use row-based logging because the time at
      which rows are inserted cannot be determined. With
      binlog_format=STATEMENT the client does a normal insert, see
      upgrade_lock_type(). Row format is set unconditionally, as the
      global binlog_format can change while the thread is running.
    */
    thd->set_current_stmt_binlog_format_row();
    /* Don't annotate insert delayed binlog events */
    thd->variables.binlog_annotate_row_events= 0;

    /*
      Clone tickets representing protection against GRL and the lock on
      the target table for the insert and add them to the list of granted
      metadata locks held by the handler thread. This is safe since the
      handler thread is not holding nor waiting on any metadata locks.
    */
    if (thd->mdl_context.clone_ticket(&di->grl_protection) ||
        thd->mdl_context.clone_ticket(&di->table_list.mdl_request))
    {
      thd->release_transactional_locks();
      di->handler_thread_initialized= TRUE;
      goto err;
    }

    /*
      Now that the ticket has been cloned, it is safe for the connection
      thread to exit.
    */
    di->handler_thread_initialized= TRUE;
    di->table_list.mdl_request.ticket= NULL;

    thd->set_query_id(next_query_id());

    if (di->open_and_lock_table())
      goto err;

    /*
      INSERT DELAYED generally expects thd->lex->current_select to be NULL,
      since this is not an attribute of the current thread. This can lead to
      problems if the thread that spawned the current one disconnects.
      current_select will then point to freed memory. But current_select is
      required to resolve the partition function. So, after fulfilling that
      requirement, we set the current_select to 0.
    */
    thd->lex->current_select= NULL;

    /* Tell client that the thread is initialized */
    mysql_cond_signal(&di->cond_client);

    /*
      Inform mdl that it needs to call mysql_lock_abort to abort locks
      for delayed insert.
    */
    thd->mdl_context.set_needs_thr_lock_abort(TRUE);

    di->table->mark_columns_needed_for_insert();
    /* Mark all columns for write as we don't know which columns we get from user */
    bitmap_set_all(di->table->write_set);

    /* Now wait until we get an insert or lock to handle */
    /* We will not abort as long as a client thread uses this thread */

    for (;;)
    {
      if (thd->killed)
      {
        uint lock_count;
        DBUG_PRINT("delayed", ("Insert delayed killed"));
        /*
          Remove this from delay insert list so that no one can request a
          table from this
        */
        mysql_mutex_unlock(&di->mutex);
        mysql_mutex_lock(&LOCK_delayed_insert);
        di->unlink();
        lock_count=di->lock_count();
        mysql_mutex_unlock(&LOCK_delayed_insert);
        mysql_mutex_lock(&di->mutex);
        if (!lock_count && !di->tables_in_use && !di->stacked_inserts &&
            !thd->lock)
          break;					// Time to die
      }

      /* Shouldn't wait if killed or an insert is waiting. */
      DBUG_PRINT("delayed",
                 ("thd->killed: %d  di->status: %d  di->stacked_inserts: %d",
                  thd->killed, di->status, di->stacked_inserts));
      if (!thd->killed && !di->status && !di->stacked_inserts)
      {
        struct timespec abstime;
        set_timespec(abstime, delayed_insert_timeout);

        /* Information for pthread_kill */
        mysql_mutex_unlock(&di->mutex);
        mysql_mutex_lock(&di->thd.mysys_var->mutex);
        di->thd.mysys_var->current_mutex= &di->mutex;
        di->thd.mysys_var->current_cond= &di->cond;
        mysql_mutex_unlock(&di->thd.mysys_var->mutex);
        mysql_mutex_lock(&di->mutex);
        THD_STAGE_INFO(&(di->thd), stage_waiting_for_insert);

        DBUG_PRINT("info",("Waiting for someone to insert rows"));
        while (!thd->killed && !di->status)
        {
          int error;
          mysql_audit_release(thd);
          error= mysql_cond_timedwait(&di->cond, &di->mutex, &abstime);
#ifdef EXTRA_DEBUG
          if (error && error != EINTR && error != ETIMEDOUT)
          {
            fprintf(stderr, "Got error %d from mysql_cond_timedwait\n", error);
            DBUG_PRINT("error", ("Got error %d from mysql_cond_timedwait",
                                 error));
          }
#endif
          if (error == ETIMEDOUT || error == ETIME)
            thd->set_killed(KILL_CONNECTION);
        }
        /* We can't lock di->mutex and mysys_var->mutex at the same time */
        mysql_mutex_unlock(&di->mutex);
        mysql_mutex_lock(&di->thd.mysys_var->mutex);
        di->thd.mysys_var->current_mutex= 0;
        di->thd.mysys_var->current_cond= 0;
        mysql_mutex_unlock(&di->thd.mysys_var->mutex);
        mysql_mutex_lock(&di->mutex);
      }

      /*
        The code depends on that the following ASSERT always hold.
        I don't want to accidently introduce and bugs in the following code
        in this commit, so I leave the small cleaning up of the code to
        a future commit
      */
      DBUG_ASSERT(thd->lock || di->stacked_inserts == 0);

      DBUG_PRINT("delayed",
                 ("thd->killed: %d  di->status: %d  di->stacked_insert: %d  di->tables_in_use: %d  thd->lock: %d",
                  thd->killed, di->status, di->stacked_inserts, di->tables_in_use, thd->lock != 0));

      /*
        This is used to test see what happens if killed is sent before
        we have time to handle the insert requests.
      */
      DBUG_EXECUTE_IF("write_delay_wakeup",
                      if (!thd->killed && di->stacked_inserts)
                        my_sleep(500000);
                      );

      if (di->tables_in_use && ! thd->lock &&
          (!thd->killed || di->stacked_inserts))
      {
        thd->set_query_id(next_query_id());
        /*
          Request for new delayed insert.
          Lock the table, but avoid to be blocked by a global read lock.
          If we got here while a global read lock exists, then one or more
          inserts started before the lock was requested. These are allowed
          to complete their work before the server returns control to the
          client which requested the global read lock. The delayed insert
          handler will close the table and finish when the outstanding
          inserts are done.
        */
        if (! (thd->lock= mysql_lock_tables(thd, &di->table, 1, 0)))
        {
          /* Fatal error */
          thd->set_killed(KILL_CONNECTION);
        }
        mysql_cond_broadcast(&di->cond_client);
      }
      if (di->stacked_inserts)
      {
        delayed_row *row;
        I_List_iterator<delayed_row> it(di->rows);
        my_thread_id cur_thd= di->thd.thread_id;

        while ((row= it++))
        {
          if (cur_thd != row->thread_id)
          {
            mysql_audit_external_lock_ex(&di->thd, row->thread_id,
                row->user, row->host, row->ip, row->query_id,
                di->table->s, F_WRLCK);
            cur_thd= row->thread_id;
          }
        }
        if (di->handle_inserts())
        {
          /* Some fatal error */
          thd->set_killed(KILL_CONNECTION);
        }
      }
      di->status=0;
      if (!di->stacked_inserts && !di->tables_in_use && thd->lock)
      {
        /*
          No one is doing a insert delayed
          Unlock table so that other threads can use it
        */
        MYSQL_LOCK *lock=thd->lock;
        thd->lock=0;
        mysql_mutex_unlock(&di->mutex);
        /*
          We need to release next_insert_id before unlocking. This is
          enforced by handler::ha_external_lock().
        */
        di->table->file->ha_release_auto_increment();
        mysql_unlock_tables(thd, lock);
        trans_commit_stmt(thd);
        di->group_count=0;
        mysql_audit_release(thd);
        /*
          Reset binlog. We can't call ha_reset() for the table as this will
          reset the table maps we have calculated earlier.
        */
        mysql_mutex_lock(&di->mutex);
      }

      /*
        Reset binlog. We can't call ha_reset() for the table as this will
        reset the table maps we have calculated earlier.
      */
      thd->reset_binlog_for_next_statement();

      if (di->tables_in_use)
        mysql_cond_broadcast(&di->cond_client); // If waiting clients
    }

  err:
    DBUG_LEAVE;
  }

  {
    DBUG_ENTER("handle_delayed_insert-cleanup");
    di->table=0;
    mysql_mutex_unlock(&di->mutex);

    /*
      Protect against mdl_locks trying to access open tables
      We use KILL_CONNECTION_HARD here to ensure that
      THD::notify_shared_lock() doesn't try to access open tables after
      this.
    */
    mysql_mutex_lock(&thd->LOCK_thd_data);
    thd->mdl_context.set_needs_thr_lock_abort(0);
    mysql_mutex_unlock(&thd->LOCK_thd_data);
    thd->set_killed(KILL_CONNECTION_HARD);	        // If error

    close_thread_tables(thd);			// Free the table
    thd->release_transactional_locks();
    mysql_cond_broadcast(&di->cond_client);       // Safety

    mysql_mutex_lock(&LOCK_delayed_create);    // Because of delayed_get_table
    mysql_mutex_lock(&LOCK_delayed_insert);
    /*
      di should be unlinked from the thread handler list and have no active
      clients
    */
    delete di;
    mysql_mutex_unlock(&LOCK_delayed_insert);
    mysql_mutex_unlock(&LOCK_delayed_create);

    DBUG_LEAVE;
  }
  my_thread_end();

  return 0;
}


/* Remove all pointers to data for blob fields so that original table doesn't try to free them */

static void unlink_blobs(TABLE *table)
{
  for (Field **ptr=table->field ; *ptr ; ptr++)
  {
    if ((*ptr)->flags & BLOB_FLAG)
      ((Field_blob *) (*ptr))->clear_temporary();
  }
}

/* Free blobs stored in current row */

static void free_delayed_insert_blobs(TABLE *table)
{
  for (Field **ptr=table->field ; *ptr ; ptr++)
  {
    if ((*ptr)->flags & BLOB_FLAG)
      ((Field_blob *) *ptr)->free();
  }
}


/* set value field for blobs to point to data in record */

static void set_delayed_insert_blobs(TABLE *table)
{
  for (Field **ptr=table->field ; *ptr ; ptr++)
  {
    if ((*ptr)->flags & BLOB_FLAG)
    {
      Field_blob *blob= ((Field_blob *) *ptr);
      uchar *data= blob->get_ptr();
      if (data)
        blob->set_value(data);     // Set value.ptr() to point to data
    }
  }
}


bool Delayed_insert::handle_inserts(void)
{
  int error;
  ulong max_rows;
  bool using_ignore= 0, using_opt_replace= 0, using_bin_log;
  delayed_row *row;
  Write_record write;
  DBUG_ENTER("handle_inserts");

  /* Allow client to insert new rows */
  mysql_mutex_unlock(&mutex);

  table->next_number_field=table->found_next_number_field;
  table->use_all_columns();

  THD_STAGE_INFO(&thd, stage_upgrading_lock);
  if (thr_upgrade_write_delay_lock(*thd.lock->locks, delayed_lock,
                                   thd.variables.lock_wait_timeout))
  {
    /*
      This can happen if thread is killed either by a shutdown
      or if another thread is removing the current table definition
      from the table cache.
    */
    my_error(ER_DELAYED_CANT_CHANGE_LOCK, MYF(ME_FATAL | ME_ERROR_LOG),
             table->s->table_name.str);
    goto err;
  }

  THD_STAGE_INFO(&thd, stage_insert);
  max_rows= delayed_insert_limit;
  if (thd.killed || table->s->tdc->flushed)
  {
    thd.set_killed(KILL_SYSTEM_THREAD);
    max_rows= ULONG_MAX;                     // Do as much as possible
  }

  if (table->file->ha_rnd_init_with_error(0))
    goto err;
  /* The binary log may have been closed since the last batch */
  thd.sync_binlog_state_with_binlog_open();
  /*
    We have to call prepare_for_row_logging() as the second call to
    handler_writes() will not have called decide_logging_format.
  */
  table->file->prepare_for_row_logging();
  table->file->prepare_for_modify(true, true);
  /*
    INSERT DELAYED only supports row-based logging. Take the state of
    the binary log once for the whole batch of rows. Each row is only
    logged if binary logging was on in the connection that sent it,
    see delayed_row::log_query.
  */
  using_bin_log= table->file->row_logging && thd.binlog_ready();

  /*
    We can't use row caching when using the binary log because if
    we get a crash, then binary log will contain rows that are not yet
    written to disk, which will cause problems in replication.
  */
  if (!using_bin_log && !table->s->long_unique_table)
    table->file->extra(HA_EXTRA_WRITE_CACHE);

  mysql_mutex_lock(&mutex);

  while ((row=rows.get()))
  {
    int tmp_error;
    stacked_inserts--;
    mysql_mutex_unlock(&mutex);
    memcpy(table->record[0],row->record,table->s->reclength);
    if (table->s->blob_fields)
      set_delayed_insert_blobs(table);

    thd.start_time=row->start_time;
    thd.start_time_sec_part=row->start_time_sec_part;
    thd.used= row->query_start_sec_part_used;
    /*
      To get the exact auto_inc interval to store in the binlog we must not
      use values from the previous interval (of the previous rows).
    */
    DBUG_PRINT("delayed", ("query: '%s'  length: %lu", row->query.str ?
                           row->query.str : "[NULL]",
                           (ulong) row->query.length));
    if (row->query.str)
    {
      /*
        This is the first row of an INSERT statement, as only the first
        row has the query. Release the reserved auto_increment values,
        like a normal INSERT does at the end of the statement. Otherwise
        a forced insert_id (SET insert_id) of this statement would be
        ignored if the previous statement in the same batch reserved
        values. This is done whether binary logging is on or not.
      */
      table->file->ha_release_auto_increment();
    }
    thd.first_successful_insert_id_in_prev_stmt= 
      row->first_successful_insert_id_in_prev_stmt;
    thd.stmt_depends_on_first_successful_insert_id_in_prev_stmt= 
      row->stmt_depends_on_first_successful_insert_id_in_prev_stmt;
    table->auto_increment_field_not_null= row->auto_increment_field_not_null;

    /* Copy the session variables. */
    thd.variables.auto_increment_increment= row->auto_increment_increment;
    thd.variables.auto_increment_offset=    row->auto_increment_offset;
    thd.variables.sql_mode=                 row->sql_mode;

    /* Copy a forced insert_id, if any. */
    if (row->forced_insert_id)
    {
      DBUG_PRINT("delayed", ("received auto_inc: %lu",
                             (ulong) row->forced_insert_id));
      thd.force_one_auto_inc_interval(row->forced_insert_id);
    }

    info.ignore= row->ignore;
    info.handle_duplicates= row->dup;
    if (info.ignore ||
	info.handle_duplicates != DUP_ERROR)
    {
      table->file->extra(HA_EXTRA_IGNORE_DUP_KEY);
      using_ignore=1;
    }
    if (info.handle_duplicates == DUP_REPLACE)
    {
      /* A table with triggers uses a normal insert */
      DBUG_ASSERT(!table->triggers);
      table->file->extra(HA_EXTRA_WRITE_CAN_REPLACE);
      using_opt_replace= 1;
    }
    if (info.handle_duplicates == DUP_UPDATE)
      table->file->extra(HA_EXTRA_INSERT_WITH_UPDATE);
    thd.clear_error(); // reset error for binlog

    tmp_error= 0;
    if (unlikely(table->vfield))
    {
      /*
        Virtual fields were not calculated by caller as the temporary
        TABLE object used had vcol_set empty. Better to calculate them
        here to make the caller faster.
      */
      tmp_error= table->update_virtual_fields(table->file,
                                              VCOL_UPDATE_FOR_WRITE);
    }

    /*
      The rows of one batch can come from statements with and without
      binary logging. handler::binlog_log_row() only logs the row if
      row_logging is set.
    */
    table->file->row_logging= using_bin_log && row->log_query;
    new (&write) Write_record(&thd, table, &info);

    if (unlikely(tmp_error || write.write_record()))
    {
      info.error_count++;				// Ignore errors
      thread_safe_increment(delayed_insert_errors,&LOCK_delayed_status);
      row->log_query= 0;
    }

    if (using_ignore)
    {
      using_ignore=0;
      table->file->extra(HA_EXTRA_NO_IGNORE_DUP_KEY);
    }
    if (using_opt_replace)
    {
      using_opt_replace= 0;
      table->file->extra(HA_EXTRA_WRITE_CANNOT_REPLACE);
    }

    if (table->s->blob_fields)
      free_delayed_insert_blobs(table);
    thread_safe_decrement(delayed_rows_in_use,&LOCK_delayed_status);
    thread_safe_increment(delayed_insert_writes,&LOCK_delayed_status);
    mysql_mutex_lock(&mutex);

    /*
      Reset the table->auto_increment_field_not_null as it is valid for
      only one row.
    */
    table->auto_increment_field_not_null= FALSE;

    delete row;
    /*
      Let READ clients do something once in a while
      We should however not break in the middle of a multi-line insert
      if we have binary logging enabled as we don't want other commands
      on this table until all entries has been processed
    */
    if (group_count++ >= max_rows && (row= rows.head()) &&
	(!(row->log_query & using_bin_log)))
    {
      group_count=0;
      if (stacked_inserts || tables_in_use)	// Let these wait a while
      {
	if (tables_in_use)
          mysql_cond_broadcast(&cond_client);   // If waiting clients
	THD_STAGE_INFO(&thd, stage_reschedule);
        mysql_mutex_unlock(&mutex);
	if (unlikely((error=table->file->extra(HA_EXTRA_NO_CACHE))))
	{
	  /* This should never happen */
	  table->file->print_error(error,MYF(0));
	  sql_print_error("%s", thd.get_stmt_da()->message());
          DBUG_PRINT("error", ("HA_EXTRA_NO_CACHE failed in loop"));
	  goto err;
	}
	query_cache_invalidate3(&thd, table, 1);
	if (thr_reschedule_write_lock(*thd.lock->locks,
                                thd.variables.lock_wait_timeout))
	{
          /* This is not known to happen. */
          my_error(ER_DELAYED_CANT_CHANGE_LOCK,
                   MYF(ME_FATAL | ME_ERROR_LOG),
                   table->s->table_name.str);
          goto err;
	}
	if (!using_bin_log && !table->s->long_unique_table)
	  table->file->extra(HA_EXTRA_WRITE_CACHE);
        mysql_mutex_lock(&mutex);
	THD_STAGE_INFO(&thd, stage_insert);
      }
      if (tables_in_use)
        mysql_cond_broadcast(&cond_client);     // If waiting clients
    }
  }

  table->file->ha_rnd_end();

  if (WSREP((&thd)))
    thd_proc_info(&thd, "Insert done");
  else
    thd_proc_info(&thd, 0);
  mysql_mutex_unlock(&mutex);

  /*
    We need to flush the pending event when using row-based
    replication since the flushing normally done in binlog_query() is
    not done last in the statement: for delayed inserts, the insert
    statement is logged *before* all rows are inserted.

    We can flush the pending event without checking the thd->lock
    since the delayed insert *thread* is not inside a stored function
    or trigger.

    TODO: Move the logging to last in the sequence of rows.
  */
  /* The last row may have turned row logging off */
  table->file->row_logging= using_bin_log;
  if (using_bin_log &&
      thd.binlog_flush_pending_rows_event(TRUE,
                                          table->file->row_logging_has_trans))
    goto err;

  if (unlikely((error=table->file->extra(HA_EXTRA_NO_CACHE))))
  {						// This shouldn't happen
    table->file->print_error(error,MYF(0));
    sql_print_error("%s", thd.get_stmt_da()->message());
    DBUG_PRINT("error", ("HA_EXTRA_NO_CACHE failed after loop"));
    goto err;
  }
  query_cache_invalidate3(&thd, table, 1);
  mysql_mutex_lock(&mutex);
  DBUG_RETURN(0);

 err:
#ifndef DBUG_OFF
  max_rows= 0;                                  // For DBUG output
#endif
  /* Remove all not used rows */
  mysql_mutex_lock(&mutex);
  while ((row=rows.get()))
  {
    if (table->s->blob_fields)
    {
      memcpy(table->record[0],row->record,table->s->reclength);
      set_delayed_insert_blobs(table);
      free_delayed_insert_blobs(table);
    }
    delete row;
    thread_safe_increment(delayed_insert_errors,&LOCK_delayed_status);
    stacked_inserts--;
#ifndef DBUG_OFF
    max_rows++;
#endif
  }
  DBUG_PRINT("error", ("dropped %lu rows after an error", max_rows));
  thread_safe_increment(delayed_insert_errors, &LOCK_delayed_status);
  DBUG_RETURN(1);
}
#endif /* EMBEDDED_LIBRARY */

/***************************************************************************
  Store records in INSERT ... SELECT *
***************************************************************************/


/*
  make insert specific preparation and checks after opening tables

  SYNOPSIS
    mysql_insert_select_prepare()
    thd         thread handler

  RETURN
  0   OK
  > 0 Error
  < 0 Ok, ignore insert
*/

int mysql_insert_select_prepare(THD *thd, select_result *sel_res)
{
  int res;
  LEX *lex= thd->lex;
  SELECT_LEX *select_lex= lex->first_select_lex();
  bool cache_insert_values= false;
  DBUG_ENTER("mysql_insert_select_prepare");

  /*
    SELECT_LEX do not belong to INSERT statement, so we can't add WHERE
    clause if table is VIEW
  */

  if ((res= mysql_prepare_insert(thd, lex->query_tables, lex->field_list, 0,
                                 lex->update_list, lex->value_list,
                                 lex->duplicates, lex->ignore,
                                 &select_lex->where, TRUE, &cache_insert_values)))
    DBUG_RETURN(res);

  /*
    If sel_res is not empty, it means we have items in returning_list.
    So we prepare the list now
  */
  if (sel_res)
    sel_res->prepare(lex->returning()->returning_list, NULL);

  DBUG_ASSERT(select_lex->leaf_tables.elements != 0);
  List_iterator<TABLE_LIST> ti(select_lex->leaf_tables);
  TABLE_LIST *table;
  uint insert_tables;

  if (select_lex->first_cond_optimization)
  {
    /* Back up leaf_tables list. */
    Query_arena *arena= thd->stmt_arena, backup;
    arena= thd->activate_stmt_arena_if_needed(&backup);  // For easier test

    insert_tables= select_lex->insert_tables;
    while ((table= ti++) && insert_tables--)
    {
      select_lex->leaf_tables_exec.push_back(table);
      table->tablenr_exec= table->table->tablenr;
      table->map_exec= table->table->map;
      table->maybe_null_exec= table->table->maybe_null;
    }
    if (arena)
      thd->restore_active_arena(arena, &backup);
  }
  ti.rewind();
  /*
    exclude first table from leaf tables list, because it belong to
    INSERT
  */
  /* skip all leaf tables belonged to view where we are insert */
  insert_tables= select_lex->insert_tables;
  while ((table= ti++) && insert_tables--)
    ti.remove();

  DBUG_RETURN(0);
}


select_insert::select_insert(THD *thd_arg, TABLE_LIST *table_list_par,
                             TABLE *table_par,
                             List<Item> *fields_par,
                             List<Item> *update_fields,
                             List<Item> *update_values,
                             enum_duplicates duplic,
                             bool ignore_check_option_errors,
                             select_result *result,
                             Write_record *write):
  select_result_interceptor(thd_arg),
  sel_result(result),
  table_list(table_list_par), table(table_par), fields(fields_par),
  write(write),
  autoinc_value_of_last_inserted_row(0),
  create_info(0),
  insert_into_view(table_list_par && table_list_par->view != 0)
{
  bzero((char*) &info,sizeof(info));
  info.handle_duplicates= duplic;
  info.ignore= ignore_check_option_errors;
  info.update_fields= update_fields;
  info.update_values= update_values;
  info.view= (table_list_par->view ? table_list_par : 0);
  info.table_list= table_list_par;
}


select_create::select_create(THD *thd_arg, TABLE_LIST *table_arg,
                             Table_specification_st *create_info_par,
                             Alter_info *alter_info_arg,
                             List<Item> &select_fields,enum_duplicates duplic,
                             bool ignore,
                             TABLE_LIST *select_tables_arg,
                             Write_record *write):
  select_insert(thd_arg, table_arg, NULL, &select_fields, 0, 0, duplic,
                ignore, NULL, write),
  select_tables(select_tables_arg),
  alter_info(alter_info_arg),
  m_plock(NULL), exit_done(0),
  saved_tmp_table_share(0)
{
  create_info= create_info_par;
  DBUG_ASSERT(create_info->default_table_charset);
  bzero(&ddl_log_state_create, sizeof(ddl_log_state_create));
  bzero(&ddl_log_state_rm, sizeof(ddl_log_state_rm));
  create_info->ddl_log_state_rm= &ddl_log_state_rm;
  create_info->ddl_log_state_create= &ddl_log_state_create;
}


int
select_insert::prepare(List<Item> &values, SELECT_LEX_UNIT *u)
{
  LEX *lex= thd->lex;
  int res= 0;
  table_map map= 0;
  SELECT_LEX *lex_current_select_save= lex->current_select;
  DBUG_ENTER("select_insert::prepare");

  unit= u;

  /*
    Since table in which we are going to insert is added to the first
    select, LEX::current_select should point to the first select while
    we are fixing fields from insert list.
  */
  lex->current_select= lex->first_select_lex();

  res= (setup_returning_fields(thd, table_list) ||
        setup_fields(thd, Ref_ptr_array(), values, MARK_COLUMNS_READ, 0, 0,
                     0) ||
        check_insert_fields(thd, table_list, *fields, values,
                            !insert_into_view, 1, &map));

  if (!res)
  {
     /*
        Check that all colN=exprN pairs are compatible for assignment, e.g.:
          INSERT INTO t1 (col1, col2) VALUES (expr1, expr2);
          INSERT INTO t1 SET col1=expr1, col2=expr2;
     */
     res= table_list->table->check_assignability_opt_fields(*fields, values,
                                                            lex->ignore);
  }

  if (!res && fields->elements)
  {
    Abort_on_warning_instant_set aws(thd,
                                     !info.ignore && thd->is_strict_mode());
    res= check_that_all_fields_are_given_values(thd, table_list->table,
                                                table_list);
  }

  if (info.handle_duplicates == DUP_UPDATE && !res)
  {
    Name_resolution_context *context= &lex->first_select_lex()->context;
    Name_resolution_context_state ctx_state;

    /* Save the state of the current name resolution context. */
    ctx_state.save_state(context, table_list);

    /* Perform name resolution only in the first table - 'table_list'. */
    table_list->next_local= 0;
    context->resolve_in_table_list_only(table_list);

    lex->first_select_lex()->no_wrap_view_item= TRUE;
    res= res ||
      check_update_fields(thd, context->table_list,
                          *info.update_fields, *info.update_values,
                          /*
                            In INSERT SELECT ON DUPLICATE KEY UPDATE col=x
                            'x' can legally refer to a non-inserted table.
                            'x' is not even resolved yet.
                           */
                          true,
                          &map);
    lex->first_select_lex()->no_wrap_view_item= FALSE;
    /*
      When we are not using GROUP BY and there are no ungrouped
      aggregate functions we can refer to other tables in the ON
      DUPLICATE KEY part.  We use next_name_resolution_table
      destructively, so check it first (views?)
    */
    DBUG_ASSERT (!table_list->next_name_resolution_table);
    if (lex->first_select_lex()->group_list.elements == 0 &&
        !lex->first_select_lex()->with_sum_func)
    {
      /*
        We must make a single context out of the two separate name
        resolution contexts : the INSERT table and the tables in the
        SELECT part of INSERT ... SELECT.  To do that we must
        concatenate the two lists
      */  
      table_list->next_name_resolution_table= 
        ctx_state.get_first_name_resolution_table();
    }

    res= res || setup_fields(thd, Ref_ptr_array(), *info.update_values,
                             MARK_COLUMNS_READ, 0, NULL, 0,
                             THD_WHERE::UPDATE_CLAUSE) ||
                /*
                  Check that all col=expr pairs are compatible for assignment in
                    INSERT INTO t1 SELECT ... FROM t2
                      ON DUPLICATE KEY UPDATE col=expr [, col=expr]
                */
                TABLE::check_assignability_explicit_fields(*info.update_fields,
                                                           *info.update_values,
                                                           lex->ignore);
    if (!res)
    {
      /*
        Traverse the update values list and substitute fields from the
        select for references (Item_ref objects) to them. This is done in
        order to get correct values from those fields when the select
        employs a temporary table.
      */
      List_iterator<Item> li(*info.update_values);
      Item *item;

      while ((item= li++))
      {
        item->transform(thd, &Item::update_value_transformer,
                        (uchar*)lex->current_select);
      }
    }

    /* Restore the current context. */
    ctx_state.restore_state(context, table_list);
  }

  lex->current_select= lex_current_select_save;
  if (res)
    DBUG_RETURN(1);
  /*
    if it is INSERT into join view then check_insert_fields already found
    real table for insert
  */
  table= table_list->table;

  /*
    Is table which we are changing used somewhere in other parts of
    query
  */
  if (unique_table(thd, table_list, table_list->next_global, 0))
  {
    /* Using same table for INSERT and SELECT */
    lex->current_select->options|= OPTION_BUFFER_RESULT;
    lex->current_select->join->select_options|= OPTION_BUFFER_RESULT;
  }
  else if (!(lex->current_select->options & OPTION_BUFFER_RESULT) &&
           thd->locked_tables_mode <= LTM_LOCK_TABLES &&
           !table->s->long_unique_table)
  {
    /*
      We must not yet prepare the result table if it is the same as one of the 
      source tables (INSERT SELECT). The preparation may disable 
      indexes on the result table, which may be used during the select, if it
      is the same table (Bug #6034). Do the preparation after the select phase
      in select_insert::prepare2().
      We won't start bulk inserts at all if this statement uses functions or
      should invoke triggers since they may access to the same table too.
    */
    table->file->ha_start_bulk_insert((ha_rows) 0);
  }
  restore_default_record_for_insert(table);
  table->reset_default_fields();
  table->next_number_field=table->found_next_number_field;

#ifdef HAVE_REPLICATION
  if (thd->rgi_slave &&
      (info.handle_duplicates == DUP_UPDATE) &&
      (table->next_number_field != NULL) &&
      rpl_master_has_bug(thd->rgi_slave->rli, RPL_BUG_MYSQL_24432,
                         TRUE, NULL, NULL))
    DBUG_RETURN(1);
#endif

  thd->cuted_fields=0;

  if (prepare_for_replace(table, info.handle_duplicates, info.ignore))
    DBUG_RETURN(1);

  if (info.handle_duplicates == DUP_REPLACE &&
      (!table->triggers || !table->triggers->has_delete_triggers()))
    table->file->extra(HA_EXTRA_WRITE_CAN_REPLACE);
  if (info.handle_duplicates == DUP_UPDATE)
    table->file->extra(HA_EXTRA_INSERT_WITH_UPDATE);
  thd->abort_on_warning= !info.ignore && thd->is_strict_mode();
  res= (table_list->prepare_where(thd, 0, TRUE) ||
        table_list->prepare_check_option(thd));

  if (!res)
  {
     table->prepare_triggers_for_insert_stmt_or_event();
     table->mark_columns_needed_for_insert();
  }
  new (write) Write_record(thd, table, &info, sel_result);

  DBUG_RETURN(res);
}


/*
  Finish the preparation of the result table.

  SYNOPSIS
    select_insert::prepare2()
    void

  DESCRIPTION
    If the result table is the same as one of the source tables
    (INSERT SELECT), the result table is not finally prepared at the
    join prepare phase.  Do the final preparation now.

  RETURN
    0   OK
*/

int select_insert::prepare2(JOIN *)
{
  DBUG_ENTER("select_insert::prepare2");
  switch_to_nullable_trigger_fields(*fields, table);
  if (table->validate_default_values_of_unset_fields(thd))
    DBUG_RETURN(1);
  if (thd->lex->describe)
    DBUG_RETURN(0);
  if (thd->lex->current_select->options & OPTION_BUFFER_RESULT &&
      thd->locked_tables_mode <= LTM_LOCK_TABLES &&
      !table->s->long_unique_table)
    table->file->ha_start_bulk_insert((ha_rows) 0);

  /* Same as the other variants of INSERT */
  if (sel_result &&
      sel_result->send_result_set_metadata(
                              thd->lex->returning()->returning_list,
                              Protocol::SEND_NUM_ROWS | Protocol::SEND_EOF))
    DBUG_RETURN(1);
  DBUG_RETURN(0);
}


void select_insert::reset_for_next_ps_execution()
{
  /* select_insert/select_create are never re-used in prepared statement */
  DBUG_ASSERT(0);
}

select_insert::~select_insert()
{
  DBUG_ENTER("~select_insert");
  sel_result= NULL;
  if (table && table->is_created())
  {
    table->next_number_field=0;
    table->auto_increment_field_not_null= FALSE;
    table->file->ha_reset();
  }
  thd->count_cuted_fields= CHECK_FIELD_IGNORE;
  thd->abort_on_warning= 0;
  DBUG_VOID_RETURN;
}


int select_insert::send_data(List<Item> &values)
{
  DBUG_ENTER("select_insert::send_data");
  bool error=0;
  bool trg_skip_row= false;

  thd->count_cuted_fields= CHECK_FIELD_WARN;	// Calculate cuted fields
  if (store_values(values, &trg_skip_row))
    DBUG_RETURN(1);
  thd->count_cuted_fields= CHECK_FIELD_ERROR_FOR_NULL;
  if (unlikely(thd->is_error()))
  {
    table->auto_increment_field_not_null= FALSE;
    DBUG_RETURN(1);
  }

  if (table_list)                               // Not CREATE ... SELECT
  {
    switch (table_list->view_check_option(thd, info.ignore)) {
    case VIEW_CHECK_SKIP:
      DBUG_RETURN(0);
    case VIEW_CHECK_ERROR:
      DBUG_RETURN(1);
    }
  }

  if (!trg_skip_row)
    error= write->write_record();
  table->auto_increment_field_not_null= FALSE;

  if (likely(!error) && !trg_skip_row)
  {
    if (table->triggers || info.handle_duplicates == DUP_UPDATE)
    {
      /*
        Restore fields of the record since it is possible that they were
        changed by ON DUPLICATE KEY UPDATE clause.
    
        If triggers exist then they can modify some fields which were not
        originally touched by INSERT ... SELECT, so we have to restore
        their original values for the next row.
      */
      restore_default_record_for_insert(table);
    }
    if (table->next_number_field)
    {
      /*
        If no value has been autogenerated so far, we need to remember the
        value we just saw, we may need to send it to client in the end.
      */
      if (thd->first_successful_insert_id_in_cur_stmt == 0) // optimization
        autoinc_value_of_last_inserted_row= 
          table->next_number_field->val_int();
      /*
        Clear auto-increment field for the next record, if triggers are used
        we will clear it twice, but this should be cheap.
      */
      table->next_number_field->reset();
    }
  }
  DBUG_RETURN(error);
}


bool select_insert::store_values(List<Item> &values, bool *trg_skip_row)
{
  DBUG_ENTER("select_insert::store_values");
  bool error;

  table->reset_default_fields();
  if (fields->elements)
    error= fill_record_n_invoke_before_triggers(thd, table, *fields, values,
                                                true, TRG_EVENT_INSERT,
                                                trg_skip_row);
  else
    error= fill_record_n_invoke_before_triggers(thd, table, table->field_to_fill(),
                                                values, true, TRG_EVENT_INSERT,
                                                trg_skip_row);

  DBUG_RETURN(error);
}

bool select_insert::prepare_eof(bool in_create_table, bool org_table_dropped)
{
  int error;
  // make sure any ROW format pending event is logged in the same binlog cache
  bool const trans_table= (thd->is_current_stmt_binlog_format_row() &&
                           table->file->row_logging) ?
    table->file->row_logging_has_trans :
    table->file->has_transactions_and_rollback();
  bool changed;
  bool binary_logged= 0;
  killed_state killed_status= thd->killed;

  DBUG_ENTER("select_insert::prepare_eof");
  DBUG_PRINT("enter", ("trans_table: %d, table_type: '%s'",
                       trans_table, table->file->table_type()));

  /****************************************************************************

    NOTE: if you change here be aware that almost the same code is in
     select_insert::abort_result_set().

  ****************************************************************************/

  error= IF_WSREP(thd->wsrep_cs().current_error(), 0) ? -1 :
    (thd->locked_tables_mode <= LTM_LOCK_TABLES) ?
    table->file->ha_end_bulk_insert() : 0;

  if (likely(!error) && unlikely(thd->is_error()))
    error= thd->get_stmt_da()->sql_errno();

  if (unlikely(finalize_replace(table, info.handle_duplicates, info.ignore)))
    DBUG_RETURN(1);
  if (error <= 0)
  {
    /* Don't convert the warning to error in case
    statistics updation fails */
    Abort_on_warning_instant_set save_abort_on_warning(thd, false);
    error= table->file->extra(HA_EXTRA_END_COPY);
    if (error == HA_ERR_FOUND_DUPP_KEY)
    {
      uint key_nr= table->file->get_dup_key(error);
      if ((int)key_nr >= 0 && key_nr < table->s->keys)
        print_keydup_error(table, &table->key_info[key_nr], MYF(0));
    }
  }
  table->file->extra(HA_EXTRA_NO_IGNORE_DUP_KEY);
  table->file->extra(HA_EXTRA_WRITE_CANNOT_REPLACE);

  if (likely((changed= (info.copied || info.deleted || info.updated))))
  {
    /*
      We must invalidate the table in the query cache before binlog writing
      and ha_autocommit_or_rollback.
    */
    query_cache_invalidate3(thd, table, 1);
  }

  if (thd->transaction->stmt.modified_non_trans_table)
    thd->transaction->all.modified_non_trans_table= TRUE;
  thd->transaction->all.m_unsafe_rollback_flags|=
    (thd->transaction->stmt.m_unsafe_rollback_flags & THD_TRANS::DID_WAIT);

  DBUG_ASSERT(trans_table || !changed || 
              thd->transaction->stmt.modified_non_trans_table);

  /*
    Write to binlog before committing transaction in case of inserts.
    No statement will be written by the binlog_query() below in RBR
    mode.  All the events are in the transaction cache and will be
    written when ha_autocommit_or_rollback() is issued below.

    Note that CREATE TEMPORARY TABLE ... SELECT is binlogged here.
    In this case in_create_table = 1 and table->s->tmp_table is set.
  */

  if (thd->binlog_ready_or_union() &&
      (!in_create_table ||
       ((table->s->tmp_table && thd->binlog_create_tmp_table() &&
         !table->s->is_gtt()))) &&
       (likely(!error) ||
        (!in_create_table &&
         (thd->transaction->stmt.modified_non_trans_table ||
          thd->log_current_statement()))))
  {
    int errcode= 0;
    int res;
    if (likely(!error))
      thd->clear_error();
    else
      errcode= query_error_code(thd, killed_status == NOT_KILLED);
    /*
      StatementBinlog forces statement format, so that a statement that
      created history partitions is logged even if it wrote no rows
      (MDEV-25477). This is only done for INSERT ... SELECT:
      can_rollback_data() is true for CREATE ... SELECT, as the new
      table is dropped on failure. It is also only done if
      OPTION_BINLOG_THIS_STMT is set and no row event is pending. For
      INSERT ... SELECT the option is only set when history partitions
      are created, which means that a base table is written and a row
      event is pending. So this never logs a statement that reads a
      temporary table that is not logged.
    */
    StatementBinlog stmt_binlog(thd, !can_rollback_data() &&
                                thd->binlog_need_stmt_format(trans_table));
    res= thd->binlog_query(THD::ROW_QUERY_TYPE,
                           thd->query(), thd->query_length(),
                           trans_table, FALSE, FALSE, errcode);
    if (res > 0)
      goto error_with_cleanup;

    if ((binary_logged= res == 0 || !table->s->tmp_table))
    {
      if (in_create_table)
        table->s->table_creation_was_logged= 1;
    }
    else if (changed && thd->is_current_stmt_binlog_format_row())
    {
      /*
        binary_logged is only false for a temporary table. The statement
        was logged in row format, but row events are not written for
        temporary tables. In effect, the table creation was not logged
        and no rows were logged.
        Mark the table as not logged, so that later statements using it
        in combination with other tables are logged in row format.
      */
      table->mark_as_not_binlogged();
    }
  }
  else if (changed)
    table->mark_as_not_binlogged();

  if (org_table_dropped && !binary_logged && likely(!error))
  {
    /*
      CREATE OR REPLACE dropped a logged temporary table and the new table
      was not logged. Log the drop of the old table.
    */
    if (binlog_drop_replaced_tmp_table(thd, table))
      goto error_with_cleanup;
  }

  if (likely(!error))
  {
    table->file->ha_release_auto_increment();
    DBUG_RETURN(false);                         // All good
  }

  table->file->print_error(error, MYF(0));
error_with_cleanup:
  table->file->ha_release_auto_increment();
  DBUG_RETURN(true);                            // Fatal error
}


bool select_insert::send_ok_packet() {
  char  message[160];                           /* status message */
  ulonglong row_count;                          /* rows affected */
  ulonglong id;                                 /* last insert-id */
  DBUG_ENTER("select_insert::send_ok_packet");

  if (info.ignore)
    my_snprintf(message, sizeof(message), ER(ER_INSERT_INFO),
                (ulong) info.records, (ulong) (info.records - info.copied),
                (long) thd->get_stmt_da()->current_statement_warn_count());
  else
    my_snprintf(message, sizeof(message), ER(ER_INSERT_INFO),
                (ulong) info.records, (ulong) (info.deleted + info.updated),
                (long) thd->get_stmt_da()->current_statement_warn_count());

  row_count= info.copied + info.deleted +
    ((thd->client_capabilities & CLIENT_FOUND_ROWS) ?
     info.touched : info.updated);

  id= (thd->first_successful_insert_id_in_cur_stmt > 0) ?
    thd->first_successful_insert_id_in_cur_stmt :
    (thd->arg_of_last_insert_id_function ?
     thd->first_successful_insert_id_in_prev_stmt :
     (info.copied ? autoinc_value_of_last_inserted_row : 0));

  /*
    Client expects an EOF/OK packet If LEX::has_returning and if result set
    meta was sent. See explanation for other variants of INSERT.
  */
  if (sel_result)
    sel_result->send_eof();
  else
    ::my_ok(thd, row_count, id, message);

  DBUG_RETURN(false);
}

bool select_insert::send_eof()
{
  bool res;
  DBUG_ENTER("select_insert::send_eof");
  res= (prepare_eof(0,0) || (!suppress_my_ok && send_ok_packet()));
  DBUG_RETURN(res);
}

void select_insert::abort_result_set()
{
  bool binary_logged= 0;
  DBUG_ENTER("select_insert::abort_result_set");
  /*
    If the creation of the table failed (due to a syntax error, for
    example), no table will have been opened and therefore 'table'
    will be NULL. In that case, we still need to execute the rollback
    and the end of the function.

    If it fail due to inability to insert in multi-table view for example,
    table will be assigned with view table structure, but that table will
    not be opened really (it is dummy to check fields types & Co).
   */
  if (table && table->file->is_open())
  {
  /****************************************************************************

    NOTE: if you change here be aware that almost the same code is in
     select_insert::prepare_eof().

  ****************************************************************************/
    bool changed, transactional_table;
    /*
      If we are not in prelocked mode, we end the bulk insert started
      before.
    */
    if (thd->locked_tables_mode <= LTM_LOCK_TABLES)
      table->file->ha_end_bulk_insert();

    finalize_replace(table, info.handle_duplicates, info.ignore);
    table->file->extra(HA_EXTRA_NO_IGNORE_DUP_KEY);
    table->file->extra(HA_EXTRA_WRITE_CANNOT_REPLACE);
    if (table->file->extra(HA_EXTRA_ABORT_COPY) == HA_ERR_ROLLBACK)
      thd->transaction_rollback_request= true;
    /*
      If at least one row has been inserted/modified and will stay in
      the table (the table doesn't have transactions) we must write to
      the binlog (and the error code will make the slave stop).

      For many errors (example: we got a duplicate key error while
      inserting into a MyISAM table), no row will be added to the table,
      so passing the error to the slave will not help since there will
      be an error code mismatch (the inserts will succeed on the slave
      with no error).

      If table creation failed, the number of rows modified will also be
      zero, so no check for that is made.
    */
    if ((changed= (info.copied || info.deleted || info.updated)))
    {
      /*
        We must invalidate the table in the query cache before binlog writing
        and ha_autocommit_or_rollback.
      */
      query_cache_invalidate3(thd, table, 1);
    }
    transactional_table= table->file->has_transactions_and_rollback();
    if (!create_info &&
        (thd->transaction->stmt.modified_non_trans_table ||
         thd->log_current_statement()))
    {
      if (!can_rollback_data())
        thd->transaction->all.modified_non_trans_table= TRUE;

      if (thd->binlog_ready())
      {
        StatementBinlog stmt_binlog(thd, !can_rollback_data() &&
                                    thd->binlog_need_stmt_format(transactional_table));
        int errcode= query_error_code(thd, thd->killed == NOT_KILLED);
        int res;
        /* error of writing binary log is ignored */
        res= thd->binlog_query(THD::ROW_QUERY_TYPE, thd->query(),
                               thd->query_length(),
                               transactional_table, FALSE, FALSE, errcode);
        binary_logged= res == 0 || !table->s->tmp_table;
      }
      if (changed)
      {
        if (!binary_logged)
          table->mark_as_not_binlogged();
        query_cache_invalidate3(thd, table, 1);
      }
      else
        thd->tmp_table_binlog_handled= 1;        // tmp table not changed
    }
    DBUG_ASSERT(transactional_table || !changed || create_info ||
		thd->transaction->stmt.modified_non_trans_table ||
                thd->transaction->all.modified_non_trans_table);

    table->file->ha_release_auto_increment();
  }

  DBUG_VOID_RETURN;
}


/***************************************************************************
  CREATE TABLE (SELECT) ...
***************************************************************************/

Field *Item::create_field_for_create_select(MEM_ROOT *root, TABLE *table)
{
  static const Tmp_field_param param(false, false, false, false, false, false);
  Tmp_field_src src;
  return create_tmp_field_ex(root, table, &src, &param);
}

void select_create::recover_rm_table() const
{
  const LEX_CSTRING *table_name= table_case_name(create_info,
                                                 &table_list->table_name);
  quick_rm_table(thd, create_info->db_type, &table_list->db,
                 table_name, QRMT_DEFAULT);
}

/**
  Create table from lists of fields and items (or just return TABLE
  object for pre-opened existing table).

  @param thd           [in]     Thread object
  @param create_info   [in]     Create information (like MAX_ROWS, ENGINE or
                                temporary table flag)
  @param create_table  [in]     Pointer to TABLE_LIST object providing database
                                and name for table to be created or to be open
  @param alter_info    [in/out] Initial list of columns and indexes for the
                                table to be created
  @param items         [in]     List of items which should be used to produce
                                rest of fields for the table (corresponding
                                fields will be added to the end of
                                alter_info->create_list)
  @param lock          [out]    Pointer to the MYSQL_LOCK object for table
                                created will be returned in this parameter.
                                Since this table is not included in THD::lock
                                caller is responsible for explicitly unlocking
                                this table.
  @param hooks         [in]     Hooks to be invoked before and after obtaining
                                table lock on the table being created.

  @note
    This function assumes that either table exists and was pre-opened and
    locked at open_and_lock_tables() stage (and in this case we just emit
    error or warning and return pre-opened TABLE object) or an exclusive
    metadata lock was acquired on table so we can safely create, open and
    lock table in it (we don't acquire metadata lock if this create is
    for temporary table).

  @note
    Since this function contains some logic specific to CREATE TABLE ...
    SELECT it should be changed before it can be used in other contexts.

  @retval non-zero  Pointer to TABLE object for table created or opened
  @retval 0         Error
*/

TABLE *select_create::create_table_from_items(THD *thd, List<Item> *items,
                                              MYSQL_LOCK **lock)
{
  TABLE tmp_table;		// Used during 'Create_field()'
  TABLE_SHARE share;
  TABLE *table= 0;
  alter_info->select_field_count= items->elements;
  /* Add selected items to field list */
  List_iterator_fast<Item> it(*items);
  Item *item;
  bool save_table_creation_was_logged;
  DBUG_ENTER("select_create::create_table_from_items");

  tmp_table.reset();
  tmp_table.s= &share;
  init_tmp_table_share(thd, &share, "", 0, "", "", true);
  tmp_table.in_use= thd;

  if (!(thd->variables.option_bits & OPTION_EXPLICIT_DEF_TIMESTAMP))
    promote_first_timestamp_column(&alter_info->create_list);

  DBUG_EXECUTE_IF("simulate_fail_in_create_table_from_items1",
                  { my_error(ER_INTERNAL_ERROR, MYF(0), "debug");
                   DBUG_RETURN(0);
                  });

  while ((item=it++))
  {
    Create_field *cr_field;
    Field *tmp_field= item->create_field_for_create_select(thd->mem_root,
                                                           &tmp_table);

    if (!tmp_field)
      DBUG_RETURN(NULL);

    Field *table_field;

    switch (item->type())
    {
      /*
        We have to take into account both the real table's fields and
        pseudo-fields used in trigger's body. These fields are used
        to copy defaults values later inside constructor of
        the class Create_field.
      */
    case Item::FIELD_ITEM:
    case Item::TRIGGER_FIELD_ITEM:
      table_field= ((Item_field *) item)->field;
      break;
    default:
      table_field= NULL;
    }

    if (!(cr_field= (new (thd->mem_root)
                     Create_field(thd, tmp_field, table_field))))
      DBUG_RETURN(NULL);
    /*
      rather inconsistently we copy constant defaults and compression
      from the original field, but not default expression or check constraint
    */
    if (table_field && table_field->default_value &&
        !table_field->default_value->expr->const_item())
      cr_field->default_value= 0;
    cr_field->check_constraint= 0;

    if (item->maybe_null())
      cr_field->flags &= ~NOT_NULL_FLAG;
    alter_info->create_list.push_back(cr_field, thd->mem_root);
  }

  if (create_info->fix_create_fields(thd, alter_info, *table_list))
    DBUG_RETURN(NULL);

  /*
    Item*::type_handler() always returns pointers to
    type_handler_{time2|datetime2|timestamp2} no matter what
    the current mysql56_temporal_format says.
    Let's convert them according to mysql56_temporal_format.
    QQ: This perhaps should eventually be fixed to have Item*::type_handler()
    respect mysql56_temporal_format, and remove the upgrade from here.
  */
  Create_field::upgrade_data_types(alter_info->create_list);

  if (create_info->check_fields(thd, alter_info,
                                table_list->table_name,
                                table_list->db))
    DBUG_RETURN(NULL);

  DEBUG_SYNC(thd,"create_table_select_before_create");

  /* Check if LOCK TABLES + CREATE OR REPLACE of existing normal table */
  if (thd->locked_tables_mode && table_list->table &&
      !create_info->tmp_table())
  {
    /* Remember information about the locked table */
    create_info->pos_in_locked_tables=
      table_list->table->pos_in_locked_tables;
    create_info->mdl_ticket= table_list->table->mdl_ticket;
  }

  /*
    Create and lock table.

    Note that we either creating (or opening existing) temporary table or
    creating base table on which name we have exclusive lock. So code below
    should not cause deadlocks or races.

    We don't log the statement, it will be logged later.

    If this is a HEAP table, the automatic DELETE FROM which is written to the
    binlog when a HEAP table is opened for the first time since startup, must
    not be written: 1) it would be wrong (imagine we're in CREATE SELECT: we
    don't want to delete from it) 2) it would be written before the CREATE
    TABLE, which is a wrong order. So we keep binary logging disabled when we
    open_table().
  */

  if (!mysql_create_table_no_lock(thd, &ddl_log_state_create, &ddl_log_state_rm,
                                  create_info, alter_info, NULL,
                                  C_ORDINARY_CREATE, table_list))
  {
    DEBUG_SYNC(thd,"create_table_select_before_open");

    /*
      If we had a temporary table or a table used with LOCK TABLES,
      it was closed by mysql_create()
    */
    table_list->table= 0;

    if (!create_info->tmp_table())
    {
      Open_table_context ot_ctx(thd, MYSQL_OPEN_REOPEN);
      TABLE_LIST::enum_open_strategy save_open_strategy;
      bool error;

      /* Force the newly created table to be opened */
      save_open_strategy= table_list->open_strategy;
      table_list->open_strategy= TABLE_LIST::OPEN_NORMAL;
      if (!table_list->mdl_request.ticket)
        table_list->mdl_request.ticket= create_info->mdl_ticket;
      DBUG_ASSERT(table_list->mdl_request.ticket);

      DBUG_EXECUTE_IF("simulate_fail_in_create_table_from_items2",
                      { my_error(ER_INTERNAL_ERROR, MYF(0), "debug");
                       DBUG_RETURN(0);
                      });

      /*
        Here we open the destination table, on which we already have
        an exclusive metadata lock. For a global temporary table this
        creates the GTT instance.
      */
      error= open_table(thd, table_list, &ot_ctx);
      table_list->open_strategy= save_open_strategy;

      if (error)
      {
        /* Newly created table will be deleted in abort_result_set() */
        DBUG_ASSERT(thd->is_error() && table_list->table == 0);
        DBUG_RETURN(0);
      }
      else if (create_info->is_gtt())
      {
        /*
          The GTT instance is created here and not in open_tables(), so
          the transaction participant has to be registered here
        */
        thd->register_gtt_participant_if_needed();
      }
      /* Restore */
    }
    else
    {
      /*
        The pointer to the newly created temporary table has been stored in
        table->create_info.
      */
      table_list->table= create_info->table;
      if (!table_list->table)
      {
        /*
          This shouldn't happen as creation of temporary table should make
          it preparable for open. Anyway we can't drop temporary table if
          we are unable to find it.
        */
        DBUG_ASSERT(0);
      }
      table_list->table->pos_in_table_list= table_list;
    }
  }
  else
    table_list->table= 0;                     // Create failed
  
  if (unlikely(!(table= table_list->table)))
  {
    if (likely(!thd->is_error()))             // CREATE ... IF NOT EXISTS
      my_ok(thd);                             //   succeed, but did nothing
    DBUG_RETURN(NULL);
  }

  DEBUG_SYNC(thd,"create_table_select_before_lock");

  table->reginfo.lock_type=TL_WRITE;

  /*
    Ensure that decide_logging_format(), called by postlock() below,
    works with temporary tables that will be logged later if needed.
  */
  save_table_creation_was_logged= table->s->table_creation_was_logged;
  table->s->table_creation_was_logged= !table->s->is_gtt() ? 1 : 0;

  /*
    mysql_lock_tables() below should never fail with request to reopen table
    since it won't wait for the table lock (we have exclusive metadata lock on
    the table) and thus can't get aborted.
  */
  if (unlikely(!((*lock)= mysql_lock_tables(thd, &table, 1, 0)) ||
               postlock(thd, &table)))
  {
    /* purecov: begin tested */
    /*
      This can happen in innodb when you get a deadlock when using same table
      in insert and select or when you run out of memory.
      It can also happen if there was a conflict in
      THD::decide_logging_format()
    */
    if (!thd->is_error())
      my_error(ER_CANT_LOCK, MYF(0), my_errno);
    if (*lock)
    {
      mysql_unlock_tables(thd, *lock);
      *lock= 0;
    }
    table->s->table_creation_was_logged= save_table_creation_was_logged;

    drop_open_table(thd, table, &table_list->db, &table_list->table_name);
    /* Table is deleted. We don't have to delete it again */
    ddl_log_update_phase(&ddl_log_state_create, DDL_LOG_FINAL_PHASE);

    DBUG_RETURN(NULL);
    /* purecov: end */
  }
  table->s->table_creation_was_logged= save_table_creation_was_logged;
  if (!table->s->tmp_table)
    table->file->prepare_for_row_logging();

  /*
    If slave is converting a statement event to row events, log the original
    create statement as an annotated row
  */
#ifdef HAVE_REPLICATION
  if (thd->slave_thread && opt_replicate_annotate_row_events &&
      thd->is_current_stmt_binlog_format_row())
    thd->variables.binlog_annotate_row_events= 1;
#endif
  DBUG_RETURN(table);
}


/*
  For row-based replication, the CREATE-SELECT statement is written
  in two pieces: the first one contain the CREATE TABLE statement
  necessary to create the table and the second part contain the rows
  that should go into the table.

  For non-temporary tables, the start of the CREATE-SELECT
  implicitly commits the previous transaction, and all events
  forming the statement will be stored the transaction cache. At end
  of the statement, the entire statement is committed as a
  transaction, and all events are written to the binary log.

  On the master, the table is locked for the duration of the
  statement, but since the CREATE part is replicated as a simple
  statement, there is no way to lock the table for accesses on the
  slave.  Hence, we have to hold on to the CREATE part of the
  statement until the statement has finished.
*/
int select_create::postlock(THD *thd, TABLE **tables)
{
  /*
    NOTE: for row format CREATE TABLE must be logged before row data.
  */

  /*
    decide_logging_format() is not called when the tables are opened
    (MYSQL_OPEN_IGNORE_LOGGING_FORMAT), as the table to create may then
    still be a GTT that CREATE OR REPLACE replaces, which would force
    row format. Decide the format here, with the final tables, before
    any rows are read.
  */
  int error;
  TABLE_LIST *save_next_global= table_list->next_global;
  table_list->next_global= select_tables;
  error= thd->decide_logging_format(table_list);
  table_list->next_global= save_next_global;

  if (unlikely(error))
    return error;

  /*
    The binlog format is now decided. With row-based replication, start
    a statement transaction before anything is written to the binary
    log, so that the CREATE TABLE and the rows are logged in one
    transaction.
  */
  if (!thd->lex->tmp_table() &&
      thd->is_current_stmt_binlog_format_row() &&
      thd->binlog_ready_no_wsrep())
  {
    thd->binlog_start_trans_and_stmt();
  }

  TABLE const *const table = *tables;
  /*
    A GTT is logged in Table_specification_st::finalize_create_table(),
    when the statement has succeeded
  */
  if (thd->is_current_stmt_binlog_format_row() && !table->s->tmp_table)
    return binlog_show_create_table(thd, *tables, create_info);
  return 0;
}


int
select_create::prepare(List<Item> &_values, SELECT_LEX_UNIT *u)
{
  List<Item> values(_values, thd->mem_root);
  MYSQL_LOCK *extra_lock= NULL;
  DBUG_ENTER("select_create::prepare");

  unit= u;

  if (!(table= create_table_from_items(thd, &values, &extra_lock)))
  {
    /* abort() deletes table */
    DBUG_RETURN(-1);
  }

  if (create_info->tmp_table())
  {
    /*
      When the temporary table was created & opened in create_table_impl(),
      the table's TABLE_SHARE (and thus TABLE) object was also linked to THD
      temporary tables lists. So, we must temporarily remove it from the
      list to keep them inaccessible from inner statements.
      e.g. CREATE TEMPORARY TABLE `t1` AS SELECT * FROM `t1`;
    */
    saved_tmp_table_share= thd->save_tmp_table_share(table_list->table);
  }

  if (extra_lock)
  {
    DBUG_ASSERT(m_plock == NULL);

    if (create_info->tmp_table())
      m_plock= &m_lock;
    else
      m_plock= &thd->extra_lock;

    *m_plock= extra_lock;
  }

  if (table->s->fields < values.elements)
  {
    my_error(ER_WRONG_VALUE_COUNT_ON_ROW, MYF(0), 1L);
    DBUG_RETURN(-1);
  }

  /* First field to copy */
  field= table->field+table->s->fields;

  /* Mark all fields that are given values */
  for (uint n= values.elements; n; )
  {
    if ((*--field)->invisible >= INVISIBLE_SYSTEM)
      continue;
    n--;
    bitmap_set_bit(table->write_set, (*field)->field_index);
  }

  table->next_number_field=table->found_next_number_field;

  restore_record(table,s->default_values);      // Get empty record
  thd->cuted_fields=0;
  if (prepare_for_replace(table, info.handle_duplicates, info.ignore))
    DBUG_RETURN(1);
  if (info.handle_duplicates == DUP_REPLACE &&
      (!table->triggers || !table->triggers->has_delete_triggers()))
    table->file->extra(HA_EXTRA_WRITE_CAN_REPLACE);
  if (info.handle_duplicates == DUP_UPDATE)
    table->file->extra(HA_EXTRA_INSERT_WITH_UPDATE);
  if (thd->locked_tables_mode <= LTM_LOCK_TABLES &&
      !table->s->long_unique_table && !table->s->hlindexes())
  {
    table->file->ha_start_bulk_insert((ha_rows) 0);
    if (thd->lex->duplicates == DUP_ERROR)
    {
      static_assert(int{HA_EXTRA_BEGIN_ALTER_IGNORE_COPY} ==
                    int{HA_EXTRA_BEGIN_COPY} + 1, "");
      table->file->extra(ha_extra_function(int{HA_EXTRA_BEGIN_COPY} +
                                           thd->lex->ignore));
    }
    table->file->extra(HA_EXTRA_WRITE_CACHE);
  }
  thd->abort_on_warning= !info.ignore && thd->is_strict_mode();
  if (check_that_all_fields_are_given_values(thd, table, table_list))
    DBUG_RETURN(1);
  table->mark_columns_needed_for_insert();
  // Mark table as used
  table->query_id= thd->query_id;
  new (write) Write_record(thd, table, &info, sel_result);
  DBUG_RETURN(0);
}


int binlog_show_create_table(THD *thd, TABLE *table,
                             Table_specification_st *create_info)
{
  /*
    Note 1: In RBR mode, we generate a CREATE TABLE statement for the
    created table by calling show_create_table().  In the event of an error,
    nothing should be written to the binary log, even if the table is
    non-transactional; therefore we pretend that the generated CREATE TABLE
    statement is for a transactional table.  The event will then be put in the
    transaction cache, and any subsequent events (e.g., table-map events and
    binrow events) will also be put there.  We can then use
    ha_autocommit_or_rollback() to either throw away the entire kaboodle of
    events, or write them to the binary log.

    We write the CREATE TABLE statement here and not in prepare()
    since there potentially are sub-selects or accesses to information
    schema that will do a close_thread_tables(), destroying the
    statement transaction cache.

    Note 2: For a GTT, the rows of the instance are never logged. The
    CREATE of the definition is written directly to the binary log by
    Table_specification_st::finalize_create_table(), after all rows
    are inserted. A failed statement does not log anything.
  */
  int result= 0;

  /*
    We have to log the query if the normal binlog is open or if we are using
    Galera, which has it's own binlog if the normal binlog is not used.
  */
  if (thd->binlog_ready())
  {
    DBUG_ASSERT(thd->is_current_stmt_binlog_format_row() ||
                table->s->is_gtt());
    StringBuffer<2048> query(system_charset_info);
    TABLE_LIST tmp_table_list;
    int errcode;

    tmp_table_list.reset();
    tmp_table_list.table = table;

    result= show_create_table(thd, &tmp_table_list, &query,
                              create_info, WITH_DB_NAME);
    DBUG_ASSERT(result == 0); /* show_create_table() always return 0 */

    errcode= query_error_code(thd, thd->killed == NOT_KILLED);
    result= thd->binlog_query(THD::STMT_QUERY_TYPE,
                              query.ptr(), query.length(),
                              /* is_trans */ TRUE,
                              /* direct */ table->s->is_gtt(),
                              /* suppress_use */ FALSE,
                              errcode) > 0;
  }
#ifdef WITH_WSREP
  if (thd->wsrep_trx().active())
  {
    WSREP_DEBUG("transaction already started for CTAS");
  }
  else
  {
    wsrep_start_transaction(thd, thd->wsrep_next_trx_id());
  }
#endif
  return result;
}


/**
   Log CREATE TABLE to binary log

   @param thd   Thread handler
   @param table Log create statement for this table

   This function is called from ALTER TABLE for a shared table converted
   to a not shared table.
*/

bool binlog_create_table(THD *thd, TABLE *table, bool replace)
{
  Table_specification_st create_info;
  bool result;
  ulonglong save_option_bits;

  /* Don't log temporary tables in row or mixed format */
  if (table->s->tmp_table && !thd->binlog_create_tmp_table())
    return 0;
  if (!thd->binlog_table_should_be_logged(&table->s->db))
    return 0;

  /*
    We have to use ROW format to ensure that future row inserts will be
    logged. For temporary tables this means the table will not be binlogged
    anymore.
  */
  thd->set_current_stmt_binlog_format_row();
  table->file->prepare_for_row_logging();

  create_info.lex_start();
  save_option_bits= thd->variables.option_bits;
  if (replace)
    create_info.set(DDL_options_st::OPT_OR_REPLACE);
  /* Ensure we write ENGINE=xxx and CHARSET=... to binary log */
  create_info.used_fields|= (HA_CREATE_USED_ENGINE |
                             HA_CREATE_USED_DEFAULT_CHARSET);
  /* Ensure we write all engine options to binary log */
  create_info.used_fields|= HA_CREATE_PRINT_ALL_OPTIONS;
  result= binlog_show_create_table(thd, table, &create_info) != 0;
  thd->variables.option_bits= save_option_bits;
  return result;
}


/**
   Log DROP TABLE to binary log

   @param thd     Thread handler
   @param table   Log drop statement for this table
   @param comment Optional comment to add to the logged statement
   @param force   Log the drop even if the table creation was not logged

   This function is called from ALTER TABLE for a shared table converted
   to a not shared table and from binlog_drop_replaced_tmp_table().
*/

bool binlog_drop_table(THD *thd, TABLE *table, const LEX_CSTRING &comment,
                       bool force)
{
  StringBuffer<2048> query(system_charset_info);
  /* Don't log temporary tables if creation was not logged */
  if (!table->s->table_creation_was_logged && !force)
    return 0;
  if (!thd->binlog_table_should_be_logged(&table->s->db))
    return 0;

  query.append(STRING_WITH_LEN("DROP "));
  if (table->s->tmp_table)
    query.append(STRING_WITH_LEN("TEMPORARY "));
  query.append(STRING_WITH_LEN("TABLE IF EXISTS "));
  append_identifier(thd, &query, &table->s->db);
  query.append('.');
  append_identifier(thd, &query, &table->s->table_name);
  if (comment.str)
    query.append(comment);

  return thd->binlog_query(THD::STMT_QUERY_TYPE,
                           query.ptr(), query.length(),
                           /* is_trans */ TRUE,
                           /* direct */ FALSE,
                           /* suppress_use */ TRUE,
                           0) > 0;
}


/**
   Log the drop of a logged temporary table that was replaced by
   CREATE OR REPLACE TEMPORARY TABLE with a table that is not logged

   @param thd     Thread handler
   @param table   The new table. It has the name of the dropped table.

   The creation of the old table was logged, so the replica has it.
   The new table is not logged, so the drop of the old table is logged
   to remove the old table on the replica.
*/

bool binlog_drop_replaced_tmp_table(THD *thd, TABLE *table)
{
  DBUG_ASSERT(table);
  return binlog_drop_table(thd, table, generated_for_hidden_create, true);
}


bool select_create::store_values(List<Item> &values, bool *trg_skip_row)
{
  return fill_record_n_invoke_before_triggers(thd, table, field, values,
                                              true, TRG_EVENT_INSERT,
                                              trg_skip_row);
}


bool select_create::send_eof()
{
  DBUG_ENTER("select_create::send_eof");

  /*
    The routine that writes the statement in the binary log
    is in select_insert::prepare_eof(). For that reason, we
    mark the flag at this point.
  */
  if (table->s->tmp_table)
    thd->transaction->stmt.mark_created_temp_table();

  if (thd->slave_thread)
    thd->variables.binlog_annotate_row_events= 0;

  debug_crash_here("ddl_log_create_before_binlog");

  /*
    In case of crash, we have to add DROP TABLE to the binary log as
    the CREATE TABLE will already be logged if we are not using row based
    replication.
  */
  if (thd->is_current_stmt_binlog_format_stmt() &&
      create_info->table_was_deleted)
  {
    if (ddl_log_state_create.is_active())       // Not temporary table
      ddl_log_update_phase(&ddl_log_state_create, DDL_CREATE_TABLE_PHASE_LOG);
    /*
      We can ignore if we replaced an old table as ddl_log_state_create will
      now handle the logging of the drop if needed.
    */
    ddl_log_complete(&ddl_log_state_rm);
  }

  debug_crash_here("ddl_log_create_before_prepare_eof");
  if (prepare_eof(1, create_info->org_tmp_table_dropped))
  {
    abort_result_set();
    DBUG_RETURN(true);
  }
  debug_crash_here("ddl_log_create_after_prepare_eof");

  if (table->s->is_local_tmp_table())
  {
    /*
      Now is good time to add the new table to THD temporary tables list.
      But, before that we need to check if same table got created by the sub-
      statement.
    */
    if (thd->find_tmp_table_share(table->s->table_cache_key.str,
                                  table->s->table_cache_key.length,
                                  TMP_TABLE_LOCAL))
    {
      my_error(ER_TABLE_EXISTS_ERROR, MYF(0), table->alias.c_ptr());
      abort_result_set();
      DBUG_RETURN(true);
    }
    else
    {
      DBUG_ASSERT(saved_tmp_table_share);
      thd->restore_tmp_table_share(saved_tmp_table_share);
    }
  }
  else
  {
    bool trans_table;

    /*
      Do an implicit commit at end of statement for non-temporary
      tables.  This can fail, but we should unlock the table
      nevertheless.
    */

#ifdef WITH_WSREP
    if (WSREP(thd) && !table->s->tmp_table &&
        table->file->partition_ht()->db_type == DB_TYPE_INNODB)
    {
      if (thd->wsrep_trx_id() == WSREP_UNDEFINED_TRX_ID)
      {
        wsrep_start_transaction(thd, thd->wsrep_next_trx_id());
      }
      DBUG_ASSERT(thd->wsrep_trx_id() != WSREP_UNDEFINED_TRX_ID);
      WSREP_DEBUG("CTAS key append for trx: %" PRIu64 " thd %llu query %lld ",
                  thd->wsrep_trx_id(), thd->thread_id, thd->query_id);

      /*
        For CTAS, append table level exclusive key for created table
        and table level shared key for selected table.
      */
      int rcode= wsrep_append_table_keys(thd, table_list, table_list,
              WSREP_SERVICE_KEY_EXCLUSIVE);
      rcode= rcode || wsrep_append_table_keys(thd, nullptr, select_tables,
              WSREP_SERVICE_KEY_SHARED);
      if (rcode)
      {
        DBUG_PRINT("wsrep", ("row key failed: %d", rcode));
        WSREP_ERROR("Appending table key for CTAS failed: %s, %d",
                    (wsrep_thd_query(thd)) ?
                    wsrep_thd_query(thd) : "void", rcode);
        abort_result_set();
        DBUG_RETURN(true);
      }
      /* If commit fails, we should be able to reset the OK status. */
      thd->get_stmt_da()->set_overwrite_status(true);
    }
#endif /* WITH_WSREP */

    /*
      If are using statement based replication the table will be deleted here
      in case of a crash as we can't use xid to check if the query was logged
    */

    /*
      As this is a CREATE ... SELECT, we have to use the transaction cache
      when using row logging. See handler::prepare_for_row_logging().
    */
    trans_table= (table->file->row_logging ? 1 :
                  table->file->has_transactions_and_rollback());

    if (create_info->finalize_create_table(thd, table_list, NullS, 0,
                                           trans_table))
    {
      abort_result_set();
      DBUG_RETURN(true);
    }
    create_info->end_create_table(thd, table_list, 0);

#ifdef WITH_WSREP
    if (WSREP(thd))
    {
      thd->get_stmt_da()->set_overwrite_status(FALSE);
      mysql_mutex_lock(&thd->LOCK_thd_data);
      if (wsrep_current_error(thd))
      {
        WSREP_DEBUG("select_create commit failed, thd: %llu err: %s %s",
                    thd->thread_id,
                    wsrep_thd_transaction_state_str(thd),
                    wsrep_thd_query(thd));
        mysql_mutex_unlock(&thd->LOCK_thd_data);
        abort_result_set();
        DBUG_RETURN(true);
      }
      mysql_mutex_unlock(&thd->LOCK_thd_data);
    }
#endif /* WITH_WSREP */

    /* Log changed table to ddl log */
    backup_log_info ddl_log;
    bzero(&ddl_log, sizeof(ddl_log));
    ddl_log.query= { C_STRING_WITH_LEN("CREATE") };
    if ((ddl_log.org_partitioned= (create_info->db_type == partition_hton)))
      ddl_log.org_storage_engine_name= create_info->new_storage_engine_name;
    else
      lex_string_set(&ddl_log.org_storage_engine_name,
                     ha_resolve_storage_engine_name(create_info->db_type));
    ddl_log.org_database=   table_list->db;
    ddl_log.org_table=      table_list->table_name;
    ddl_log.org_table_id=   create_info->tabledef_version;
    backup_log_ddl(&ddl_log);
  }

  /*
    exit_done must only be set after last potential call to
    abort_result_set().
  */
  exit_done= 1;                                 // Avoid double calls

  send_ok_packet();

  /* m_plock is the lock for the newly created table */

  DBUG_ASSERT(m_plock && *m_plock);
  if (m_plock)
  {
    MYSQL_LOCK *lock= *m_plock;
    *m_plock= NULL;
    m_plock= NULL;

    /*
      A global temporary table is not locked by LOCK TABLES. The MDL
      locks of the replaced table are released by
      Sql_cmd_create_table_like::execute() at end of statement.
    */
    if (create_info->pos_in_locked_tables && !create_info->is_gtt())
    {
      DBUG_ASSERT(create_info->pos_in_locked_tables->table == 0);

      /*
        We have created a table that was originally locked and then deleted.
        We should add back the lock to ensure that all tables in the
        thd->open_list are locked!
      */
      table->mdl_ticket= create_info->mdl_ticket;

      /* The following should never fail, except if out of memory */
      if (!thd->locked_tables_list.restore_lock(thd,
                                                create_info->
                                                pos_in_locked_tables,
                                                table, lock,
                                                create_info->table_was_deleted))
        lock= 0;                              // Lock merged
    }
    if (lock)
    {
      /* Remove the temporary lock that was added for the new table */
      mysql_unlock_tables(thd, lock);
    }
  }
  DBUG_RETURN(false);
}


/*
  Count number of tables without rollback that are changed by the
  statement, not counting skip_table.
  This code loops over the same tables as THD::binlog_write_table_maps().
  A non-transactional temporary table is never locked, so it is never
  counted.
*/

uint THD::count_tables_without_rollback(const TABLE *skip_table)
{
  MYSQL_LOCK *locks[2], **locks_end= locks;
  uint found= 0;
  DBUG_ENTER("THD::count_tables_without_rollback");

  if ((*locks_end= extra_lock))
    locks_end++;
  if ((*locks_end= lock))
    locks_end++;

  for (MYSQL_LOCK **cur_lock= locks ; cur_lock < locks_end ; cur_lock++)
  {
    TABLE **const end_ptr= (*cur_lock)->table + (*cur_lock)->table_count;
    for (TABLE **table_ptr= (*cur_lock)->table;
         table_ptr != end_ptr ;
         ++table_ptr)
    {
      TABLE *table= *table_ptr;
      if (table != skip_table &&
          table->reginfo.lock_type >= TL_FIRST_WRITE &&
          !table->file->has_transactions_and_rollback())
        found++;
    }
  }
  DBUG_RETURN(found);
}


void select_create::abort_result_set()
{
  BINLOG_STATE save;
  DBUG_ENTER("select_create::abort_result_set");

  /*
    Avoid double calls, could happen in case of out of memory on cleanup
    or if binary logging fails.
  */
  if (exit_done)
    DBUG_VOID_RETURN;
  exit_done= 1;

  /*
    In select_insert::abort_result_set() we roll back the statement, including
    truncating the transaction cache of the binary log. To do this, we
    pretend that the statement is transactional, even though it might
    be the case that it was not.

    We roll back the statement prior to deleting the table and prior
    to releasing the lock on the table, since there might be potential
    for failure if the rollback is executed after the drop or after
    unlocking the table.

    We also roll back the statement regardless of whether the creation
    of the table succeeded or not, since we need to reset the binary
    log state.
    
    However if there was an original table that was deleted, as part of
    create or replace table, then we must log the statement.
  */

  thd->tmp_disable_binlog(&save, BINLOG_STATE_TMP_DISABLED);
  select_insert::abort_result_set();
  thd->transaction->stmt.modified_non_trans_table= FALSE;
  thd->reenable_binlog(&save);

  /*
    In the error case, we remove any partially created table. So clear any
    incident event generates due to cache error, as it no longer relevant.
  */
  binlog_clear_incident(thd);

  if (table)
  {
    bool tmp_table=    table->s->is_local_tmp_table();
    bool gtt_instance= table->s->is_gtt_instance();
    bool non_transactional_table_updated;
    /*
      CREATE SELECT failed. Remove all row events and clear caches if
      there is no other non-transactional tables than the current one or
      if all tables are transactional.
      If there are non transactional tables used in triggers, we have
      to write the create table + drop table together with all the other
      table changes to the binlog.
    */
    if (!(non_transactional_table_updated=
          thd->count_tables_without_rollback(table) != 0))
      thd->binlog_remove_rows_events();

    if (tmp_table)
    {
      DBUG_ASSERT(saved_tmp_table_share);
      thd->restore_tmp_table_share(saved_tmp_table_share);
    }

    finalize_replace(table, info.handle_duplicates, info.ignore);
    table->file->extra(HA_EXTRA_NO_IGNORE_DUP_KEY);
    table->file->extra(HA_EXTRA_WRITE_CANNOT_REPLACE);
    table->auto_increment_field_not_null= FALSE;

    if (m_plock)
    {
      /* Unlock the original table */
      mysql_unlock_tables(thd, *m_plock);
      *m_plock= NULL;
      m_plock= NULL;
    }

    debug_crash_here("ddl_log_create_before_drop_open_table");
    drop_open_table(thd, table, &table_list->db, &table_list->table_name);

    if (gtt_instance)
    {
      /*
        We dropped the GTT instance. Also remove the GTT definition
        that was created by this statement.
      */
      tdc_remove_table(thd, table_list->db.str, table_list->table_name.str);
      recover_rm_table();
    }

    /* Table is deleted. We don't have to delete it again */
    ddl_log_update_phase(&ddl_log_state_create, DDL_LOG_FINAL_PHASE);

    table=0;                                    // Safety
    if (thd->log_current_statement())
    {
      if (thd->binlog_ready_no_wsrep())
      {
        /* Remove logging of drop, create + insert rows */
        if (!non_transactional_table_updated)
          binlog_reset_cache(thd);
      }
      else if (!tmp_table && create_info->table_was_deleted)
      {
        backup_log_info ddl_log;
        bzero(&ddl_log, sizeof(ddl_log));
        ddl_log.query= { C_STRING_WITH_LEN("DROP_AFTER_CREATE") };
        ddl_log.org_partitioned= (create_info->db_type == partition_hton);
        ddl_log.org_storage_engine_name= create_info->org_storage_engine_name;
        ddl_log.org_database=     table_list->db;
        ddl_log.org_table=        table_list->table_name;
        ddl_log.org_table_id=     create_info->tabledef_version;
        backup_log_ddl(&ddl_log);
      }
    }
    else if (mysql_bin_log.is_open() && non_transactional_table_updated &&
             !thd->is_current_stmt_binlog_format_row())
    {
      /* Binlog failed create .. select with side effects */
      int errcode= query_error_code(thd, thd->killed == NOT_KILLED);
      (void) thd->binlog_query(THD::ROW_QUERY_TYPE, thd->query(),
                               thd->query_length(),
                               0, FALSE, FALSE, errcode);
    }
  }
  create_info->revert_create_table(thd, table_list);

  if (create_info->table_was_deleted)
  {
    /* Unlock locked table that was dropped by CREATE. */
    (void) trans_rollback_stmt(thd);
    thd->locked_tables_list.unlock_locked_table(thd, create_info->mdl_ticket);
  }
  else if (create_info->pos_in_locked_tables)
    create_info->finalize_locked_tables(thd, true /* failed */);

  DBUG_VOID_RETURN;
}
