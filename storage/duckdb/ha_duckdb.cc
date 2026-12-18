/*
  Copyright (c) 2026, MariaDB Foundation.
  Copyright (c) 2026, Roman Nozdrin <drrtuy@gmail.com>
  Copyright (c) 2026, Leonid Fedorov.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; version 2 of the License.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA
*/

#define MYSQL_SERVER 1
#include "ha_duckdb.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <utility>
#include <vector>

#include <my_global.h>
#include <mysql/plugin.h>
#include <mysql/plugin_function.h>
#include "sql_class.h"
#include "sql_table.h"

#include "duckdb_manager.h"
#include "duckdb_context.h"
#include "duckdb_query.h"
#include "duckdb_config.h"
#include "duckdb_timezone.h"
#include "duckdb_types.h"
#include "duckdb_select.h"
#include "ddl_convertor.h"
#include "dml_convertor.h"
#include "row_helpers.h"
#include "ha_duckdb_pushdown.h"
#include "duckdb_log.h"

/* Global status counters */
struct duckdb_status_t
{
  ulonglong duckdb_rows_insert;
  ulonglong duckdb_rows_update;
  ulonglong duckdb_rows_delete;
  ulonglong duckdb_rows_insert_in_batch;
  ulonglong duckdb_rows_update_in_batch;
  ulonglong duckdb_rows_delete_in_batch;
  ulonglong duckdb_commit;
  ulonglong duckdb_rollback;
};

static duckdb_status_t srv_duckdb_status;

/* Plugin variables */
static my_bool copy_ddl_in_batch= TRUE;
static my_bool dml_in_batch= TRUE;
static my_bool update_modified_column_only= TRUE;
static ulonglong autoinc_cache_size= 1000;

static handler *duckdb_create_handler(handlerton *hton, TABLE_SHARE *table,
                                      MEM_ROOT *mem_root);

handlerton *duckdb_hton;

/* ----- Per-thread context via thd_get_ha_data / thd_set_ha_data ----- */

static myduck::DuckdbThdContext *get_duckdb_context(THD *thd)
{
  auto *ctx= static_cast<myduck::DuckdbThdContext *>(
      thd_get_ha_data(thd, duckdb_hton));
  if (!ctx)
  {
    ctx= new myduck::DuckdbThdContext();
    thd_set_ha_data(thd, duckdb_hton, ctx);
  }
  return ctx;
}

/* ----- Transaction callbacks ----- */

/**
  Fail a prepare or a commit of a transaction that an earlier DuckDB error
  invalidated and that has changes in DuckDB: DuckDB would roll it back
  silently. In a two-phase commit this must happen in prepare, before the
  binlog and the other engines commit.

  Only a transaction with changes needs the probe. The read-write flag of a
  failed top-level statement is dropped with the statement, so a transaction
  whose only DuckDB statement failed has nothing to lose, and the other engines must
  still be able to commit. Its silent rollback is harmless.

  @return true on error, the error is reported.
*/
static bool duckdb_transaction_invalid(THD *thd)
{
  Ha_trx_info *stmt_info= &thd->ha_data[duckdb_hton->slot].ha_info[0];
  Ha_trx_info *all_info= &thd->ha_data[duckdb_hton->slot].ha_info[1];
  if (!(stmt_info->is_started() && stmt_info->is_trx_read_write()) &&
      !(all_info->is_started() && all_info->is_trx_read_write()))
    return false;

  std::string error_msg;
  if (!get_duckdb_context(thd)->duckdb_trans_validate(error_msg))
    return false;

  /* The server rolls the transaction back, so drop DuckDB's advice. */
  const std::string advice= " (please ROLLBACK)";
  size_t pos= error_msg.find(advice);
  if (pos != std::string::npos)
    error_msg.erase(pos, advice.size());

  my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
           ("the transaction was aborted by an earlier error and is rolled "
            "back, its changes in DuckDB are lost: " + error_msg).c_str(),
           "DuckDB");
  return true;
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_prepare(THD *thd, bool all)
#else
static int duckdb_prepare(handlerton *hton, THD *thd, bool all)
#endif
{
  if (all || !thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
  {
    if (duckdb_transaction_invalid(thd))
      return HA_ERR_GENERIC;

    std::string error_msg;
    auto *ctx= get_duckdb_context(thd);
    if (ctx->flush_appenders(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR, error_msg.c_str(), "DuckDB");
      return HA_ERR_GENERIC;
    }
  }
  return 0;
}

static void push_duckdb_query_error(const std::string &err)
{
  if (err.find("Parser Error") != std::string::npos ||
      err.find("syntax error") != std::string::npos)
  {
    my_error(ER_PARSE_ERROR, MYF(0), err.c_str());
    return;
  }

  my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, err.c_str(), "DuckDB");
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_commit(THD *thd, bool commit_trx)
#else
static int duckdb_commit(handlerton *hton, THD *thd, bool commit_trx)
#endif
{
  if (commit_trx ||
      (!thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN)))
  {
    srv_duckdb_status.duckdb_commit++;

    std::string error_msg;
    auto *ctx= get_duckdb_context(thd);

    /* The single-engine path has no prepare, see duckdb_transaction_invalid */
    if (duckdb_transaction_invalid(thd))
    {
      {
        std::string rb_msg;
        if (ctx->duckdb_trans_rollback(rb_msg))
          sql_print_warning("DuckDB: rollback after a failed commit failed: %s",
                            rb_msg.c_str());
      }
      return HA_ERR_GENERIC;
    }

    /* Safety net: flush if prepare() was not called (no 2PC).
       This is a no-op when appenders were already flushed. */
    if (ctx->flush_appenders(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR, error_msg.c_str(), "DuckDB");
      {
        std::string rb_msg;
        if (ctx->duckdb_trans_rollback(rb_msg))
          sql_print_warning("DuckDB: rollback after a failed commit failed: %s",
                            rb_msg.c_str());
      }
      return HA_ERR_GENERIC;
    }

    if (ctx->duckdb_trans_commit(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(), "DuckDB");
      {
        std::string rb_msg;
        if (ctx->duckdb_trans_rollback(rb_msg))
          sql_print_warning("DuckDB: rollback after a failed commit failed: %s",
                            rb_msg.c_str());
      }
      return HA_ERR_GENERIC;
    }
  }
  return 0;
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_rollback(THD *thd, bool rollback_trx)
#else
static int duckdb_rollback(handlerton *hton, THD *thd, bool rollback_trx)
#endif
{
  if (rollback_trx ||
      !thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
  {
    srv_duckdb_status.duckdb_rollback++;

    std::string error_msg;
    auto *ctx= get_duckdb_context(thd);
    if (ctx->duckdb_trans_rollback(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(), "DuckDB");
      return HA_ERR_GENERIC;
    }
  }
  return 0;
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_close_connection(THD *thd)
#else
static int duckdb_close_connection(handlerton *hton, THD *thd)
#endif
{
  auto *ctx= static_cast<myduck::DuckdbThdContext *>(
      thd_get_ha_data(thd, duckdb_hton));
  if (ctx)
  {
    delete ctx;
    thd_set_ha_data(thd, duckdb_hton, nullptr);
  }
  return 0;
}

static int duckdb_register_trx(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  std::string error_msg;
  if (ctx->duckdb_trans_begin(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
             "DuckDB");
    return HA_ERR_GENERIC;
  }

  trans_register_ha(thd, false, duckdb_hton, 0);

  if (thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
    trans_register_ha(thd, true, duckdb_hton, 0);

  return 0;
}

/*
  The tables of a DROP DATABASE that delete_table() could not drop because
  DuckDB refuses to drop a parent before its child. duckdb_drop_database()
  drops them once their children are gone. Valid for the statement that made
  the list (query_id) only.
*/
static thread_local struct DeferredDrops
{
  THD *thd= nullptr;
  query_id_t query_id= 0;
  std::vector<std::pair<std::string, std::string>> tables;
} deferred_drops;

/*
  Drop the AUTO_INCREMENT sequence of a table, if any. It must go after the
  table: while the column default exists the catalog dependency blocks the
  drop. The name is derived from the table alone, so no lookup is needed and
  the statement is harmless for tables without AUTO_INCREMENT.
*/
static std::string drop_sequence_query(const std::string &db,
                                       const std::string &table)
{
  return "DROP SEQUENCE IF EXISTS " + quote_duckdb_identifier(db) + "." +
         quote_duckdb_identifier(autoinc_sequence_name(table));
}

static void duckdb_drop_database(handlerton *hton, char *path)
{
  THD *thd= current_thd;
  DBUG_ENTER("duckdb_drop_database");

  Databasename db(path);

  if (duckdb_register_trx(thd))
    DBUG_VOID_RETURN;
  auto *ctx= get_duckdb_context(thd);

  /*
    Only the tables that the server asked to drop are dropped: a plain DROP
    SCHEMA below must not take with it what is not ours, such as the tables
    of a database whose name differs only in case (DuckDB compares schema
    names without case), or DuckDB-only tables made by run_in_duckdb().
  */
  if (deferred_drops.thd == thd && deferred_drops.query_id == thd->query_id)
  {
    std::vector<std::string> pending;
    for (const auto &t : deferred_drops.tables)
      if (t.first == db.name)
        pending.push_back(t.second);

    /*
      A table can be refused again while a table that references it is still
      there, and the server visits the tables in an order we do not control.
      Repeat until a pass drops nothing: every pass drops at least the tables
      whose children are gone, so a chain of any depth goes in as many passes
      as it is deep.
    */
    std::string last_error;
    bool progress= true;
    while (progress && !pending.empty())
    {
      progress= false;
      for (auto it= pending.begin(); it != pending.end();)
      {
        auto res= myduck::duckdb_query(
            ctx->get_connection(),
            "DROP TABLE IF EXISTS " + quote_duckdb_identifier(db.name) + "." +
                quote_duckdb_identifier(*it));
        if (res->HasError())
        {
          last_error= res->GetError();
          ++it;
          continue;
        }
        auto seq= myduck::duckdb_query(ctx->get_connection(),
                                       drop_sequence_query(db.name, *it));
        if (seq->HasError())
          sql_print_warning("DuckDB: DROP SEQUENCE of '%s.%s' failed: %s",
                            db.name.c_str(), it->c_str(),
                            seq->GetError().c_str());
        it= pending.erase(it);
        progress= true;
      }
    }
    for (const auto &t : pending)
    {
      sql_print_warning("DuckDB: DROP TABLE of '%s.%s' failed: %s",
                        db.name.c_str(), t.c_str(), last_error.c_str());
      push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN,
                          ER_UNKNOWN_ERROR,
                          "DuckDB: dropping table '%s.%s' failed, it "
                          "remains in DuckDB: %s",
                          db.name.c_str(), t.c_str(), last_error.c_str());
    }
  }
  deferred_drops= {};

  /*
    DuckDB refuses to drop a schema that still has objects, and that error
    aborts the transaction: its COMMIT then becomes a silent ROLLBACK that
    undoes the drops above, while the server has removed the .frm files and
    reports success. So look first, and drop the schema only when it is
    empty. What can remain: an object made by run_in_duckdb() (a table,
    view, sequence, macro or type), a table that could not be dropped, or
    the tables of a database whose name differs only in case (DuckDB
    compares schema names without case).
  */
  std::string schema_lit= "'";
  for (char c : db.name)
  {
    if (c == '\'')
      schema_lit+= '\'';
    schema_lit+= c;
  }
  schema_lit+= "'";
  auto left= myduck::duckdb_query(
      ctx->get_connection(),
      "SELECT DISTINCT name FROM ("
      "SELECT table_name AS name, schema_name, database_name "
      "FROM duckdb_tables() UNION ALL "
      "SELECT view_name, schema_name, database_name FROM duckdb_views() "
      "WHERE NOT internal UNION ALL "
      "SELECT sequence_name, schema_name, database_name "
      "FROM duckdb_sequences() UNION ALL "
      "SELECT function_name, schema_name, database_name "
      "FROM duckdb_functions() WHERE NOT internal UNION ALL "
      "SELECT type_name, schema_name, database_name "
      "FROM duckdb_types() WHERE NOT internal) "
      "WHERE database_name = current_database() AND "
      "lower(schema_name)=lower(" + schema_lit + ") ORDER BY name");
  std::string remaining;
  size_t remaining_count= 0;
  if (left->HasError())
  {
    sql_print_warning("DuckDB: listing the objects of schema '%s' failed: %s",
                      db.name.c_str(), left->GetError().c_str());
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                        "DuckDB: schema '%s' is not dropped, listing its "
                        "objects failed: %s",
                        db.name.c_str(), left->GetError().c_str());
    DBUG_VOID_RETURN;
  }
  for (auto chunk= left->Fetch(); chunk && chunk->size(); chunk= left->Fetch())
  {
    for (size_t i= 0; i < chunk->size(); i++, remaining_count++)
    {
      if (remaining_count < 5)
        remaining+= (remaining.empty() ? "" : ", ") +
                    chunk->GetValue(0, i).ToString();
    }
  }
  if (remaining_count)
  {
    if (remaining_count > 5)
      remaining+= ", ...";
    sql_print_warning("DuckDB: schema '%s' is not dropped, it still has: %s",
                      db.name.c_str(), remaining.c_str());
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                        "DuckDB: schema '%s' is not dropped, it still has: %s",
                        db.name.c_str(), remaining.c_str());
    DBUG_VOID_RETURN;
  }

  std::string query= "DROP SCHEMA IF EXISTS " + quote_duckdb_identifier(db.name);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);
  if (query_result->HasError())
  {
    /* This hook returns void, so tell the client with a warning. */
    sql_print_warning("DuckDB: %s failed: %s", query.c_str(),
                      query_result->GetError().c_str());
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                        "DuckDB: dropping schema '%s' failed: %s",
                        db.name.c_str(), query_result->GetError().c_str());
  }
  DBUG_VOID_RETURN;
}

