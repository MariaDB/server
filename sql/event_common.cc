/* Copyright (c) 2005, 2010, Oracle and/or its affiliates.
   Copyright (c) 2012, 2026, MariaDB plc.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1335  USA */

#include "mariadb.h"                          /* NO_EMBEDDED_ACCESS_CHECKS */

#include <my_alloc.h>              // MEM_ROOT
#include "event_common.h"
#include "event_db_repository.h"   // enum enum_events_table_field
#include "log.h"                   // sql_print_warning
#include "records.h"               // READ_RECORD
#include "sp.h"                    // load_charset
#include "sp_head.h"               // SP_TYPE_PROCEDURE
#include "mysql/psi/mysql_sp.h"    // MYSQL_DROP_SP
#include "sql_base.h"              // MYSQL_LOCK_IGNORE_TIMEOUT
#include "sql_class.h"             // THD
#include "sql_db.h"                // get_default_db_collation
#include "sql_show.h"              // append_definer()


/**************************************************************************
  Event_creation_ctx implementation.
**************************************************************************/

bool
Event_creation_ctx::load_from_db(THD *thd,
                                 MEM_ROOT *event_mem_root,
                                 const char *db_name,
                                 const char *event_name,
                                 TABLE *event_tbl,
                                 Stored_program_creation_ctx **ctx,
                                 bool log_warnings)
{
  /*
    Load character set/collation attributes.

    log_warnings allows callers executed on every SHOW/I_S query
    to suppress error log output; the invalid context is still
    reported to them through the return value.
  */

  CHARSET_INFO *client_cs;
  CHARSET_INFO *connection_cl;
  CHARSET_INFO *db_cl;

  bool invalid_creation_ctx= false;

  if (load_charset(thd, event_mem_root,
                   event_tbl->field[ET_FIELD_CHARACTER_SET_CLIENT],
                   thd->variables.character_set_client,
                   &client_cs))
  {
    if (log_warnings)
      sql_print_warning("Event '%s'.'%s': invalid value "
                        "in column mysql.event.character_set_client.",
                        (const char *) db_name,
                        (const char *) event_name);

    invalid_creation_ctx= true;
  }

  if (load_collation(thd, event_mem_root,
                     event_tbl->field[ET_FIELD_COLLATION_CONNECTION],
                     thd->variables.collation_connection,
                     &connection_cl))
  {
    if (log_warnings)
      sql_print_warning("Event '%s'.'%s': invalid value "
                        "in column mysql.event.collation_connection.",
                        (const char *) db_name,
                        (const char *) event_name);

    invalid_creation_ctx= true;
  }

  if (load_collation(thd, event_mem_root,
                     event_tbl->field[ET_FIELD_DB_COLLATION],
                     NULL,
                     &db_cl))
  {
    if (log_warnings)
      sql_print_warning("Event '%s'.'%s': invalid value "
                        "in column mysql.event.db_collation.",
                        (const char *) db_name,
                        (const char *) event_name);

    invalid_creation_ctx= true;
  }

  /*
    If we failed to resolve the database collation, load the default one
    from the disk.
  */

  if (!db_cl)
    db_cl= get_default_db_collation(thd, db_name);

  /* Create the context. */

  if (likely(ctx))
    *ctx= new Event_creation_ctx(client_cs, connection_cl, db_cl);

  return invalid_creation_ctx;
}


