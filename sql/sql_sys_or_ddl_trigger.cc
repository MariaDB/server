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

#include "mariadb.h"              /* NO_EMBEDDED_ACCESS_CHECKS */

#include <m_ctype.h>
#include <m_string.h>
#include <mysqld_error.h>

#include "table.h"

#include "event_common.h"         // Event_creation_ctx
#include "event_db_repository.h"  // enum_events_table_field
#include "event_parse_data.h"     // Event_parse_data
#include "events.h"

#include "key.h"                  // key_copy
#include "lex_string.h"
#include "lock.h"                 // lock_object_name
#include "log.h"                  // sql_print_error
#include "mysqld.h"               // next_thread_id
#include "records.h"

#include "scope.h"                // scope_exit
#include "sp_head.h"              // sp_head
#include "sql_base.h"             // close_thread_tables
#include "sql_db.h"               // get_default_db_collation
#include "sql_i_s.h"              // schema_table_store_record
#include "sql_parse.h"            // sp_process_definer
#include "sql_show.h"             // append_identifier
#include "sql_sys_or_ddl_trigger.h"
#include "sql_table.h"            // write_bin_log
#include "sql_trigger.h"
#include "strfunc.h"              //set_to_string
#include "transaction.h"
#include "wsrep_mysqld.h"
#ifdef WITH_WSREP
#include "wsrep_trans_observer.h"
#endif /* WITH_WSREP */
#include "event_parse_data.h"
#include "mysql/psi/mysql_sp.h"

/**
  Accessors for the error stored in the Diagnostics_area of a THD that are
  safe to call when no error is set: Diagnostics_area::message() and
  sql_errno() assert that the status is DA_ERROR.
*/

static inline const char *thd_error_message(THD *thd)
{
  return thd->is_error() ? thd->get_stmt_da()->message() : "unknown error";
}

static inline uint thd_error_errno(THD *thd)
{
  return thd->is_error() ? thd->get_stmt_da()->sql_errno() : 0;
}

/*
  Bit position of the first system event within mysql.event.kind;
  bit 0 of kind is SCHEDULE
*/
#define KIND_SYS_SHIFT 2

static_assert(
  Event_parse_data::SYS_TRG_ON_STARTUP  ==
    (sys_trg2bit(TRG_EVENT_STARTUP) >> KIND_SYS_SHIFT));

static_assert(
  Event_parse_data::SYS_TRG_ON_SHUTDOWN ==
    (sys_trg2bit(TRG_EVENT_SHUTDOWN) >> KIND_SYS_SHIFT));

static_assert(
  Event_parse_data::SYS_TRG_ON_LOGON ==
    (sys_trg2bit(TRG_EVENT_LOGON) >> KIND_SYS_SHIFT));

static_assert(
  Event_parse_data::SYS_TRG_ON_LOGOFF ==
    (sys_trg2bit(TRG_EVENT_LOGOFF) >> KIND_SYS_SHIFT));

static_assert(
  Event_parse_data::SYS_TRG_ON_DDL ==
    (sys_trg2bit(TRG_EVENT_DDL) >> KIND_SYS_SHIFT));

/*
  The column mysql.event.`when` is declared as ENUM('BEFORE','AFTER'), so its
  values are 1-based and in the same order as trg_action_time_type, whose
  values start from 0. See also convert_to_action_time_enum() for the
  opposite conversion.
*/
static_assert(TRG_ACTION_BEFORE == 0 && TRG_ACTION_AFTER == 1 &&
              TRG_ACTION_MAX == 2,
              "mysql.event.when is ENUM('BEFORE','AFTER'): the values must be "
              "1-based and in the same order as trg_action_time_type");

static inline longlong action_time_to_when(trg_action_time_type action_time)
{
  return static_cast<longlong>(action_time) + 1;
}

/**
  parser mask -> kind

  trg_chistics.events has meaningful bits for every trigger events,
  that is for DML, DDL, system events. Matching of event types and values of
  trg_chistics.events is depicted below:
    ON INSERT = 0x01
    ON UPDATE = 0x02
    ON DELETE = 0x04
    ON STARTUP = 0x08
    ON SHUTDOWN =0x10
    ON LOGON = 0x20
    ON LOGOFF = 0x40
    ON DDL = 0x80

  The table mysql.event declares the column `kind` as a set with
  the following values
    `kind` set('SCHEDULE','STARTUP','SHUTDOWN','LOGON','LOGOFF','DDL')

  So, events for system triggers stored in the column mysql.event.kind
  has the following values:
    SCHEDULE = 0x01
    STARTUP = 0x02
    SHUTDOWN = 0x04
    LOGON = 0x08
    LOGOFF = 0x10
    DDL = 0x20

  So, for mapping trg_chistics.events to mysql.event.kind we have to
  shift trg_chistics.events to the right by 3 bits (to get the first not DML
  trigger event type) and then shift to the left by 1 bit to take into
  account the enumerator value for SCHEDULE
*/

constexpr ulonglong events_to_kind(trg_all_events_set ev)
{ return (ulonglong(ev) & ~TRG_DML_EVENTS_MASK) >> KIND_SYS_SHIFT; }

/**
  Form the qualified trigger name based on information from sp_name

  @param spname  trigger name from lex
  @param[out] trigname_buf  output buffer where to store
                            the qualified trigger name

  @return a pointer to the provided buffer filled with qualified trigger name
*/

static inline const char *trg_qname(const sp_name *spname,
                                    char *trigname_buf)
{
  strxnmov(trigname_buf, FN_REFLEN - 1,
           spname->m_db.str, ".",
           spname->m_name.str, NullS);

  return trigname_buf;
}

/**
  Raise the error ER_TRG_ALREADY_EXISTS

  @param spname  Trigger name
*/

void report_trg_already_exist_error(const sp_name *spname)
{
  char trigname_buff[FN_REFLEN];

  my_error(ER_TRG_ALREADY_EXISTS, MYF(0), trg_qname(spname, trigname_buff));
}


/**
  Push the warning ER_TRG_ALREADY_EXISTS

  @param thd thread context
  @param spname  trigger name
*/

void report_trg_already_exist_warning(THD *thd,
                                      const sp_name *spname)
{
  char trigname_buff[FN_REFLEN];

  push_warning_printf(thd, Sql_condition::WARN_LEVEL_NOTE,
                      ER_TRG_ALREADY_EXISTS,
                      ER_THD(thd, ER_TRG_ALREADY_EXISTS),
                      trg_qname(spname, trigname_buff));
}

  /**
  Check whether there is a trigger with specified name on DML event

  @return true in case there is a trigger with supplied name on DML event,
          else return false
*/

static bool check_dml_trigger_exist(sp_name *spname)
{
  char trn_path_buff[FN_REFLEN];
  LEX_CSTRING trn_path= { trn_path_buff, 0 };

  build_trn_path(spname, (LEX_STRING*) &trn_path);

  if (!check_trn_exists(&trn_path))
    return true;

  return false;
}

#define DONT_REPORT_TRG_DOES_NOT_EXIST_ERROR true
#define REPORT_TRG_DOES_NOT_EXIST_ERROR false

#define DO_CHECK_EVENT_NAME_COLLISION true
#define DONT_CHECK_EVENT_NAME_COLLISION false

/**
  Search for a system or ddl trigger by its name in the table mysql.event
  using index and fetch the record if one there is in the index

  @param         event_table  opened mysql.event table
  @param         spname  trigger name to check
  @param[out]    found   true in case a record for the trigger name is found,
                         else false
  @param[out]    has_event_with_the_same_name  if point passed in set it to
                 the value true in case there event with the same name as
                 the trigger
  @param silent  does ignore or output the error ER_TRG_DOES_NOT_EXIST
  @param check_event_name_collision  true in case to check the name is strictly
                                     not the name of event, false in case
                                     the name relates to a system trigger

  @return false on success, true on error
*/

static bool fetch_trigger_record_by_name(
  TABLE *event_table,
  const sp_name *spname,
  bool *found,
  bool *has_event_with_the_same_name,
  bool silent,
  bool check_event_name_collision)
{
  /*
    Guard against names longer than the key columns, as
    Event_db_repository::find_named_event() does: Field::store() would
    truncate such a name and the lookup could match a different, shorter
    row. A name that long can't exist in the table, so report "not found".
  */
  if (spname->m_db.length > event_table->field[ET_FIELD_DB]->field_length ||
      spname->m_name.length > event_table->field[ET_FIELD_NAME]->field_length)
  {
    *found= false;
    if (!silent)
    {
      my_error(ER_TRG_DOES_NOT_EXIST, MYF(0));
      return true;
    }
    return false;
  }

  event_table->field[ET_FIELD_DB]->store(spname->m_db.str,
                                         spname->m_db.length, &my_charset_bin);
  event_table->field[ET_FIELD_NAME]->store(spname->m_name.str,
                                           spname->m_name.length,
                                           &my_charset_bin);

  if (check_event_table_primary_key(event_table))
  {
    my_error(ER_CANNOT_LOAD_FROM_TABLE_V2, MYF(0), "mysql", "event");
    return true;
  }

  uchar key[MAX_KEY_LENGTH];
  key_copy(key, event_table->record[0], event_table->key_info,
           event_table->key_info->key_length);

  int ret= event_table->file->ha_index_read_idx_map(event_table->record[0], 0,
                                                    key, HA_WHOLE_KEY,
                                                    HA_READ_KEY_EXACT);
  /*
    ret != 0 in case error or 'row not found' condition;
    ret == 0 if 'row found'
  */
  if (!ret)
  {
    bool ret;

    if (check_event_name_collision )
      ret= is_not_event_row(event_table);
    else
      ret= is_sys_trigger_row(event_table);

    if (ret)
      *found= true;
    else
    {
      *found= false;

      if (has_event_with_the_same_name)
      {
        *has_event_with_the_same_name= true;

        return false;
      }

      /*
        Trigger doesn't exist in case the record is for the real event
      */
      if (!silent)
      {
        my_error(ER_TRG_DOES_NOT_EXIST, MYF(0));
        return true;
      }
    }

    return false;
  }
  else
  {
    if (ret == HA_ERR_KEY_NOT_FOUND || ret == HA_ERR_END_OF_FILE)
    {
      *found= false;
      if (!silent)
      {
        my_error(ER_TRG_DOES_NOT_EXIST, MYF(0));
        return true;
      }
      else
        return false;
    }
    else
    {
      event_table->file->print_error(ret, MYF(0));
      return true;
    }
  }
}


static inline bool report_data_too_long_error(Field *field)
{
  my_error(ER_EVENT_DATA_TOO_LONG, MYF(0),
           field->field_name.str);
  return true;
}

static inline bool report_event_store_failed_error(Field *field, int ret)
{
  my_error(ER_EVENT_STORE_FAILED, MYF(0),
           field->field_name.str, ret);
  return true;
}

/**
  Store information about the trigger being created into the table's buffer
  for later write into the table mysql.event

  @param thd  thread context
  @param lex  LEX used for parsing the original CREATE TRIGGER statement
  @param event_table  Opened table mysql.event where to store the trigger's
                      metadata
  @param sphead  an instance of sp_head created for trigger
  @param trg_chistics  trigger characteristics (event time, event kind, etc)
  @param sql_mode  sql_mode used for creation of the trigger

  @return false on success, true on error
*/

static bool store_trigger_metadata(THD *thd, LEX *lex, TABLE *event_table,
                                   sp_head *sphead,
                                   const st_trg_chistics &trg_chistics,
                                   sql_mode_t sql_mode,
                                   enum Event_parse_data::enum_status status)
{
  restore_record(event_table, s->default_values);

  if (sphead->m_body.length > event_table->field[ET_FIELD_BODY]->field_length)
  {
    my_error(ER_TOO_LONG_BODY, MYF(0), sphead->m_name.str);

    return true;
  }

  Field **fields= event_table->field;
  int ret;

  char definer_buf[USER_HOST_BUFF_SIZE];
  LEX_CSTRING definer;
  lex->definer->set_lex_string(&definer, definer_buf);

  if (fields[ET_FIELD_DEFINER]->store(definer.str, definer.length,
                                      system_charset_info))
    return report_data_too_long_error(fields[ET_FIELD_DEFINER]);