/* ----- Handlerton init ----- */

static int duckdb_init_func(void *p)
{
  DBUG_ENTER("duckdb_init_func");

  duckdb_hton= (handlerton *) p;
  duckdb_hton->db_type= DB_TYPE_AUTOASSIGN;
  duckdb_hton->create= duckdb_create_handler;
  duckdb_hton->flags= HTON_TEMPORARY_NOT_SUPPORTED | HTON_NO_PARTITION;
  duckdb_hton->prepare= duckdb_prepare;
  duckdb_hton->commit= duckdb_commit;
  duckdb_hton->rollback= duckdb_rollback;
  duckdb_hton->close_connection= duckdb_close_connection;
  duckdb_hton->drop_database= duckdb_drop_database;

  duckdb_hton->create_select= create_duckdb_select_handler;
  duckdb_hton->create_unit= create_duckdb_unit_handler;

  myduck::TimeZoneOffsetHelper::init_timezone();

  if (myduck::DuckdbManager::CreateInstance())
  {
    sql_print_error("DuckDB: failed to create DuckdbManager instance");
    DBUG_RETURN(1);
  }

  sql_print_information("DuckDB storage engine initialized");
  DBUG_RETURN(0);
}

static int duckdb_deinit_func(void *p)
{
  DBUG_ENTER("duckdb_deinit_func");
  myduck::DuckdbManager::Cleanup();
  DBUG_RETURN(0);
}

/* ----- Share management ----- */

Duckdb_share::Duckdb_share()
{
  thr_lock_init(&lock);
  mysql_mutex_init(PSI_INSTRUMENT_ME, &autoinc_refill_mutex,
                   MY_MUTEX_INIT_FAST);
}

Duckdb_share *ha_duckdb::get_share()
{
  Duckdb_share *tmp_share;
  DBUG_ENTER("ha_duckdb::get_share()");

  lock_shared_ha_data();
  if (!(tmp_share= static_cast<Duckdb_share *>(get_ha_share_ptr())))
  {
    tmp_share= new Duckdb_share;
    if (!tmp_share)
      goto err;
    set_ha_share_ptr(static_cast<Handler_share *>(tmp_share));
  }
err:
  unlock_shared_ha_data();
  DBUG_RETURN(tmp_share);
}

/* ----- Handler creation ----- */

static handler *duckdb_create_handler(handlerton *hton, TABLE_SHARE *table,
                                      MEM_ROOT *mem_root)
{
  return new (mem_root) ha_duckdb(hton, table);
}

ha_duckdb::ha_duckdb(handlerton *hton, TABLE_SHARE *table_arg)
    : handler(hton, table_arg)
{
  my_bitmap_init(&m_blob_map, nullptr, MAX_FIELDS);
}

ha_duckdb::~ha_duckdb() { my_bitmap_free(&m_blob_map); }

/* ----- Basic handler methods ----- */

int ha_duckdb::open(const char *, int, uint)
{
  DBUG_ENTER("ha_duckdb::open");

  if (!(share= get_share()))
    DBUG_RETURN(1);
  thr_lock_data_init(&share->lock, &lock, nullptr);

  DBUG_RETURN(0);
}

int ha_duckdb::close(void)
{
  DBUG_ENTER("ha_duckdb::close");
  DBUG_RETURN(0);
}

/* ----- DML helpers ----- */

static int execute_dml(THD *thd, DMLConvertor *convertor)
{
  if (convertor->check())
    return HA_DUCKDB_DML_ERROR;

  auto query= convertor->translate();
  auto *ctx= get_duckdb_context(thd);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, query_result->GetError().c_str(), "DuckDB");
    return HA_DUCKDB_DML_ERROR;
  }

  return 0;
}

/* check whether field is modified */
static bool calc_field_difference(const uchar *old_row, const uchar *new_row,
                                  TABLE *table, Field *field)
{
  ulong o_len;
  ulong n_len;
  const uchar *o_ptr;
  const uchar *n_ptr;

  o_ptr= (const uchar *) old_row + field->offset(table->record[0]);
  n_ptr= (const uchar *) new_row + field->offset(table->record[0]);

  o_len= n_len= field->pack_length();

  switch (field->type())
  {
  case MYSQL_TYPE_VARCHAR:
    o_ptr= row_mysql_read_true_varchar(
        &o_len, o_ptr, (ulong) ((Field_varstring *) field)->length_bytes);
    n_ptr= row_mysql_read_true_varchar(
        &n_len, n_ptr, (ulong) ((Field_varstring *) field)->length_bytes);
    break;
  case MYSQL_TYPE_GEOMETRY:
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_LONG_BLOB:
    o_ptr= row_mysql_read_blob_ref(&o_len, o_ptr, o_len);
    n_ptr= row_mysql_read_blob_ref(&n_len, n_ptr, n_len);
    break;
  default:;
  }

  if (field->real_maybe_null())
  {
    if (field->is_null_in_record(old_row))
      o_len= ~0U;
    if (field->is_null_in_record(new_row))
      n_len= ~0U;
  }

  return o_len != n_len ||
         (o_len != ~0U && o_len != 0 && 0 != memcmp(o_ptr, n_ptr, o_len));
}

/* calculate row difference, set bit for modified columns in table->tmp_set */
static bool calc_row_difference(const uchar *old_row, const uchar *new_row,
                                TABLE *table)
{
  bool res= false;
  bitmap_clear_all(&table->tmp_set);

  for (uint i= 0; i < table->s->fields; i++)
  {
    Field *field= table->field[i];
    if (calc_field_difference(old_row, new_row, table, field))
    {
      bitmap_set_bit(&table->tmp_set, field->field_index);
      res= true;
    }
  }
  return res;
}

/* check whether PK is modified */
static bool calc_pk_difference(const uchar *old_row, const uchar *new_row,
                               TABLE *table) __attribute__((unused));
static bool calc_pk_difference(const uchar *old_row, const uchar *new_row,
                               TABLE *table)
{
  KEY *key_info= table->key_info;
  if (!key_info)
    return false;

  KEY_PART_INFO *key_part= table->key_info->key_part;
  for (uint j= 0; j < key_info->user_defined_key_parts; j++, key_part++)
  {
    if (calc_field_difference(old_row, new_row, table, key_part->field))
      return true;
  }
  return false;
}

static bool table_in_foreign_key(THD *thd, TABLE *table, bool *in_fk);

/*
  A table that takes part in a FOREIGN KEY is never batched. DuckDB checks the
  constraint when the row reaches it, and the buffered rows are flushed in
  table-name order, not in write order, so a child could reach DuckDB before
  its parent. Its rows go to DuckDB at once, after the rows buffered so far
  have been flushed. The other tables of the transaction are buffered anew.
*/
static int get_batch_state(THD *thd, bool insert_only, TABLE *table,
                           myduck::BatchState *batch_state)
{
  auto *ctx= get_duckdb_context(thd);

  /*
    Also when the variable was switched OFF meanwhile: a transaction that
    started batching keeps its batch state.
  */
  const myduck::BatchState cur_state= ctx->get_batch_state();
  bool in_fk= false;
  if ((dml_in_batch || cur_state == myduck::BatchState::IN_INSERT_ONLY_BATCH ||
       cur_state == myduck::BatchState::IN_MIX_BATCH) &&
      table_in_foreign_key(thd, table, &in_fk))
    return HA_DUCKDB_DML_ERROR;
  if (in_fk)
  {
    std::string error_msg;
    if (ctx->flush_appenders(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
               error_msg.c_str(), "DuckDB");
      return HA_DUCKDB_APPEND_ERROR;
    }
    *batch_state= myduck::BatchState::NOT_IN_BATCH;
    return 0;
  }

  *batch_state= ctx->get_batch_state();

  if (*batch_state == myduck::BatchState::IN_INSERT_ONLY_BATCH &&
      !insert_only)
  {
    std::string error_msg;
    if (ctx->flush_appenders(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
               error_msg.c_str(), "DuckDB");
      return HA_DUCKDB_APPEND_ERROR;
    }
    *batch_state= myduck::BatchState::UNDEFINED;
  }

  if (*batch_state == myduck::BatchState::UNDEFINED)
  {
    if (!dml_in_batch)
      *batch_state= myduck::BatchState::NOT_IN_BATCH;
    else if (insert_only)
      *batch_state= myduck::BatchState::IN_INSERT_ONLY_BATCH;
    else
      *batch_state= myduck::BatchState::IN_MIX_BATCH;
    ctx->set_batch_state(*batch_state);
  }
  return 0;
}

