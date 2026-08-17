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
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335  USA */

#ifndef SQL_RETURNING_INTO_INCLUDED
#define SQL_RETURNING_INTO_INCLUDED

#include "sql_class.h"

class select_dumpvar;
struct TABLE_LIST;
struct TABLE;

/**
  The offsets in the text of a statement of a routine that is written to the
  binary log, of the INTO clause of UPDATE .. RETURNING .. INTO that is
  rewritten (see Returning_into). They are used to add RAISE_ERROR() to
  the statement when an assignment to an INTO target fails, see
  Sql_cmd_update::update_single_table(). 0 means that the offset is not set.

  They are set by subst_spvars() for the text that is in THD::query, and
  are kept in the runtime context of the routine (sp_rcontext), not in THD
  or in the parse tree: a function or a trigger that is called by
  the statement has its own context, so it does not change the offsets of
  the statement that called it, and the parse tree can be replaced
  (parsed again) after the text is rewritten.
*/
struct Returning_into_log_offsets
{
  /* The offset of the INTO keyword */
  size_t into_offset;
  /*
    The offset of the end of the list of NULL, if the INTO targets are
    replaced one by one, see Returning_into::m_null_per_target. A NULL is
    added after it for the column of RAISE_ERROR().
  */
  size_t list_end_offset;

  Returning_into_log_offsets() { reset(); }
  void reset() { into_offset= list_end_offset= 0; }
};


/**
  @class Returning_into - the INTO clause of UPDATE..RETURNING..INTO

  It refers to the INTO target list (select_dumpvar), which is owned by
  LEX::result, and has the checks of the statement that are done before
  an AUTO partition is created.

  It is also a rewritable part of the statement text, for the binary log.
  A statement of a stored routine is written to the binary log as its
  text, with the SP variables replaced by NAME_CONST() calls, see
  subst_spvars(). The INTO targets are not values, and the slave does not
  have them (or has no such SP variables). If a target is not a user
  variable, the INTO clause is replaced with INTO NULL for the binary log,
  which makes the slave execute the statement with the same checks as the
  master (a single row), and discard the row. The replaced text is
  the clause: from the INTO keyword to the end of the last target. The text
  after it is not a part of the clause: it is copied as it is, and it can
  have rewritable parameters of its own, e.g. SP variables, which are
  rewritten as usual. Nothing here depends on the position of the INTO
  clause in the statement.
*/
class Returning_into: public Rewritable_query_parameter
{
  /*
    The target list. It is created by the parser, is owned by LEX::result
    and is the same for all executions of a prepared statement or a routine.
    NULL if the statement has no INTO.
  */
  select_dumpvar *m_result;
  /*
    The value of Lex_input_stream::exec_comment_events() when the parser
    reads INTO of UPDATE .. RETURNING .. INTO as the lookahead token, or
    UINT_MAX if it is not saved. It is compared with the value in the INTO
    action, to find if an executable comment can be in the INTO clause.
    A false positive is harmless, see m_null_per_target.
  */
  uint m_exec_comment_events_at_into;
  /*
    Every INTO target is replaced with NULL on its own, and the other text of
    the statement is not changed. It is used if an executable comment can be
    in the INTO clause: if the clause is replaced as a whole, a comment can
    have only one end in the replaced text, and the statement is not correct.
    Then this object is not a part of the text (its length is 0), it only
    remembers where INTO is, to add RAISE_ERROR() before it.
  */
  bool m_null_per_target;

public:
  Returning_into()
    :m_result(nullptr),
     m_exec_comment_events_at_into(UINT_MAX),
     m_null_per_target(false)
  { }

  bool is_set() const { return m_result != nullptr; }
  select_dumpvar *result() const { return m_result; }
  void set_result(select_dumpvar *res) { m_result= res; }

  void save_exec_comment_events_at_into(uint events)
  { m_exec_comment_events_at_into= events; }

  /**
    Check if an executable comment can be in the INTO clause: a boundary of
    such a comment was read after INTO. The answer can be a false positive,
    e.g. for a comment that is after the clause, but it never misses a comment
    that has an end in the clause. It is true if the value at INTO is not
    saved.
    @param events_now  Lex_input_stream::exec_comment_events() now
  */
  bool exec_comment_may_be_in_clause(uint events_now) const
  {
    return m_exec_comment_events_at_into == UINT_MAX ||
           m_exec_comment_events_at_into != events_now;
  }