static const
TABLE_FIELD_TYPE event_table_fields[ET_FIELD_COUNT] =
{
  {
    { STRING_WITH_LEN("db") },
    { STRING_WITH_LEN("char(64)") },
    { STRING_WITH_LEN("utf8mb") }
  },
  {
    { STRING_WITH_LEN("name") },
    { STRING_WITH_LEN("char(64)") },
    { STRING_WITH_LEN("utf8mb") }
  },
  {
    { STRING_WITH_LEN("body") },
    { STRING_WITH_LEN("longblob") },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("definer") },
    { STRING_WITH_LEN("varchar(") },
    { STRING_WITH_LEN("utf8mb") }
  },
  {
    { STRING_WITH_LEN("execute_at") },
    { STRING_WITH_LEN("datetime") + CAN_BE_NULL },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("interval_value") },
    { STRING_WITH_LEN("int(11)") + CAN_BE_NULL },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("interval_field") },
    { STRING_WITH_LEN("enum('YEAR','QUARTER','MONTH','DAY',"
    "'HOUR','MINUTE','WEEK','SECOND','MICROSECOND','YEAR_MONTH','DAY_HOUR',"
    "'DAY_MINUTE','DAY_SECOND','HOUR_MINUTE','HOUR_SECOND','MINUTE_SECOND',"
    "'DAY_MICROSECOND','HOUR_MICROSECOND','MINUTE_MICROSECOND',"
    "'SECOND_MICROSECOND')") + CAN_BE_NULL},
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("created") },
    { STRING_WITH_LEN("timestamp") },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("modified") },
    { STRING_WITH_LEN("timestamp") },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("last_executed") },
    { STRING_WITH_LEN("datetime") + CAN_BE_NULL },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("starts") },
    { STRING_WITH_LEN("datetime") + CAN_BE_NULL },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("ends") },
    { STRING_WITH_LEN("datetime") + CAN_BE_NULL },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("status") },
    { STRING_WITH_LEN("enum('ENABLED','DISABLED','SLAVESIDE_DISABLED')") },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("on_completion") },
    { STRING_WITH_LEN("enum('DROP','PRESERVE')") },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("sql_mode") },
    { STRING_WITH_LEN("set('REAL_AS_FLOAT','PIPES_AS_CONCAT','ANSI_QUOTES',"
    "'IGNORE_SPACE','IGNORE_BAD_TABLE_OPTIONS','ONLY_FULL_GROUP_BY',"
    "'NO_UNSIGNED_SUBTRACTION',"
    "'NO_DIR_IN_CREATE','POSTGRESQL','ORACLE','MSSQL','DB2','MAXDB',"
    "'NO_KEY_OPTIONS','NO_TABLE_OPTIONS','NO_FIELD_OPTIONS','MYSQL323','MYSQL40',"
    "'ANSI','NO_AUTO_VALUE_ON_ZERO','NO_BACKSLASH_ESCAPES','STRICT_TRANS_TABLES',"
    "'STRICT_ALL_TABLES','NO_ZERO_IN_DATE','NO_ZERO_DATE','INVALID_DATES',"
    "'ERROR_FOR_DIVISION_BY_ZERO','TRADITIONAL','NO_AUTO_CREATE_USER',"
    "'HIGH_NOT_PRECEDENCE','NO_ENGINE_SUBSTITUTION','PAD_CHAR_TO_FULL_LENGTH',"
    "'EMPTY_STRING_IS_NULL','SIMULTANEOUS_ASSIGNMENT')") },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("comment") },
    { STRING_WITH_LEN("char(64)") },
    { STRING_WITH_LEN("utf8mb") }
  },
  {
    { STRING_WITH_LEN("originator") },
    { STRING_WITH_LEN("int(10)") },
    {NULL, 0}
  },
  {
    { STRING_WITH_LEN("time_zone") },
    { STRING_WITH_LEN("char(64)") },
    { STRING_WITH_LEN("latin1") }
  },
  {
    { STRING_WITH_LEN("character_set_client") },
    { STRING_WITH_LEN("char(32)") + CAN_BE_NULL },
    { STRING_WITH_LEN("utf8mb") }
  },
  {
    { STRING_WITH_LEN("collation_connection") },
    { STRING_WITH_LEN("char(") + CAN_BE_NULL },
    { STRING_WITH_LEN("utf8mb") }
  },
  {
    { STRING_WITH_LEN("db_collation") },
    { STRING_WITH_LEN("char(") + CAN_BE_NULL },
    { STRING_WITH_LEN("utf8mb") }
  },
  {
    { STRING_WITH_LEN("body_utf8") },
    { STRING_WITH_LEN("longblob") + CAN_BE_NULL },
    { NULL, 0 }
  },
  {
    { STRING_WITH_LEN("kind") },
    { STRING_WITH_LEN("set('SCHEDULE','STARTUP','SHUTDOWN',"
                      "'LOGON','LOGOFF','DDL')") },
    { NULL, 0 }
  },
  {
    { STRING_WITH_LEN("when") },
    { STRING_WITH_LEN("enum('BEFORE','AFTER')") + CAN_BE_NULL },
    { NULL, 0 }
  },
  {
    { STRING_WITH_LEN("ddl_type") },
    { STRING_WITH_LEN("set('CREATE','ALTER','DROP','TRUNCATE',"
                      "'ANALYZE','RENAME','GRANT','REVOKE',"
                      "'COMMENT','ANY_DDL')") + CAN_BE_NULL },
    { NULL, 0 }
  }
};