/* Build duckdb type map of blob type */
static void build_duckdb_blob_map(Field **field_list, MY_BITMAP *map)
{
  for (Field **f_ptr= field_list; *f_ptr != nullptr; f_ptr++)
  {
    Field *field= *f_ptr;
    enum_field_types type= field->real_type();

    if (type == MYSQL_TYPE_SET || type == MYSQL_TYPE_ENUM ||
        type == MYSQL_TYPE_BIT || type == MYSQL_TYPE_GEOMETRY ||
        type == MYSQL_TYPE_VARCHAR || type == MYSQL_TYPE_STRING ||
        type == MYSQL_TYPE_TINY_BLOB || type == MYSQL_TYPE_BLOB ||
        type == MYSQL_TYPE_MEDIUM_BLOB || type == MYSQL_TYPE_LONG_BLOB)
    {
      if (FieldConvertor::convert_type(field) == "BLOB")
        bitmap_set_bit(map, field->field_index);
    }
  }
}

/* ----- DML operations ----- */

int ha_duckdb::write_row(const uchar *buf)
{
  DBUG_ENTER("ha_duckdb::write_row");
  int ret= 0;
  THD *thd= ha_thd();

  DBUG_ASSERT(table_share != nullptr && table != nullptr);
  MY_BITMAP *org_bitmap= dbug_tmp_use_all_columns(table, &table->read_set);

  ret= duckdb_register_trx(thd);
  if (ret)
  {
    dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
    DBUG_RETURN(ret);
  }

  /*
    Fill the AUTO_INCREMENT field. Every row reaches DuckDB with all columns
    materialized (both the Appender and the SQL insert paths), so the value
    must be assigned here; the sequence-backed column default in DuckDB is
    never consulted on this path.
  */
  if (table->next_number_field && buf == table->record[0] &&
      (ret= update_auto_increment()))
  {
    dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
    DBUG_RETURN(ret);
  }

  myduck::BatchState batch_state;
  ret= get_batch_state(thd, true, table, &batch_state);
  if (ret)
  {
    dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
    DBUG_RETURN(ret);
  }

  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    InsertConvertor convertor(table, false);
    ret= execute_dml(thd, &convertor);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_insert++;
  }
  else
  {
    if (m_first_write)
    {
      build_duckdb_blob_map(table->field, &m_blob_map);
      m_first_write= false;
    }
    auto *ctx= get_duckdb_context(thd);
    ret= ctx->append_row_insert(table, &m_blob_map);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_insert_in_batch++;
    else
    {
      /* Appender failed (e.g. table not yet created during ALTER TABLE).
         Fall back to non-batch SQL insert. */
      ctx->set_batch_state(myduck::BatchState::NOT_IN_BATCH);
      InsertConvertor convertor(table, false);
      ret= execute_dml(thd, &convertor);
      if (ret == 0)
        srv_duckdb_status.duckdb_rows_insert++;
    }
  }

  dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
  DBUG_RETURN(ret);
}

/*
  Consume `want` ids from the table's AUTO_INCREMENT sequence in one query
  and return the first id of the block, or 0 on failure (a sequence value is
  never 0: CREATE SEQUENCE is emitted with START WITH >= 1).

  nextval() calls of a concurrent DuckDB-side writer (batch ingestion through
  run_in_duckdb relying on the column default) may interleave with ours
  inside this query. The ids missing from our span belong to that writer, so
  such a block must not be handed out; detect it by comparing the span width
  with the block size and retry. MariaDB-side callers cannot cause this: they
  are serialized on the share's autoinc_refill_mutex.
*/
static ulonglong reserve_autoinc_block(THD *thd, const char *db_name,
                                       const char *table_name, ulonglong want)
{
  /*
    The qualified sequence name is a quoted identifier nested inside a
    single-quoted string literal argument to nextval(). Escape the inner
    identifiers (doubling ") and then escape the result for the enclosing
    literal (doubling ') so a crafted schema/table name cannot inject SQL
    (MDEV-40653).
  */
  std::string qualified=
      quote_duckdb_identifier(std::string(db_name)) + "." +
      quote_duckdb_identifier(autoinc_sequence_name(table_name));
  std::string escaped;
  escaped.reserve(qualified.size());
  for (char c : qualified)
  {
    if (c == '\'')
      escaped.push_back('\'');
    escaped.push_back(c);
  }
  std::string query=
      "SELECT min(x), max(x) FROM (SELECT nextval('" + escaped +
      "') AS x FROM range(" + std::to_string(want) + ")) t";

  auto *ctx= get_duckdb_context(thd);
  for (int attempt= 0; attempt < 3; attempt++)
  {
    auto result= myduck::duckdb_query(ctx->get_connection(), query);
    if (result == nullptr || result->HasError())
      return 0;
    auto chunk= result->Fetch();
    if (chunk == nullptr || chunk->size() == 0)
      return 0;
    int64_t lo= chunk->GetValue(0, 0).GetValue<int64_t>();
    int64_t hi= chunk->GetValue(1, 0).GetValue<int64_t>();
    if ((ulonglong) (hi - lo) + 1 == want)
      return (ulonglong) lo;
  }
  return 0;
}

void ha_duckdb::get_auto_increment(ulonglong offset, ulonglong increment,
                                   ulonglong nb_desired_values,
                                   ulonglong *first_value,
                                   ulonglong *nb_reserved_values)
{
  DBUG_ENTER("ha_duckdb::get_auto_increment");

  /*
    The server rounds the first value up to the offset/increment grid
    (handler.cc:4389: at most first + increment - 1) and then steps
    `increment` at a time, so it uses ids <= first + nb_desired * increment
    - 1. Consume exactly that many from the cache to keep the server inside
    our block while leaving no unused ids behind.
  */
  ulonglong need= nb_desired_values * increment;
  if (need / increment != nb_desired_values) /* multiplication overflow */
  {
    *first_value= ULONGLONG_MAX;
    *nb_reserved_values= 0;
    DBUG_VOID_RETURN;
  }

  Duckdb_share::Autoinc_range cur= share->autoinc_range.load();
  for (;;)
  {
    /* Fast path: claim [cur.next, cur.next + need) with one CAS. */
    while (cur.end - cur.next >= need)
    {
      Duckdb_share::Autoinc_range claimed= {cur.next + need, cur.end};
      if (share->autoinc_range.compare_exchange_weak(cur, claimed))
      {
        *first_value= cur.next;
        *nb_reserved_values= nb_desired_values;
        DBUG_VOID_RETURN;
      }
      /* CAS failure reloaded cur. */
    }

    mysql_mutex_lock(&share->autoinc_refill_mutex);
    cur= share->autoinc_range.load();
    if (cur.end - cur.next >= need)
    {
      /* Someone refilled while we waited; back to the fast path. */
      mysql_mutex_unlock(&share->autoinc_refill_mutex);
      continue;
    }

    ulonglong want= std::max(need, autoinc_cache_size);
    DatabaseTableNames dt(table->s->normalized_path.str);
    ulonglong first= reserve_autoinc_block(ha_thd(), dt.db_name.c_str(),
                                           dt.table_name.c_str(), want);
    if (first == 0)
    {
      mysql_mutex_unlock(&share->autoinc_refill_mutex);
      /* The only failure signal the server understands. */
      *first_value= ULONGLONG_MAX;
      *nb_reserved_values= 0;
      DBUG_VOID_RETURN;
    }
    /*
      Publish the new block minus our own share. A plain store cannot clash
      with concurrent fast-path claims: those still come from the old range,
      which lies entirely below `first` because the sequence is monotonic.
      The remainder of the old block is dropped, not merged: ids between the
      two blocks may already belong to a DuckDB-side writer. The unused ids
      become gaps, which AUTO_INCREMENT permits.
    */
    share->autoinc_range.store({first + need, first + want});
    mysql_mutex_unlock(&share->autoinc_refill_mutex);

    *first_value= first;
    *nb_reserved_values= nb_desired_values;
    DBUG_VOID_RETURN;
  }
}

int ha_duckdb::update_row(const uchar *old_row, const uchar *new_row)
{
  DBUG_ENTER("ha_duckdb::update_row");
  int ret= 0;
  THD *thd= ha_thd();

  /*
    The batch path writes the whole record[0] as the new row version, so
    a replicated UPDATE needs a complete after-image. Rows_log_event::
    do_apply_event() narrows write_set to the after-image columns; with a
    MINIMAL or NOBLOB master the missing columns would silently get
    defaults. Reject such events instead.
  */
  if (myduck::thd_is_row_injection(thd) &&
      !bitmap_is_set_all(table->write_set))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
             "Replicated UPDATE lacks columns in the after-image; "
             "DuckDB tables require binlog_row_image=FULL on the master",
             "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  myduck::BatchState batch_state;
  ret= get_batch_state(thd, false, table, &batch_state);
  if (ret)
    DBUG_RETURN(ret);

  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    if (update_modified_column_only &&
        calc_row_difference(old_row, new_row, table))
    {
      bitmap_copy(table->write_set, &table->tmp_set);
    }
    bitmap_clear_all(&table->tmp_set);

    UpdateConvertor update_convertor(table, old_row);
    ret= execute_dml(thd, &update_convertor);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_update++;
  }
  else
  {
    auto *ctx= get_duckdb_context(thd);
    ret= ctx->append_row_update(table, old_row);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_update_in_batch++;
    else
    {
      ctx->set_batch_state(myduck::BatchState::NOT_IN_BATCH);
      UpdateConvertor update_convertor(table, old_row);
      ret= execute_dml(thd, &update_convertor);
      if (ret == 0)
        srv_duckdb_status.duckdb_rows_update++;
    }
  }

  DBUG_RETURN(ret);
}

int ha_duckdb::delete_row(const uchar *)
{
  DBUG_ENTER("ha_duckdb::delete_row");
  int ret= 0;
  THD *thd= ha_thd();

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  myduck::BatchState batch_state;
  ret= get_batch_state(thd, false, table, &batch_state);
  if (ret)
    DBUG_RETURN(ret);

  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    DeleteConvertor convertor(table);
    ret= execute_dml(thd, &convertor);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_delete++;
  }
  else
  {
    auto *ctx= get_duckdb_context(thd);
    ret= ctx->append_row_delete(table);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_delete_in_batch++;
    else
    {
      ctx->set_batch_state(myduck::BatchState::NOT_IN_BATCH);
      DeleteConvertor convertor(table);
      ret= execute_dml(thd, &convertor);
      if (ret == 0)
        srv_duckdb_status.duckdb_rows_delete++;
    }
  }

  DBUG_RETURN(ret);
}

/* ----- Index stubs (not supported) ----- */

int ha_duckdb::index_read_map(uchar *, const uchar *, key_part_map,
                              enum ha_rkey_function)
{
  DBUG_ENTER("ha_duckdb::index_read_map");
  DBUG_RETURN(HA_ERR_WRONG_COMMAND);
}

int ha_duckdb::index_next(uchar *)
{
  DBUG_ENTER("ha_duckdb::index_next");
  DBUG_RETURN(HA_ERR_WRONG_COMMAND);
}

int ha_duckdb::index_prev(uchar *)
{
  DBUG_ENTER("ha_duckdb::index_prev");
  DBUG_RETURN(HA_ERR_WRONG_COMMAND);
}

