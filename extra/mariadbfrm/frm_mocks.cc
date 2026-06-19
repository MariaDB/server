/* Copyright (c) 2025, 2026, MariaDB

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1335 USA */

#include "mariadb.h"
#include "handler.h"
#include "sql_plugin.h"
#include "sql_class.h"
#include "table.h"
#include "frm_mocks.h"

class FRM_Mock_Handler : public handler
{
public:
  FRM_Mock_Handler(handlerton *hton_arg, TABLE_SHARE *share_arg)
      : handler(hton_arg, share_arg)
  {
    cached_table_flags= FRM_Mock_Handler::table_flags();
  }

  int open(const char *name, int mode, uint test_if_locked) override
  {
    return 0;
  }
  int close() override { return 0; }
  int write_row(const uchar *buf) override { return HA_ERR_WRONG_COMMAND; }
  int update_row(const uchar *old_data, const uchar *new_data) override
  {
    return HA_ERR_WRONG_COMMAND;
  }
  int delete_row(const uchar *buf) override { return HA_ERR_WRONG_COMMAND; }
  int index_read_map(uchar *buf, const uchar *key, key_part_map keypart_map,
                     ha_rkey_function find_flag) override
  {
    return HA_ERR_WRONG_COMMAND;
  }
  int index_next(uchar *buf) override { return HA_ERR_WRONG_COMMAND; }
  int index_prev(uchar *buf) override { return HA_ERR_WRONG_COMMAND; }
  int index_first(uchar *buf) override { return HA_ERR_WRONG_COMMAND; }
  int index_last(uchar *buf) override { return HA_ERR_WRONG_COMMAND; }
  int rnd_init(bool scan) override { return 0; }
  int rnd_end() override { return 0; }
  int rnd_next(uchar *buf) override { return HA_ERR_END_OF_FILE; }
  int rnd_pos(uchar *buf, uchar *pos) override { return HA_ERR_WRONG_COMMAND; }
  void position(const uchar *record) override {}
  int info(uint flag) override { return 0; }

  [[nodiscard]] ulong index_flags(uint idx, uint part,
                                  bool all_parts) const override
  {
    return (HA_READ_NEXT | HA_READ_PREV | HA_READ_ORDER | HA_READ_RANGE);
  }
  THR_LOCK_DATA **store_lock(THD *thd, THR_LOCK_DATA **to,
                             thr_lock_type lock_type) override
  {
    return to;
  }
  int create(const char *name, TABLE *form, HA_CREATE_INFO *info) override
  {
    return HA_ERR_WRONG_COMMAND;
  }
  [[nodiscard]] const char *table_type() const override { return "FRM_MOCK"; }
  LEX_CSTRING *engine_name() override
  {
    if (table_share && table_share->frm_engine_name.str)
      return &table_share->frm_engine_name;
    return handler::engine_name();
  }
  [[nodiscard]] ulonglong table_flags() const override
  {
    return (HA_NO_TRANSACTIONS | HA_REC_NOT_IN_SEQ | HA_CAN_GEOMETRY | HA_CAN_VIRTUAL_COLUMNS);
  }
  [[nodiscard]] uint max_supported_key_length() const override { return 1000; }
  [[nodiscard]] uint max_supported_key_part_length() const override
  {
    return 255;
  }
  int delete_all_rows() override { return HA_ERR_WRONG_COMMAND; }
  ha_rows records_in_range(uint inx, const key_range *min_key,
                           const key_range *max_key,
                           page_range *pages) override
  {
    return 10;
  }
};

static handler *frm_mock_create_handler(handlerton *hton, TABLE_SHARE *table,
                                        MEM_ROOT *mem_root)
{
  return new (mem_root) FRM_Mock_Handler(hton, table);
}

static int frm_mock_plugin_init(void *p)
{
  handlerton *hton= static_cast<handlerton *>(p);
  hton->flags= HTON_CAN_RECREATE | HTON_HIDDEN;
  hton->create= frm_mock_create_handler;
  return 0;
}

static struct st_mysql_storage_engine frm_mock_storage_engine= {
    MYSQL_HANDLERTON_INTERFACE_VERSION};

static struct st_maria_plugin frm_mock_plugins[]= {
    {MYSQL_STORAGE_ENGINE_PLUGIN,
     &frm_mock_storage_engine,
     "FRM_MOCK",
     "MariaDB",
     "Mock storage engine for FRM parsing",
     PLUGIN_LICENSE_GPL,
     frm_mock_plugin_init,
     nullptr,
     0x0100,
     nullptr,
     nullptr,
     "1.0",
     MariaDB_PLUGIN_MATURITY_STABLE},
    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};

struct st_maria_plugin *mysql_mandatory_plugins[]= {nullptr};
struct st_maria_plugin *mysql_optional_plugins[]= {frm_mock_plugins, nullptr};

