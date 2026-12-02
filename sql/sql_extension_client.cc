/* Copyright (c) 2026, MariaDB plc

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

/**
  @file
  The SQL extension client service (include/mysql/service_sql_extension_client.h):
  SQL that an extension plugin's execute() runs as the client, on a MYSQL
  handle (sql_extension_connect_as_client()) or with its results going to
  the client (sql_extension_forward_sql()); the character sets of that SQL;
  and the error of a rollback of the client's transaction that the SQL
  caused. The as-client mode of the SQL service's local connection and
  execute_sql_as_client() are in sql_prepare.cc, among the classes they
  extend. The statement this SQL runs for is executed by sql_extension.cc;
  what the two share is in sql_extension_internal.h.
*/

#include "mariadb.h"
#include "sql_priv.h"
#include "sql_class.h"
#include "sql_prepare.h"     // mysql_real_connect_local_as_client
#include "sql_common.h"      // set_mysql_extended_error
#include "sql_extension.h"
#include "sql_extension_internal.h"
#include <mysql/plugin_sql_extension.h>

using namespace sql_extension_internal;


/*
  The character sets of the SQL a handler runs
*/

static bool is_utf8mb4(const CHARSET_INFO *cs)
{
  return cs && my_charset_same(cs, &my_charset_utf8mb4_general_ci);
}


Sql_extension_charsets::Sql_extension_charsets(THD *thd,
                                               Sql_extension_results results)
  : m_thd(thd),
    m_client(thd->variables.character_set_client),
    m_connection(thd->variables.collation_connection),
    m_results(thd->variables.character_set_results),
    m_changed(!is_utf8mb4(m_client) || !is_utf8mb4(m_connection) ||
              (results == Sql_extension_results::UTF8MB4 &&
               !is_utf8mb4(m_results)))
{
  if (!m_changed)
    return;
  CHARSET_INFO *utf8mb4= thd->variables.character_set_collations.
    get_collation_for_charset(thd, &my_charset_utf8mb4_general_ci);
  thd->update_charset(utf8mb4, is_utf8mb4(m_connection) ? m_connection
                                                        : utf8mb4,
                      results == Sql_extension_results::UTF8MB4 ? utf8mb4
                                                                : m_results);
}


Sql_extension_charsets::~Sql_extension_charsets()
{
  /* Also when only SET NAMES in the SQL changed them */
  const system_variables &v= m_thd->variables;
  if (m_changed || v.character_set_client != m_client ||
      v.collation_connection != m_connection ||
      v.character_set_results != m_results)
    m_thd->update_charset(m_client, m_connection, m_results);
}


/*
  A rollback of the client's transaction caused by the handler's SQL
  (Rollback_error, in sql_extension_internal.h)
*/

void sql_extension_note_implicit_rollback(THD *thd)
{
  /*
    Only a rollback an engine or the MDL subsystem asked for: a deadlock,
    a lock wait timeout with innodb_rollback_on_timeout, an INSERT ...
    SELECT whose bulk insert could not be undone on its own. The error
    kept is the one the statement failed with (the deadlock, the timeout,
    or for that INSERT the error that stopped it, a duplicate key say).
    Not the rollback CHECK TABLE and the like do for a corrupt table:
    their statement succeeds, and they commit any transaction before they
    start.
  */
  if (running.thd != thd || !thd->transaction_rollback_request)
    return;
  const Diagnostics_area *da= thd->get_stmt_da();
  /* No error: the rollback of CHECK TABLE and the like, not noted */
  if (da->is_error())
    running.rollback->note(da->sql_errno(), da->message(), thd->query_id);
}


void sql_extension_note_error_handled(THD *thd, uint sql_errno)
{
  if (running.thd == thd)
    running.rollback->handler_took(sql_errno, thd->query_id);
}


void sql_extension_note_sql_done(THD *thd, query_id_t run_start, bool failed)
{
  if (failed && running.thd == thd)
    running.rollback->run_failed(run_start);
}


/*
  The client service
*/

struct st_mysql *sql_extension_connect_as_client(MYSQL_THD thd,
                                                 struct st_mysql *mysql)
{
  static const char func[]= "sql_extension_connect_as_client";
  /* Raises the error, or logs it on a thread of the plugin without a THD */
  bool wrong_thd= check_service_call(thd, func, false);
  if (!mysql)
  {
    if (!wrong_thd)                     // one error for one invalid call
      my_error(ER_STD_INVALID_ARGUMENT, MYF(0), "mysql is NULL", func);
    return NULL;
  }
  if (wrong_thd)
  {
    /*
      On the handle too, where the plugin looks for it. From what was
      raised, not read back from a diagnostics area: one may hold an older
      error, or none if a handler took the condition.
    */
    set_mysql_extended_error(mysql, ER_STD_INVALID_ARGUMENT,
                             mysql_errno_to_sqlstate(ER_STD_INVALID_ARGUMENT),
                             ER_THD_OR_DEFAULT(current_thd,
                                               ER_STD_INVALID_ARGUMENT),
                             not_execute_thd, func);
    return NULL;
  }
  return mysql_real_connect_local_as_client(mysql);
}


int sql_extension_forward_sql(MYSQL_THD thd, const char *query, size_t length)
{
  if (check_service_call(thd, "sql_extension_forward_sql", true))
    return 1;
  if (!query)
  {
    my_error(ER_STD_INVALID_ARGUMENT, MYF(0), "query is NULL",
             "sql_extension_forward_sql");
    return 1;
  }
  Diagnostics_area da(thd->query_id, false, true);
  bool failed= execute_sql_as_client(thd, { query, length }, &da);

  /* Its conditions become the extension statement's, its error too */
  Diagnostics_area *stmt_da= thd->get_stmt_da();
  Diagnostics_area::Sql_condition_iterator it= da.sql_conditions();
  const Sql_condition *cond;
  while ((cond= it++))
    stmt_da->push_warning(thd, cond);
  if (failed)
  {
    if (da.is_error())
      stmt_da->set_error_status(da.sql_errno(), da.message(),
                                da.get_sqlstate(), NULL);
    /* Or it was killed while it ran, which may leave no error */
    else if (!thd->send_kill_message())
    {
      DBUG_ASSERT(0);                   // a failure should come with an error
      my_error(ER_INTERNAL_ERROR, MYF(0),
               "forwarded SQL failed without an error");
    }
    return 1;
  }
  /* Its final packet, held like that of any other result */
  if (da.is_ok())
    stmt_da->set_ok_status(da.affected_rows(), da.last_insert_id(),
                           da.message());
  else if (da.is_eof())
    stmt_da->set_eof_status(thd);
  else
  {
    /*
      Not expected: a statement that succeeds ends with an OK or an end
      of rows. An OK, as Protocol::end_statement() sends for an empty area.
    */
    DBUG_ASSERT(0);
    my_ok(thd);
  }
  running.results->hold(thd);
  return 0;
}