int ha_duckdb::index_first(uchar *)
{
  DBUG_ENTER("ha_duckdb::index_first");
  DBUG_RETURN(HA_ERR_WRONG_COMMAND);
}

int ha_duckdb::index_last(uchar *)
{
  DBUG_ENTER("ha_duckdb::index_last");
  DBUG_RETURN(HA_ERR_WRONG_COMMAND);
}

/* ----- Table scan (rnd_*) ----- */

int ha_duckdb::rnd_init(bool)
{
  DBUG_ENTER("ha_duckdb::rnd_init");
  THD *thd= ha_thd();
  std::string schema_name;
  std::string table_name;

  if (table && table->s)
  {
    schema_name.assign(table->s->db.str, table->s->db.length);
    table_name.assign(table->s->table_name.str, table->s->table_name.length);
  }
  else
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);

  auto *ctx= get_duckdb_context(thd);
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
             error_msg.c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_APPEND_ERROR);
  }

  std::string query= "SELECT * FROM " + quote_duckdb_identifier(schema_name) +
                     "." + quote_duckdb_identifier(table_name);
  query_result= myduck::duckdb_query(ctx->get_connection(), query);
  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR, query_result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  current_chunk.reset();
  current_row_index= 0;

  for (auto *field= table->field; *field; ++field)
    bitmap_set_bit(table->write_set, (*field)->field_index);

  DBUG_RETURN(0);
}

int ha_duckdb::rnd_end()
{
  DBUG_ENTER("ha_duckdb::rnd_end");
  query_result.reset();
  current_chunk.reset();
  DBUG_RETURN(0);
}

int ha_duckdb::rnd_next(uchar *buf)
{
  DBUG_ENTER("ha_duckdb::rnd_next");
  THD *thd= ha_thd();

  if (!query_result)
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);

  memset(buf, 0, table->s->reclength);

  /* fetch new chunk when current chunk is empty */
  if (!current_chunk || current_row_index >= current_chunk->size())
  {
    current_chunk.reset();
    current_chunk= query_result->Fetch();

    if (!current_chunk)
    {
      if (query_result->HasError())
      {
        my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR,
                 query_result->GetError().c_str(), "DuckDB");
        DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
      }
      DBUG_RETURN(HA_ERR_END_OF_FILE);
    }
    current_row_index= 0;
  }

  /* store the fields of a tuple */
  for (size_t col_idx= 0; col_idx < current_chunk->ColumnCount(); ++col_idx)
  {
    duckdb::Value value= current_chunk->GetValue(col_idx, current_row_index);
    Field *field= table->field[col_idx];
    store_duckdb_field_in_mysql_format(field, value, thd);
  }

  /* update NULL field tag */
  if (table->s->null_bytes > 0)
  {
    if (table->null_flags)
      memcpy(buf, table->null_flags, table->s->null_bytes);
    else
      memset(buf, 0, table->s->null_bytes);
  }

  current_row_index++;
  DBUG_RETURN(0);
}

void ha_duckdb::position(const uchar *)
{
  DBUG_ENTER("ha_duckdb::position");
  DBUG_VOID_RETURN;
}

int ha_duckdb::rnd_pos(uchar *, uchar *)
{
  DBUG_ENTER("ha_duckdb::rnd_pos");
  DBUG_RETURN(HA_ERR_WRONG_COMMAND);
}

/*
  Read-free replication apply. Rows_log_event::find_row() unpacks the
  event's before-image into record[0] before locating the row; with
  HA_PRIMARY_KEY_REQUIRED_FOR_POSITION it locates it through this
  method. DuckDB identifies rows by primary key taken from the record
  itself, so no lookup is needed: report success and leave the
  before-image in record[0].

  Any caller outside of the replication applier (filesort, multi-table
  UPDATE/DELETE) must keep getting an error: faking success there would
  silently corrupt data.
*/
int ha_duckdb::rnd_pos_by_record(uchar *)
{
  DBUG_ENTER("ha_duckdb::rnd_pos_by_record");
  if (!myduck::thd_is_replication_applier(ha_thd()))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  DBUG_RETURN(0);
}

int ha_duckdb::info(uint flag)
{
  DBUG_ENTER("ha_duckdb::info");
  if (flag & HA_STATUS_VARIABLE)
  {
    /* Retrieve variable info, such as row counts and file lengths */
    stats.records= records();
    stats.deleted= 0;
    // stats.data_file_length =
    // stats.index_file_length =
    // stats.delete_length =
    stats.check_time= 0;
    // stats.mrr_length_per_rec =

    // stats.data_file_length may be unset for TIAMAT; avoid division by
    // garbage.
    if (stats.records == 0 || stats.data_file_length == 0)
      stats.mean_rec_length= 0;
    else
      stats.mean_rec_length= (ulong) (stats.data_file_length / stats.records);
  }

  DBUG_RETURN(0);
}

ha_rows ha_duckdb::records()
{
  DBUG_ENTER("ha_tiamat::records");
  // Optimizer may call records()/info() in contexts where ha_share isn't
  // initialized for this handler instance. Return a conservative estimate.
  if (stats.records)
    DBUG_RETURN(stats.records);
  DBUG_RETURN(10);
}

int ha_duckdb::extra(enum ha_extra_function operation)
{
  DBUG_ENTER("ha_duckdb::extra");
  THD *thd= ha_thd();
  auto *ctx= get_duckdb_context(thd);

  switch (operation)
  {
  case HA_EXTRA_BEGIN_COPY:
    ctx->set_in_copy_ddl(true);
    break;
  case HA_EXTRA_END_COPY:
  case HA_EXTRA_ABORT_COPY:
    ctx->set_in_copy_ddl(false);
    break;
  default:
    break;
  }
  DBUG_RETURN(0);
}

int ha_duckdb::delete_all_rows()
{
  DBUG_ENTER("ha_duckdb::delete_all_rows");
  int ret= 0;
  THD *thd= ha_thd();

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);

  /* Discard any pending batch rows for this table */
  DatabaseTableNames dt(table->s->normalized_path.str);
  ctx->delete_appender(dt.db_name, dt.table_name);

  /* Execute DELETE FROM "schema"."table" */
  std::string query= "DELETE FROM " + quote_duckdb_identifier(dt.db_name) +
                     "." + quote_duckdb_identifier(dt.table_name);

  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);
  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, query_result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  DBUG_RETURN(0);
}

const COND *ha_duckdb::cond_push(const COND *)
{
  DBUG_ENTER("ha_duckdb::cond_push");
  DBUG_RETURN(NULL);
}

int ha_duckdb::direct_delete_rows_init()
{
  DBUG_ENTER("ha_duckdb::direct_delete_rows_init");
  DBUG_RETURN(0);
}

int ha_duckdb::direct_delete_rows(ha_rows *delete_rows)
{
  DBUG_ENTER("ha_duckdb::direct_delete_rows");
  int ret= 0;
  THD *thd= ha_thd();
  LEX_STRING *source_query= thd_query_string(thd);
  if (myduck::mariadb_query_has_unsafe_quote_escape(
          thd, source_query->str, source_query->length))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
             "Unsafe MariaDB backslash quote escape in forwarded SQL",
             "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);

  /* Flush any pending batch rows so DuckDB sees consistent data */
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR, error_msg.c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* Execute the original DELETE statement in DuckDB */
  LEX_STRING *qs= thd_query_string(thd);
  std::string query(qs->str, qs->length);
  auto result= myduck::duckdb_query(thd, query, true);
  if (result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* DuckDB returns a single row with the count of affected rows */
  auto chunk= result->Fetch();
  if (chunk && chunk->size() > 0)
    *delete_rows= chunk->GetValue(0, 0).GetValue<int64_t>();
  else
    *delete_rows= 0;

  srv_duckdb_status.duckdb_rows_delete+= *delete_rows;

  DBUG_RETURN(0);
}

int ha_duckdb::direct_update_rows_init(List<Item> *update_fields
                                       __attribute__((unused)))
{
  DBUG_ENTER("ha_duckdb::direct_update_rows_init");
  DBUG_RETURN(0);
}

int ha_duckdb::direct_update_rows(ha_rows *update_rows, ha_rows *found_rows)
{
  DBUG_ENTER("ha_duckdb::direct_update_rows");
  int ret= 0;
  THD *thd= ha_thd();
  LEX_STRING *source_query= thd_query_string(thd);
  if (myduck::mariadb_query_has_unsafe_quote_escape(
          thd, source_query->str, source_query->length))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
             "Unsafe MariaDB backslash quote escape in forwarded SQL",
             "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);

  /* Flush any pending batch rows so DuckDB sees consistent data */
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR, error_msg.c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* Execute the original UPDATE statement in DuckDB */
  LEX_STRING *qs= thd_query_string(thd);
  std::string query(qs->str, qs->length);
  auto result= myduck::duckdb_query(thd, query, true);
  if (result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* DuckDB returns a single row with the count of affected rows */
  auto chunk= result->Fetch();
  ha_rows affected= 0;
  if (chunk && chunk->size() > 0)
    affected= chunk->GetValue(0, 0).GetValue<int64_t>();

  *update_rows= affected;
  *found_rows= affected;

  srv_duckdb_status.duckdb_rows_update+= affected;

  DBUG_RETURN(0);
}

/*
  The server calls start_stmt(), not external_lock(), for each statement
  under LOCK TABLES and for sub-statements of stored functions and triggers.
  Without registering here DuckDB would not take part in the transaction:
  its read-write mark would be dropped and a commit could lose the changes
  silently, see duckdb_transaction_invalid().
*/
int ha_duckdb::start_stmt(THD *thd, thr_lock_type lock_type)
{
  DBUG_ENTER("ha_duckdb::start_stmt");
  /* Same rejection as external_lock(): DuckDB has no row locks. */
  if (thd_sql_command(thd) == SQLCOM_SELECT &&
      (lock_type == TL_READ_WITH_SHARED_LOCKS || lock_type >= TL_FIRST_WRITE))
  {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "locking SELECT");
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  }
  /* DuckDB does not support XA transactions. Reject DML early. */
  if (myduck::reject_xa_if_active(thd))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  DBUG_RETURN(duckdb_register_trx(thd));
}

int ha_duckdb::external_lock(THD *thd, int lock_type)
{
  DBUG_ENTER("ha_duckdb::external_lock");
  if (lock_type != F_UNLCK)
  {
    /* DuckDB has no row locks: reject SELECT ... FOR UPDATE / LOCK IN SHARE MODE. */
    if (thd_sql_command(thd) == SQLCOM_SELECT &&
        (table->reginfo.lock_type == TL_READ_WITH_SHARED_LOCKS ||
         table->reginfo.lock_type >= TL_FIRST_WRITE))
    {
      my_error(ER_NOT_SUPPORTED_YET, MYF(0), "locking SELECT");
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
    }

    /* DuckDB does not support XA transactions. Reject DML early. */
    if (myduck::reject_xa_if_active(thd))
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);

    int ret= duckdb_register_trx(thd);
    if (ret)
      DBUG_RETURN(ret);
  }
  DBUG_RETURN(0);
}

uint ha_duckdb::lock_count(void) const { return 0; }