  if (fields[ET_FIELD_DB]->store(sphead->m_db.str,
                                 sphead->m_db.length,
                                 system_charset_info))
    return report_data_too_long_error(fields[ET_FIELD_DB]);

  if (fields[ET_FIELD_NAME]->store(sphead->m_name.str,
                                   sphead->m_name.length,
                                   system_charset_info))
    return report_data_too_long_error(fields[ET_FIELD_NAME]);

  fields[ET_FIELD_CHARACTER_SET_CLIENT]->set_notnull();
  ret= fields[ET_FIELD_CHARACTER_SET_CLIENT]->store(
    &thd->variables.character_set_client->cs_name,
    system_charset_info);
  if (ret)
    return
      report_event_store_failed_error(fields[ET_FIELD_CHARACTER_SET_CLIENT],
                                      ret);

  fields[ET_FIELD_COLLATION_CONNECTION]->set_notnull();
  ret= fields[ET_FIELD_COLLATION_CONNECTION]->
    store(&thd->variables.collation_connection->coll_name,
          system_charset_info);
  if (ret)
    return
      report_event_store_failed_error(fields[ET_FIELD_COLLATION_CONNECTION],
                                      ret);

  CHARSET_INFO *db_cl= get_default_db_collation(thd, sphead->m_db.str);

  fields[ET_FIELD_DB_COLLATION]->set_notnull();
  ret= fields[ET_FIELD_DB_COLLATION]->store(&db_cl->coll_name,
                                            system_charset_info);
  if (ret)
    return report_event_store_failed_error(fields[ET_FIELD_DB_COLLATION],
                                           ret);

  ret= fields[ET_FIELD_STATUS]->store((longlong)status, true);
  if (ret)
    return report_event_store_failed_error(fields[ET_FIELD_STATUS],
                                           ret);

  ret= fields[ET_FIELD_ON_COMPLETION]->store(
    (longlong)Event_parse_data::ON_COMPLETION_PRESERVE, true);
  if (ret)
    return report_event_store_failed_error(fields[ET_FIELD_ON_COMPLETION],
                                           ret);

  ret= fields[ET_FIELD_ORIGINATOR]->store(
    (longlong)global_system_variables.server_id, true);
  if (ret)
    return report_event_store_failed_error(fields[ET_FIELD_ORIGINATOR],
                                           ret);

  ret= fields[ET_FIELD_CREATED]->set_time();
  if (ret)
    return report_event_store_failed_error(fields[ET_FIELD_CREATED],
                                           ret);

  ret= fields[ET_FIELD_SQL_MODE]->store((longlong)sql_mode, true);
  if (ret)
    return report_event_store_failed_error(fields[ET_FIELD_SQL_MODE],
                                           ret);

  ret= fields[ET_FIELD_BODY]->store(sphead->m_body.str,
                                    sphead->m_body.length,
                                    system_charset_info);
  if (ret)
    return report_event_store_failed_error(fields[ET_FIELD_BODY],
                                           ret);

  /*
    The column body keeps the trigger body in the client character set,
    so keep also its utf8 representation to be shown in
    information_schema.TRIGGERS (the way it is done for events and
    DML triggers).
  */
  fields[ET_FIELD_BODY_UTF8]->set_notnull();
  ret= fields[ET_FIELD_BODY_UTF8]->store(sphead->m_body_utf8.str,
                                         sphead->m_body_utf8.length,
                                         system_charset_info);
  if (ret)
    return report_event_store_failed_error(fields[ET_FIELD_BODY_UTF8],
                                           ret);

  ret= fields[ET_FIELD_KIND]->store(events_to_kind(trg_chistics.events),
                                    true);
  if (ret)
    return report_event_store_failed_error(fields[ET_FIELD_KIND],
                                           ret);

  ret= fields[ET_FIELD_WHEN]->store(
         action_time_to_when(trg_chistics.action_time), true);
  if (ret)
    return report_event_store_failed_error(fields[ET_FIELD_WHEN],
                                           ret);
  fields[ET_FIELD_WHEN]->set_notnull();

  return false;
}

/**
  The class Session_states_guard is RAII class to recover
  the sql_mode and binlog format it was before entering constructor.
  Also constructor resets sql_mode to 0 as a side effect.
  It is typically used for restoring sql_mode and binlog_format on any return
  path from a function where this guard class is instantiated.
*/

class Session_states_guard : public Sql_mode_instant_set
{
public:
  explicit Session_states_guard(THD *thd)
  : Sql_mode_instant_set(thd, 0),
    m_saved_binlog_format{BINLOG_FORMAT_UNSPEC},
    m_restore_binlog_format{false}
  {}
  Session_states_guard(THD *thd,
                       enum_binlog_format saved_binlog_format)
  : Sql_mode_instant_set(thd, 0),
    m_saved_binlog_format{saved_binlog_format},
    m_restore_binlog_format{true}
  {}
  ~Session_states_guard()
  {
    if (m_restore_binlog_format)
      thd->restore_stmt_binlog_format(m_saved_binlog_format);
  }
private:
  enum_binlog_format m_saved_binlog_format;
  bool m_restore_binlog_format;
};


/**
  Final steps executed on successful run CREATE TRIGGER statement

  @param thd       thread context

  @return false on success, true on error
*/

inline static bool finalize_stmt(THD *thd)
{
  char buffer[1024];
  String log_query(buffer, sizeof(buffer), &my_charset_bin);

  if (create_query_string(thd, &log_query) ||
      write_bin_log(thd, true, log_query.ptr(), log_query.length()))
    return true;

  my_ok(thd);
  return false;
}


/**
  Check prerequisites for CREATE TRIGGER statement before executing it,
  such as the privilege SUPER_ACL is granted to the user going to create
  the system trigger, specified database exist and is not the `mysql` database,
  action_time and trigger event type are not conflicted, trigger definer
  can be created with success

  @param thd       thread context

  @return false on success, true on error
*/

static bool create_sys_trg_precondition_check(THD *thd)
{
  /*
    The SUPER privilege is required to create ON STARTUP/ON SHUTDOWN
    system triggers
  */
  if (check_global_access(thd, SUPER_ACL))
    return true;

  DBUG_ASSERT(thd->lex->spname->m_db.length != 0);

  if (check_db_dir_existence(thd->lex->spname->m_db.str))
  {
    my_error(ER_BAD_DB_ERROR, MYF(0), thd->lex->spname->m_db.str);
    return true;
  }

  /*
    We don't allow creating system triggers in the 'mysql' schema
  */
  if (thd->lex->spname->m_db.streq(MYSQL_SCHEMA_NAME))
  {
    my_error(ER_NO_TRIGGERS_ON_SYSTEM_SCHEMA, MYF(0));
    return true;
  }

  if (thd->lex->trg_chistics.action_time == TRG_ACTION_BEFORE &&
      (sys_trg2bit(TRG_EVENT_STARTUP) & thd->lex->trg_chistics.events))
  {
    my_error(ER_SYSTEM_TRG_SEMANTIC_ERROR, MYF(0), thd->lex->spname->m_db.str,
             thd->lex->spname->m_name.str, "BEFORE", "STARTUP");
    return true;
  }

  if (thd->lex->trg_chistics.action_time == TRG_ACTION_AFTER &&
      (sys_trg2bit(TRG_EVENT_SHUTDOWN) & thd->lex->trg_chistics.events))
  {
    my_error(ER_SYSTEM_TRG_SEMANTIC_ERROR, MYF(0), thd->lex->spname->m_db.str,
             thd->lex->spname->m_name.str, "AFTER", "SHUTDOWN");
    return true;
  }

  if (sp_process_definer(thd))
    return true;

  return false;
}


/**
  Core implementation of CREATE TRIGGER statement for system triggers.

  @param thd       thread context

  @return false on success, true on error
*/

static bool mysql_create_sys_trigger_impl(THD *thd)
{
  enum Event_parse_data::enum_status status= thd->lex->trg_chistics.status;

  /*
    On a replica an explicitly disabled trigger stays disabled, only an
    enabled one is turned into SLAVESIDE_DISABLED.
  */
  if (status == Event_parse_data::ENABLED &&
      ((thd->system_thread == SYSTEM_THREAD_SLAVE_SQL) ||
       (thd->system_thread == SYSTEM_THREAD_SLAVE_IO)))
  {
    status= Event_parse_data::SLAVESIDE_DISABLED;
  }

  sql_mode_t saved_mode= thd->variables.sql_mode;
  enum_binlog_format binlog_fmt= thd->set_current_stmt_binlog_format_stmt();
  /*
    Reset sql_mode during data dictionary operations and activate the guard
    to restore original sql_mode and binlog format on any return path from
    this function.
  */
  Session_states_guard guard{thd, binlog_fmt};

  /*
    Use the MDL_key::TRIGGER namespace for acquiring the mdl lock on system
    trigger name to guard against attempt to create a DML trigger with the same
    name as the system trigger being created.
  */
  if (lock_object_name(thd, MDL_key::TRIGGER, thd->lex->spname->m_db,
                       thd->lex->spname->m_name))
    return true;

  if (check_dml_trigger_exist(thd->lex->spname))
  {
    if (thd->lex->create_info.if_not_exists())
    {
      report_trg_already_exist_warning(thd, thd->lex->spname);
      return false;
    }

    /*
      Report error in case there is a trigger on DML event with
      the same name as the system trigger we are going to create
    */
    report_trg_already_exist_error(thd->lex->spname);
    return true;
  }

  TABLE *event_table;
  bool sys_triggers_enabled;
  if (Event_db_repository::open_event_table(thd, TL_WRITE, &event_table,
                                            false, &sys_triggers_enabled))
    return true;

  if (!sys_triggers_enabled)
  {
    my_error(ER_SYSTEM_TRG_DISABLED, MYF(0));
    return true;
  }


  bool has_event_with_the_same_name= false, found;
  if (fetch_trigger_record_by_name(event_table, thd->lex->spname,
                                   &found,
                                   &has_event_with_the_same_name,
                                   DONT_REPORT_TRG_DOES_NOT_EXIST_ERROR,
                                   DONT_CHECK_EVENT_NAME_COLLISION))
    return true;

  if (has_event_with_the_same_name)
  {
    my_error(ER_TRG_EVENT_CONFLICTS_NAME,  MYF(0),
             "Event", thd->lex->spname->m_name.str);
    return true;
  }

  if (found)
  {
    if (thd->lex->create_info.if_not_exists())
    {
      report_trg_already_exist_warning(thd, thd->lex->spname);

      return false;
    }

    if (!thd->lex->create_info.or_replace())
    {
      report_trg_already_exist_error(thd->lex->spname);
      return true;
    }

    store_record(event_table, record[1]);
  }

  if (store_trigger_metadata(thd, thd->lex, event_table, thd->lex->sphead,
                             thd->lex->trg_chistics, saved_mode, status))
    return true;

  int ret;
  if (found)
    ret= event_table->file->ha_update_row(event_table->record[1],
                                          event_table->record[0]);
  else
    ret= event_table->file->ha_write_row(event_table->record[0]);

  if (ret)
  {
    event_table->file->print_error(ret, MYF(0));
    return true;
  }

  return false;
}


/**
  Handle the statement CREATE TRIGGER for system triggers,
  such as ON STARTUP, ON SHUTDOWN.

  @param thd  thread context

  @return false on success, true on error
*/

bool mysql_create_sys_trigger(THD *thd)
{
  bool ret;

  if (create_sys_trg_precondition_check(thd))
    return true;

  WSREP_TO_ISOLATION_BEGIN(WSREP_MYSQL_DB, NULL, NULL);

  ret= mysql_create_sys_trigger_impl(thd);

  if (!ret)
    ret= finalize_stmt(thd);

  return ret;

#ifdef WITH_WSREP
wsrep_error_label:
  return true;
#endif
}


/**
  Check whether support of system triggers enabled and there is a trigger
  with specified name. Do it in a separate transaction to work under
  LOCK TABLE.

  @param thd  thread context
  @param spname  the trigger name to check for existence
  @param[out] found  on return from this function has the value true in case
                     the trigger found by name, else false

  @return false on success, true on error
*/

