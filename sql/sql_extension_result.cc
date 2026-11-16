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
  The SQL extension result service (include/mysql/service_sql_extension_result.h):
  the result sets and OK packets that an extension plugin's execute() sends,
  whole or streamed. The statement they belong to is run by
  sql_extension.cc; what the two share is in sql_extension_internal.h.
*/

#include "mariadb.h"
#include "sql_priv.h"
#include "sql_class.h"
#include "sql_type_json.h"                      // Type_handler_json_common
#include "my_decimal.h"
#include <json_lib.h>
#include "sql_extension_internal.h"
#include <mysql/plugin_sql_extension.h>

using namespace sql_extension_internal;

namespace {

/**
  Parse a decimal integer cell. Leading and trailing spaces are not
  accepted: the plugin produced the text.
*/
bool parse_integer_cell(const sql_extension_cell &cell, bool is_unsigned,
                        longlong *value)
{
  const char *p= cell.str, *end= cell.str + cell.length;
  bool negative= false;
  if (p < end && *p == '-' && !is_unsigned)
  {
    negative= true;
    p++;
  }
  if (p == end)
    return true;
  ulonglong limit= is_unsigned ? ULONGLONG_MAX :
                   negative ? ulonglong(LONGLONG_MAX) + 1 : LONGLONG_MAX;
  ulonglong n= 0;
  for (; p < end; p++)
  {
    if (*p < '0' || *p > '9')
      return true;
    uint digit= uint(*p - '0');
    if (n > (limit - digit) / 10)
      return true;
    n= n * 10 + digit;
  }
  *value= negative ? longlong(0 - n) : longlong(n);
  return false;
}


/** State shared by the cells of one result set */
struct Parse_context
{
  THD *thd;
  json_engine_t je;
  bool je_ready= false;               // je.stack set up, on the first use