THR_LOCK_DATA **ha_duckdb::store_lock(THD *, THR_LOCK_DATA **to,
                                      enum thr_lock_type)
{
  return to;
}

ha_rows ha_duckdb::records_in_range(uint, const key_range *, const key_range *,
                                    page_range *)
{
  DBUG_ENTER("ha_duckdb::records_in_range");
  DBUG_RETURN(10);
}

/* ----- DDL operations ----- */

static std::string duckdb_string_literal(const char *str, size_t length)
{
  std::string out= "'";
  for (size_t i= 0; i < length; i++)
  {
    if (str[i] == '\'')
      out+= '\'';
    out+= str[i];
  }
  return out + "'";
}

/*
  SQL expression for lower(<str>). DuckDB keeps the case of names and compares
  them case-insensitively, so lowering both sides with its lower() makes the
  comparison independent of the case the user typed.
*/
static std::string duckdb_lower_literal(const std::string &str)
{
  return "lower(" + duckdb_string_literal(str.data(), str.size()) + ")";
}

static bool same_name(const std::string &a, const std::string &b)
{
  return strcasecmp(a.c_str(), b.c_str()) == 0;
}

static void report_add_foreign_key_unsupported()
{
  my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                  "ALTER TABLE ADD FOREIGN KEY operation not supported",
                  MYF(0));
}

/* Run a query returning one row of BIGINTs, report an error on failure. */
static bool duckdb_query_counts(THD *thd, const std::string &query,
                                std::vector<int64_t> *counts)
{
  auto *ctx= get_duckdb_context(thd);
  auto res= myduck::duckdb_query(ctx->get_connection(), query);
  if (res->HasError())
  {
    push_duckdb_query_error(res->GetError());
    return true;
  }
  auto chunk= res->Fetch();
  if (!chunk || !chunk->size())
  {
    my_printf_error(ER_GET_ERRMSG, "DuckDB: unexpected empty result of '%s'",
                    MYF(0), query.c_str());
    return true;
  }
  for (size_t i= 0; i < counts->size(); i++)
    (*counts)[i]= chunk->GetValue(i, 0).GetValue<int64_t>();
  return false;
}

/*
  Count the FOREIGN KEYs in which db.table is the child (as_child) or the
  referenced parent. A child listed in children_excluded, as a (db, name)
  pair, does not count: it is dropped earlier in the same DROP TABLE.
  @return true on error.
*/
static bool duckdb_fk_count(THD *thd, const std::string &db,
                            const std::string &table, bool as_child,
                            const std::vector<std::pair<std::string,
                                                        std::string>>
                                &children_excluded,
                            int64_t *count)
{
  std::string q= "SELECT count(*) FROM duckdb_constraints() WHERE "
                 "constraint_type='FOREIGN KEY' AND lower(schema_name)=" +
                 duckdb_lower_literal(db) + " AND " +
                 (as_child ? "lower(table_name)=" : "lower(referenced_table)=") +
                 duckdb_lower_literal(table);
  for (const auto &c : children_excluded)
    q+= " AND NOT (lower(schema_name)=" + duckdb_lower_literal(c.first) +
        " AND lower(table_name)=" + duckdb_lower_literal(c.second) + ")";
  std::vector<int64_t> counts(1);
  if (duckdb_query_counts(thd, q, &counts))
    return true;
  *count= counts[0];
  return false;
}

/* See the forward declaration above get_batch_state(). */
static bool table_in_foreign_key(THD *thd, TABLE *table, bool *in_fk)
{
  auto *ctx= get_duckdb_context(thd);
  const std::string db(table->s->db.str, table->s->db.length);
  const std::string name(table->s->table_name.str, table->s->table_name.length);
  std::string key= db + "." + name;
  for (auto &c : key)
    c= my_tolower(system_charset_info, c);

  auto &cache= ctx->fk_tables();
  auto it= cache.find(key);
  if (it != cache.end())
  {
    *in_fk= it->second;
    return false;
  }

  std::vector<int64_t> counts(1);
  if (duckdb_query_counts(
          thd,
          "SELECT count(*) FROM duckdb_constraints() WHERE "
          "constraint_type='FOREIGN KEY' AND lower(schema_name)=" +
              duckdb_lower_literal(db) + " AND (lower(table_name)=" +
              duckdb_lower_literal(name) + " OR lower(referenced_table)=" +
              duckdb_lower_literal(name) + ")",
          &counts))
    return true;
  *in_fk= counts[0] > 0;
  cache[key]= *in_fk;
  return false;
}

/**
  ALTER TABLE reaches create() for the shadow table of an ALGORITHM=COPY
  alter, where check_if_supported_inplace_alter() is not consulted.

  - Adding a FOREIGN KEY by ALTER is not supported.
  - ha_duckdb does not report existing foreign keys to the server, so a COPY
    alter would rebuild the table without them. Reject it, for a child and
    for a referenced parent (whose rebuild would fail on the dependency and
    leave the shadow table behind).

  @return true on error, the error is reported.
*/
static bool check_alter_foreign_keys(THD *thd,
                                     const HA_CREATE_INFO *create_info)
{
  if (thd->lex->sql_command == SQLCOM_CREATE_TABLE ||
      !create_info->alter_info)
    return false;

  List_iterator<Key> it(create_info->alter_info->key_list);
  Key *key;
  while ((key= it++))
  {
    if (key->type == Key::FOREIGN_KEY && !key->old)
    {
      report_add_foreign_key_unsupported();
      return true;
    }
  }

  TABLE_LIST *src= thd->lex->query_tables;
  DBUG_ASSERT(src && src->db.str && src->table_name.str);
  if (!src || !src->db.str || !src->table_name.str)
  {
    my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                    "DuckDB: cannot find the table being altered to check "
                    "it for FOREIGN KEYs",
                    MYF(0));
    return true;
  }

  std::vector<int64_t> counts(1);
  if (duckdb_query_counts(
          thd,
          "SELECT count(*) FROM duckdb_constraints() WHERE "
          "lower(schema_name)=" +
              duckdb_lower_literal(std::string(src->db.str, src->db.length)) +
              " AND lower(table_name)=" +
              duckdb_lower_literal(
                  std::string(src->table_name.str, src->table_name.length)) +
              " AND constraint_type='FOREIGN KEY'",
          &counts))
    return true;
  /*
    duckdb_constraints() lists an FK only under its child table, so a
    referenced parent is found through referenced_table.
  */
  std::vector<int64_t> parent_counts(1);
  if (duckdb_query_counts(
          thd,
          "SELECT count(*) FROM duckdb_constraints() WHERE "
          "lower(schema_name)=" +
              duckdb_lower_literal(std::string(src->db.str, src->db.length)) +
              " AND constraint_type='FOREIGN KEY' AND "
              "lower(referenced_table)=" +
              duckdb_lower_literal(
                  std::string(src->table_name.str, src->table_name.length)),
          &parent_counts))
    return true;
  if (counts[0] > 0 || parent_counts[0] > 0)
  {
    my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                    "DuckDB: ALTER TABLE of '%s' that takes part in a "
                    "FOREIGN KEY needs a table rebuild, which would drop "
                    "the constraint or fail on the dependency",
                    MYF(0), src->table_name.str);
    return true;
  }
  return false;
}

/**
  DuckDB accepts a FOREIGN KEY only if the referenced columns of the parent
  carry a PRIMARY KEY or UNIQUE constraint, but ha_duckdb creates tables
  without key constraints. So, before the child is created, add a PRIMARY KEY
  on the referenced columns of every parent that has no such constraint yet.

  All foreign keys are validated before the first parent is altered, so a
  statement rejected by these checks does not leave a key behind. Pending
  batched rows are flushed first, because the catalog queries and the ALTER
  must see the parent's current data (an ADD PRIMARY KEY checks it). A failure
  reported by DuckDB itself after the first ALTER can still leave one under
  autocommit=0, where the statement is not rolled back, unless the error
  invalidates the DuckDB transaction. @c err_type then receives the type of
  that error. Messages about the added keys are returned in @c notes, to be
  pushed by the caller.

  @return true on error, the error is reported.
*/
static bool ensure_fk_parent_keys(THD *thd, const HA_CREATE_INFO *create_info,
                                  const std::string &schema_name,
                                  const std::string &table_name,
                                  std::vector<std::string> *notes,
                                  duckdb::ExceptionType *err_type)
{
  if (!create_info->alter_info)
    return false;

  struct parent_key
  {
    std::string db, table, names_plain, names_quoted;
    std::vector<std::string> sorted_names;
  };
  std::vector<parent_key> to_add;

  auto *ctx= get_duckdb_context(thd);
  bool flushed= false;

  List_iterator<Key> it(create_info->alter_info->key_list);
  Key *key;
  while ((key= it++))
  {
    if (key->type != Key::FOREIGN_KEY || key->old)
      continue;
    auto *fk= static_cast<Foreign_key *>(key);
    /* mysql_prepare_create_table() always fills in the referenced columns. */
    DBUG_ASSERT(fk->ref_columns.elements);

    std::string ref_db= fk->ref_db.str
                            ? std::string(fk->ref_db.str, fk->ref_db.length)
                            : schema_name;
    std::string ref_table(fk->ref_table.str, fk->ref_table.length);

    if (!same_name(ref_db, schema_name))
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: FOREIGN KEY on '%s' references '%s.%s', which "
                      "is in another database; DuckDB does not support "
                      "foreign keys across schemas",
                      MYF(0), table_name.c_str(), ref_db.c_str(),
                      ref_table.c_str());
      return true;
    }

    if (same_name(ref_table, table_name))
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: self-referencing FOREIGN KEY on '%s' is not "
                      "supported",
                      MYF(0), table_name.c_str());
      return true;
    }

    std::string names_lower, names_plain, names_quoted;
    std::vector<std::string> sorted_names;
    List_iterator_fast<Key_part_spec> cit(fk->ref_columns);
    while (const Key_part_spec *part= cit++)
    {
      std::string col(part->field_name.str, part->field_name.length);
      std::string lower_col= col;
      std::transform(lower_col.begin(), lower_col.end(), lower_col.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      sorted_names.push_back(lower_col);
      if (!names_lower.empty())
      {
        names_lower+= ",";
        names_plain+= ",";
        names_quoted+= ",";
      }
      names_lower+= duckdb_lower_literal(col);
      names_plain+= col;
      names_quoted+= quote_duckdb_identifier(col);
    }
    std::sort(sorted_names.begin(), sorted_names.end());

    /* An earlier FK of this statement already asked for a key on the parent. */
    bool pending= false;
    for (const auto &p : to_add)
    {
      if (!same_name(p.db, ref_db) || !same_name(p.table, ref_table))
        continue;
      if (p.sorted_names != sorted_names)
      {
        my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                        "DuckDB: FOREIGN KEY on '%s' references (%s) of "
                        "'%s.%s', but another FOREIGN KEY of this statement "
                        "needs a different PRIMARY KEY there",
                        MYF(0), table_name.c_str(), names_plain.c_str(),
                        ref_db.c_str(), ref_table.c_str());
        return true;
      }
      pending= true;
    }
    if (pending)
      continue;

    if (!flushed)
    {
      std::string flush_error;
      if (ctx->flush_appenders(flush_error))
      {
        push_duckdb_query_error(flush_error);
        return true;
      }
      flushed= true;
    }

    const std::string where=
        " WHERE lower(schema_name)=" + duckdb_lower_literal(ref_db) +
        " AND lower(table_name)=" + duckdb_lower_literal(ref_table);
    const std::string constraints= "FROM duckdb_constraints()" + where;
    std::vector<int64_t> counts(3);
    if (duckdb_query_counts(
            thd,
            "SELECT (SELECT count(*) FROM duckdb_tables()" + where +
                "), (SELECT count(*) " + constraints +
                " AND constraint_type IN ('PRIMARY KEY','UNIQUE')"
                " AND list_sort(list_transform(constraint_column_names,"
                " x -> lower(x))) = list_sort([" + names_lower + "])),"
                " (SELECT count(*) " + constraints +
                " AND constraint_type='PRIMARY KEY')",
            &counts))
      return true;

    if (counts[0] == 0)
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: FOREIGN KEY on '%s' references '%s.%s', which "
                      "does not exist or is not a DuckDB table",
                      MYF(0), table_name.c_str(), ref_db.c_str(),
                      ref_table.c_str());
      return true;
    }
    if (counts[1] > 0)
      continue; /* the referenced columns already form a key */
    if (counts[2] > 0)
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: FOREIGN KEY on '%s' references (%s) of '%s.%s', "
                      "which are not its PRIMARY KEY columns",
                      MYF(0), table_name.c_str(), names_plain.c_str(),
                      ref_db.c_str(), ref_table.c_str());
      return true;
    }
    to_add.push_back(
        {ref_db, ref_table, names_plain, names_quoted, sorted_names});
  }

  for (const auto &p : to_add)
  {
    auto res= myduck::duckdb_query(
        ctx->get_connection(),
        "ALTER TABLE " + quote_duckdb_identifier(p.db) + "." +
            quote_duckdb_identifier(p.table) + " ADD PRIMARY KEY (" +
            p.names_quoted + ")");
    if (res->HasError())
    {
      *err_type= res->GetErrorType();
      push_duckdb_query_error("adding PRIMARY KEY (" + p.names_plain +
                              ") to '" + p.db + "." + p.table +
                              "' for the FOREIGN KEY on '" + table_name +
                              "': " + res->GetError());
      return true;
    }
    notes->push_back("DuckDB: added PRIMARY KEY (" + p.names_plain + ") to '" +
                     p.db + "." + p.table + "' in DuckDB, as required by the "
                     "FOREIGN KEY on '" + table_name + "'");
  }
  return false;
}