const LEX_CSTRING
Event_db_repository_common::MYSQL_EVENT_NAME= { STRING_WITH_LEN("event") };

const TABLE_FIELD_DEF
Event_db_repository_common::event_table_def= {ET_FIELD_COUNT, event_table_fields, 0, (uint*) 0};

const TABLE_FIELD_DEF
Event_db_repository_common::event_table_def_wo_trg= {ET_FIELD_COUNT_WO_TRG,
                                                     event_table_fields,
                                                     0, (uint*) 0};

/**
  Open mysql.event table for read.

  It's assumed that the caller knows what they are doing:
  - whether it was necessary to reset-and-backup the open tables state
  - whether the requested lock does not lead to a deadlock
  - whether this open mode would work under LOCK TABLES, or inside a
  stored function or trigger.

  Note that if the table can't be locked successfully this operation will
  close it. Therefore it provides guarantee that it either opens and locks
  table or fails without leaving any tables open.

  @param[in]  thd  Thread context
  @param[in]  lock_type  How to lock the table
  @param[out] table  We will store the open table here
  @param      force_error  throw error in case columns count is wrong and
                           table's version and server version are equal
  @param[out] enable_sys_trg  True on return in case system triggers supported,
                              else false
  @param      ignore_lock_timeout  by default the maximum lock wait timeout
                                   is used; pass false to honour the
                                   session's lock_wait_timeout

  @retval TRUE open and lock failed - an error message is pushed into the
               stack
  @retval FALSE success
*/

bool
Event_db_repository_common::open_event_table(THD *thd,
                                             enum thr_lock_type lock_type,
                                             TABLE **table,
                                             bool force_error,
                                             bool *enable_sys_trg,
                                             bool ignore_lock_timeout)
{
  TABLE_LIST tables;
  DBUG_ENTER("Event_db_repository::open_event_table");

  tables.init_one_table(&MYSQL_SCHEMA_NAME, &MYSQL_EVENT_NAME, 0, lock_type);

  if (open_and_lock_tables(thd, &tables, false,
                          ignore_lock_timeout ? MYSQL_LOCK_IGNORE_TIMEOUT : 0))
  {
    *enable_sys_trg= false;

    DBUG_RETURN(true);
  }

  *table= tables.table;
  tables.table->use_all_columns();
  /* NOTE: &tables pointer will be invalid after return */
  tables.table->pos_in_table_list= NULL;

  if (check_event_table_for_validness(*table, force_error, enable_sys_trg))
  {
    thd->commit_whole_transaction_and_close_tables();
    *table= 0;                                  // Table is now closed
    my_error(ER_EVENT_OPEN_TABLE_FAILED, MYF(0));
    DBUG_RETURN(true);
  }

  DBUG_RETURN(false);
}


/**
  Open mysql.event and check whether mysql.event exists and is up to date
  (or from a newer version of MariaDB)

  This function is called only when the server is started.
  @pre The passed in thread handle has no open tables.

  @retval FALSE  OK
  @retval TRUE   Error, an error message is output to the error log.
*/

bool
Event_db_repository_common::check_system_tables(THD *thd)
{
  TABLE_LIST tables;
  bool ret= false;
  DBUG_ENTER("Event_db_repository::check_system_tables");
  DBUG_PRINT("enter", ("thd: %p", thd));

  /* Check mysql.event */
  tables.init_one_table(&MYSQL_SCHEMA_NAME, &MYSQL_EVENT_NAME, 0, TL_READ);

  if (open_and_lock_tables(thd, &tables, false, MYSQL_LOCK_IGNORE_TIMEOUT))
  {
    ret= true;
    sql_print_error("Cannot open mysql.event");
  }
  else
  {
    bool system_triggers_enabled __attribute__((unused));
    /*
      Pass true for the parameter force_error in order to stop loading events
      on broken layout of the table mysql.event to handle the following
      use case:
        server had been upgraded for version with support of system triggers
        and later the column mysql.event.kind was dropped by running
        the statement ALTER TABLE mysql.evnt DROP COLUMN` kind`. This is
        extremely corner case but server should be ready to process it in order
        to guard against malicious activities as much as possible.
        If we didn't do that, server with support of system triggers can
        be started, a system trigger be created and then the column kind
        of the table mysql.event is dropped. After that, we have a record in
        the table mysql.event originally relating with triggers and so
        missing values for some columns of mysql.event table that must be
        present in case the real event be created. Since the column `kind`
        is dropped it is no more possible to distinguish a record relating to
        trigger from a record relating to event. In result, fetched record is
        considered as record storing event metadata and later on loading event
        from the table mysql.event in the method
          Event_queue_element::load_from_row
        the following assert be fired
          DBUG_ASSERT(!(starts_null && ends_null && !expression &&
                      execute_at_null));
    */
    ret= check_event_table_for_validness(tables.table, true,
                                         &system_triggers_enabled);

    close_mysql_tables(thd);
  }

  DBUG_RETURN(ret);
}


