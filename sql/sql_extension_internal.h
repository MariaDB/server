#ifndef SQL_EXTENSION_INTERNAL_INCLUDED
#define SQL_EXTENSION_INTERNAL_INCLUDED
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
  What sql_extension.cc (the statements claimed by extension plugins) and
  the files of the services share: sql_extension_result.cc (results),
  sql_extension_client.cc (SQL run as the client) and
  sql_extension_connection_data.cc (data kept on the connection). Not for
  plugins, nor for the rest of the server: sql_extension.h is its
  interface.
*/

#include "sql_class.h"
#include "sql_plugin.h"

namespace sql_extension_internal {

class Rollback_error;
class Result_sequence;
struct Result_stream;

/**
  The extension statement executing on this thread: its THD (NULL if none),
  plugin and results. Deliberately thread-local, not a THD member: handler
  SQL runs on the same OS thread, on the client's THD or on a THD of its
  own (the plain SQL service under LOCK TABLES), and a nested extension
  statement is refused on both.
*/
struct Running_extension
{
  /** The client's THD; NULL while no extension statement executes */
  THD *thd;
  /**
    The plugin executing it, locked by Sql_cmd_sql_extension::execute();
    its name (plugin_name()) is the one error messages show
  */
  plugin_ref plugin;
  /** Where the service functions put its results */
  Result_sequence *results;
  /** Unique to the statement among all those of the server */
  ulonglong serial;
  /** The error of SQL that rolled back the client's transaction */
  Rollback_error *rollback;
};
extern thread_local Running_extension running;


/**
  The results of one extension statement. The final packet of the latest
  result (its OK or end of rows) is held back: when another result starts
  it is sent with SERVER_MORE_RESULTS_EXISTS, and when the statement ends
  it becomes the statement's own final packet. So a single result is sent
  with no SERVER_MORE_RESULTS_EXISTS, several end like those of a stored
  procedure, and an error after some results still lets the client read
  them. A streamed result set (sql_extension_result_begin()) is open from
  its metadata to its end of rows; it is held then like any other.
*/
class Result_sequence
{
  enum { NONE, END_OF_ROWS, OK } m_held= NONE;
  ulonglong m_affected_rows= 0;
  ulonglong m_last_insert_id= 0;
  char m_message[MYSQL_ERRMSG_SIZE];
  /** The open streamed result set, on the statement's memory root */
  Result_stream *m_stream= nullptr;

  const char *message() const { return m_message[0] ? m_message : nullptr; }

public:
  Result_sequence()= default;
  Result_sequence(const Result_sequence &)= delete;
  Result_sequence &operator=(const Result_sequence &)= delete;
  /** Every held result is sent (finish(), send_with_more()) or dropped */
  ~Result_sequence() { DBUG_ASSERT(m_held == NONE && !m_stream); }

  bool holds_result() const { return m_held != NONE; }

  /** The streamed result set whose rows are being sent, if any */
  Result_stream *stream() const { return m_stream; }
  void open_stream(Result_stream *stream)
  {
    DBUG_ASSERT(!m_stream && m_held == NONE);
    m_stream= stream;
  }
  void close_stream() { m_stream= nullptr; }

  /**
    Take the result the diagnostics area holds (the OK or end of rows of a
    result just sent) and empty it, so that a later error can be raised.
  */
  void hold(THD *thd)
  {
    Diagnostics_area *da= thd->get_stmt_da();
    DBUG_ASSERT(da->is_ok() || da->is_eof());
    DBUG_ASSERT(m_held == NONE && !m_stream);
    if (da->is_ok())
    {
      m_held= OK;
      m_affected_rows= da->affected_rows();
      m_last_insert_id= da->last_insert_id();
      strmake_buf(m_message, da->message());
    }
    else
      m_held= END_OF_ROWS;
    da->reset_diagnostics_area();
  }