int ha_duckdb::create(const char *name, TABLE *form,
                      HA_CREATE_INFO *create_info)
{
  DBUG_ENTER("ha_duckdb::create");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  DatabaseTableNames dt(name);
  CreateTableConvertor convertor(thd, form, create_info, dt.db_name,
                                 dt.table_name);

  /* Before convertor.check(): an ADD FOREIGN KEY by ALTER is reported as
     such, not through the CREATE-time checks of the shadow table. */
  std::vector<std::string> fk_notes;
  if (check_alter_foreign_keys(thd, create_info) || convertor.check())
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);

  /*
    Under autocommit=0 the statement is not rolled back in DuckDB (see
    duckdb_rollback()), so a key added to a parent stays even when this
    statement fails, unless DuckDB's error invalidated the transaction.
    Tell the user, as the success path does.
  */
  auto report_leftover_keys= [&](duckdb::ExceptionType type)
  {
    /* After an error that invalidates the transaction the DuckDB transaction
       is rolled back, so the key is gone. */
    if (!(thd->variables.option_bits & OPTION_NOT_AUTOCOMMIT) ||
        duckdb::Exception::InvalidatesTransaction(type))
      return;
    for (const auto &note : fk_notes)
      push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN,
                          ER_UNKNOWN_ERROR,
                          "%s; the statement failed, but the key stays "
                          "because autocommit=0",
                          note.c_str());
  };

  duckdb::ExceptionType err_type= duckdb::ExceptionType::INVALID;
  if (ensure_fk_parent_keys(thd, create_info, dt.db_name, dt.table_name,
                            &fk_notes, &err_type))
  {
    report_leftover_keys(err_type);
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);
  }

  /* The FK lookups of the transaction, see table_in_foreign_key() */
  get_duckdb_context(thd)->fk_tables().clear();

  std::string query= convertor.translate();

  auto *ctx= get_duckdb_context(thd);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
  {
    push_duckdb_query_error(query_result->GetError());
    report_leftover_keys(query_result->GetErrorType());
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);
  }

  /*
    A lasting change to a table that the statement does not name, hence a
    Warning: a Note would be hidden by sql_notes=0.
  */
  for (const auto &note : fk_notes)
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                        "%s", note.c_str());

  /* The server does not know the constraint. SHOW CREATE TABLE and mysqldump
     need get_foreign_key_create_info(), information_schema and DROP FOREIGN
     KEY need get_foreign_key_list(); ha_duckdb has neither. */
  if (create_info->alter_info)
  {
    List_iterator<Key> it(create_info->alter_info->key_list);
    Key *key;
    while ((key= it++))
    {
      if (key->type == Key::FOREIGN_KEY && !key->old)
      {
        push_warning_printf(
            thd, Sql_condition::WARN_LEVEL_NOTE, ER_UNKNOWN_ERROR,
            "DuckDB: the FOREIGN KEYs of '%s' are enforced by DuckDB, but "
            "SHOW CREATE TABLE, information_schema and mysqldump do not "
            "show them",
            dt.table_name.c_str());
        break;
      }
    }
  }

  DBUG_RETURN(0);
}

/*
  Whether DuckDB has any FOREIGN KEY at all: without one the check of a
  multi-table DROP TABLE below has nothing to find. Looked up once per
  statement (query_id), not once per listed table. A failed lookup counts as
  "yes", so that the check runs and reports it.
*/
static bool any_foreign_key(THD *thd)
{
  static thread_local struct
  {
    THD *thd= nullptr;
    query_id_t query_id= 0;
    bool any= true;
  } cached;

  if (cached.thd == thd && cached.query_id == thd->query_id)
    return cached.any;

  bool any= true;
  auto *ctx= get_duckdb_context(thd);
  auto res= myduck::duckdb_query(
      ctx->get_connection(),
      "SELECT count(*) FROM duckdb_constraints() WHERE "
      "constraint_type='FOREIGN KEY'");
  if (!res->HasError())
  {
    auto chunk= res->Fetch();
    if (chunk && chunk->size())
      any= chunk->GetValue(0, 0).GetValue<int64_t>() > 0;
  }
  cached= {thd, thd->query_id, any};
  return any;
}

/*
  The server deletes the .frm of each table whose drop succeeded, and a
  failing drop in a multi-table DROP TABLE rolls the statement back in
  DuckDB only. A parent listed before its child would therefore leave an
  orphan table in DuckDB. So the whole list is checked before the first
  DuckDB table is dropped, and every DuckDB table of such a statement is
  refused alike. The verdict is the same on every call of the statement, so
  it is computed once (per query_id) and reported on each call.

  @return true if the statement is refused, the error is reported.
*/
static bool check_multi_drop(THD *thd)
{
  static thread_local struct
  {
    THD *thd= nullptr;
    query_id_t query_id= 0;
    int verdict= 0; /* 0 fine, 1 refused, 2 lookup failed (reported once) */
    std::string refused;
  } cached;

  if (cached.thd != thd || cached.query_id != thd->query_id)
  {
    cached= {thd, thd->query_id, 0, ""};
    if (any_foreign_key(thd))
    {
      std::vector<std::pair<std::string, std::string>> before;
      for (TABLE_LIST *t= thd->lex->query_tables; t && !cached.verdict;
           t= t->next_global)
      {
        if (!t->db.str || !t->table_name.str)
          continue;
        /*
          A TEMPORARY table of that name is dropped instead of the real one.
          The server drops it as soon as it reaches it, so it cannot be found
          by name any more at a later call. Only a real table has a metadata
          lock ticket in the list, taken before the first drop (sql_table.cc,
          mysql_rm_table_no_locks()). Under LOCK TABLES it is the ticket of
          the table lock, which is upgraded to exclusive only when the table
          is reached, so the lock type is not tested.
        */
        if (!t->mdl_request.ticket)
          continue;
        std::string tdb(t->db.str, t->db.length);
        std::string tn(t->table_name.str, t->table_name.length);
        int64_t fk_count= 0;
        /* Children of this table that are not dropped before it. */
        if (duckdb_fk_count(thd, tdb, tn, false, before, &fk_count))
          cached.verdict= 2;
        else if (fk_count > 0)
        {
          cached.verdict= 1;
          cached.refused= tn;
        }
        else
          before.emplace_back(tdb, tn);
      }
    }
    if (cached.verdict == 2)
      return true;
  }

  if (cached.verdict == 1)
    my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                    "DuckDB: cannot drop '%s': it is referenced by a "
                    "FOREIGN KEY of a table not dropped before it",
                    MYF(0), cached.refused.c_str());
  return cached.verdict != 0;
}