  explicit Parse_context(THD *thd_arg) : thd(thd_arg) {}
};


/** A cell parsed according to the type of its column */
struct Cell_value
{
  longlong integer;
  double real;
  my_decimal decimal;
  MYSQL_TIME time;
  uint fraction_digits;               // of TIME and DATETIME cells
};


/**
  The type of a column, once check_column() has checked it (for
  sql_extension_send_result_set() and for the columns of a streamed
  result set): as an enum, so that -Wswitch checks the switches on it
*/
typedef enum sql_extension_column_type Column_type;

inline Column_type column_type(const sql_extension_column &col)
{
  DBUG_ASSERT(col.type >= SQL_EXTENSION_COLUMN_STRING &&
              col.type <= SQL_EXTENSION_COLUMN_JSON);
  return static_cast<Column_type>(col.type);
}


/** Cells of STRING, BINARY and JSON columns are sent as given */
bool is_text_column(Column_type type)
{
  return type == SQL_EXTENSION_COLUMN_STRING ||
         type == SQL_EXTENSION_COLUMN_BINARY ||
         type == SQL_EXTENSION_COLUMN_JSON;
}


CHARSET_INFO *column_charset(Column_type type)
{
  switch (type) {
  case SQL_EXTENSION_COLUMN_STRING: return &my_charset_utf8mb4_general_ci;
  case SQL_EXTENSION_COLUMN_BINARY: return &my_charset_bin;
  case SQL_EXTENSION_COLUMN_JSON:   return &my_charset_utf8mb4_bin;
  case SQL_EXTENSION_COLUMN_INTEGER:
  case SQL_EXTENSION_COLUMN_UNSIGNED:
  case SQL_EXTENSION_COLUMN_DOUBLE:
  case SQL_EXTENSION_COLUMN_DECIMAL:
  case SQL_EXTENSION_COLUMN_DATE:
  case SQL_EXTENSION_COLUMN_TIME:
  case SQL_EXTENSION_COLUMN_DATETIME:
    break;
  }
  return &my_charset_numeric;
}

/**
  Parse a cell in the format of its column's type (service_sql_extension_result.h).

  @return true if the text is not a valid value of that type
*/
bool parse_cell(Parse_context *ctx, Column_type type,
                const sql_extension_cell &cell, Cell_value *value)
{
  const char *end= cell.str + cell.length;
  MYSQL_TIME_STATUS status;
  my_time_status_init(&status);
  value->fraction_digits= 0;

  switch (type) {
  case SQL_EXTENSION_COLUMN_STRING:
    /* Sent as utf8mb4: ill-formed text would reach the client as '?' */
    return Well_formed_prefix(&my_charset_utf8mb4_general_ci, cell.str,
                              cell.length).length() != cell.length;
  case SQL_EXTENSION_COLUMN_BINARY:
    return false;
  case SQL_EXTENSION_COLUMN_INTEGER:
  case SQL_EXTENSION_COLUMN_UNSIGNED:
    return parse_integer_cell(cell, type == SQL_EXTENSION_COLUMN_UNSIGNED,
                              &value->integer);
  case SQL_EXTENSION_COLUMN_DOUBLE:
  {
    char *stop= const_cast<char *>(end);
    int error;
    if (!cell.length)
      return true;
    value->real= my_strtod(cell.str, &stop, &error);
    return error || stop != end;
  }
  case SQL_EXTENSION_COLUMN_DECIMAL:
  {
    const char *stop;
    /* Mask 0: report the outcome, raise nothing */
    return !cell.length ||
           str2my_decimal(0, cell.str, cell.length, &my_charset_latin1,
                          &value->decimal, &stop) != E_DEC_OK ||
           stop != end;
  }
  case SQL_EXTENSION_COLUMN_DATE:
  case SQL_EXTENSION_COLUMN_DATETIME:
    if (str_to_datetime_or_date(cell.str, cell.length, &value->time, 0,
                                &status) || status.warnings)
      return true;
    value->fraction_digits= status.precision;
    return value->time.time_type !=
           (type == SQL_EXTENSION_COLUMN_DATE ? MYSQL_TIMESTAMP_DATE
                                              : MYSQL_TIMESTAMP_DATETIME);
  case SQL_EXTENSION_COLUMN_TIME:
    if (str_to_datetime_or_date_or_time(cell.str, cell.length, &value->time,
                                        0, &status, TIME_MAX_HOUR,
                                        TIME_MAX_HOUR) || status.warnings)
      return true;
    value->fraction_digits= status.precision;
    return value->time.time_type != MYSQL_TIMESTAMP_TIME;
  case SQL_EXTENSION_COLUMN_JSON:
    if (!ctx->je_ready)
    {
      if (mem_root_dynamic_array_init(ctx->thd->mem_root, PSI_INSTRUMENT_MEM,
                                      &ctx->je.stack, sizeof(int), NULL,
                                      JSON_DEPTH_DEFAULT, JSON_DEPTH_INC,
                                      MYF(0)))
        return true;
      ctx->je_ready= true;
    }
    /* As item_jsonfunc.cc sets it: the engine polls the volatile state */
    ctx->je.killed_ptr= const_cast<uint32_t *>(
      reinterpret_cast<volatile uint32_t *>(&ctx->thd->killed));
    DBUG_EXECUTE_IF("sql_extension_json_killed",
                    ctx->thd->set_killed(KILL_QUERY););
    return !json_valid(cell.str, cell.length, &my_charset_utf8mb4_bin,
                       &ctx->je);
  }
  return true;
}


/** Indexed by enum sql_extension_column_type, for error messages */
const char *const column_type_names[]=
{
  "utf8mb4 string", "binary string", "integer", "unsigned integer", "double",
  "decimal", "date", "time", "datetime", "JSON document"
};
static_assert(array_elements(column_type_names) ==
              SQL_EXTENSION_COLUMN_JSON + 1, "a name for every column type");


/** What the cells of a column require of its metadata */
struct Column_extent : public Sql_alloc
{
  /* The longest cell: characters for STRING and JSON, bytes for others */
  size_t max_cell_length= 0;
  uint int_digits= 1;                 // DECIMAL: digits before the point
  /* DECIMAL: the scale; TIME and DATETIME: the fractional seconds */
  uint decimals= 0;
  bool nullable= false;
};


/**
  The metadata of one result set column, with the type handler
  make_column_item() chose for it.
*/
class Item_extension_column : public Item_empty_string
{
  const Type_handler *m_handler;
public:
  Item_extension_column(THD *thd, const char *name, uint length,
                        CHARSET_INFO *cs, const Type_handler *handler)
    : Item_empty_string(thd, name, length, cs), m_handler(handler)
  { DBUG_ASSERT(handler); }
  const Type_handler *type_handler() const override { return m_handler; }
  void make_send_field(THD *thd, Send_field *field) override
  { init_make_send_field(field, type_handler()); }
protected:
  Item *shallow_copy(THD *thd) const override
  { return get_item_copy<Item_extension_column>(thd, this); }
};


Item *make_column_item(THD *thd, const sql_extension_column &col,
                       const Column_extent &extent)
{
  /*
    Display width of strings in characters, as for a VARCHAR(n); at least
    1, as for ''. Item_empty_string multiplies it by the charset's bytes
    per character, 4 for utf8mb4, hence the bound.
  */
  uint length= uint(MY_MIN(MY_MAX(extent.max_cell_length, 1), UINT_MAX32 / 4));
  uint frac= extent.decimals;
  const Type_handler *handler= NULL;
  Column_type type= column_type(col);
  CHARSET_INFO *cs= column_charset(type);
  uint max_length= 0;
  bool is_unsigned= false;

  switch (type) {
  case SQL_EXTENSION_COLUMN_STRING:
  case SQL_EXTENSION_COLUMN_BINARY:
    /* VARCHAR, or a BLOB type for long strings, as for any string */
    handler= Type_handler::string_type_handler(length * cs->mbmaxlen);
    break;
  case SQL_EXTENSION_COLUMN_JSON:
    handler= Type_handler_json_common::json_type_handler(length *
                                                         cs->mbmaxlen);
    break;
  case SQL_EXTENSION_COLUMN_UNSIGNED:
    is_unsigned= true;
    /* fall through */
  case SQL_EXTENSION_COLUMN_INTEGER:
    handler= is_unsigned
             ? static_cast<const Type_handler *>(&type_handler_ulonglong)
             : &type_handler_slonglong;
    max_length= MY_INT64_NUM_DECIMAL_DIGITS;
    frac= 0;
    break;
  case SQL_EXTENSION_COLUMN_DOUBLE:
    handler= &type_handler_double;
    max_length= MAX_DOUBLE_STR_LENGTH;
    frac= NOT_FIXED_DEC;
    break;
  case SQL_EXTENSION_COLUMN_DECIMAL:
    handler= &type_handler_newdecimal;
    max_length= my_decimal_precision_to_length_no_truncation(
                  decimal_digits_t(extent.int_digits + frac),
                  decimal_digits_t(frac), false);
    break;
  case SQL_EXTENSION_COLUMN_DATE:
    handler= &type_handler_newdate;
    break;
  case SQL_EXTENSION_COLUMN_TIME:
    handler= &type_handler_time2;
    break;
  case SQL_EXTENSION_COLUMN_DATETIME:
    handler= &type_handler_datetime2;
    break;
  }

  /* The Item copies the name onto the memory root */
  Item_extension_column *item= new (thd->mem_root)
    Item_extension_column(thd, col.name, length, cs, handler);
  if (!item)
    return NULL;
  switch (type) {
  case SQL_EXTENSION_COLUMN_STRING:
  case SQL_EXTENSION_COLUMN_BINARY:
  case SQL_EXTENSION_COLUMN_JSON:
    break;
  case SQL_EXTENSION_COLUMN_DATE:
    item->fix_attributes_date();
    break;
  case SQL_EXTENSION_COLUMN_TIME:
    item->fix_attributes_time(decimal_digits_t(frac));
    break;
  case SQL_EXTENSION_COLUMN_DATETIME:
    item->fix_attributes_datetime(decimal_digits_t(frac));
    break;
  case SQL_EXTENSION_COLUMN_INTEGER:
  case SQL_EXTENSION_COLUMN_UNSIGNED:
  case SQL_EXTENSION_COLUMN_DOUBLE:
  case SQL_EXTENSION_COLUMN_DECIMAL:
    item->max_length= max_length;
    item->decimals= decimal_digits_t(frac);
    item->unsigned_flag= is_unsigned;
    break;
  }
  item->set_maybe_null(extent.nullable);
  return item;
}


/**
  Send the metadata of a result set. Always in full: a client that caches
  the metadata of a prepared statement (MARIADB_CLIENT_CACHE_METADATA)
  keeps it only from one result set to the next, so after an OK it cannot
  read a result set whose metadata was skipped as unchanged. Stored
  procedures send theirs in full for the same reason.
*/
bool send_metadata(THD *thd, size_t ncols, const sql_extension_column *cols,
                   const Column_extent *extent)
{
  List<Item> fields;
  for (size_t c= 0; c < ncols; c++)
  {
    Item *item= make_column_item(thd, cols[c], extent[c]);
    if (!item || fields.push_back(item, thd->mem_root))
      return true;
  }
  return thd->protocol->send_result_set_metadata(&fields,
                                                 Protocol::SEND_NUM_ROWS |
                                                 Protocol::SEND_EOF |
                                                 Protocol::SEND_FORCE_COLUMN_INFO);
}


/**
  Send one non-NULL cell, parsed by parse_cell() into value. Strings and
  JSON documents are sent as given.
*/
bool store_value(Protocol *protocol, Column_type type,
                 const sql_extension_cell &cell, Cell_value &value,
                 const Column_extent &extent)
{
  switch (type) {
  case SQL_EXTENSION_COLUMN_INTEGER:
  case SQL_EXTENSION_COLUMN_UNSIGNED:
    return protocol->store_longlong(value.integer,
                                    type == SQL_EXTENSION_COLUMN_UNSIGNED);
  case SQL_EXTENSION_COLUMN_DOUBLE:
    return protocol->store_double(value.real, NOT_FIXED_DEC);
  case SQL_EXTENSION_COLUMN_DECIMAL:
  {
    /* Every value with the column's scale, as for a DECIMAL column */
    StringBuffer<DECIMAL_MAX_STR_LENGTH> str;
    my_decimal rounded;
    value.decimal.to_string_round(&str, decimal_digits_t(extent.decimals),
                                  &rounded);
    return protocol->store(str.ptr(), str.length(), &my_charset_numeric);
  }
  case SQL_EXTENSION_COLUMN_DATE:
    return protocol->store_date(&value.time);
  case SQL_EXTENSION_COLUMN_TIME:
    return protocol->store_time(&value.time, int(extent.decimals));
  case SQL_EXTENSION_COLUMN_DATETIME:
    return protocol->store_datetime(&value.time, int(extent.decimals));
  case SQL_EXTENSION_COLUMN_STRING:
  case SQL_EXTENSION_COLUMN_BINARY:
  case SQL_EXTENSION_COLUMN_JSON:
    break;
  }
  return protocol->store(cell.str, cell.length, column_charset(type));
}


/**
  Send one non-NULL cell, already checked by parse_cell(): other cells
  than strings and JSON documents are parsed again for their value.
*/
bool store_cell(Parse_context *ctx, Protocol *protocol, Column_type type,
                const sql_extension_cell &cell, const Column_extent &extent)
{
  Cell_value value;
  if (!is_text_column(type))
  {
    /* Checked already by the caller: the same text parses the same way */
    bool bad= parse_cell(ctx, type, cell, &value);
    DBUG_ASSERT(!bad);
    if (bad)
    {
      my_error(ER_INTERNAL_ERROR, MYF(0),
               "an SQL extension result cell no longer parses");
      return true;
    }
  }
  return store_value(protocol, type, cell, value, extent);
}


} // namespace