  /**
    Check that an SP variable that is an INTO target is not read by
    the statement after it is assigned. The primary assigns every target
    right after its item is evaluated, so a read of the variable by the
    WHERE or the SET of a later row, or by a later item of the RETURNING list,
    gets the new value. The statement is written to the binary log with
    the value from before the statement (NAME_CONST()) and INTO NULL, so
    a replica reads the old value, and can match other rows, or stop
    (MDEV-43636). A read by the same item that is assigned to the variable,
    or by an earlier item, is the old value on the primary too.
    The reads are the items of the statement that read the variable
    (Item::reads_variable(): the SP variables, their ROW fields, and
    the associative array elements and methods), which the parser has
    created when INTO is parsed.
    @param thd              the thread
    @param returning_items  the items of the RETURNING list
    @returns true (and raises an error) if a variable is read
  */
  bool check_targets_not_read(THD *thd,
                              const List<Item> &returning_items) const;

  /**
    Set the text of the statement of a routine that is replaced for
    the binary log, when the INTO targets are parsed. Nothing is replaced
    if every target is a user variable: it is replayed as is.
    The text is the INTO clause, from INTO to the end of the last target. The
    text after it is not a part of the clause, it is not replaced (e.g. the
    end of an executable comment that has INTO, MDEV-43638). If
    an executable comment can be in the clause, every target is replaced
    with NULL on its own instead, see m_null_per_target.
    @param thd                      the thread
    @param sphead                   the routine being parsed, or NULL
    @param into_start               the start of INTO in the text
    @param into_end                 the end of INTO in the text
    @param exec_comment_events_now  Lex_input_stream::exec_comment_events()
  */
  void set_text_to_replace(THD *thd, sp_head *sphead, const char *into_start,
                           const char *into_end,
                           uint exec_comment_events_now);
  bool null_per_target() const { return m_null_per_target; }

  /**
    Remember where INTO is in the text of the statement for the binary log:
    RAISE_ERROR() is added before it, if the assignment to a target fails
    (see Returning_into_log_offsets). Write INTO NULL, unless the
    targets are replaced one by one (m_null_per_target), then INTO is not
    changed, except that a blank is added after it, if the first target is
    just after INTO (e.g. INTO`v`), as NULL would be a part of the keyword.
    The text after the INTO clause is copied as it is.
  */
  bool append_for_log(THD *thd, String *str) override;

  /*
    Check the statement before an AUTO partition of the updated table
    is created, so that a statement which fails later does not leave
    a partition on the primary only: the number of the INTO targets
    against RETURNING *, and the statements that are rejected as
    multi-table UPDATE.
    @returns true (and raises an error) if the statement is rejected
  */
  bool check_before_partition_creation(THD *thd, TABLE_LIST *table_list,
                                       const TABLE *table) const;
  /*
    Raise the error of a statement that is, or becomes, a multi-table UPDATE:
    RETURNING..INTO is not supported for it.
  */
  static void raise_multitable_not_supported();
  /*
    Reject a statement that updates a table with AUTO partitions and uses
    a view in a subquery. Such a view can refer to the updated table, which
    makes the statement a multi-table UPDATE. It is not known before
    the view is opened, and opening it comes after the AUTO partitions are
    created. It is checked every time the table is opened, not only when
    a partition is due, so the result does not depend on the time.
    @returns true (and raises an error) if the statement is rejected
  */
  bool check_views_with_auto_partitions(THD *thd,
                                        const TABLE_LIST *table_list) const;
  /*
    Check if the WHERE clause has a subquery that can make the statement
    a multi-table UPDATE (now: an IN or =ANY subquery that can be converted
    to a semi-join, at the AND-top-level). It is a syntactic check, so it
    can reject a statement that the optimizer would not convert, and it does
    not depend on optimizer_switch.
  */
  bool where_may_make_multitable(THD *thd) const;
};


#endif /* SQL_RETURNING_INTO_INCLUDED */