int ha_duckdb::delete_table(const char *name)
{
  DBUG_ENTER("ha_duckdb::delete_table");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  DatabaseTableNames dt(name);
  /* The FK lookups of the transaction, see table_in_foreign_key() */
  get_duckdb_context(thd)->fk_tables().clear();

  if (thd->lex->sql_command == SQLCOM_DROP_TABLE &&
      !thd->lex->tmp_table() && thd->lex->query_tables &&
      thd->lex->query_tables->next_global && check_multi_drop(thd))
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);

  std::string query= "DROP TABLE IF EXISTS " +
                     quote_duckdb_identifier(dt.db_name) + "." +
                     quote_duckdb_identifier(dt.table_name);

  auto *ctx= get_duckdb_context(thd);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result == nullptr)
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  if (query_result->HasError())
  {
    /*
      DROP DATABASE drops the tables in the order the server visits them, and
      DuckDB refuses to drop a parent before its child. Leave such a table to
      the drop of duckdb_drop_database(), which runs after the children are
      gone and reports a failure to the client. Any other error is a real one.
      Every CatalogException is deferred, not only the parent-before-child
      one: the later drop reports what still fails. The AUTO_INCREMENT
      sequence of such a table goes with it there.

      DuckDB raises that refusal as a CatalogException. Under its default
      transaction invalidation policy a CATALOG error leaves the transaction
      usable, so the later drops can still run in it. Most other error
      classes invalidate it, so they are reported, not deferred.
    */
    if (thd->lex->sql_command == SQLCOM_DROP_DB &&
        query_result->GetErrorType() == duckdb::ExceptionType::CATALOG)
    {
      DBUG_PRINT("info", ("deferring DROP TABLE of %s.%s to DROP DATABASE: %s",
                          dt.db_name.c_str(), dt.table_name.c_str(),
                          query_result->GetError().c_str()));
      if (deferred_drops.thd != thd || deferred_drops.query_id != thd->query_id)
        deferred_drops= {thd, thd->query_id, {}};
      deferred_drops.tables.emplace_back(dt.db_name, dt.table_name);
      DBUG_RETURN(0);
    }
    push_duckdb_query_error(query_result->GetError());
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

  /* The AUTO_INCREMENT sequence goes after the table, see the helper. */
  std::string seq_query= drop_sequence_query(dt.db_name, dt.table_name);
  auto seq_result= myduck::duckdb_query(ctx->get_connection(), seq_query);

  if (seq_result == nullptr)
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  if (seq_result->HasError())
  {
    push_duckdb_query_error(seq_result->GetError());
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

  DBUG_RETURN(0);
}

/*
  The last rename that failed in rename_table(), per thread. It is valid for
  the statement that made it only: the pair is matched on query_id, so a
  stale entry (ALTER ... RENAME TO has no undo) never skips a later rename.
*/
static thread_local struct RefusedRename
{
  THD *thd= nullptr;
  query_id_t query_id= 0;
  std::string from, to;
} refused_rename;

int ha_duckdb::rename_table(const char *from, const char *to)
{
  DBUG_ENTER("ha_duckdb::rename_table");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  /*
    When a rename of RENAME TABLE or CREATE OR REPLACE fails, the server
    renames the tables it already handled back (the DDL log undo), the failed
    one included, although
    nothing was renamed in DuckDB for it. Skip that undo call, or its failure
    replaces the real error. The pair is only valid for the statement that
    recorded it (query_id): ALTER ... RENAME TO has no undo and leaves it.
  */
  if (refused_rename.thd == thd && refused_rename.query_id == thd->query_id &&
      refused_rename.from == to && refused_rename.to == from)
  {
    refused_rename= {};
    DBUG_RETURN(0);
  }
  refused_rename= {};

  /* Every failure below leaves DuckDB unchanged: record it for the undo. */
  auto fail= [&]() {
    refused_rename= {thd, thd->query_id, from, to};
    return HA_DUCKDB_RENAME_ERROR;
  };

  DatabaseTableNames old_t(from);
  DatabaseTableNames new_t(to);
  get_duckdb_context(thd)->fk_tables().clear();

  auto convertor= std::make_unique<RenameTableConvertor>(
      old_t.db_name, old_t.table_name, new_t.db_name, new_t.table_name);

  if (convertor->check())
    DBUG_RETURN(fail());

  /*
    DuckDB renames an FK child without complaint, but its parent keeps a
    constraint that names the old child, and every later DML on the parent
    fails. A referenced parent it refuses itself, but with an error that
    aborts its transaction and hides the refusal behind the undo's error.
    Refuse both before calling DuckDB.
  */
  {
    int64_t as_child= 0, as_parent= 0;
    if (duckdb_fk_count(thd, old_t.db_name, old_t.table_name, true, {},
                        &as_child) ||
        duckdb_fk_count(thd, old_t.db_name, old_t.table_name, false, {},
                        &as_parent))
      DBUG_RETURN(fail());
    if (as_child > 0 || as_parent > 0)
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: cannot rename '%s': it %s a FOREIGN KEY",
                      MYF(0), old_t.table_name.c_str(),
                      as_child > 0 ? "is the child of" : "is referenced by");
      DBUG_RETURN(fail());
    }
  }

  std::string query= convertor->translate();

  auto *ctx= get_duckdb_context(thd);
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    push_duckdb_query_error(error_msg);
    DBUG_RETURN(fail());
  }

  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
  {
    push_duckdb_query_error(query_result->GetError());
    DBUG_RETURN(fail());
  }

  DBUG_RETURN(0);
}

int ha_duckdb::truncate()
{
  DBUG_ENTER("ha_duckdb::truncate");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  std::string schema_name(table->s->db.str, table->s->db.length);
  std::string table_name(table->s->table_name.str,
                         table->s->table_name.length);

  std::ostringstream query;
  query << "USE " << quote_duckdb_identifier(schema_name) << ";";
  query << "TRUNCATE TABLE " << quote_duckdb_identifier(table_name) << ";";

  auto *ctx= get_duckdb_context(thd);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query.str());

  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_TRUNCATE_TABLE_ERROR, query_result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_TRUNCATE_TABLE_ERROR);
  }

  DBUG_RETURN(0);
}

/* ----- ALTER TABLE (inplace) ----- */

static inline bool database_changed(const char *old_schema,
                                    const char *new_schema)
{
  return strcasecmp(old_schema, new_schema) != 0;
}

bool ha_duckdb::can_switch_engines()
{
  DBUG_ENTER("ha_duckdb::can_switch_engines");
  THD *thd= ha_thd();

  if (duckdb_register_trx(thd))
    DBUG_RETURN(false);

  std::string schema(table->s->db.str, table->s->db.length);
  std::string name(table->s->table_name.str, table->s->table_name.length);
  const std::string schema_cond=
      " lower(schema_name)=" + duckdb_lower_literal(schema);

  /* A child, or a parent that another table references. */
  std::vector<int64_t> counts(1);
  if (duckdb_query_counts(
          thd,
          "SELECT count(*) FROM duckdb_constraints() WHERE "
          "constraint_type='FOREIGN KEY' AND" + schema_cond +
              " AND (lower(table_name)=" + duckdb_lower_literal(name) +
              " OR lower(referenced_table)=" + duckdb_lower_literal(name) + ")",
          &counts))
    DBUG_RETURN(false);
  if (counts[0] > 0)
  {
    /* The first error stays the statement's status, so this one is shown. */
    my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                    "DuckDB: cannot change the engine of '%s': it is the "
                    "child or the referenced parent of a FOREIGN KEY",
                    MYF(0), name.c_str());
    DBUG_RETURN(false);
  }
  DBUG_RETURN(true);
}

enum_alter_inplace_result
ha_duckdb::check_if_supported_inplace_alter(TABLE *altered_table,
                                            Alter_inplace_info *ha_alter_info)
{
  DBUG_ENTER("ha_duckdb::check_if_supported_inplace_alter");

  if (database_changed(table->s->db.str, altered_table->s->db.str))
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  if (ha_alter_info->alter_info->flags & ALTER_COLUMN_ORDER)
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  if (ha_alter_info->error_if_not_empty)
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  /* Reject ALTER on tables without PK when require_primary_key is ON */
  if (myduck::require_primary_key && table->s->primary_key == MAX_KEY)
  {
    my_error(ER_REQUIRES_PRIMARY_KEY, MYF(0));
    DBUG_RETURN(HA_ALTER_ERROR);
  }

  if (ha_alter_info->alter_info->flags & ALTER_ADD_FOREIGN_KEY)
  {
    report_add_foreign_key_unsupported();
    DBUG_RETURN(HA_ALTER_ERROR);
  }

  /*
    A rename together with an in-place change would run the change in DuckDB
    and only then hit the refusal in rename_table(), leaving the .frm and
    DuckDB out of step after the statement rollback. Refuse it up front.
  */
  if (ha_alter_info->alter_info->flags & ALTER_RENAME)
  {
    int64_t as_child= 0, as_parent= 0;
    std::string db(table->s->db.str, table->s->db.length);
    std::string name(table->s->table_name.str, table->s->table_name.length);
    THD *thd= ha_thd();
    if (duckdb_register_trx(thd) ||
        duckdb_fk_count(thd, db, name, true, {}, &as_child) ||
        duckdb_fk_count(thd, db, name, false, {}, &as_parent))
      DBUG_RETURN(HA_ALTER_ERROR);
    if (as_child > 0 || as_parent > 0)
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: cannot rename '%s': it takes part in a "
                      "FOREIGN KEY",
                      MYF(0), name.c_str());
      DBUG_RETURN(HA_ALTER_ERROR);
    }
  }

  DBUG_RETURN(HA_ALTER_INPLACE_NO_LOCK);
}

bool ha_duckdb::commit_inplace_alter_table(TABLE *altered_table,
                                           Alter_inplace_info *ha_alter_info,
                                           bool commit)
{
  DBUG_ENTER("ha_duckdb::commit_inplace_alter_table");

  if (!commit)
    DBUG_RETURN(false);

  THD *thd= ha_thd();
  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(true);

  ulonglong handler_flags= ha_alter_info->handler_flags;
  ulonglong sql_flags= ha_alter_info->alter_info->flags;

  using DDL_convertor= std::unique_ptr<AlterTableConvertor>;
  using DDL_convertors= std::vector<DDL_convertor>;
  DDL_convertor convertor;
  DDL_convertors convertors;

  std::string schema_name(table->s->db.str, table->s->db.length);
  std::string table_name(table->s->table_name.str,
                         table->s->table_name.length);

  if (handler_flags & ALTER_ADD_COLUMN)
  {
    convertor= std::make_unique<AddColumnConvertor>(
        schema_name, table_name, altered_table, ha_alter_info->alter_info);
    convertors.push_back(std::move(convertor));
  }

  if (handler_flags & ALTER_DROP_COLUMN)
  {
    convertor= std::make_unique<DropColumnConvertor>(
        schema_name, table_name, table, altered_table,
        ha_alter_info->alter_info);
    convertors.push_back(std::move(convertor));
  }

  if ((sql_flags & ALTER_CHANGE_COLUMN) || (handler_flags & ALTER_COLUMN_NAME))
  {
    convertor= std::make_unique<ChangeColumnConvertor>(
        schema_name, table_name, altered_table, ha_alter_info->alter_info);
    convertors.push_back(std::move(convertor));
  }

  if (sql_flags & ALTER_CHANGE_COLUMN_DEFAULT)
  {
    convertor= std::make_unique<ChangeColumnDefaultConvertor>(
        schema_name, table_name, table, altered_table);
    convertors.push_back(std::move(convertor));
  }

  /*
    When adding a primary key, set NOT NULL on the corresponding columns
    in DuckDB (DuckDB doesn't have indexes, but needs the constraint).
  */
  if (sql_flags & ALTER_ADD_INDEX)
  {
    convertor= std::make_unique<ChangeColumnForPrimaryKeyConvertor>(
        schema_name, table_name, altered_table);
    convertors.push_back(std::move(convertor));
  }

  if (convertors.empty())
    DBUG_RETURN(false);

  std::vector<std::string> statements;
  for (auto &conv : convertors)
  {
    if (!conv || conv->check())
      DBUG_RETURN(true);

    std::string sql= conv->translate();
    if (!sql.empty())
      statements.push_back(std::move(sql));
  }

  if (statements.empty())
    DBUG_RETURN(false);

  /* A single MariaDB ALTER TABLE can produce multiple DuckDB statements.
     Execute the generated operations atomically on a dedicated connection. */
  auto con= myduck::DuckdbManager::CreateConnection();
  auto query_result= myduck::duckdb_query(*con, "BEGIN");
  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
             query_result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(true);
  }

  for (const auto &sql : statements)
  {
    query_result= myduck::duckdb_query(*con, sql);
    if (query_result->HasError())
    {
      std::string error= query_result->GetError();
      myduck::duckdb_query(*con, "ROLLBACK");
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
      DBUG_RETURN(true);
    }
  }

  query_result= myduck::duckdb_query(*con, "COMMIT");
  if (query_result->HasError())
  {
    std::string error= query_result->GetError();
    if (con->HasActiveTransaction())
      myduck::duckdb_query(*con, "ROLLBACK");
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
    DBUG_RETURN(true);
  }

  DBUG_RETURN(false);
}

/* ----- Plugin declaration ----- */

my_bool allow_run_in_duckdb= FALSE;

/* ---- global variables (no DuckDB push) ---- */