/**
  Create a new query string for removing executable comments
  for avoiding leak and keeping consistency of the execution
  on master and slave.

  @param[in] thd                 Thread handler
  @param[in] buf                 Query string

  @return false on success, true on error
*/

bool
create_query_string(THD *thd, String *buf)
{
  buf->length(0);
  /* Append the "CREATE" part of the query */
  if (thd->lex->create_info.or_replace())
  {
    if (buf->append(STRING_WITH_LEN("CREATE OR REPLACE ")))
      return true;
  }
  else if (buf->append(STRING_WITH_LEN("CREATE ")))
    return true;
  /* Append definer */
  append_definer(thd, buf, &(thd->lex->definer->user),
                 &(thd->lex->definer->host));
  /* Append the left part of thd->query after "DEFINER" part */
  if (buf->append(thd->lex->stmt_definition_begin,
                  thd->lex->stmt_definition_end -
                  thd->lex->stmt_definition_begin))
    return true;

  return false;
}


/**
  Check structure of the mysql.event table for validness - the table
  must contains either all columns required for support of events or
  all columns required for event plus columns required for support of
  system triggers

  @param ev  opened mysql.event table
  @param     force_error  throw error in case columns count is wrong and
                          table's version and server version are equal
  @param[out] system_triggers_enabled  true on return from the call in case
                                       system triggers feature is supported,
                                       else false

  @return false in case structure of the table mysql.event is valid,
          else return true;
  @note the error is not set in DA in case return value is true
*/

bool Event_db_repository_common::check_event_table_for_validness(
  TABLE *ev,
  bool force_error,
  bool *system_triggers_enabled)
{
  if (table_intact.check(ev, &event_table_def, &event_table_def_wo_trg,
                         force_error, system_triggers_enabled))
    return true;

  return false;
}


/*
  Drops all events in the selected database, from mysql.event.
  System triggers also dropped by this method.

  SYNOPSIS
    Event_db_repository::drop_schema_events()
      thd     Thread
      schema  The database to clean from events
*/

void
Event_db_repository_common::drop_schema_events(THD *thd,
                                               const LEX_CSTRING *schema)
{
  int ret= 0;
  TABLE *table= nullptr;
  READ_RECORD read_record_info;
  enum enum_events_table_field field= ET_FIELD_DB;
  DBUG_ENTER("Event_db_repository::drop_schema_events");
  DBUG_PRINT("enter", ("field: %d  schema: %s", field, schema->str));

  start_new_trans new_trans(thd);

  if (open_event_table(thd, TL_WRITE, &table, true))
  {
    new_trans.restore_old_transaction();
    DBUG_VOID_RETURN;
  }

  /* only enabled events are in memory, so we go now and delete the rest */
  if (init_read_record(&read_record_info, thd, table,
                       nullptr, nullptr, 1, 0, false))
    goto end;

  while (!ret && !(read_record_info.read_record()))
  {
    char *et_field= get_field(thd->mem_root, table->field[field]);

    /* et_field may be NULL if the table is corrupted or out of memory */
    if (et_field)
    {
      LEX_CSTRING et_field_lex= { et_field, strlen(et_field) };
      DBUG_PRINT("info", ("Current event %s name=%s", et_field,
                          get_field(thd->mem_root,
                                    table->field[ET_FIELD_NAME])));

      if (!sortcmp_lex_string(&et_field_lex, schema, system_charset_info))
      {
        DBUG_PRINT("info", ("Dropping"));
        const bool is_sys_trg= is_sys_trigger_row(table);
        const char *trg_name=
          is_sys_trg ? get_field(thd->mem_root, table->field[ET_FIELD_NAME]) :
                       nullptr;

        if ((ret= table->file->ha_delete_row(table->record[0])))
          table->file->print_error(ret, MYF(0));
        else if (trg_name)
        {
          /*
            Drop statistics for the dropped system trigger from
            performance schema (events are handled by the event queue).
            System triggers are registered in performance schema with
            the type SP_TYPE_PROCEDURE, so use the same type here
            as the statement DROP TRIGGER does.
          */
          MYSQL_DROP_SP(SP_TYPE_PROCEDURE,
                        schema->str, static_cast<uint>(schema->length),
                        trg_name, static_cast<uint>(strlen(trg_name)));
        }
      }
    }
  }
  end_read_record(&read_record_info);

end:
  thd->commit_whole_transaction_and_close_tables();
  new_trans.restore_old_transaction();
  DBUG_VOID_RETURN;
}