bool find_sys_trigger_by_name(THD *thd, sp_name *spname, bool *found)
{
  start_new_trans new_trans(thd);
  TABLE_LIST event_table;

  event_table.init_one_table(&MYSQL_SCHEMA_NAME,
                             &Event_db_repository_common::MYSQL_EVENT_NAME,
                             0, TL_READ);

  Table_exists_error_handler_ex no_such_table_handler;
  thd->push_internal_handler(&no_such_table_handler);
  bool ret= open_system_tables_for_read(thd, &event_table);
  thd->pop_internal_handler();
  if (ret)
  {
    if (no_such_table_handler.safely_trapped_errors())
    {
      /*
        Missing the table mysql.event or the whole database mysql
        shouldn't be treated as error because of backward compatibility -
        previous versions of mysql/mariadb used to rely entirely on
        .TRG/.TRN files while checking for trigger for presence. So,
        missing the mysql.event should be treated as 'no system trigger found'
        and fall back to handling a regular DML trigger.
      */
      *found= false;
      return false;
    }

    return true;
  }

  auto scope_cleaner= make_scope_exit(
    [&thd]()
    {
      thd->commit_whole_transaction_and_close_tables();
    }
  );

  bool system_triggers_enabled;
  if (Event_db_repository_common::check_event_table_for_validness(
        event_table.table, false,
        &system_triggers_enabled) ||
      !system_triggers_enabled)
  {
    /*
      Broken mysql.event table layout is treated as 'no system trigger found'
      since support of system triggers totally depends on the correct layout
      of the table mysql.event. No required columns, no triggers support.
    */
    *found= false;

    return false;
  }

  ret= fetch_trigger_record_by_name(event_table.table, spname,
                                    found, nullptr,
                                    DONT_REPORT_TRG_DOES_NOT_EXIST_ERROR,
                                    DONT_CHECK_EVENT_NAME_COLLISION);

  return ret;
}


/**
  Delete metadata about a system trigger represented by thd->lex->spname
  from the table mysql.event

  @param thd  thread context
  @param[out] no_sys_trigger_found  true in case there is no system trigger
                                    with the specified name, else false

  @return false on success, true on error
*/

static bool drop_trigger_in_dd(THD *thd, bool *no_sys_trigger_found)
{
  enum_binlog_format binlog_fmt= thd->set_current_stmt_binlog_format_stmt();
  /*
    Reset sql_mode during data dictionary operations and activate the guard
    to restore original sql_mode and binlog format on any return path from
    this function.
  */
  Session_states_guard guard{thd, binlog_fmt};
  TABLE *event_table;
  bool sys_triggers_enabled;

  if (Event_db_repository::open_event_table(thd, TL_WRITE, &event_table,
                                            false, &sys_triggers_enabled))
    return true;

  if (!sys_triggers_enabled)
  {
    close_thread_tables_for_query(thd);
    *no_sys_trigger_found= true;
    return false;
  }

  bool found= false;
  /*
    Check existence of a trigger by its name the second time.
    Do that this time under protection of MDL lock in the namespace
      MDL_key::TRIGGER
    It is not possible to check for presence of a trigger by its name
    immediately under the MDL lock since that would break tests where
    non existent trigger to be dropped in the LOCK TABLE mode
  */
  bool ret= fetch_trigger_record_by_name(event_table, thd->lex->spname,
                                         &found,
                                         nullptr,
                                         DONT_REPORT_TRG_DOES_NOT_EXIST_ERROR,
                                         DONT_CHECK_EVENT_NAME_COLLISION);
  if (ret)
    return true;

  if (!found)
  {
    close_thread_tables_for_query(thd);
    *no_sys_trigger_found= true;
    return false;
  }
  else
    *no_sys_trigger_found= false;

  ret= event_table->file->ha_delete_row(event_table->record[0]);
  if (ret)
    event_table->file->print_error(ret, MYF(0));

  return ret;
}


/**
  Core implementation of the statement DROP TRIGGER for system triggers.

  @param thd  thread context
  @param[out] no_sys_trigger_found  true in case there is no system trigger
                                    with the specified name, else false
  @param[out] wsrep_isolation_started  on return is set to the true value
                                       in case replication to Galera
                                       has been started

  @return false on success, true on error
*/

static bool mysql_drop_sys_or_ddl_trigger_impl(THD *thd,
                                               bool *no_sys_trigger_found,
                                               bool *wsrep_isolation_started)
{
  /*
    The SUPER privilege is required to drop ON STARTUP/ON SHUTDOWN
    system triggers. Note that the function mysql_drop_sys_or_ddl_trigger
    is also called for DML triggers, so the check is done unconditionally.
  */
  if (check_global_access(thd, SUPER_ACL))
    return true;

  /*
    Privilege check must be run before TOI starts (before call of
    WSREP_TO_ISOLATION_BEGIN ) else unprivileged DROP TRIGGER could be
    replicated to the other Galera nodes, whose appliers run with
    all privileges. Those nodes would drop the trigger while the local
    node refuses.
  */
  WSREP_TO_ISOLATION_BEGIN(WSREP_MYSQL_DB, nullptr, nullptr);
  *wsrep_isolation_started= true;

  /*
    Protect against concurrent create/drop. The MDL lock is acquired
    after entering TOI, the same order as in mysql_create_sys_trigger()
    and Events::drop_event(), to avoid a lock-order inversion with
    another statement that already holds the lock and waits for TOI.
  */
  if (lock_object_name(thd, MDL_key::TRIGGER, thd->lex->spname->m_db,
                       thd->lex->spname->m_name))
    return true;

  return drop_trigger_in_dd(thd, no_sys_trigger_found);

#ifdef WITH_WSREP
wsrep_error_label:
  return true;
#endif
}


/**
  Handle the statement DROP TRIGGER for system triggers,
  such as ON STARTUP, ON SHUTDOWN. Trigger name is specified by
  thd->lex->spname. The function performs preliminary checks and delegates
  the execution to the mysql_drop_sys_or_ddl_trigger_impl function, finally
  write the statement to binlog in case the system trigger was really dropped
  with success.

  @param thd  thread context
  @param[out] no_sys_trigger_found  true in case there is no system trigger
                                    with the specified name, else false
  @param[out] wsrep_isolation_started  on return is set to the true in case
                                       WSREP_TO_ISOLATION_BEGIN has been
                                       called

  @return false on success, true on error
  @note the case `trigger not found` is considered as a success result
         with setting the @param no_sys_trigger_found to the true value
*/

bool mysql_drop_sys_or_ddl_trigger(THD *thd,
                                   bool *no_sys_trigger_found,
                                   bool *wsrep_isolation_started)
{
  if (!thd->lex->spname->m_db.length)
  {
    my_error(ER_NO_DB_ERROR, MYF(0));
    return true;
  }

  /*
    First check whether support of system triggers enabled and then check
    whether the trigger does exist. It is performed by a separate function
    that opens the table mysql.event on reading within a new independent
    transaction to handle the case when DROP TRIGGER be executed in
    locked_tables_mode and there is no a trigger with the supplied name.
  */
  bool found= false;

  if (find_sys_trigger_by_name(thd, thd->lex->spname, &found))
    return true;

  if (!found)
  {
    /*
      The use case 'trigger not found' is handled at the function
      mysql_create_or_drop_trigger() if there is no a DML trigger
      with specified name
    */
    *no_sys_trigger_found= true;

    return false;
  }

  bool ret;

  ret= mysql_drop_sys_or_ddl_trigger_impl(thd,
                                          no_sys_trigger_found,
                                          wsrep_isolation_started);

  if (!ret && !*no_sys_trigger_found)
  {
    MYSQL_DROP_SP(SP_TYPE_PROCEDURE, thd->lex->spname->m_db.str,
                  static_cast<uint>(thd->lex->spname->m_db.length),
                  thd->lex->spname->m_name.str,
                  static_cast<uint>(thd->lex->spname->m_name.length));
    /* Binlog the drop trigger statement. */
    if (write_bin_log(thd, false, thd->query(), thd->query_length()))
      return true;

    my_ok(thd);
  }

  return ret;
}

void Sys_trigger::execute()
{
  /*
    A trigger body that never returns blocks startup/shutdown (no client
    can connect yet at startup, so it can't be killed), so tell in the error
    log which trigger is being run to give a hint about the reason.
  */
  if (global_system_variables.log_warnings)
    sql_print_information("Executing system trigger %s", m_sp->m_qname.str);

  m_thd->reset_for_next_command();
  m_thd->reset_kill_query();
  m_thd->set_time();

#ifdef WITH_WSREP
  wsrep_open(m_thd);
  wsrep_before_command(m_thd);
#endif

  if (execute_impl())
    m_thd->clear_error();

#ifdef WITH_WSREP
  wsrep_after_command_ignore_result(m_thd);
  wsrep_close(m_thd);
#endif
}

bool Sys_trigger::execute_impl()
{
  List<Item> empty_item_list;

#ifndef NO_EMBEDDED_ACCESS_CHECKS
  Security_context trg_sctx, *save_sctx= NULL;
#endif

  auto scope_cleaner= make_scope_exit(
    [
     this
#ifndef NO_EMBEDDED_ACCESS_CHECKS
     ,&save_sctx
     ,&trg_sctx
#endif
     ]()
    {
#ifndef NO_EMBEDDED_ACCESS_CHECKS
      if (save_sctx)
        trg_sctx.restore_security_context(m_thd, save_sctx);
#endif
      close_thread_tables_for_query(m_thd);
      m_thd->release_transactional_locks();

      m_thd->lex->unit.cleanup();
      m_thd->end_statement();
      m_thd->cleanup_after_query();
      m_thd->reset_query();
    }
  );

#ifndef NO_EMBEDDED_ACCESS_CHECKS
  if (trg_sctx.change_security_context(m_thd,
                                       &m_sp->m_definer.user,
                                       &m_sp->m_definer.host,
                                       &m_sp->m_db, &save_sctx))
  {
    sql_print_error("System trigger %s execution failing, "
                    "failed to switch to security context of "
                    "the user %s@%s (%s).",
                    m_sp->m_qname.str, m_sp->m_definer.user.str,
                    m_sp->m_definer.host.str,
                    thd_error_message(m_thd));

    return true;
  }

  /*
    The THD for system triggers is exempted from the read-only mode, but
    switching to the security context of the definer replaced its
    master_access with the definer's one. Without READ ONLY ADMIN privilege
    the trigger would fail with ER_OPTION_PREVENTS_STATEMENT under
    --read-only, so restore the exemption for the duration of the trigger
    execution (the original security context is restored on exit).
  */
  m_thd->security_ctx->master_access.force_allow(PRIV_IGNORE_READ_ONLY, true);
#endif

  /*
    Switch to the trigger's database in all builds, including embedded ones
    (mysql_change_db() skips the access checks itself when they are compiled
    out). The THD is shared by all system triggers and compile_trigger_stmt()
    leaves it set to the db of the last compiled trigger, so unqualified
    table names would otherwise be resolved in the wrong schema.
  */
  if (mysql_change_db(m_thd, m_sp->m_db, false))
  {
    sql_print_error("System trigger %s execution failing, "
                    "failed to switch to the db %s (%s).",
                    m_sp->m_qname.str, m_sp->m_db.str,
                    thd_error_message(m_thd));

    return true;
  }

  if (check_access(m_thd, SUPER_ACL, m_sp->m_db.str, nullptr,
                   nullptr, false, false))
  {
    sql_print_error("System trigger %s execution failing: "
                    "user %s doesn't have SUPER privilege.",
                    m_sp->m_qname.str,
                    m_sp->m_definer.user.str);

    return true;
  }

  bool ret= m_sp->execute_procedure(m_thd, &empty_item_list);

  if (ret)
  {
    sql_print_error("System trigger (%s) execution failing %d (%s)",
                    m_sp->m_qname.str,
                    thd_error_errno(m_thd),
                    thd_error_message(m_thd));
    trans_rollback(m_thd);
  }
  else
  {
    m_thd->get_stmt_da()->set_overwrite_status(true);
    ret= trans_commit(m_thd);
    if (ret)
      sql_print_error("Commit of system trigger (%s) work failed %d (%s)",
                      m_sp->m_qname.str,
                      thd_error_errno(m_thd),
                      thd_error_message(m_thd));

    m_thd->get_stmt_da()->set_overwrite_status(false);
  }

  return ret;
}