/* Declared in sql_extension_internal.h, held by Result_sequence */
namespace sql_extension_internal {

/**
  The open streamed result set of a statement: its columns, the metadata
  declared for them, and the rows sent so far
*/
struct Result_stream : public Sql_alloc
{
  size_t ncols;
  sql_extension_column *cols;          // names on the memory root
  Column_extent *extent;               // declared, not taken from the cells
  ulonglong rows= 0;
  Parse_context ctx;

  Result_stream(THD *thd, size_t ncols_arg, sql_extension_column *cols_arg,
                Column_extent *extent_arg)
    : ncols(ncols_arg), cols(cols_arg), extent(extent_arg), ctx(thd) {}
};

} // namespace sql_extension_internal


namespace {


/** The longest STRING, BINARY or JSON value a column may declare */
const ulonglong max_declared_length= UINT_MAX32 / 4;


/**
  Check the name and type of column c (counted from 0) of a result set.
  Returns true with ER_SQL_EXTENSION_INVALID_RESULT raised.
*/
bool check_column(size_t c, const char *name, int type)
{
  if (!name)
    return invalid_result("column %llu has no name", ulonglong(c + 1));
  if (type < SQL_EXTENSION_COLUMN_STRING || type > SQL_EXTENSION_COLUMN_JSON)
    return invalid_result("column %-.64sQ has the unknown type %d", name,
                          type);
  return false;
}


/**
  Parse a non-NULL cell of a column (row counts from 1). Returns true with
  an error raised: ER_SQL_EXTENSION_INVALID_RESULT if the cell is not a
  valid value of its type, but not when the server ran out of memory (the
  error is set) or the statement was killed meanwhile, which is not the
  plugin's fault.
*/
bool parse_valid_cell(THD *thd, Parse_context *ctx, Column_type type,
                      const sql_extension_cell &cell, ulonglong row,
                      const char *name, Cell_value *value)
{
  if (!parse_cell(ctx, type, cell, value))
    return false;
  if (thd->is_error() || thd->send_kill_message())
    return true;
  return invalid_result("cell %llu of column %-.64sQ is not a valid %s", row,
                        name, column_type_names[type]);
}


/** Write the row stored in the protocol, and count it as sent */
bool write_row(THD *thd, Protocol *protocol)
{
  if (protocol->write())
    return true;
  /* Rows_sent of the slow log, ROWS_SENT of the performance schema */
  thd->inc_sent_row_count(1);
  return false;
}


/**
  Check a column definition of a streamed result set and set the extent
  it declares. Returns true with ER_SQL_EXTENSION_INVALID_RESULT raised.
*/
bool declared_extent(size_t c, const sql_extension_column_def &def,
                     Column_extent *extent)
{
  if (check_column(c, def.name, def.type))
    return true;
  extent->nullable= def.nullable != 0;
  switch (static_cast<Column_type>(def.type)) {
  case SQL_EXTENSION_COLUMN_STRING:
  case SQL_EXTENSION_COLUMN_BINARY:
  case SQL_EXTENSION_COLUMN_JSON:
    if (def.length > max_declared_length)
      return invalid_result("column %-.64sQ is declared longer than %llu",
                            def.name, max_declared_length);
    extent->max_cell_length= size_t(def.length);
    break;
  case SQL_EXTENSION_COLUMN_DECIMAL:
    if (!def.precision || def.precision > DECIMAL_MAX_PRECISION ||
        def.scale > DECIMAL_MAX_SCALE || def.scale > def.precision)
    {
      return invalid_result("decimal column %-.64sQ is declared with %u "
                            "digits, %u after the point: at most %u, and %u "
                            "after the point", def.name, def.precision,
                            def.scale, uint(DECIMAL_MAX_PRECISION),
                            uint(DECIMAL_MAX_SCALE));
    }
    extent->int_digits= def.precision - def.scale;
    extent->decimals= def.scale;
    break;
  case SQL_EXTENSION_COLUMN_TIME:
  case SQL_EXTENSION_COLUMN_DATETIME:
    if (def.scale > TIME_SECOND_PART_DIGITS)
    {
      return invalid_result("column %-.64sQ is declared with %u fractional "
                            "digits: at most %u", def.name, def.scale,
                            uint(TIME_SECOND_PART_DIGITS));
    }
    extent->decimals= def.scale;
    break;
  case SQL_EXTENSION_COLUMN_INTEGER:
  case SQL_EXTENSION_COLUMN_UNSIGNED:
  case SQL_EXTENSION_COLUMN_DOUBLE:
  case SQL_EXTENSION_COLUMN_DATE:
    break;
  }
  return false;
}


/**
  Check that a parsed cell fits the declared extent of its column (row
  counts from 1). Returns true with ER_SQL_EXTENSION_INVALID_RESULT raised.
*/
bool check_fits(const Result_stream &s, size_t c, ulonglong row,
                const sql_extension_cell &cell, const Cell_value &value)
{
  const Column_type type= column_type(s.cols[c]);
  const Column_extent &e= s.extent[c];
  const char *name= s.cols[c].name;
  switch (type) {
  case SQL_EXTENSION_COLUMN_STRING:
  case SQL_EXTENSION_COLUMN_JSON:
  case SQL_EXTENSION_COLUMN_BINARY:
  {
    size_t length= type == SQL_EXTENSION_COLUMN_BINARY ? cell.length :
                   column_charset(type)->numchars(cell.str,
                                                  cell.str + cell.length);
    if (length <= e.max_cell_length)
      return false;
    return invalid_result("cell %llu of column %-.64sQ is longer than the "
                          "%llu declared", row, name,
                          ulonglong(e.max_cell_length));
  }
  case SQL_EXTENSION_COLUMN_DECIMAL:
  {
    /*
      Leading zeros do not count, nor do trailing ones after the scale:
      the cell is sent rounded to the scale, which must not change it
    */
    my_decimal rounded;
    if (uint(my_decimal_intg(&value.decimal)) <= e.int_digits &&
        (uint(value.decimal.frac) <= e.decimals ||
         (!value.decimal.round_to(&rounded, int(e.decimals), TRUNCATE, 0) &&
          !my_decimal_cmp(&rounded, &value.decimal))))
      return false;
    return invalid_result("cell %llu of column %-.64sQ does not fit "
                          "DECIMAL(%u,%u)", row, name,
                          e.int_digits + e.decimals, e.decimals);
  }
  case SQL_EXTENSION_COLUMN_TIME:
  case SQL_EXTENSION_COLUMN_DATETIME:
    if (value.fraction_digits <= e.decimals)
      return false;
    return invalid_result("cell %llu of column %-.64sQ has more than the %u "
                          "fractional digits declared", row, name,
                          e.decimals);
  case SQL_EXTENSION_COLUMN_INTEGER:
  case SQL_EXTENSION_COLUMN_UNSIGNED:
  case SQL_EXTENSION_COLUMN_DOUBLE:
  case SQL_EXTENSION_COLUMN_DATE:
    break;
  }
  return false;
}

} // namespace


