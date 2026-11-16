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
  sql_extension_result.cc (the result service) share. Not for plugins,
  nor for the rest of the server: sql_extension.h is its interface.
*/

#include "sql_class.h"
#include "sql_plugin.h"

namespace sql_extension_internal {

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
  /** The plugin executing it, for error messages */
  const char *plugin_name;
  /** Where the service functions put its results */
  Result_sequence *results;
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


/** SQL_EXTENSION_CLIENT_* for the statement executing on thd */
uint client_flags(THD *thd);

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