static constexpr LEX_CSTRING base_event_time[]= {
  LEX_CSTRING{STRING_WITH_LEN("BEFORE")},
  LEX_CSTRING{STRING_WITH_LEN("AFTER")}
};

static constexpr LEX_CSTRING base_event_names[]= {
  LEX_CSTRING{STRING_WITH_LEN("SCHEDULE")},
  LEX_CSTRING{STRING_WITH_LEN("STARTUP")},
  LEX_CSTRING{STRING_WITH_LEN("SHUTDOWN")},
  LEX_CSTRING{STRING_WITH_LEN("LOGON")},
  LEX_CSTRING{STRING_WITH_LEN("LOGOFF")},
  LEX_CSTRING{STRING_WITH_LEN("DDL")}
};

static_assert(array_elements(base_event_time) == TRG_ACTION_MAX,
              "base_event_time must have a name for every "
              "trg_action_time_type");

/*
  base_event_names is indexed by the bit number of mysql.event.kind:
  SCHEDULE followed by every system event.
*/
static_assert(array_elements(base_event_names) ==
              TRG_SYS_EVENT_MAX - TRG_SYS_EVENT_MIN + 1,
              "base_event_names must list SCHEDULE and every system event");

static constexpr size_t sum_name_lengths(const LEX_CSTRING *names, size_t n)
{
  return n ? names[0].length + 1 + sum_name_lengths(names + 1, n - 1) : 0;
}

static constexpr size_t max_event_names_length=
  sum_name_lengths(base_event_names, array_elements(base_event_names));


/**
  Convert the value of trigger kind mask into a comma separated strings value

  The names are taken from the array base_event_names, indexed by the bit
  number of the column mysql.event.kind:
    base_event_names[0] == "SCHEDULE"
    base_event_names[1] == "STARTUP"
    base_event_names[2] == "SHUTDOWN"
    base_event_names[3] == "LOGON",
    base_event_names[4] == "LOGOFF"
    base_event_names[5] == "DDL"

  @param [out] set_of_events - text representation of trigger events bitmap
                               value
  @param trg_kind  - bitmap containing turned on bit for every event the system
                     trigger is created for. Events mask numbering is started
                     from the bit number 1, bit number 0 is reserved for the
                     special value 'SCHEDULE'. The parameter trg_kind never
                     contains a value with the 0 bit set.

  @return LEX_CSTRING containing text representation of trigger events bitmap
                      value
*/

static LEX_CSTRING events_to_string(char *set_of_events,
                                    const ulonglong trg_kind)
{
  size_t offset= 0;

  /*
    Empty result C-string to get a printable result string
    in case trg_kind equals 0
  */
  set_of_events[offset]= 0;
  /*
    Shift right by one bit since the bit for "SCHEDULE" is never set in
    the argument trg_kind
  */
  ulonglong kind= (trg_kind) >> 1;
  for (int idx= 1; kind != 0; kind= kind >> 1, idx++)
  {
    if (kind & 0x1)
      offset+= snprintf(set_of_events + offset,
                        max_event_names_length - offset, "%s,",
                        base_event_names[idx].str);
  }
  if (offset)
  {
    set_of_events[offset - 1]= 0;
    offset= offset - 1;
  }
  return LEX_CSTRING{set_of_events, offset};
}


/**
  Convert the definer string to back quoted form `user`@`host`

  @param thd  thread context
  @param definer  definer value
  @param[out] quoted_definer  output buffer to store back quoted string value

  @return converted string value
*/

static LEX_CSTRING
convert_to_quoted_definer(THD *thd, const LEX_CSTRING &definer,
                          StringBuffer<1024> *quoted_definer)
{
  const char *delimiter= strchr(definer.str, '@');
  if (delimiter)
  {
    if (delimiter > definer.str)
    {
      LEX_CSTRING orig_user{definer.str, size_t(delimiter - definer.str)};
      append_identifier(thd, quoted_definer, &orig_user);
      const size_t host_len= (definer.length -
                              /* subtract the length of user part */
                              (delimiter - definer.str) -
                              /* subtract 1 for the symbol @ */
                              1);
      LEX_CSTRING orig_host{delimiter + 1, host_len};
      append_at_host(thd, quoted_definer, &orig_host);
    }
    else
    {
      LEX_CSTRING orig_host{definer.str + 1, definer.length - 1};
      append_at_host(thd, quoted_definer, &orig_host);
    }
  }
  else
    append_identifier(thd, quoted_definer, &definer);

  return quoted_definer->to_lex_cstring();
}


/**
  Based on input parameter values, assemble the CREATE TRIGGER statement
  used to create the system trigger.

  @param       thd               Thread handler
  @param[out]  create_trg_stmt   Where to store the resulted
                                 CREATE TRIGGER statement
  @param       trg_definer       Definer used for trigger creation
  @param       trg_name          Trigger name
  @param       trg_kind          Trigger kind (ON STARTUP, ON SHUTDOWN, etc)
  @param       trg_when          Trigger event time (BEFORE, AFTER)
  @param       body              Trigger body

  @return false on success, true on error
*/

static bool reconstruct_create_trigger_stmt(
  THD *thd, String *create_trg_stmt,
  const LEX_CSTRING &trg_definer,
  const LEX_CSTRING &trg_name,
  ulonglong trg_kind,
  trg_action_time_type trg_when,
  const LEX_STRING &body,
  Event_parse_data::enum_status trg_status)
{
  static constexpr LEX_CSTRING status_str[]=
  {
    LEX_CSTRING{STRING_WITH_LEN("INVALID")},
    LEX_CSTRING{STRING_WITH_LEN("ENABLE")},
    LEX_CSTRING{STRING_WITH_LEN("DISABLE")},
    LEX_CSTRING{STRING_WITH_LEN("DISABLE ON SLAVE")}
  };

  static const LEX_CSTRING prefix{STRING_WITH_LEN("CREATE DEFINER=")};

  static const LEX_CSTRING trigger_clause{STRING_WITH_LEN(" TRIGGER ")};

  static const size_t space_reserved_for_extension = 64;

  char *buffer;
  size_t buffer_len= prefix.length + trg_definer.length +
                     trigger_clause.length + trg_name.length + 1 +
                     base_event_time[trg_when].length + 1 +
                     max_event_names_length + 1 +
                     body.length + 1 + space_reserved_for_extension;
  buffer= thd->alloc(buffer_len);
  if (buffer == nullptr)
    return true;

  create_trg_stmt->set(buffer, buffer_len, system_charset_info);
  create_trg_stmt->length(0);

  StringBuffer<1024> quoted_definer;

  char event_names_buf[max_event_names_length + 1];
  bool ret= create_trg_stmt->append(prefix) ||
            create_trg_stmt->append(
              /*
                Convert a definer value to the quoted form `user`@`host`
                to align with output of SHOW CREATE TRIGGER for DML triggers
              */
              convert_to_quoted_definer(thd, trg_definer, &quoted_definer)
            ) ||
            create_trg_stmt->append(trigger_clause) ||
            append_identifier(thd, create_trg_stmt, &trg_name) ||
            create_trg_stmt->append(' ') ||
            create_trg_stmt->append(base_event_time[trg_when]) ||
            create_trg_stmt->append(' ') ||

            create_trg_stmt->append(events_to_string(event_names_buf,
                                                     trg_kind)) ||
            create_trg_stmt->append(' ') ||
            create_trg_stmt->append(status_str[trg_status]) ||
            create_trg_stmt->append(' ') ||
            create_trg_stmt->append(body, system_charset_info);

  return ret;
}


/**
  Construct the CREATE PROCEDURE statement that is passed to parser.
  The statement CREATE PROCEDURE is constructed instead of CREATE TRIGGER
  since system triggers are considered as stored procedures.
  The CREATE PROCEDURE statement is created with SQL SECURITY INVOKER clause

  @param      thd  thread context
  @param[out] create_trg_stmt  buffer where to write the resulting statement
  @param      trg_name  trigger name
  @param      body  trigger body

  @return false on success, true on error
*/

static bool construct_sp_sql_for_sys_trigger(
  THD *thd, String *create_trg_stmt,
  const LEX_CSTRING &trg_name,
  const LEX_CSTRING &body)
{
  static const LEX_CSTRING prefix{STRING_WITH_LEN("CREATE PROCEDURE ")};
  static const LEX_CSTRING security_invoker_str{
    STRING_WITH_LEN("() SQL SECURITY INVOKER ")};
  static const LEX_CSTRING oracle_begin_str{STRING_WITH_LEN(" AS BEGIN ")};
  static const LEX_CSTRING oracle_end_str{STRING_WITH_LEN("; END")};
  size_t buffer_len= prefix.length +
                     security_invoker_str.length +
                     trg_name.length + 1 +
                     body.length + 1 +
                     ((thd->variables.sql_mode & MODE_ORACLE) ?
                       oracle_begin_str.length + oracle_end_str.length : 0);
  char *buffer= thd->alloc(buffer_len);

  if (buffer == nullptr)
    return true;

  create_trg_stmt->set(buffer, buffer_len, system_charset_info);
  create_trg_stmt->length(0);

  bool ret=
    create_trg_stmt->append(prefix) ||
    append_identifier(thd, create_trg_stmt, &trg_name) ||
    create_trg_stmt->append(security_invoker_str) ||
    create_trg_stmt->append((thd->variables.sql_mode & MODE_ORACLE) ?
                             oracle_begin_str : empty_clex_str) ||
    create_trg_stmt->append(&body) ||
    create_trg_stmt->append((thd->variables.sql_mode & MODE_ORACLE) ?
                             oracle_end_str : empty_clex_str);

  return ret;
}

/**
  RAII class to restore original lex object on return from the function
  compile_trigger_stmt().
*/

class Trigger_compilation_resources_guard
{
public:
  explicit Trigger_compilation_resources_guard(THD *thd)
  : m_thd{thd}, m_lex{thd->lex}
  {}
  ~Trigger_compilation_resources_guard()
  {
    m_thd->lex= m_lex;
  }
private:
  THD *m_thd;
  LEX *m_lex;
};


/**
  Parse the CREATE PROCEDURE statement reconstructed from the original
  CREATE TRIGGER statement and return sp_head for compiled kinda trigger.

  @param thd  thread context
  @param db_name  database name
  @param create_trigger_stmt reconstructed from trigger metadata
                             the CREATE PROCEDURE statement to compile
  @param ctx  Trigger creation context
  @param[out] parse_error  output parameter for storing result of
                           parsing the statement: false on success,
                           true on error

  @return sp_head object on success, nullptr on error
*/

static sp_head *compile_trigger_stmt(THD *thd,
                                     const LEX_CSTRING &db_name,
                                     const String *create_trigger_stmt,
                                     Stored_program_creation_ctx *ctx,
                                     bool *parse_error)
{
  LEX lex;
  Parser_state parser_state;

  Trigger_compilation_resources_guard guard{thd};
  thd->set_db(&db_name);
  thd->lex= &lex;

  if (parser_state.init(thd, (char*) create_trigger_stmt->ptr(),
                        create_trigger_stmt->length()))
    return nullptr;

  lex_start(thd);
  /*
    Nullify lex->sphead explicitly in order to be sure that on return
    from parse_sql() it either contains a valid pointer on allocated
    instance of sp_head or null pointer and never contains garbage value.
  */
  thd->lex->sphead= nullptr;
  thd->spcont= NULL;
  lex.trg_chistics.events= TRG_EVENT_UNKNOWN;
  lex.trg_chistics.action_time= TRG_ACTION_MAX;

  *parse_error= parse_sql(thd, &parser_state, ctx);

  if (*parse_error)
  {
    /*
      Parse error could happen after sp_head has been created
      so free it explicitly to avoid memory leaks
    */
    lex_end(&lex);
    sp_head::destroy(thd->lex->sphead);
    thd->lex->sphead= nullptr;
    return nullptr;
  }

  sp_head *sphead= thd->lex->sphead;
  if (sphead != nullptr)
    sphead->init_psi_share();

  thd->lex->sphead= nullptr;

  lex_end(&lex);

  return sphead;
}


