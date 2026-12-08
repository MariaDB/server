#define MYSQL_SERVER
#include "mariadb.h"
#include "sql_class.h"
#include "sql_lex.h"
#include "sql_type_json.h"

Type_handler_json type_handler_json;
Type_collection_json_plugin type_collection_json;

const Type_collection *Type_handler_json::type_collection() const
{
  return &type_collection_json;
}


bool Type_handler_json::Column_definition_set_attributes(
    THD *thd,
    Column_definition *def,
    const Lex_field_type_st &attr,
    column_definition_type_t type) const
{
  if (Type_handler_long_blob::Column_definition_set_attributes(thd, def, attr, type))
    return true;
  def->charset= &my_charset_utf8mb4_bin;
  return false;
}


Field *Type_handler_json::make_table_field(MEM_ROOT *root,
                                           const LEX_CSTRING *name,
                                           const Record_addr &addr,
                                           const Type_all_attributes &attr,
                                           TABLE_SHARE *share) const
{
  return new (root) Field_json(addr.ptr(), addr.null_ptr(), addr.null_bit(),
                               Field::NONE, name, share);
}

Field *Type_handler_json::make_table_field_from_def(
    TABLE_SHARE *share, MEM_ROOT *root, const LEX_CSTRING *name,
    const Record_addr &rec, const Bit_addr &bit,
    const Column_definition_attributes *attr, uint32 flags) const
{
  return new (root) Field_json(rec.ptr(), rec.null_ptr(), rec.null_bit(),
                               attr->unireg_check, name, share);
}

Field *Type_handler_json::make_conversion_table_field(
    MEM_ROOT *root, TABLE *table, uint metadata, const Field *target) const
{
  /* A JSON field uses 4 bytes for length as json file is a long blob*/
  uint pack_length= metadata & 0x00ff;
  if (pack_length != 4)
    return NULL;

  return new (root) Field_json(NULL, (uchar *) "", 1, Field::NONE,
                               &empty_clex_str, table->s);
}

const Type_handler *Type_handler_json::type_handler_for_comparison() const
{
  return &type_handler_json;
}

const Type_handler *
Type_handler_json::type_handler_for_tmp_table(const Item *item,
                                             const Tmp_field_param *param) const
{
  return &type_handler_json;
}

bool Type_handler_json::Item_hybrid_func_fix_attributes(
    THD *thd, const LEX_CSTRING &func_name,
    Type_handler_hybrid_field_type *handler, Type_all_attributes *func,
    Item **items, uint nitems) const
{
  /*
    JSON results have the same fixed collation as Field_json, regardless of
    the arguments' collations.
  */
  func->collation.set(&my_charset_utf8mb4_bin, DERIVATION_IMPLICIT);
  if (func->agg_item_set_converter(func->collation, func_name, items, nitems,
                                   MY_COLL_ALLOW_CONV, 1))
    return true;

  func->fix_char_length(func->find_max_char_length(items, nitems));
  func->unsigned_flag= false;
  func->decimals= func->max_length ? NOT_FIXED_DEC : 0;
  handler->set_handler(&type_handler_json);
  return false;
}

Item *
Type_handler_json::create_typecast_item(THD *thd, Item *item,
                                        const Type_cast_attributes &attr) const
{
  // Match the fixed character set and collation of Field_json.
  return new (thd->mem_root) Item_json_typecast(thd, item, &my_charset_utf8mb4_bin);
}

Item *Type_handler_json::make_constructor_item(THD *thd,
                                               List<Item> *args) const
{
  if (!args || args->elements != 1)
    return nullptr;
  Item_args tmp(thd, *args);
  return new (thd->mem_root) Item_json_typecast(
      thd, tmp.arguments()[0], &my_charset_utf8mb4_bin);
}
/********************Type collection json *******************/

const Type_handler *
Type_collection_json_plugin::aggregate_for_comparison(const Type_handler *a,
                                               const Type_handler *b) const
{
  if (a->type_collection() == this)
    swap_variables(const Type_handler *, a, b);
  if (a->is_scalar_type() || a == &type_handler_null)
    return b;
  return NULL;
}

const Type_handler *
Type_collection_json_plugin::aggregate_for_result(const Type_handler *a,
                                           const Type_handler *b) const
{
  return aggregate_for_comparison(a, b);
}

const Type_handler *
Type_collection_json_plugin::aggregate_for_min_max(const Type_handler *a,
                                            const Type_handler *b) const
{
  return aggregate_for_comparison(a, b);
}

const Type_handler *
Type_collection_json_plugin::aggregate_for_num_op(const Type_handler *a,
                                           const Type_handler *b) const
{
  return NULL;
}