int sql_extension_send_result_set(MYSQL_THD thd, size_t ncols,
                                  const struct sql_extension_column *cols,
                                  size_t nrows,
                                  const struct sql_extension_cell *cells)
{
  if (check_service_call(thd, "sql_extension_send_result_set", true))
    return 1;
  if (!ncols || !cols)
    return invalid_result("a result set needs columns");
  if (nrows && !cells)
    return invalid_result("rows were given without cells");

  /* Check everything before sending anything */
  for (size_t c= 0; c < ncols; c++)
    if (check_column(c, cols[c].name, cols[c].type))
      return 1;
  /* On the statement's memory root */
  Column_extent *extent= new (thd->mem_root) Column_extent[ncols];
  if (!extent)
    return 1;
  Parse_context ctx(thd);
  for (size_t r= 0; r < nrows; r++)
    for (size_t c= 0; c < ncols; c++)
    {
      const sql_extension_cell &cell= cells[r * ncols + c];
      const Column_type type= column_type(cols[c]);
      Column_extent &e= extent[c];
      if (!cell.str)
      {
        e.nullable= true;
        continue;
      }
      Cell_value value;
      if (parse_valid_cell(thd, &ctx, type, cell, ulonglong(r + 1),
                           cols[c].name, &value))
        return 1;
      set_if_bigger(e.max_cell_length, is_text_column(type) ?
                    column_charset(type)->
                      numchars(cell.str, cell.str + cell.length) :
                    cell.length);
      if (type == SQL_EXTENSION_COLUMN_DECIMAL)
      {
        set_if_bigger(e.int_digits, uint(my_decimal_intg(&value.decimal)));
        set_if_bigger(e.decimals, uint(value.decimal.frac));
      }
      else
        set_if_bigger(e.decimals, value.fraction_digits);
    }
  for (size_t c= 0; c < ncols; c++)
    if (column_type(cols[c]) == SQL_EXTENSION_COLUMN_DECIMAL &&
        (extent[c].decimals > DECIMAL_MAX_SCALE ||
         extent[c].int_digits + extent[c].decimals > DECIMAL_MAX_PRECISION))
    {
      return invalid_result("decimal column %-.64sQ needs more than %u "
                            "digits or more than %u after the point",
                            cols[c].name, uint(DECIMAL_MAX_PRECISION),
                            uint(DECIMAL_MAX_SCALE));
    }

  if (send_metadata(thd, ncols, cols, extent))
    return 1;
  Protocol *protocol= thd->protocol;
  for (size_t r= 0; r < nrows; r++)
  {
    protocol->prepare_for_resend();
    for (size_t c= 0; c < ncols; c++)
    {
      const sql_extension_cell &cell= cells[r * ncols + c];
      if (cell.str ? store_cell(&ctx, protocol, column_type(cols[c]), cell,
                                extent[c])
                   : protocol->store_null())
        return 1;
    }
    if (write_row(thd, protocol))
      return 1;
  }
  my_eof(thd);
  running.results->hold(thd);
  return 0;
}


