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

#ifndef _EVENT_COMMON_H_
#define _EVENT_COMMON_H_

#include "sp_head.h"       // Stored_program_creation_ctx
#include "sql_alloc.h"     // Sql_alloc

/**
  Event_creation_ctx -- creation context of events.
*/

class Event_creation_ctx :public Stored_program_creation_ctx,
                          public Sql_alloc
{
public:
  static bool load_from_db(THD *thd,
                           MEM_ROOT *event_mem_root,
                           const char *db_name,
                           const char *event_name,
                           TABLE *event_tbl,
                           Stored_program_creation_ctx **ctx,
                           bool log_warnings);

public:
  Stored_program_creation_ctx *clone(MEM_ROOT *mem_root) override
  {
    return new (mem_root)
               Event_creation_ctx(m_client_cs, m_connection_cl, m_db_cl);
  }

protected:
  Object_creation_ctx *create_backup_ctx(THD *thd) const override
  {
    /*
      We can avoid usual backup/restore employed in stored programs since we
      know that this is a top level statement and the worker thread is
      allocated exclusively to execute this event.
    */

    return NULL;
  }

private:
  Event_creation_ctx(CHARSET_INFO *client_cs,
                     CHARSET_INFO *connection_cl,
                     CHARSET_INFO *db_cl)
    : Stored_program_creation_ctx(client_cs, connection_cl, db_cl)
  { }
};

class Event_table_check_intact_log_error : public Table_check_intact_log_error
{
public:
  /** Checks whether a table is intact. */
  bool check(TABLE *table, const TABLE_FIELD_DEF *table_def,
             const TABLE_FIELD_DEF *table_def_wo_sys_triggers,
             bool force_error,
             bool *system_triggers_enabled);
};

class Event_db_repository_common
{
public:
  static bool open_event_table(THD *thd, enum thr_lock_type lock_type,
                               TABLE **table,
                               bool force_error,
                               bool *enable_sys_trg,
                               bool ignore_lock_timeout= true);

  static bool open_event_table(THD *thd, enum thr_lock_type lock_type,
                               TABLE **table,
                               bool force_error,
                               bool ignore_lock_timeout= true)
  {
    bool sys_triggers_enabled __attribute__((unused));
    return open_event_table(thd, lock_type, table, force_error,
                            &sys_triggers_enabled, ignore_lock_timeout);
  }

  static bool check_system_tables(THD *thd);

  /** In case of an error, a message is printed to the error log. */
  static Event_table_check_intact_log_error table_intact;

  static const LEX_CSTRING MYSQL_EVENT_NAME;

  static const TABLE_FIELD_DEF event_table_def;

  static const TABLE_FIELD_DEF event_table_def_wo_trg;

  static bool check_event_table_for_validness(TABLE *ev,
                                              bool force_error,
                                              bool *system_triggers_enabled);

  static void drop_schema_events(THD *thd, const LEX_CSTRING *schema);
};

class Events_common
{
public:
  static ulong startup_state;

  /*
    the following block is to support --event-scheduler command line option
    and the @@global.event_scheduler SQL variable.
    See sys_var.cc
  */
  enum enum_opt_event_scheduler { EVENTS_OFF, EVENTS_ON, EVENTS_DISABLED,
                                  EVENTS_ORIGINAL };
};

bool create_query_string(THD *thd, String *buf);
bool check_event_table_primary_key(TABLE *table);
LEX_CSTRING ev_status_to_str(longlong status);
int sortcmp_lex_string(const LEX_CSTRING *s, const LEX_CSTRING *t,
                       const CHARSET_INFO *cs);

bool is_sys_trigger_row_impl(TABLE *event_table, bool exact_match);

static inline bool is_not_event_row(TABLE *event_table)
{
  return is_sys_trigger_row_impl(event_table, true);
}

static inline bool is_sys_trigger_row(TABLE *event_table)
{
  return is_sys_trigger_row_impl(event_table, false);
}

#endif