/**
  Based on trigger's meta-data retrieved from the table mysql.event,
  reconstruct the CREATE PROCEDURE statement, parse it and create
  an instance of the class Sys_trigger that encapsulate all
  trigger-specific stuff including sp_head.

  @param thd               thread context
  @param db_name           database name where the trigger is defined
  @param trg_name          trigger name
  @param trg_definer       trigger definer
  @param trg_body          trigger body
  @param sql_mode          sql_mode used on trigger creation
  @param ctx               creation context
  @param[out] parse_error  output variable to store parsing result:
                           false on success, true on error

  @return a pointer to the instance of the class Sys_trigger on success,
          null_ptr on error
*/

static Sys_trigger *
instantiate_sys_trigger(THD *thd,
                        const LEX_CSTRING&db_name,
                        const LEX_CSTRING &trg_name,
                        const LEX_STRING &trg_definer,
                        const LEX_STRING &trg_body,
                        sql_mode_t sql_mode,
                        Stored_program_creation_ctx *ctx,
                        bool *parse_error)
{
  /*
    Buffer for storing CREATE PROCEDURE statement constructed for
    system trigger on loading trigger's metadata from mysql.event table
  */
  String create_sp_stmt;

  Sql_mode_instant_set guard(thd, sql_mode);

  /*
    System triggers in runtime is treated as stored procedures, so
    construct the CREATE PROCEDURE statement based on metadata
    retrieved for the system trigger from the table mysql.event.
  */
  if (construct_sp_sql_for_sys_trigger(thd, &create_sp_stmt,
                                       trg_name, trg_body))
    return nullptr;

  Sys_trigger *sys_trg= nullptr;

  sp_head *sp= compile_trigger_stmt(thd, db_name, &create_sp_stmt, ctx,
                                    parse_error);
  if (sp)
  {
    sys_trg= new (thd->mem_root) Sys_trigger(thd, sp);

    if (likely(sys_trg != nullptr))
    {
      sp->m_sql_mode= sql_mode;
      sp->set_creation_ctx(ctx);
      sp->optimize();

      sp->set_definer(trg_definer.str, trg_definer.length);
    }
    else
      sp_head::destroy(sp);
  }

  create_sp_stmt.free();

  return sys_trg;
}


/**
  Do loading of a system trigger from the next record fetched from the table
  mysql.event for event types different from SCHEDULE_EVENT, that is from
  the record storing system trigger's metadata

  @param thd  thread context
  @param event_table  opened table mysql.event
  @param[out] db_name  database name
  @param[out] trg_name  trigger name
  @param[out] trg_body  trigger body
  @param[out] trg_definer  trigger definer
  @param[out] sql_mode  sql_mode used on trigger creation
  @param[out] trg_when  time when to run the trigger
  @param[out] skip_trigger_record  out parameter is set to the true in case
                                   error happened on loading trigger
                                   creation context and so the record for
                                   that trigger should be skipped
  @param[out] creation_ctx  creation context
  @param log_warnings  whether to write to the error log about an invalid
                       creation context. Callers invoked on every query
                       (SHOW / I_S) pass false.

  @return false on success, true on error
*/

static bool load_trigger_metadata(THD *thd, TABLE *event_table,
                                  LEX_STRING *db_name,
                                  LEX_CSTRING *trg_name,
                                  LEX_STRING *trg_body,
                                  LEX_STRING *trg_definer,
                                  sql_mode_t *sql_mode,
                                  longlong *trg_when,
                                  bool *skip_trigger_record,
                                  Stored_program_creation_ctx **creation_ctx,
                                  bool log_warnings)
{
  *db_name=
    event_table->field[ET_FIELD_DB]->val_lex_string_strmake(thd->mem_root);
  if (db_name->str == nullptr)
    return true;

  *trg_name=
    event_table->field[ET_FIELD_NAME]->val_lex_string_strmake(thd->mem_root);
  if (trg_name->str == nullptr)
    return true;

  *trg_body=
    event_table->field[ET_FIELD_BODY]->val_lex_string_strmake(thd->mem_root);
  if (trg_body->str == nullptr)
    return true;

  *trg_definer=
    event_table->field[ET_FIELD_DEFINER]->val_lex_string_strmake(thd->mem_root);

  if (trg_definer->str == nullptr)
    return true;

  *sql_mode= (sql_mode_t) event_table->field[ET_FIELD_SQL_MODE]->val_int();

  if (Event_creation_ctx::load_from_db(thd, thd->mem_root,
                                       db_name->str, trg_name->str,
                                       event_table,
                                       creation_ctx,
                                       log_warnings))
    /*
      Failure on loading trigger context from the table mysql.event
      isn't considered as error. Just set flags for that case in order to skip
      triggers with invalid metadata
    */
    *skip_trigger_record= true;
  else
    *skip_trigger_record= false;

  if (creation_ctx && *creation_ctx == nullptr)
    return true;

  *trg_when=
    (trg_action_time_type)(event_table->field[ET_FIELD_WHEN]->val_int());

  return false;
}


/**
  events for system triggers stored in the column mysql.event.kind
  has the following values:
  SCHEDULE = 0x01
  STARTUP = 0x02
  SHUTDOWN = 0x04
  LOGON = 0x08
  LOGOFF = 0x10
  DDL = 0x20

  The following function checks the event kind for validness,
  meaning that no bits are set except ones listed above.
  All above bits set is also considered as invalid since
  the bit SCHEDULE and others ones are mutually exclusive.
*/

static inline bool is_trg_kind_invalid(ulonglong trg_event)
{
  constexpr ulonglong SYS_TRG_BITS= Event_parse_data::SYS_TRG_ON_STARTUP  |
                                    Event_parse_data::SYS_TRG_ON_SHUTDOWN |
                                    Event_parse_data::SYS_TRG_ON_LOGON    |
                                    Event_parse_data::SYS_TRG_ON_LOGOFF   |
                                    Event_parse_data::SYS_TRG_ON_DDL;
  constexpr ulonglong ALL_BITS= SYS_TRG_BITS |
                                Event_parse_data::SCHEDULE_EVENT;

  return
    /*
      No bits is set for trigger event that considered
      as error condition
    */
    trg_event == 0 ||
    /*
      All bits is set, i.e
      SCHEDULE | STARTUP | SHUTDOWN | LOGON | LOGOFF | DDL
      that is invalid case
    */
    trg_event == ALL_BITS ||
    /*
      No bits to the left from the most
      significant DDL bit can be set
    */
    ((trg_event) & ~ALL_BITS) != 0 ||
    /*
      SCHEDULE bit and any of STARTUP/SHUTDOWN/LOGON/LOGOFF/DDL
      can't be set together since they are mutually exclusive
    */
    (((trg_event & Event_parse_data::SCHEDULE_EVENT) != 0) &&
     ((trg_event & SYS_TRG_BITS) != 0));
}


/**
  Convert the value for a trigger event time (BEFORE, AFTER) from
  format used for storing in the table mysql.event to host representation
  used in runtime.

  @param when  The original value retrieved from the column
               mysql.event.when

  @return the value converted to the type trg_action_time_type
*/

static inline trg_action_time_type convert_to_action_time_enum(longlong when)
{
  /*
    trigger event time is stored in the mysql.event table in the column
    `when` declared as enum('BEFORE','AFTER'). So, enumerators has
    the following values: 1 for `BEFORE`, 2 for `AFTER`.
    On the other hand, the enum trg_action_time_type has values starting
    from 0, so adjust values restored from the table mysql.event before using
    them for calculations.
  */
  return static_cast<trg_action_time_type>(when - 1);
}


/**
  Helper procedure to append a formatting string to the error message buffer
  with control on buffer overflow. If the buffer already holds a message,
  ", " is inserted before the new text. The result is always NUL-terminated
  and truncated if it does not fit.

  @param err_msg[out]  characters buffer to write the formatted message
  @param cur_msg_len  length of the current message stored in the buffer
  @param err_msg_buf_sz  capacity characters buffer
  @param fmt  format used for message output

  @return length of the message now stored in the buffer
          (always < err_msg_buf_sz)
*/

static size_t write_message_to_buf(char *err_msg,
                                   size_t cur_msg_len,
                                   size_t err_msg_buf_sz,
                                   const char *fmt, ...)
{
  DBUG_ASSERT(err_msg_buf_sz > 0);
  size_t pos= MY_MIN(cur_msg_len, err_msg_buf_sz - 1);

  int n;

  if (pos)
  {
    n= snprintf(err_msg + pos, err_msg_buf_sz - pos, ", ");
    if (n > 0)
      pos= MY_MIN(pos + (size_t) n, err_msg_buf_sz - 1);
  }

  va_list args;
  va_start(args, fmt);
  n= vsnprintf(err_msg + pos, err_msg_buf_sz - pos, fmt, args);
  va_end(args);
  if (n > 0)
    pos= MY_MIN(pos + (size_t) n, err_msg_buf_sz - 1);

  return pos;
}

/**
  Check the trigger kind and trigger time of action for validity.
  Form an error message in case values of trigger kind or time is not valid.

  @param err_msg[out]  buffer where to write the error message in case error
  @param err_msg_buf_sz  size of buffer for an error message
  @param trg_kind  value of a trigger kind to check for validity
  @param trg_when  value of a trigger action time to check for validity

  @return false on success, true on error
*/

static bool check_valid_trigger_metadata(char *err_msg,
                                         size_t err_msg_buf_sz,
                                         ulonglong trg_kind,
                                         longlong trg_when)
{
  bool ret= false;
  size_t cur_msg_len= 0;

  if (is_trg_kind_invalid(trg_kind))
  {
    cur_msg_len= write_message_to_buf(err_msg, 0, err_msg_buf_sz,
                                      "Invalid event.kind value %llu",
                                      trg_kind);
    ret= true;
  }

  if (!(1 <= trg_when && trg_when <= TRG_ACTION_MAX))
  {
    cur_msg_len= write_message_to_buf(err_msg, cur_msg_len, err_msg_buf_sz,
                                      "Invalid event.when value %lld", trg_when);
    ret= true;
  }

  if (!ret)
  {
    trg_action_time_type action_time= convert_to_action_time_enum(trg_when);

    if ((trg_kind & Event_parse_data::SYS_TRG_ON_SHUTDOWN) &&
        action_time == TRG_ACTION_AFTER)
    {
      write_message_to_buf(err_msg, 0, err_msg_buf_sz,
                           "AFTER and SHUTDOWN clauses can't be used together");
      ret= true;
    }
    else if ((trg_kind & Event_parse_data::SYS_TRG_ON_STARTUP) &&
             action_time == TRG_ACTION_BEFORE)
    {
      write_message_to_buf(err_msg, 0, err_msg_buf_sz,
                           "BEFORE and STARTUP clauses can't be used together");
      ret= true;
    }
  }

  return ret;
}


/**
  Check the trigger kind and trigger time of action for validity.
  Raise the error in diagnostics area in case the trigger metadata
  is not valid.

  @param db_name  the database name
  @param trg_name  the trigger name
  @param trg_kind  value of a trigger kind to check for validity
  @param trg_when  value of a trigger action time to check for validity

  @return false on success, true on error
*/

static bool check_valid_trigger_metadata(const LEX_STRING &db_name,
                                         const LEX_CSTRING &trg_name,
                                         ulonglong trg_kind, longlong trg_when)
{
  bool ret;
  char err_msg[MYSQL_ERRMSG_SIZE];

  err_msg[0]= 0;
  ret= check_valid_trigger_metadata(err_msg, sizeof(err_msg),
                                    trg_kind, trg_when);
  if (ret)
    my_error(ER_SYSTEM_TRG_INVALID_METADATA, MYF(0),
             db_name.str, trg_name.str, err_msg);

  return ret;
}


static inline bool
trg_status_is_invalid(longlong trg_status)
{
  return trg_status != Event_parse_data::ENABLED &&
         trg_status != Event_parse_data::DISABLED &&
         trg_status != Event_parse_data::SLAVESIDE_DISABLED;
}
/**
  Fetch a status of the trigger, check for possible values and store
  in out parameter. Write an ERROR to the server log in case the value of
  status is out of valid range

  @param db_name  database name
  @param trg_name  trigger name
  @param event_table  opened mysql.event table
  @param [out] status  the value of status retrieved from the field
                       event.status
  @param write_error_msg_to_log  whether to write the error message to
                                 the logfile in case the trigger has wrong
                                 value of status

  @return false on success, true on error
*/

