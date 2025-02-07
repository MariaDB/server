/* Copyright (c) 2026, MariaDB plc.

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

#ifndef TEMPORARY_TABLES_INCLUDED
#define TEMPORARY_TABLES_INCLUDED

/*
  Functions for global temporary tables (GTT) that are not THD
  methods. The THD methods are declared in sql_class.h.
  See Docs/global_temporary_tables.txt.
*/

#include "table.h"

int open_gtt_in_locked_tables_mode(THD *thd, TABLE_LIST *table_list,
                                   bool open_instance);
void release_gtt_mdl_locks(THD *thd, TABLE_LIST *tables, bool release);


/*
  True if the table is opened as a GTT instance. A GTT definition
  opened from the table definition cache is not an instance.
*/

static inline bool is_gtt_instance(const TABLE_LIST *tl)
{
  return tl->table && tl->table->s->is_gtt_instance();
}

#endif /* TEMPORARY_TABLES_INCLUDED */