int sql_extension_send_ok(MYSQL_THD thd, unsigned long long affected_rows,
                          const char *message)
{
  if (check_service_call(thd, "sql_extension_send_ok", true))
    return 1;
  if (message)
  {
    /* Refused rather than cut, or sent as '?' */
    static_assert(MYSQL_ERRMSG_SIZE == 512, "the error message says 511");
    size_t length= strlen(message);
    if (length >= MYSQL_ERRMSG_SIZE)
      return invalid_result("an OK message longer than 511 bytes");
    if (Well_formed_prefix(&my_charset_utf8mb4_general_ci, message,
                           length).length() != length)
      return invalid_result("an OK message that is not well-formed utf8mb4");
  }
  my_ok(thd, ulonglong(affected_rows), 0, message);
  running.results->hold(thd);
  return 0;
}


int sql_extension_result_begin(MYSQL_THD thd, size_t ncols,
                               const struct sql_extension_column_def *defs)
{
  if (check_service_call(thd, "sql_extension_result_begin", true))
    return 1;
  if (!ncols || !defs)
    return invalid_result("a result set needs columns");
  /* On the statement's memory root, as the stream outlives this call */
  Column_extent *extent= new (thd->mem_root) Column_extent[ncols];
  auto *cols= reinterpret_cast<sql_extension_column *>(
    thd->alloc(ncols * sizeof(sql_extension_column)));
  if (!extent || !cols)
    return 1;
  for (size_t c= 0; c < ncols; c++)
  {
    if (declared_extent(c, defs[c], &extent[c]))
      return 1;
    if (!(cols[c].name= thd->strdup(defs[c].name)))
      return 1;
    cols[c].type= defs[c].type;
  }
  auto *stream= new (thd->mem_root) Result_stream(thd, ncols, cols, extent);
  if (!stream || send_metadata(thd, ncols, cols, extent))
    return 1;
  running.results->open_stream(stream);
  return 0;
}