static inline bool
fetch_and_check_status(LEX_STRING& db_name,
                       LEX_CSTRING& trg_name,
                       TABLE *event_table,
                       Event_parse_data::enum_status *status,
                       bool write_error_msg_to_log)
{
  longlong status_from_db= event_table->field[ET_FIELD_STATUS]->val_int();

  if (trg_status_is_invalid(status_from_db))
  {
    if (write_error_msg_to_log)
      sql_print_error("Fail to load metadata for trigger %s.%s "
                      "[invalid status=%lld]. Skip it.",
                      (db_name.str ? db_name.str : "\"null\""),
                      (trg_name.str ? trg_name.str : "\"null\""),
                      status_from_db);
    /*
      Assign the fake status value 0 to display the message 'INVALID' for
      status field in output of SHOW TRIGGERS statement
    */
    *status= Event_parse_data::INVALID;
    return true;
  }

  *status=
    static_cast<Event_parse_data::enum_status>(status_from_db);

  return false;
}


/**
  Check that the event is enable in the table mysql.event

  @param event_table  opened mysql.event table

  @return true in case the field status of the table mysql.event
          has the value ENABLED; false in case status != ENABLED or
          has invalid value
*/

static inline bool status_enabled(LEX_STRING& db_name,
                                  LEX_CSTRING& trg_name,
                                  TABLE *event_table)
{
  Event_parse_data::enum_status trg_status;
  if (fetch_and_check_status(db_name, trg_name, event_table,
                             &trg_status, true))
    return false;

  return trg_status == Event_parse_data::ENABLED;
}


/**
  Load system triggers of the specified type from the table mysql.event

  @param thd  thread context
  @param trg_action_time   action time of trigger (BEFORE, AFTER) that is
                           requested by the caller
  @param trg_type_to_load  type of system triggers to load (ON STARTUP,
                           ON SHUTDOWN, etc)
  @param[out] triggers_list  the list of Sys_trigger objects to execute for
                             specified combination of trigger
                             'action time'/type

  @return false on success, true on error
  @note failure on opening the table mysql.event is not considered as error
*/

static bool load_system_triggers(THD *thd,
                                 trg_action_time_type trg_action_time,
                                 Event_parse_data::enum_kind trg_type_to_load,
                                 List<Sys_trigger> *triggers_list)
{
  TABLE *event_table;
  start_new_trans new_trans(thd);
  bool sys_triggers_enabled;

  /*
    Don't use MYSQL_LOCK_IGNORE_TIMEOUT here: a conflicting lock on
    mysql.event held by another session must not make the server hang
    on startup/shutdown for up to LONG_TIMEOUT. Use lock_wait_timeout of the
    THD dedicated to system triggers instead.
  */
  if (Event_db_repository::open_event_table(thd, TL_READ, &event_table,
                                            false, &sys_triggers_enabled,
                                            false))
  {
    sql_print_error("The error on opening mysql.event table is [%s]",
                    thd_error_message(thd));
    thd->clear_error();
    return false;
  }

  auto scope_cleaner= make_scope_exit(
    [&thd]()
    {
      thd->commit_whole_transaction_and_close_tables();
    }
  );

  if (sys_triggers_enabled == false)
  {
    /*
      The layout of mysql.event has the column `kind`, but wasn't verified
      to be usable for system triggers (e.g. the table comes from a newer
      server version), so stored triggers can't be run. Don't do it silently.
    */
    if (event_table->s->fields > ET_FIELD_KIND)
      sql_print_warning("The layout of the table mysql.event is not "
                        "supported for system triggers, they are not run");
    return false;
  }

  READ_RECORD read_record_info;
  if (init_read_record(&read_record_info, thd, event_table,
                       nullptr, nullptr, 0, 1, false))
    return true;

  bool ret= false;
  int read_result;
  while (!(read_result= read_record_info.read_record()))
  {
    /*
      Skip records for real events (not triggers)
    */
    if (!is_sys_trigger_row(event_table))
      continue;

    longlong trg_kind_in= event_table->field[ET_FIELD_KIND]->val_int();
    /*
      Skip records not matching the requested trigger type
    */
    if ((trg_kind_in & trg_type_to_load) == 0)
      continue;

    LEX_CSTRING trg_name= null_clex_str;
    LEX_STRING db_name= empty_lex_str, trg_body= empty_lex_str,
               trg_definer= empty_lex_str;
    longlong trg_when_in;
    Stored_program_creation_ctx *creation_ctx;
    bool skip_trigger;
    sql_mode_t sql_mode;
    if (load_trigger_metadata(thd, event_table, &db_name, &trg_name,
                              &trg_body, &trg_definer, &sql_mode,
                              &trg_when_in, &skip_trigger, &creation_ctx,
                              true))
    {
      ret= true;
      break;
    }

    /*
      Skip records for disabled triggers or triggers with invalid status
    */
    if (!status_enabled(db_name, trg_name, event_table))
      continue;

    if (skip_trigger)
    {
      sql_print_error("Fail to load metadata for trigger %s.%s [%s]. Skip it.",
                      (db_name.str ? db_name.str : "\"null\""),
                      (trg_name.str ? trg_name.str : "\"null\""),
                      "invalid creation context");

      /*
        Skip triggers with invalid data fetched from the table mysql.event
      */
      continue;
    }

    char err_msg[MYSQL_ERRMSG_SIZE];
    err_msg[0]= 0;
    if (check_valid_trigger_metadata(err_msg, sizeof(err_msg),
                                     trg_kind_in, trg_when_in))
    {
      sql_print_error("Fail to load metadata for trigger %s.%s [%s]. Skip it.",
                      (db_name.str ? db_name.str : "\"null\""),
                      (trg_name.str ? trg_name.str : "\"null\""),
                      err_msg);
      /*
        Skip triggers with invalid metadata (assuming that somebody updated
        the trigger metadata explicitly bypassing the SQL interface (i.e.,
        the trigger metadata is set explicitly with the statement
        `UPDATE mysql.event SET ...`))
      */
      continue;
    }

    trg_action_time_type  trg_when= convert_to_action_time_enum(trg_when_in);
    /*
      Skip triggers not matching requested action time
    */
    if (trg_when != trg_action_time)
      continue;

    bool parse_error= false;
    Sys_trigger *sys_trg=
      instantiate_sys_trigger(thd, db_name, trg_name,
                              trg_definer,
                              trg_body, sql_mode, creation_ctx,
                              &parse_error);

    if (parse_error)
    {
      delete sys_trg;
      sql_print_error("Error on parsing the trigger %s.%s retrieved "
                      "from mysql.event: [%s]. Skip it.",
                      db_name.str, trg_name.str,
                      thd_error_message(thd));
      thd->clear_error();

      /*
        Skip triggers containing non-parsable body, probably updated
        intentionally for some records in the table mysql.event. Doing this way
        we allow to start server even on presence of unparseable triggers
      */
      continue;
    }

    if (sys_trg == nullptr ||
        triggers_list->push_back(sys_trg, thd->mem_root))
    {
      delete sys_trg;
      /* OOM error happened */
      ret= true;
      break;
    }
  }

  if (read_result > 0)
  {
    sql_print_error("Failure on reading from the table mysql.event: [%s]",
                    thd_error_message(thd));
    ret= true;
  }

  end_read_record(&read_record_info);

  return ret;
}


/**
  Initialize THD used for handling System triggers ON STARTUP/ON SHUTDOWN
*/

static THD*
init_thd_for_on_startup_shutdown_triggers()
{
  /*
    operator new() for the class THD invokes my_malloc for memory allocation
    and passes it the flag MY_FAE that forces calling abort() in case
    OOM error. It means that thd_for_sys_triggers never equals nullptr.
  */
  THD *thd_for_sys_triggers= new THD{next_thread_id()};

  DBUG_ASSERT(thd_for_sys_triggers != nullptr);

  thd_for_sys_triggers->system_thread= SYSTEM_THREAD_GENERIC;
  thd_for_sys_triggers->set_command(COM_DAEMON);
  server_threads.insert(thd_for_sys_triggers);
  thd_for_sys_triggers->store_globals();
  thd_for_sys_triggers->set_query_inner(
    (char*) STRING_WITH_LEN("load_system_triggers"),
    default_charset_info);
  thd_for_sys_triggers->set_time();

  /*
    Turn off read only mode for THD dedicated to handling system triggers
  */
  thd_for_sys_triggers->security_ctx->master_access.force_allow(
    PRIV_IGNORE_READ_ONLY, true);
  thd_for_sys_triggers->tx_read_only= false;
  thd_for_sys_triggers->variables.tx_read_only= false;
  lex_start(thd_for_sys_triggers);

  thd_for_sys_triggers->variables.lock_wait_timeout=
    sys_trg_lock_wait_timeout;

  return thd_for_sys_triggers;
}


/**
  Run system triggers for specified action time and event type, if any.

  @param triggers_list List of triggers for run
  @param action_time  Time when trigger is invoked (before or after)
  @param event_type   Type of trigger to fire (ON STARTUP, ON SHUTDOWN)
*/

static void
run_sys_triggers(List<Sys_trigger> &triggers_list,
                 enum trg_action_time_type action_time,
                 trg_sys_event_type event_type)
{
  if (triggers_list.is_empty())
    return;

  const bool do_output_info= (global_system_variables.log_warnings);
  const LEX_CSTRING &action_type_name=
      base_event_names[event_type - TRG_EVENT_STARTUP + 1];
  const LEX_CSTRING &action_time_name= base_event_time[action_time];

  if (do_output_info)
    sql_print_information("Start execution of %s %s triggers",
                          action_time_name.str, action_type_name.str);
  List_iterator_fast<Sys_trigger> iter(triggers_list);
  Sys_trigger *trg;
  while ((trg= iter++))
  {
    trg->execute();
  }

  if (do_output_info)
    sql_print_information("End execution of %s %s triggers",
                          action_time_name.str, action_type_name.str);
}


/**
  Release any resource allocated in runtime for support of system triggers.
*/

static void release_resources(THD *original_thd,
                              THD *thd_for_sys_triggers,
                              List<Sys_trigger> *triggers_list)
{
  triggers_list->delete_elements();
  close_thread_tables(thd_for_sys_triggers);
  lex_end_nops(thd_for_sys_triggers->lex);
  server_threads.erase(thd_for_sys_triggers);
  delete thd_for_sys_triggers;

  set_current_thd(original_thd);
}


/**
  Core procedure to run system triggers ON STARTUP/ON SHUTDOWN

  @param action_time  trigger action time
  @param trg_event    event type (TRG_EVENT_STARTUP, TRG_EVENT_SHUTDOWN)
*/

static void invoke_sys_triggers(trg_action_time_type action_time,
                                trg_sys_event_type trg_event)
{
  THD *original_thd= current_thd;
  THD *thd_for_sys_triggers= init_thd_for_on_startup_shutdown_triggers();

  Event_parse_data::enum_kind trg_kind=
    (Event_parse_data::enum_kind)events_to_kind(sys_trg2bit(trg_event));

  List<Sys_trigger> triggers_list;
  if (load_system_triggers(thd_for_sys_triggers,
                           action_time,
                           trg_kind,
                           &triggers_list))
  {
    sql_print_error("Fail to load system triggers metadata from "
                    "the table mysql.event [%s]",
                    thd_error_message(thd_for_sys_triggers));
    thd_for_sys_triggers->clear_error();
    release_resources(original_thd, thd_for_sys_triggers, &triggers_list);
    return;
  }

  run_sys_triggers(triggers_list, action_time, trg_event);

  release_resources(original_thd, thd_for_sys_triggers, &triggers_list);
}


/**
  Load ON STARTUP triggers from the table mysql.event and run them

  @param bootstrap_or_noacl  true in case server is run either with bootstrap
                             or skip_grant_table option, else false
*/

