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

#ifndef SQL_RENAME_INCLUDED
#define SQL_RENAME_INCLUDED

#include "sql_class.h"
#include "table_cache.h"

class THD;
struct TABLE_LIST;

/**
   Parameters for do_rename
*/

struct rename_param
{
  Lex_ident_table old_alias, new_alias;
  LEX_CUSTRING old_version;
  handlerton *from_table_hton;
  int rename_flags; /* FN_FROM_IS_TMP, FN_TO_IS_TMP */
  rename_param():
   from_table_hton(NULL),
   rename_flags(0) {}
};

// NB: FK_ddl_backup responds for share release unlike FK_table_backup
class FK_ddl_backup
{
public:
  Share_acquire sa;
  FK_list foreign_keys;
  FK_list referenced_keys;

  FK_ddl_backup() {}
  FK_ddl_backup(Share_acquire&& _sa);
  FK_ddl_backup(const FK_ddl_backup&)= delete;
  FK_ddl_backup(FK_ddl_backup&& src) :
    sa(std::move(src.sa)),
    foreign_keys(src.foreign_keys),
    referenced_keys(src.referenced_keys)
  {}

  void rollback(THD *thd);
};

class FK_rename_backup : public FK_ddl_backup
{
public:
  FK_rename_backup(Share_acquire&& _sa);
  /* The name the table has now. Its shadow frm is found by this name. */
  Table_name new_name;
  /*
    The table was renamed by this statement and its share is released.
    Its frm does not have the changes of the statement yet, so they are kept
    here for a later pair of the statement that needs the table again: the
    tables its foreign keys refer to and, for each of its referenced keys,
    the foreign table and the referential actions (the hints written to the
    frm need them).
  */
  FK_list saved_foreign_keys;
  FK_list saved_referenced_keys;
  /*
    The record has nothing to install and nothing to roll back: a later pair
    acquired the table again and the new record has the shadow frm, or the
    lists of the share could not be copied.
  */
  bool dead= false;
  bool save(THD *thd);
  bool restore(THD *thd, TABLE_SHARE *share);
  void supersede(THD *thd);
  bool install(THD *thd);
  void rollback(THD *thd);
};

class FK_create_vector: public mbd::vector<FK_ddl_backup> {};

/*
  CREATE OR REPLACE renames the old table to a backup name and the ddl log
  drops it, so its hints in the referenced tables are removed at the rename.
  They are written to the frms when the statement succeeds and restored when
  it fails.
*/
class FK_replace_backup: public FK_create_vector
{
  THD *thd;
public:
  FK_replace_backup(THD *_thd) : thd(_thd) {}
  ~FK_replace_backup() { rollback(); }
  void commit();
  void rollback();
};
class FK_rename_vector: public mbd::vector<FK_rename_backup> {};

bool mysql_rename_tables(THD *thd, TABLE_LIST *table_list, bool silent,
                         bool if_exists);
bool do_rename(THD *thd, const rename_param *param, DDL_LOG_STATE *ddl_log_state,
               TABLE_LIST *ren_table, const Lex_ident_db *new_db,
               bool skip_error, bool *force_if_exists,
               FK_rename_vector *fk_rename_backup= NULL);

#endif /* SQL_RENAME_INCLUDED */