static MYSQL_SYSVAR_BOOL(allow_run_in_duckdb, allow_run_in_duckdb,
                         PLUGIN_VAR_RQCMDARG,
                         "Allow execution of run_in_duckdb() function "
                         "(requires SUPER privilege)",
                         NULL, NULL, FALSE);

static MYSQL_SYSVAR_BOOL(copy_ddl_in_batch, copy_ddl_in_batch,
                         PLUGIN_VAR_RQCMDARG,
                         "Use batch insert to speed up copy ddl", NULL, NULL,
                         TRUE);

static MYSQL_SYSVAR_BOOL(dml_in_batch, dml_in_batch, PLUGIN_VAR_RQCMDARG,
                         "Use batch to speed up INSERT/UPDATE/DELETE", NULL,
                         NULL, TRUE);

static MYSQL_SYSVAR_BOOL(update_modified_column_only,
                         update_modified_column_only, PLUGIN_VAR_RQCMDARG,
                         "Whether to only update modified columns", NULL, NULL,
                         TRUE);

static MYSQL_SYSVAR_ULONGLONG(autoinc_cache_size, autoinc_cache_size,
                              PLUGIN_VAR_RQCMDARG,
                              "Number of AUTO_INCREMENT ids reserved from the "
                              "backing DuckDB sequence per query",
                              NULL, NULL, 1000, 1, 1048576, 0);

/* ---- Global proxy variables (pushed into DuckDB) ---- */

static MYSQL_SYSVAR_ULONGLONG(memory_limit, myduck::global_memory_limit,
                              PLUGIN_VAR_RQCMDARG,
                              "DuckDB memory limit in bytes (0 = default)",
                              NULL, myduck::update_memory_limit_cb, 0, 0,
                              ULONGLONG_MAX, 0);

static MYSQL_SYSVAR_STR(temp_directory, myduck::global_duckdb_temp_directory,
                        PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                        "Directory for DuckDB temporary files", NULL, NULL,
                        NULL);

static MYSQL_SYSVAR_ULONGLONG(max_temp_directory_size,
                              myduck::global_max_temp_directory_size,
                              PLUGIN_VAR_RQCMDARG,
                              "Max disk space for DuckDB temp directory "
                              "(0 = 90%% of available)",
                              NULL, myduck::update_max_temp_directory_size_cb,
                              0, 0, ULONGLONG_MAX, 1024);

static MYSQL_SYSVAR_ULONGLONG(max_threads, myduck::global_max_threads,
                              PLUGIN_VAR_RQCMDARG,
                              "DuckDB max threads (0 = default)", NULL,
                              myduck::update_threads_cb, 0, 0, 1048576, 0);

static MYSQL_SYSVAR_BOOL(use_direct_io, myduck::global_use_dio,
                         PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                         "Use Direct I/O for DuckDB data files", NULL, NULL,
                         FALSE);

static MYSQL_SYSVAR_BOOL(scheduler_process_partial,
                         myduck::global_scheduler_process_partial,
                         PLUGIN_VAR_RQCMDARG,
                         "Partially process tasks before rescheduling", NULL,
                         myduck::update_scheduler_process_partial_cb, TRUE);

static MYSQL_SYSVAR_ULONGLONG(checkpoint_threshold,
                              myduck::checkpoint_threshold,
                              PLUGIN_VAR_RQCMDARG,
                              "DuckDB WAL checkpoint threshold in bytes", NULL,
                              myduck::update_checkpoint_threshold_cb,
                              268435456, 0, ULONGLONG_MAX, 1024);

static MYSQL_SYSVAR_BOOL(use_double_for_decimal,
                         myduck::use_double_for_decimal, PLUGIN_VAR_RQCMDARG,
                         "Use DOUBLE for DECIMAL precision > 38", NULL, NULL,
                         TRUE);

static MYSQL_SYSVAR_BOOL(require_primary_key, myduck::require_primary_key,
                         PLUGIN_VAR_RQCMDARG,
                         "Require primary key for DuckDB tables", NULL, NULL,
                         TRUE);

static MYSQL_SYSVAR_ULONGLONG(appender_allocator_flush_threshold,
                              myduck::appender_allocator_flush_threshold,
                              PLUGIN_VAR_RQCMDARG,
                              "Flush appender allocator when batch memory "
                              "reaches this threshold",
                              NULL, myduck::update_appender_flush_threshold_cb,
                              67108864, 0, ULONGLONG_MAX, 1024);

static MYSQL_SYSVAR_SET(log_options, myduck::duckdb_log_options,
                        PLUGIN_VAR_RQCMDARG, "DuckDB operation types to log",
                        NULL, NULL, 0, &myduck::log_options_typelib);

/* ---- Session variables (propagated per-connection) ---- */

static MYSQL_THDVAR_ULONGLONG(merge_join_threshold, PLUGIN_VAR_RQCMDARG,
                              "Row count threshold to prefer merge join", NULL,
                              NULL, 4611686018427387904ULL, 0,
                              4611686018427387904ULL, 0);

static MYSQL_THDVAR_BOOL(force_no_collation, PLUGIN_VAR_RQCMDARG,
                         "Disable collation pushdown, use binary comparison",
                         NULL, NULL, FALSE);

static MYSQL_THDVAR_ENUM(explain_output, PLUGIN_VAR_RQCMDARG,
                         "DuckDB EXPLAIN output format", NULL, NULL,
                         myduck::EXPLAIN_PHYSICAL_ONLY,
                         &myduck::explain_output_typelib);

static MYSQL_THDVAR_SET(disabled_optimizers, PLUGIN_VAR_RQCMDARG,
                        "Disable specific DuckDB optimizer rules", NULL, NULL,
                        0, &myduck::disabled_optimizers_typelib);

static MYSQL_THDVAR_BOOL(cross_engine_ryow, PLUGIN_VAR_RQCMDARG,
                         "In cross-engine joins, read own uncommitted writes "
                         "from non-DuckDB tables via a direct handler scan in "
                         "the parent transaction (disables predicate pushdown "
                         "and index access path for those tables)",
                         NULL, NULL, FALSE);

/* ---- THDVAR accessor functions (used from duckdb_context.cc) ---- */

namespace myduck
{

ulonglong get_thd_merge_join_threshold(THD *thd)
{
  return THDVAR(thd, merge_join_threshold);
}

my_bool get_thd_force_no_collation(THD *thd)
{
  return THDVAR(thd, force_no_collation);
}

ulong get_thd_explain_output(THD *thd) { return THDVAR(thd, explain_output); }

ulonglong get_thd_disabled_optimizers(THD *thd)
{
  return THDVAR(thd, disabled_optimizers);
}

my_bool get_thd_cross_engine_ryow(THD *thd)
{
  return THDVAR(thd, cross_engine_ryow);
}

} // namespace myduck

static struct st_mysql_sys_var *duckdb_system_variables[]= {
    MYSQL_SYSVAR(allow_run_in_duckdb),
    MYSQL_SYSVAR(copy_ddl_in_batch), MYSQL_SYSVAR(dml_in_batch),
    MYSQL_SYSVAR(update_modified_column_only),
    MYSQL_SYSVAR(autoinc_cache_size),
    /* Global proxy */
    MYSQL_SYSVAR(memory_limit), MYSQL_SYSVAR(temp_directory),
    MYSQL_SYSVAR(max_temp_directory_size), MYSQL_SYSVAR(max_threads),
    MYSQL_SYSVAR(use_direct_io), MYSQL_SYSVAR(scheduler_process_partial),
    MYSQL_SYSVAR(checkpoint_threshold), MYSQL_SYSVAR(use_double_for_decimal),
    MYSQL_SYSVAR(require_primary_key),
    MYSQL_SYSVAR(appender_allocator_flush_threshold),
    MYSQL_SYSVAR(log_options),
    /* Session proxy */
    MYSQL_SYSVAR(merge_join_threshold), MYSQL_SYSVAR(force_no_collation),
    MYSQL_SYSVAR(explain_output), MYSQL_SYSVAR(disabled_optimizers),
    MYSQL_SYSVAR(cross_engine_ryow), NULL};

static int show_duckdb_version(MYSQL_THD, struct st_mysql_show_var *var,
                               void *, system_status_var *, enum_var_type)
{
  var->type= SHOW_CHAR;
  var->value= const_cast<char *>(duckdb::DuckDB::LibraryVersion());
  return 0;
}

static struct st_mysql_show_var duckdb_status_variables[]= {
    {"Duckdb_version", (char *) show_duckdb_version, SHOW_SIMPLE_FUNC},
    {"Duckdb_rows_insert", (char *) &srv_duckdb_status.duckdb_rows_insert,
     SHOW_LONGLONG},
    {"Duckdb_rows_update", (char *) &srv_duckdb_status.duckdb_rows_update,
     SHOW_LONGLONG},
    {"Duckdb_rows_delete", (char *) &srv_duckdb_status.duckdb_rows_delete,
     SHOW_LONGLONG},
    {"Duckdb_rows_insert_in_batch",
     (char *) &srv_duckdb_status.duckdb_rows_insert_in_batch, SHOW_LONGLONG},
    {"Duckdb_rows_update_in_batch",
     (char *) &srv_duckdb_status.duckdb_rows_update_in_batch, SHOW_LONGLONG},
    {"Duckdb_rows_delete_in_batch",
     (char *) &srv_duckdb_status.duckdb_rows_delete_in_batch, SHOW_LONGLONG},
    {"Duckdb_commit", (char *) &srv_duckdb_status.duckdb_commit,
     SHOW_LONGLONG},
    {"Duckdb_rollback", (char *) &srv_duckdb_status.duckdb_rollback,
     SHOW_LONGLONG},
    {NullS, NullS, SHOW_LONG}};

static struct st_mysql_storage_engine duckdb_storage_engine= {
    MYSQL_HANDLERTON_INTERFACE_VERSION};

extern Plugin_function plugin_descriptor_function_run_in_duckdb;

maria_declare_plugin(duckdb)
{
    MYSQL_STORAGE_ENGINE_PLUGIN,
    &duckdb_storage_engine,
    "DUCKDB",
    "drrtuy,lfedorov",
    "DuckDB storage engine",
    PLUGIN_LICENSE_GPL,
    duckdb_init_func,              /* Plugin Init */
    duckdb_deinit_func,            /* Plugin Deinit */
    0x0100,                        /* version number (1.0) */
    duckdb_status_variables,       /* status variables */
    duckdb_system_variables,       /* system variables */
    "1.0",                         /* string version */
    MariaDB_PLUGIN_MATURITY_GAMMA  /* maturity */
},
{
    MariaDB_FUNCTION_PLUGIN,
    &plugin_descriptor_function_run_in_duckdb,
    "RUN_IN_DUCKDB",
    "drrtuy,lfedorov",
    "Execute a SQL query in DuckDB and return the result as a string",
    PLUGIN_LICENSE_GPL,
    NULL,                          /* Plugin Init */
    NULL,                          /* Plugin Deinit */
    0x0100,                        /* version number (1.0) */
    NULL,                          /* status variables */
    NULL,                          /* system variables */
    "1.0",                         /* string version */
    MariaDB_PLUGIN_MATURITY_GAMMA  /* maturity */
}
maria_declare_plugin_end;