/**
  Check that the mysql.event tables has valid primary key

  @return false on success, true on error
*/

bool check_event_table_primary_key(TABLE *table)
{
  return table->s->keys == 0 ||
         table->key_info[0].user_defined_key_parts != 2 ||
         table->key_info[0].key_part[0].fieldnr != ET_FIELD_DB+1 ||
         table->key_info[0].key_part[1].fieldnr != ET_FIELD_NAME+1;
}


/**
  Return text representation of status value retrieved from
  the column status of the table mysql.event
*/

LEX_CSTRING ev_status_to_str(longlong status)
{
  static LEX_CSTRING str_representaion[] =
  {
    LEX_CSTRING{STRING_WITH_LEN("INVALID")},
    LEX_CSTRING{STRING_WITH_LEN("ENABLED")},
    LEX_CSTRING{STRING_WITH_LEN("DISABLED")},
    LEX_CSTRING{STRING_WITH_LEN("SLAVESIDE_DISABLED")}
  };

  DBUG_ASSERT(status == Event_parse_data::INVALID ||
              status == Event_parse_data::ENABLED ||
              status == Event_parse_data::DISABLED ||
              status == Event_parse_data::SLAVESIDE_DISABLED);
  return str_representaion[status];
}


/*
  Compares 2 LEX strings regarding case.

  SYNOPSIS
    sortcmp_lex_string()
      s   First LEX_STRING
      t   Second LEX_STRING
      cs  Charset

  RETURN VALUE
   -1   s < t
    0   s == t
    1   s > t
*/

int sortcmp_lex_string(const LEX_CSTRING *s, const LEX_CSTRING *t,
                       const CHARSET_INFO *cs)
{
  return cs->strnncollsp(s->str, s->length,
                         t->str, t->length);
}


/**
  Check that layout of the table mysql.event has all columns required for
  support of either system triggers or events. In case the table mysql.event
  has all columns required for support of system triggers, the out parameter
  system_triggers_enabled is set to true; in case the table mysql.event
  contains only columns required for support of events, the out parameter
  system_triggers_enabled is set to false.

  @param table  opened table mysql.event
  @param table_def  definition of the table mysql.event with support of
                    system triggers
  @param table_def_wo_sys_triggers  definition of the table mysql.event with
                                    support of events only
  @param  force_error  throw error in case columns count is wrong and table's
                       version and server version are equal
  @param[out] system_triggers_enabled  on success return from the call is set
                                       to true in case system triggers
                                       are supported, else is set to false

  @return false on success, true on error
  @note the error is not set in DA on failure
*/