int sql_extension_result_rows(MYSQL_THD thd, size_t nrows,
                              const struct sql_extension_cell *cells)
{
  if (check_service_call(thd, "sql_extension_result_rows", false))
    return 1;
  /* An error, of an earlier batch say, ends the result set */
  if (thd->is_error())
    return 1;
  Result_stream *s= running.results->stream();
  if (!s)
    return invalid_result("rows were given while no result set is open");
  if (nrows && !cells)
    return invalid_result("rows were given without cells");

  Protocol *protocol= thd->protocol;
  for (size_t r= 0; r < nrows; r++)
  {
    /*
      Killed (KILL, max_statement_time): the kill error ends it. A kill
      with no error of its own does not, unless an error is already set.
      Defensive: the one such kill, LIMIT ROWS EXAMINED, is cleared when
      the SELECT that set it ends (handle_select()), before a later batch.
    */
    if (thd->check_killed(true) &&
        (thd->send_kill_message() || thd->is_error()))
      return 1;
    const ulonglong row= s->rows + r + 1;
    /*
      Checked and stored cell by cell: a row with a cell that is refused is
      never written, and the error takes the place of the end of rows
    */
    protocol->prepare_for_resend();
    for (size_t c= 0; c < s->ncols; c++)
    {
      const sql_extension_cell &cell= cells[r * s->ncols + c];
      const Column_type type= column_type(s->cols[c]);
      if (!cell.str)
      {
        if (!s->extent[c].nullable)
        {
          return invalid_result("cell %llu of column %-.64sQ is NULL, which "
                                "the column does not allow", row,
                                s->cols[c].name);
        }
        if (protocol->store_null())
          return 1;
        continue;
      }
      Cell_value value;
      if (parse_valid_cell(thd, &s->ctx, type, cell, row, s->cols[c].name,
                           &value) ||
          check_fits(*s, c, row, cell, value) ||
          store_value(protocol, type, cell, value, s->extent[c]))
        return 1;
    }
    if (write_row(thd, protocol))
      return 1;
  }
  s->rows+= nrows;
  return 0;
}


int sql_extension_result_end(MYSQL_THD thd)
{
  if (check_service_call(thd, "sql_extension_result_end", false))
    return 1;
  if (thd->is_error())
    return 1;
  if (!running.results->stream())
    return invalid_result("a result set was ended while none is open");
  running.results->close_stream();
  my_eof(thd);
  running.results->hold(thd);
  return 0;
}


unsigned int sql_extension_client_flags(MYSQL_THD thd)
{
  if (check_service_call(thd, "sql_extension_client_flags", false))
    return 0;
  return client_flags(thd);
}