bool Type_handler_json::
       Item_func_round_fix_length_and_dec(Item_func_round *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_func_int_val_fix_length_and_dec(Item_func_int_val *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_func_abs_fix_length_and_dec(Item_func_abs *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_func_neg_fix_length_and_dec(Item_func_neg *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_sum_sum_fix_length_and_dec(Item_sum_sum *item) const
{
  LEX_CSTRING name= {STRING_WITH_LEN("sum")};
  return Item_func_or_sum_illegal_param(name);
}

bool Type_handler_json::
       Item_sum_avg_fix_length_and_dec(Item_sum_avg *item) const
{
  LEX_CSTRING name= {STRING_WITH_LEN("avg")};
  return Item_func_or_sum_illegal_param(name);
}

bool Type_handler_json::
       Item_sum_variance_fix_length_and_dec(Item_sum_variance *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_func_signed_fix_length_and_dec(Item_func_signed *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_func_unsigned_fix_length_and_dec(Item_func_unsigned *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_double_typecast_fix_length_and_dec(Item_double_typecast *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_float_typecast_fix_length_and_dec(Item_float_typecast *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_decimal_typecast_fix_length_and_dec(Item_decimal_typecast *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_time_typecast_fix_length_and_dec(Item_time_typecast *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_date_typecast_fix_length_and_dec(Item_date_typecast *item) const
{
  return Item_func_or_sum_illegal_param(item);
}

bool Type_handler_json::
       Item_datetime_typecast_fix_length_and_dec(Item_datetime_typecast *item)
                                              const
{
  return Item_func_or_sum_illegal_param(item);
}

/********************** Field_json *************************/

void Field_json::sql_type(String &res) const
{
  res.set_ascii(STRING_WITH_LEN("json"));
}

int Field_json::report_wrong_value(const ErrConv &val)
{
  THD *thd= get_thd();
  my_error(ER_TRUNCATED_WRONG_VALUE_FOR_FIELD, MYF(0),
           "json", val.ptr(), table ? table->s->db.str : nullptr,
           table ? table->s->table_name.str : nullptr, field_name.str,
           static_cast<ulong>(thd->get_stmt_da()->current_row_for_warning()));
  reset();
  return 1;
}

int Field_json::store(const char *from, size_t length, CHARSET_INFO *cs)
{
  if (get_thd()->count_cuted_fields != CHECK_FIELD_IGNORE)
  {
    THD *thd= get_thd();
    json_engine_t je;
    int stack_buf[JSON_DEPTH_LIMIT];
    mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                                &je.stack, sizeof(int), stack_buf,
                                JSON_DEPTH_LIMIT, JSON_DEPTH_INC, MYF(0));
    je.killed_ptr= (const uint32_t *) &thd->killed;

    if (!json_valid(from, length, cs, &je))
    {
      return report_wrong_value(ErrConvString(from, length, cs));
    }
  }

  return Field_blob::store(from, length, cs);
}

enum_conv_type Field_json::rpl_conv_type_from(const Conv_source &source,
                                              const Relay_log_info *rli,
                                              const Conv_param &param) const
{
  if (source.type_handler() == &type_handler_long_blob)
    return rpl_conv_type_from_same_data_type(source.metadata(), rli, param);

  return Field_blob::rpl_conv_type_from(source, rli, param);
}

/***************************************************/

class Item_json_typecast_func_handler : public Item_handled_func::Handler_str
{
public:
  const Type_handler *
  return_type_handler(const Item_handled_func *item) const override
  {
    return &type_handler_json;
  }

  const Type_handler *
  type_handler_for_create_select(const Item_handled_func *item) const override
  {
    return &type_handler_json;
  }

  bool fix_length_and_dec(Item_handled_func *item) const override
  {
    return false;
  }
  String *val_str(Item_handled_func *item, String *to) const override
  {
    DBUG_ASSERT(dynamic_cast<const Item_json_typecast *>(item));
    return static_cast<Item_json_typecast *>(item)->val_str_generic(to);
  }
};

static Item_json_typecast_func_handler item_json_typecast_func_handler;

bool Item_json_typecast::fix_length_and_dec(THD *thd)
{
  set_maybe_null();
  Item_char_typecast::fix_length_and_dec_str();
  set_func_handler(&item_json_typecast_func_handler);
  return false;
}

String *Item_json_typecast::val_str(String *to)
{
  String *res= Item_char_typecast::val_str(to);
  if (!res)
    return nullptr;

  THD *thd= current_thd;
  json_engine_t je;
  int stack_buf[JSON_DEPTH_LIMIT];
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), stack_buf,
                              JSON_DEPTH_LIMIT, JSON_DEPTH_INC, MYF(0));
  je.killed_ptr= (const uint32_t *) &thd->killed;
  if (!json_valid(res->ptr(), res->length(), res->charset(), &je))
  {
    ErrConvString err(res->ptr(), res->length(), res->charset());
    push_warning_printf(
        thd, Sql_condition::WARN_LEVEL_WARN, ER_TRUNCATED_WRONG_VALUE,
        ER_THD(thd, ER_TRUNCATED_WRONG_VALUE), "JSON", err.ptr());
    null_value= true;
    return nullptr;
  }
  return res;
}

void Item_json_typecast::print(String *str, enum_query_type query_type)
{
  str->append(STRING_WITH_LEN("cast("));
  args[0]->print(str, query_type);
  str->append(STRING_WITH_LEN(" as json"));
  str->append(')');
}