bool Event_table_check_intact_log_error::check(
    TABLE *table, const TABLE_FIELD_DEF *table_def,
    const TABLE_FIELD_DEF *table_def_wo_sys_triggers,
    bool force_error,
    bool *system_triggers_enabled)
{
  bool error= false;
  DBUG_ENTER("table_check_intact");
  DBUG_PRINT("info",("table: %s  expected_count: %d",
      table->alias.c_ptr(), table_def->count));

  /* Whether the table definition has already been validated. */
  if (table->s->table_field_def_cache == table_def)
  {
    *system_triggers_enabled= true;
    goto end;
  }

  else if (table->s->table_field_def_cache == table_def_wo_sys_triggers)
  {
    *system_triggers_enabled= false;
    goto end;
  }

  if (table->s->fields != table_def->count)
  {
    THD *thd= current_thd;
    DBUG_PRINT("info", ("Column count has changed, checking the definition"));

    /*
      Disable system triggers since the base structure of the table
      mysql.event could miss mandatory columns
    */
    *system_triggers_enabled= false;

    /* previous MySQL version */
    if (MYSQL_VERSION_ID > table->s->mysql_version)
    {
      /*
          If the table mysql.event has actually less columns than
          expected by server, it could be possibly caused by attempt
          to start server against the old data dictionary (previous version of
          server without support of system triggers but with full-fledged
          support of events.) In this case check that every column of
          the mysql.event table has correct structure, that is all required
          columns except those needed for support of system trigger
          are presented.
       */
      if (table->s->fields < table_def->count &&
          /*
            The following condition is to gate against running on too old
            layout of mysql.event table
          */
          table->s->fields >= table_def_wo_sys_triggers->count)
      {
        /*
          Check that the core subset of mysql.event table's columns
          are present allowing for support of events
        */
        bool ret= check_columns(table, table_def_wo_sys_triggers,
                                table->s->fields);
        if (ret)
          DBUG_RETURN(true);
      }
      else
      {
        report_error(ER_COL_COUNT_DOESNT_MATCH_PLEASE_UPDATE,
                     ER_THD(thd, ER_COL_COUNT_DOESNT_MATCH_PLEASE_UPDATE),
                     table->alias.c_ptr(), table_def->count, table->s->fields,
                     static_cast<int>(table->s->mysql_version),
                     MYSQL_VERSION_ID);
        DBUG_RETURN(true);
      }
    }
    else if (MYSQL_VERSION_ID == table->s->mysql_version)
    {
      report_error(ER_COL_COUNT_DOESNT_MATCH_CORRUPTED_V2,
                   ER_THD(thd, ER_COL_COUNT_DOESNT_MATCH_CORRUPTED_V2),
                   table->s->db.str, table->s->table_name.str,
                   table_def->count, table->s->fields);
      DBUG_RETURN(force_error);
    }
    /*
      Something has definitely changed, but we're running an older
      version of the server with new system tables. Columns added at
      the end of the table are considered backward compatible, so
      the column definitions are not validated here; only the primary
      key is checked below.

      Note that system triggers stay disabled in this case
      (*system_triggers_enabled was set to false above), since the table
      layout was not verified to contain the columns they require.
    */
  }
  else
  {
    if (check_columns(table, table_def, table->s->fields))
      DBUG_RETURN(true);

    *system_triggers_enabled= true;
  }

  error= check_primary_keys(table, table_def);

  if (likely(! error))
  {
     if (*system_triggers_enabled)
       table->s->table_field_def_cache= table_def;
     else
       table->s->table_field_def_cache= table_def_wo_sys_triggers;
  }
end:

  if (has_keys && !error && !table->key_info)
  {
    report_error(0, "Incorrect definition of table %s.%s: "
                 "indexes are missing",
                 table->s->db.str, table->alias.c_ptr());
    error= true;
  }

  DBUG_RETURN(error);
}


/**
  Check whether the current fetched row of the table mysql.event
  describes a system trigger, not an event

  @param event_table  Table descriptor for opened mysql.event table
  @param exact_match  True in case exact match with SCHEDULE_EVENT required,
                      else check SCHEDULE_EVENT bit is set

  @return true in case SCHEDULE_EVENT bit is not set in the `kind` field of
               the current row, else false
*/

bool is_sys_trigger_row_impl(TABLE *event_table,
                             bool exact_match)
{
  if (event_table->s->fields > ET_FIELD_KIND)
  {
    longlong trg_kind= event_table->field[ET_FIELD_KIND]->val_int();
    if (exact_match)
      return trg_kind != Event_parse_data::SCHEDULE_EVENT;
    else
      return (trg_kind & Event_parse_data::SCHEDULE_EVENT) == 0;
  }
  else
    return false;
}


Event_table_check_intact_log_error Event_db_repository_common::table_intact;
ulong Events_common::startup_state= Events_common::EVENTS_OFF;