  /**
    Send the held result, followed by more results.
    @return true if writing it failed (the client is gone): the error is
            then the statement's, unless the statement holds one already
  */
  bool send_with_more(THD *thd)
  {
    if (m_held == NONE)
      return false;
    /*
      Through a diagnostics area of its own, so that one the statement
      holds (an error) is kept. Writing to a client that is gone (KILL
      CONNECTION, a disconnect) raises an error in it, so it needs warning
      memory. Only the first failed write raises one: later writes to the
      connection fail silently, so the error must reach the statement,
      which would otherwise end as if the client had got its results.
    */
    Diagnostics_area da(thd->query_id, false, true);
    Diagnostics_area *save_da= thd->get_stmt_da();
    thd->set_stmt_da(&da);
    if (m_held == OK)
      da.set_ok_status(m_affected_rows, m_last_insert_id, message());
    else
      da.set_eof_status(thd);
    uint more= ~thd->server_status & SERVER_MORE_RESULTS_EXISTS;
    thd->server_status|= SERVER_MORE_RESULTS_EXISTS;
    thd->protocol->end_statement();
    DBUG_EXECUTE_IF("sql_extension_held_write_fails",
                    {
                      /* As net_send_ok() and net_send_eof() fail */
                      thd->net.error= 2;
                      da.set_overwrite_status(true);
                      my_error(ER_NET_ERROR_ON_WRITE, MYF(0));
                      da.set_overwrite_status(false);
                    });
    thd->server_status&= ~more;
    thd->set_stmt_da(save_da);
    m_held= NONE;
    if (!da.is_error())
      return false;
    if (!save_da->is_error())
      save_da->set_error_status(da.sql_errno(), da.message(),
                                da.get_sqlstate(), NULL);
    return true;
  }

  /** Drop the held result: an error replaces it */
  void drop() { m_held= NONE; }

  /** Make the held result the final packet of the statement */
  void finish(THD *thd)
  {
    DBUG_ASSERT(!thd->get_stmt_da()->is_set());
    if (m_held == OK)
      my_ok(thd, m_affected_rows, m_last_insert_id, message());
    else if (m_held == END_OF_ROWS)
      my_eof(thd);
    m_held= NONE;
  }
};


/**
  The error that came with a rollback of the client's transaction that an
  engine or the MDL subsystem asked for during an extension statement, and
  whether a stored program handled it. The statement fails with it unless
  the program did (see sql_extension_note_implicit_rollback() and the
  functions after it, in sql_extension_client.cc).
*/
class Rollback_error
{
  uint m_sql_errno= 0;                          // 0: none
  /**
    The statement that got it. Query ids only grow, and each instruction of
    a stored program takes a new one, so a statement started at or after
    a given id has one at or above it.
  */
  query_id_t m_query_id= 0;
  /**
    A handler of a stored program took it, and the run of SQL that got it
    did not fail after all
  */
  bool m_handled= false;
  char m_message[MYSQL_ERRMSG_SIZE]= "";

public:
  /** The statement fails with this error */
  bool pending() const { return m_sql_errno && !m_handled; }
  uint sql_errno() const { return m_sql_errno; }
  const char *message() const { return m_message; }

  /** A rollback with this error: the first one not handled wins */
  void note(uint sql_errno, const char *message, query_id_t query_id)
  {
    if (pending())
      return;
    m_sql_errno= sql_errno;
    m_query_id= query_id;
    m_handled= false;
    strmake_buf(m_message, message);
  }

  /**
    A handler took an error. It is this rollback's if the number is the same
    and the rollback came from the instruction the handler guards
    (handler_query_id) or from a routine it called, which got later ids. A
    later error of the same number (another deadlock, a SIGNAL) has a later
    id than the instruction that got the rollback.
  */
  void handler_took(uint sql_errno, query_id_t handler_query_id)
  {
    if (m_sql_errno == sql_errno && m_query_id >= handler_query_id)
      m_handled= true;
  }

  /**
    A run of SQL, started when the next query id was run_start, failed: if
    the rollback came from it, the error escaped the handler that took it
    (RESIGNAL, another error) or the program failed later on
  */
  void run_failed(query_id_t run_start)
  {
    if (m_sql_errno && m_query_id >= run_start)
      m_handled= false;
  }
};


/** SQL_EXTENSION_CLIENT_* for the statement executing on thd */
uint client_flags(THD *thd);

/** Memory of the registry and of the data kept on connections */
extern PSI_memory_key key_memory_sql_extension;

/** The argument of ER_STD_INVALID_ARGUMENT for a call on the wrong thd */
extern const char not_execute_thd[];

/**
  Raise ER_SQL_EXTENSION_INVALID_RESULT for the running plugin, saying what
  was wrong (my_snprintf() format and arguments, cut to fit the message)
  @retval true always
*/
bool invalid_result(const char *format, ...) ATTRIBUTE_FORMAT(printf, 1, 2);

/**
  Check that a service function is called from execute(), on its THD.
  With `result`, the function starts a result: the statement must have no
  error, no streamed result set open, and no OK or end of rows set by
  other means than the service; a result already sent is followed by
  more results, which the client must accept.
  @return false if the call may go on; true if not, with an error raised
          or already set
*/
bool check_service_call(THD *thd, const char *func, bool result);

} // namespace sql_extension_internal

#endif /* SQL_EXTENSION_INTERNAL_INCLUDED */