void run_after_startup_triggers(bool bootstrap_or_noacl)
{
  if (bootstrap_or_noacl)
    return;

  invoke_sys_triggers(TRG_ACTION_AFTER, TRG_EVENT_STARTUP);
}


/**
  Run ON SHUTDOWN triggers

  @param bootstrap_or_noacl  true in case server is run either with bootstrap
                             or skip_grant_table option, else false
*/

void run_before_shutdown_triggers(bool bootstrap_or_noacl)
{
  if (bootstrap_or_noacl)
    return;

  invoke_sys_triggers(TRG_ACTION_BEFORE, TRG_EVENT_SHUTDOWN);
}


static bool send_show_create_trigger_result(
  THD *thd, MEM_ROOT *mem_root,
  Protocol *protocol,
  const LEX_CSTRING &trg_name,
  const LEX_CSTRING &trg_sql_mode,
  const LEX_CSTRING &trg_create_sql_stmt,
  MYSQL_TIME created,
  CHARSET_INFO *client_cs,
  CHARSET_INFO *connection_cl,
  CHARSET_INFO *db_cl)
{
  if (send_show_create_trigger_metadata(thd, mem_root, protocol,
                                        trg_sql_mode, trg_create_sql_stmt))
    return true;

  protocol->prepare_for_resend();

  protocol->store(trg_name.str,
                  trg_name.length,
                  system_charset_info);

  protocol->store(trg_sql_mode.str,
                  trg_sql_mode.length,
                  system_charset_info);

  protocol->store(trg_create_sql_stmt.str,
                  trg_create_sql_stmt.length,
                  client_cs);

  protocol->store(&client_cs->cs_name, system_charset_info);

  protocol->store(&connection_cl->coll_name, system_charset_info);

  protocol->store(&db_cl->coll_name, system_charset_info);

  protocol->store_datetime(&created, 2);

  bool ret= protocol->write();

  if (!ret)
    my_eof(thd);

  return ret;
}


/**
  Get the event creation timestamp

  @param event_table  opened mysql.event table

  @return date and time when the event was created
*/

static inline
MYSQL_TIME event_created_timestamp(TABLE *event_table)
{
  ulonglong created= event_table->field[ET_FIELD_CREATED]->val_int();
  MYSQL_TIME created_timestamp;
  int not_used= 0;

  number_to_datetime_or_date(created, 0, &created_timestamp, 0, &not_used);

  return created_timestamp;
}


/**
  Check whether the current user either has the SUPER privilege or
  permissions to query data from the mysql.event table.

  @param thd  thread context

  @return false on success, true on error
*/

static bool check_for_permissions_to_search_sys_triggers(THD *thd,
                                                         bool no_error)
{
  if (check_global_access(thd, SUPER_ACL, true))
  {
    TABLE_LIST tables;
    bzero((char*) &tables,sizeof(tables));
    tables.db= MYSQL_SCHEMA_NAME;
    tables.table_name=
      Lex_ident_table(Event_db_repository_common::MYSQL_EVENT_NAME);
    tables.alias=
      Lex_ident_table(Event_db_repository_common::MYSQL_EVENT_NAME);
    tables.lock_type= TL_READ;

    if (check_single_table_access (thd, SELECT_ACL, &tables, no_error))
      return true;
  }

  return false;
}


/**
  Implementation of SHOW CREATE TRIGGER statement for system triggers

  @param thd       thread context
  @param trg_name  trigger name specified for SHOW CREATE TRIGGER statement

  @return false on success, true on error
*/

bool show_create_sys_trigger(THD *thd, const sp_name *trg_name)
{
  start_new_trans new_trans(thd);
  TABLE *event_table;
  /*
    Activate the guard to restore original sql_mode
    on any return path from this function.
   */
  Session_states_guard guard{thd};

  bool sys_triggers_enabled, ret;

  Table_exists_error_handler_ex no_such_table_handler;
  thd->push_internal_handler(&no_such_table_handler);
  ret= Event_db_repository::open_event_table(thd, TL_READ, &event_table,
                                             false, &sys_triggers_enabled);
  thd->pop_internal_handler();
  if (ret)
  {
    if (no_such_table_handler.safely_trapped_errors())
    {
      /*
        Raise the error ER_TRG_DOES_NOT_EXIST when the table mysql.event
        is missing
      */
      my_error(ER_TRG_DOES_NOT_EXIST, MYF(0));
    }

    return true;
  }

  auto scope_cleaner= make_scope_exit(
    [&thd]()
    {
      thd->commit_whole_transaction_and_close_tables();
    }
  );

  if (!sys_triggers_enabled)
  {
    /*
      The variable sys_triggers_enabled has the value false in case
      the table mysql.event lacks some columns required for support of
      system triggers. It is assumed that this use case is possible when
      MariaDB server with support of system triggers is started against
      database created by prior version of server w/o such support.
      In this case raise the error ER_TRG_DOES_NOT_EXIST since a system
      trigger can't exist in such database
    */
    my_error(ER_TRG_DOES_NOT_EXIST, MYF(0));
    return true;
  }

  bool has_event_with_the_same_name= false;
  bool found __attribute__((unused));
  /*
    Set up the search key and look up the record in mysql.event for
    the trigger.
  */
  if (fetch_trigger_record_by_name(event_table, trg_name,
                                   &found,
                                   &has_event_with_the_same_name,
                                   REPORT_TRG_DOES_NOT_EXIST_ERROR,
                                   DO_CHECK_EVENT_NAME_COLLISION))
    return true;

  /*
    Trigger doesn't exist in case the record is for the real event
  */
  if (has_event_with_the_same_name)
  {
    my_error(ER_TRG_DOES_NOT_EXIST, MYF(0));
    return true;
  }

  /*
    Check whether the user running SHOW CREATE TRIGGER statement
    has permissions to query data about system triggers.
    Do checking for access rights after presence of the trigger assured, else
    ER_SPECIFIC_ACCESS_DENIED_ERROR be emitted instead of ER_TRG_DOES_NOT_EXIST
    that misleading in case a user mistyping the DML trigger name.
  */
  if (check_for_permissions_to_search_sys_triggers(thd, false))
    return true;

  LEX_STRING db_name, trg_body, trg_definer;
  LEX_CSTRING trigger_name{(char*)trg_name->m_name.str,
                           trg_name->m_name.length};
  sql_mode_t sql_mode;
  longlong trg_when_in;
  Stored_program_creation_ctx *creation_ctx;
  bool invalid_creating_ctx;
  if (load_trigger_metadata(thd, event_table, &db_name, &trigger_name,
                            &trg_body, &trg_definer, &sql_mode, &trg_when_in,
                            &invalid_creating_ctx, &creation_ctx, false))
  {
    my_error(ER_CANNOT_LOAD_FROM_TABLE_V2, MYF(0), "mysql", "event");
    return true;
  }

  if (invalid_creating_ctx)
    push_warning_printf(thd,
                            Sql_condition::WARN_LEVEL_WARN,
                            ER_SYSTEM_TRG_INVALID_METADATA,
                            ER_THD(thd, ER_SYSTEM_TRG_INVALID_METADATA),
                            (const char *) db_name.str,
                            (const char *) trigger_name.str,
                            "invalid creation context");

  ulonglong trg_kind_in=
    static_cast<ulonglong>(event_table->field[ET_FIELD_KIND]->val_int());

  if (check_valid_trigger_metadata(db_name, trigger_name,
                                   trg_kind_in, trg_when_in))
    return true;

  String create_trg_stmt;
  trg_action_time_type trg_when= convert_to_action_time_enum(trg_when_in);

  longlong trg_status= event_table->field[ET_FIELD_STATUS]->val_int();
  if (trg_status_is_invalid(trg_status))
  {
    char err_msg[64];
    snprintf(err_msg, sizeof(err_msg), "Invalid event.status value %lld",
             trg_status);
    my_error(ER_SYSTEM_TRG_INVALID_METADATA, MYF(0),
             db_name.str, trigger_name.str, err_msg);
    return true;
  }

  if (reconstruct_create_trigger_stmt(
        thd, &create_trg_stmt,
        trg_definer,
        trigger_name,
        trg_kind_in,
        trg_when,
        trg_body,
        (Event_parse_data::enum_status)trg_status))
    return true;

  LEX_CSTRING trg_sql_mode_str;
  sql_mode_string_representation(thd, sql_mode, &trg_sql_mode_str);

  MYSQL_TIME created_timestamp= event_created_timestamp(event_table);

  if (send_show_create_trigger_result(thd, thd->mem_root, thd->protocol,
                                      trg_name->m_name,
                                      trg_sql_mode_str,
                                      create_trg_stmt.to_lex_cstring(),
                                      created_timestamp,
                                      creation_ctx->get_client_cs(),
                                      creation_ctx->get_connection_cl(),
                                      creation_ctx->get_db_cl()))
    return true;

  return false;
}


/**
  Fill a record of information_schema.triggers for a system trigger

  @param thd       thread context
  @param trg_name  the trigger name
  @param table     TABLE object for the table information_schema.triggers
  @param db_name   the name of database where the trigger is defined
  @param sql_mode  sql_mode used on trigger creation
  @param definer   definer used on trigger creation
  @param trg_body  body of the trigger
  @param trg_body_cs  character set of trg_body: the client character set
                      the trigger was created with, or utf8 in case
                      the utf8 representation of the body is used
  @param trg_time  trigger event time (BEFORE or AFTER)
  @param trg_event trigger event (ON STARTUP, ON SHUTDOWN, etc)
  @param created_timestamp  date/time when the trigger created
  @param client_cs_name  client character set name
  @param connection_cl_name  connection collation name
  @param db_cl_name  database collation name
  @param trg_status  status of the trigger (ENABLED, DISABLED,
                                            SLAVESIDE_DISABLED)

  @return false on success, true on error
*/

static bool store_sys_trigger(THD *thd, const LEX_CSTRING &trg_name,
                              TABLE *table, const LEX_STRING *db_name,
                              sql_mode_t sql_mode,
                              const LEX_STRING &definer,
                              const LEX_STRING &trg_body,
                              CHARSET_INFO *trg_body_cs,
                              const LEX_CSTRING &trg_time,
                              const LEX_CSTRING &trg_event,
                              const MYSQL_TIME &created_timestamp,
                              const LEX_CSTRING &client_cs_name,
                              const LEX_CSTRING &connection_cl_name,
                              const LEX_CSTRING &db_cl_name,
                              const LEX_CSTRING &trg_status)
{
  CHARSET_INFO *cs= system_charset_info;

  restore_record(table, s->default_values);
  /* TRIGGER_CATALOG */
  table->field[0]->store(STRING_WITH_LEN("def"), cs);
  /* TRIGGER_SCHEMA */
  table->field[1]->store(*db_name, cs);
  /* TRIGGER_NAME */
  table->field[2]->store(trg_name, cs);
  /* EVENT_MANIPULATION for a system trigger (STARTUP, SHUTDOWN, DDL, etc) */
  table->field[3]->store(trg_event, cs);
  /* EVENT_OBJECT_CATALOG */
  table->field[4]->store(STRING_WITH_LEN("def"), cs);
  /* EVENT_OBJECT_SCHEMA */
  table->field[5]->store(empty_clex_str, cs);
  /* EVENT_OBJECT_TABLE */
  table->field[6]->store(empty_clex_str, cs);
  /* ACTION_ORDER */
  table->field[7]->store(0, true);
  /* ACTION_CONDITION */
  table->field[8]->set_null();
  /* ACTION_STATEMENT */
  table->field[9]->set_notnull();
  table->field[9]->store(trg_body.str, trg_body.length, trg_body_cs);

  /* ACTION_ORIENTATION */
  table->field[10]->store(STRING_WITH_LEN("STATEMENT"), cs);
  /* ACTION_TIMING (BEFORE, AFTER) */
  table->field[11]->store(trg_time, cs);
  /* ACTION_REFERENCE_OLD_TABLE */
  table->field[12]->set_null();
  /* ACTION_REFERENCE_NEW_TABLE */
  table->field[13]->set_null();
  /* ACTION_REFERENCE_OLD_ROW */
  table->field[14]->store(empty_clex_str, cs);
  /* ACTION_REFERENCE_NEW_ROW */
  table->field[15]->store(empty_clex_str, cs);

  /* CREATED */
  table->field[16]->set_notnull();
  table->field[16]->store_time_dec(&created_timestamp, 2);

  LEX_CSTRING sql_mode_rep;
  sql_mode_string_representation(thd, sql_mode, &sql_mode_rep);
  /* SQL_MODE */
  table->field[17]->store(sql_mode_rep.str, sql_mode_rep.length, cs);
  /* DEFINER */
  table->field[18]->set_notnull();
  table->field[18]->store(definer, cs);
  /* CHARACTER_SET_CLIENT */
  table->field[19]->store(client_cs_name, cs);
  /* COLLATION_CONNECTION */
  table->field[20]->store(connection_cl_name, cs);
  /* DATABASE_COLLATION */
  table->field[21]->store(db_cl_name, cs);
  table->field[22]->store(trg_status, cs);

  return schema_table_store_record(thd, table);
}


