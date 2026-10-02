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
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA
*/

#include "handler.h"

/*
  singleton with index options and tabledef
  `- hlindexton
  in TABLE_SHARE - TABLE_SHARE and shared context
  `- hlindex_share
  in TABLE - TABLE or read context
  `- hlindex

*/

class hlindex : public Sql_alloc
{
public:
  TABLE *table;
  bool update_needed; // index columns are in write_set, only used for UPDATE
  hlindex(TABLE *t) : table(t), update_needed(false) { }
  virtual ~hlindex();

  virtual int read_first(TABLE *tbl, KEY *keyinfo, const uchar *value,
                         size_t value_len, ulonglong limit) = 0;
  virtual int read_next(TABLE *tbl) = 0;
  virtual int read_end(TABLE *tbl) = 0;

  virtual int insert_row(TABLE *tbl, KEY *keyinfo) = 0;
  virtual int delete_row(TABLE *tbl, const uchar *rec, KEY *keyinfo) = 0;
  virtual int delete_all(TABLE *tbl, KEY *keyinfo, bool truncate) = 0;

  /*
    @retval  0  bulk insert started
    @retval -1  bulk insert is not used, rows are inserted one by one
    @retval >0  error code
  */
  virtual int start_bulk_insert(TABLE *tbl, KEY *keyinfo, ha_rows rows) = 0;
  /* with discard=true only frees the bulk insert state */
  virtual int end_bulk_insert(TABLE *tbl, KEY *keyinfo, bool discard) = 0;

  virtual bool reading() = 0;
};

class hlindex_share : public Sql_alloc
{
public:
  hlindex_share(TABLE_SHARE *s) : s(s) {}
  virtual hlindex *create(TABLE *tbl, MEM_ROOT *mem_root) = 0;
  virtual ~hlindex_share();

  TABLE_SHARE *s;
};

struct hlindexton : public transaction_participant
{
  ha_create_table_option *options;
  const LEX_CSTRING (*table_def)(THD *thd, uint ref_length);
  hlindex_share *(*create)(TABLE_SHARE *share, MEM_ROOT *mem_root);
  uint (*uses_distance)(KEY *keyinfo);
};
