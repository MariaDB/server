/* Copyright (c) 2006, 2010, Oracle and/or its affiliates. All rights reserved.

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

#ifndef SQL_UPDATE_INCLUDED
#define SQL_UPDATE_INCLUDED

#include "sql_class.h"                          /* enum_duplicates */
#include "sql_cmd.h"                            // Sql_cmd_dml
#include "sql_base.h"

class Item;
struct TABLE_LIST;
class THD;

typedef class st_select_lex SELECT_LEX;
typedef class st_select_lex_unit SELECT_LEX_UNIT;

bool check_unique_table(THD *thd, TABLE_LIST *table_list);
bool records_are_comparable(const TABLE *table);
bool compare_record(const TABLE *table);

/**
   @class Sql_cmd_update - class used for any UPDATE statements

   This class is derived from Sql_cmd_dml and contains implementations
   for abstract virtual function of the latter such as precheck() and
   prepare_inner(). It also overrides the implementation of execute_inner()
   providing a special handling for single-table update statements that
   are not converted to multi-table updates.
   The class provides an object of the Multiupdate_prelocking_strategy class
   for the virtual function get_dml_prelocking_strategy().
*/
class Sql_cmd_update final : public Sql_cmd_dml
{
public:
  ha_rows found{0}, updated{0};
  Sql_cmd_update(LEX *lex_arg, bool multitable_arg)
    :Sql_cmd_dml(lex_arg),
     multitable(multitable_arg),
     m_with_old_value_items(false),
     m_returning_into(nullptr), returning_result(nullptr),
     save_protocol(nullptr)
  {}

  bool returns_result_set() const override;

  bool set_returning_into_result(select_dumpvar *res) override;
  /*
    Check the statement before an AUTO partition of the updated table
    is created, so that a statement which fails later does not leave
    a partition on the primary only: the number of the INTO targets
    against RETURNING *, and the statements that are rejected as
    multi-table UPDATE.
    @returns true (and raises an error) if the statement is rejected
  */
  bool check_returning_into_before_partition_creation(
         THD *thd, TABLE_LIST *table_list, const TABLE *table);
  /*
    Reject a statement that updates a table with AUTO partitions and uses
    a view in a subquery. Such a view can refer to the updated table, which
    makes the statement a multi-table UPDATE. It is not known before
    the view is opened, and opening it comes after the AUTO partitions are
    created. It is checked every time the table is opened, not only when
    a partition is due, so the result does not depend on the time.
    @returns true (and raises an error) if the statement is rejected
  */
  bool check_returning_into_views_with_auto_partitions(
         THD *thd, const TABLE_LIST *table_list);
  /*
    Check if the WHERE clause has a subquery that can make the statement
    a multi-table UPDATE (now: an IN or =ANY subquery that can be converted
    to a semi-join, at the AND-top-level). It is a syntactic check, so it
    can reject a statement that the optimizer would not convert, and it does
    not depend on optimizer_switch.
  */
  bool returning_into_where_may_make_multitable(THD *thd) const;

  DML_prelocking_strategy *get_dml_prelocking_strategy() override
  {
    return &multiupdate_prelocking_strategy;
  }

  bool processing_as_multitable_update_prohibited(THD *thd);

  bool is_multitable() const { return multitable; }

  void set_as_multitable() { multitable= true; }

  void set_with_old_value_items() { m_with_old_value_items= true; }

  void get_dml_stat (ha_rows &found, ha_rows &changed) override
  {

     found= this->found;
     changed= this->updated;
  }

  /**
    @brief Check if the statement has RETURNING with INTO
  */
  bool with_returning_into() const override
  {
    return m_returning_into != nullptr;
  }

protected:
  /**
    @brief Perform precheck of table privileges for update statements
  */
  bool precheck(THD *thd) override;

  /**
    @brief Perform context analysis for update statements
  */
  bool prepare_inner(THD *thd) override;

  /**
    @brief Perform optimization and execution actions needed for updates
  */
  bool execute_inner(THD *thd) override;

private:

  /**
    @brief Special handling of single-table updates after prepare phase
  */
  bool update_single_table(THD *thd);

  /**
    @brief Send OK for a single-table update that has no rows to process
           (e.g. no partitions used, an impossible WHERE, an empty table)
    @returns true on error, false on success
  */
  bool send_ok_no_matching_records(THD *thd);

  /*
    True if the statement is a multi-table update or converted to such.
    For a single-table update this flag is set to true if the statement
    is supposed to be converted to multi-table update.
  */
  bool multitable;

  bool m_with_old_value_items; // Has OLD_VALUE(col)

  /*
    The RETURNING..INTO target list. It is created by the parser, is owned
    by LEX::result and is the same for all executions of a prepared statement
    or a routine. Its state (e.g. the row counter) is reset for every
    execution by reinit_stmt_before_use(). NULL if there is no INTO.
    It never sends the OK packet (disable_my_ok_calls()): this is done by
    Sql_cmd_update, with the "Rows matched" info.
  */
  select_dumpvar *m_returning_into;

  /*
    The result of RETURNING for the current execution:
    m_returning_into, or select_send/select_send_analyze, which are created
    for every execution. It is valid only during execute_inner().
  */
  select_result *returning_result;

  /* The prelocking strategy used when opening the used tables */
  Multiupdate_prelocking_strategy multiupdate_prelocking_strategy;

 public:
  /* The list of the updating expressions used in the set clause */
  List<Item> *update_value_list;
  Protocol *save_protocol;
};

#endif /* SQL_UPDATE_INCLUDED */