/**
  Retrieve information about a system trigger from the table mysql.event
  and store it in information schema

  @param thd  thread context
  @param ev_table  Opened table mysql.event
  @param tables  an instance of the struct TABLE_LIST for the table
                 information_schema.triggers

  @return false on success, true on error
*/

static bool retrieve_and_store_record(THD *thd, TABLE *ev_table,
                                      TABLE_LIST *tables)
{
  if (!is_not_event_row(ev_table))
    /* Skip records for regular event */
    return false;

  LEX_CSTRING trg_name;
  LEX_STRING db_name, trg_body, trg_definer;
  longlong trg_when_in;
  sql_mode_t sql_mode;
  bool skip_trigger_record;
  if (load_trigger_metadata(thd, ev_table, &db_name, &trg_name, &trg_body,
                            &trg_definer, &sql_mode, &trg_when_in,
                            &skip_trigger_record, nullptr, false))
  {
    // OOM condition
    my_error(ER_OUT_OF_RESOURCES, MYF(0));

    return true;
  }

  const char *wild= thd->lex->wild ? thd->lex->wild->ptr() : NullS;
  if (!(!wild || !wild[0] || !wild_case_compare(system_charset_info,
                                                trg_name.str, wild)))
    return false;

  longlong kind_val= ev_table->field[ET_FIELD_KIND]->val_int();
  char err_detail[128];
  err_detail[0]= 0;
  if (skip_trigger_record ||
      check_valid_trigger_metadata(err_detail, sizeof(err_detail),
                                   kind_val, trg_when_in))
  {
    /*
      This function is called as part of handling the statement
      SHOW TRIGGERS or querying the table information_schema.TRIGGERS.
      Output the warning in order to get the DBA a chance to find and drop
      invalid trigger entry.
    */
    push_warning_printf(thd,
                        Sql_condition::WARN_LEVEL_WARN,
                        ER_SYSTEM_TRG_INVALID_METADATA,
                        ER_THD(thd, ER_SYSTEM_TRG_INVALID_METADATA),
                        (const char *) db_name.str,
                        (const char *) trg_name.str,
                        err_detail[0] ? err_detail :
                                        "invalid creation context");

    return false;
  }

  trg_action_time_type trg_when= convert_to_action_time_enum(trg_when_in);

  const Lex_cstring client_cs_name(
    ev_table->field[ET_FIELD_CHARACTER_SET_CLIENT]->val_lex_string_strmake(
      thd->mem_root));

  if (client_cs_name.str == nullptr)
    return true;

  const Lex_cstring connection_cs_name(
    ev_table->field[ET_FIELD_COLLATION_CONNECTION]->val_lex_string_strmake(
      thd->mem_root));

  if (connection_cs_name.str == nullptr)
    return true;

  const Lex_cstring db_cs_name(
    ev_table->field[ET_FIELD_DB_COLLATION]->val_lex_string_strmake(
      thd->mem_root));

  if (db_cs_name.str == nullptr)
    return true;

  MYSQL_TIME created_timestamp= event_created_timestamp(ev_table);
  char event_names_buf[max_event_names_length + 1];

  Event_parse_data::enum_status trg_status;
  /*
    Ignore possible error caused by invalid value of status to display
    information about trigger independently on status value
  */
  (void)fetch_and_check_status(db_name, trg_name, ev_table,
                               &trg_status, false);

  /*
    Prefer the utf8 representation of the body. Fall back to converting
    the body from the client character set for rows having no body_utf8.
  */
  LEX_STRING body_to_show= trg_body;
  CHARSET_INFO *body_cs= system_charset_info;
  Field *body_utf8_field= ev_table->field[ET_FIELD_BODY_UTF8];
  if (!body_utf8_field->is_null())
  {
    LEX_CSTRING body_utf8=
      body_utf8_field->val_lex_string_strmake(thd->mem_root);
    if (body_utf8.str == nullptr)
      return true;
    body_to_show.str= const_cast<char*>(body_utf8.str);
    body_to_show.length= body_utf8.length;
  }
  else if (CHARSET_INFO *client_cs=
             get_charset_by_csname(client_cs_name.str, MY_CS_PRIMARY,
                                   MYF(0)))
    body_cs= client_cs;

  return store_sys_trigger(
    thd, trg_name, tables->table, &db_name, sql_mode, trg_definer,
    body_to_show, body_cs,
    base_event_time[trg_when],
    events_to_string(event_names_buf, kind_val),
    created_timestamp,
    client_cs_name,
    connection_cs_name,
    db_cs_name,
    ev_status_to_str(trg_status));
}


#undef DONT_REPORT_TRG_DOES_NOT_EXIST_ERROR
#undef REPORT_TRG_DOES_NOT_EXIST_ERROR
#undef DO_CHECK_EVENT_NAME_COLLISION
#undef DONT_CHECK_EVENT_NAME_COLLISION


/**
  Do full table scan of the table mysql.event to retrieve information about
  a system trigger from the table mysql.event. Store retrieved data into
  the table information_schema.triggers

  @param thd       thread context
  @param ev_table  opened table mysql.event
  @param tables    an instance of the struct TABLE_LIST for the table
                   information_schema.triggers

  @return false on success, true on error
*/

static bool full_scan_mysql_event_table(THD *thd, TABLE *ev_table,
                                        TABLE_LIST *tables)
{
  READ_RECORD read_record_info;
  if (init_read_record(&read_record_info, thd, ev_table,
                       nullptr, nullptr, 0, 1, false))
    return true;

  bool ret= false;
  int read_result;

  while (!(read_result= read_record_info.read_record()) &&
         !thd->killed && !thd->is_error())
  {
    if (retrieve_and_store_record(thd, ev_table, tables))
    {
      ret= true;
      break;
    }
  }

  end_read_record(&read_record_info);

  if (ret)
    return true;

  /* Read result == -1 in case full file has been read (EOF reached) */
  if (read_result < 0)
    return false;

  /*  Some error happened on read from data file */
  return true;
}


/**
  Do index scan of the table mysql.event to retrieve information about
  a system trigger from the table mysql.event. Store retrieved data into
  the table information_schema.triggers

  @param thd       thread context
  @param ev_table  opened table mysql.event
  @param tables    an instance of the struct TABLE_LIST for the table
                   information_schema.triggers

  @return false on success, true on error
*/

static bool index_scan_mysql_event_table(THD *thd, TABLE *ev_table,
                                         TABLE_LIST *tables)
{
  KEY *key_info;
  uint key_len;
  uchar *key_buf;

  const LEX_CSTRING *lexdb= &thd->lex->first_select_lex()->db;
  if (is_infoschema_db(lexdb) || is_perfschema_db(lexdb))
    return false;

  int ret= ev_table->file->ha_index_init(0, 1);

  if (ret)
  {
    ev_table->file->print_error(ret, MYF(0));
    return true;
  }

  if (check_event_table_primary_key(ev_table))
  {
    my_error(ER_CANNOT_LOAD_FROM_TABLE_V2, MYF(0), "mysql", "event");
    ev_table->file->ha_index_end();

    return true;
  }

  const DBNameBuffer db_tmp(*lexdb, lower_case_table_names);
  const char *db= db_tmp.to_lex_cstring().str;

  ev_table->field[ET_FIELD_DB]->store(db, strlen(db), system_charset_info);

  key_info= ev_table->key_info;

  key_len= key_info->key_part[0].store_length;

  if (!(key_buf= (uchar *)alloc_root(thd->mem_root, key_len)))
  {
    ev_table->file->ha_index_end();

    return true;
  }

  key_copy(key_buf, ev_table->record[0], key_info, key_len);
  ret= ev_table->file->ha_index_read_map(ev_table->record[0],
                                         key_buf,
                                         (key_part_map)1,
                                         HA_READ_KEY_EXACT);
  if (!ret)
  {
    do
    {
      if (retrieve_and_store_record(thd, ev_table, tables))
      {
        ev_table->file->ha_index_end();

        return true;
      }

      ret= ev_table->file->ha_index_next_same(ev_table->record[0],
                                              key_buf, key_len);
    }
    while (ret == 0);
  }

  /*  ret is guaranteed to be != 0 */
  if (ret == HA_ERR_END_OF_FILE || ret == HA_ERR_KEY_NOT_FOUND)
    ret= 0;
  else
    ev_table->file->print_error(ret, MYF(0));

  ev_table->file->ha_index_end();

  return ret != 0;
}

/**
  Fill in the table information_schema.triggers with data about existing
  system triggers based on the data stored in the table mysql.event.

  @param thd     thread context
  @param tables  an instance of the struct TABLE_LIST for the table
                 information_schema.triggers

  @return false on success, true on error
*/

bool fill_schema_triggers_from_mysql_events(THD *thd, TABLE_LIST *tables)
{
  /*
    Check for permissions to query mysql database before searching
    system triggers; do it silently (no_errors=true) in order to don't break
    the whole statement SHOW TRIGGERS in case there are also DML triggers
   */
  if (check_for_permissions_to_search_sys_triggers(thd, true))
    return false;

  start_new_trans new_trans(thd);

  bool sys_triggers_enabled, ret;
  TABLE *ev_table;

  Query_tables_list query_tables_list_backup;
  thd->lex->reset_n_backup_query_tables_list(&query_tables_list_backup);

  Table_exists_error_handler_ex no_such_table_handler;
  thd->push_internal_handler(&no_such_table_handler);
  ret= Event_db_repository::open_event_table(thd, TL_READ, &ev_table, true,
                                             &sys_triggers_enabled);
  thd->pop_internal_handler();
  if (ret)
  {
    thd->lex->restore_backup_query_tables_list(&query_tables_list_backup);

    /*
      Catch the possible error ER_EVENT_OPEN_TABLE_FAILED that can be raised
      by the method check_event_table_for_validness() in case opening
      the mysql.event table with broken layout. In that case, clear the error
      and return success to be backward compatible with previous version of
      server where SHOW TRIGGERS didn't access to the mysql.event table and
      operated solely on .TRG/.TRN files. By the same reason, catch the error
      ER_NO_SUCH_TABLE since mariadb server can be started on the data
      dictionary missing the table mysql.event
    */
    if (thd->is_error() &&
        (thd->get_stmt_da()->sql_errno() == ER_EVENT_OPEN_TABLE_FAILED))
    {
      thd->clear_error();
      return false;
    }

    if (no_such_table_handler.safely_trapped_errors())
      return false;

    return true;
  }

  auto scope_cleaner= make_scope_exit(
    [&thd, &query_tables_list_backup]()
    {
      thd->commit_whole_transaction_and_close_tables();

      thd->lex->restore_backup_query_tables_list(&query_tables_list_backup);
    }
  );

  if (!sys_triggers_enabled)
  {
    /*
      ET_FIELD_KIND, ET_FIELD_WHEN accessed later in the method
        retrieve_and_store_record ()
      are missed on old mysql.event. In this case just return from
      the function.
    */

    return false;
  }

  /*
    lexdb == null_clex_str in case executing a direct query from
    information_schema.triggers. For SHOW TRIGGERS lexdb != null_clex_str
  */
  if (thd->lex->first_select_lex()->db.str == nullptr)
    return full_scan_mysql_event_table(thd, ev_table, tables);
  else
    return index_scan_mysql_event_table(thd, ev_table, tables);
}
