/* Copyright (c) 2016, 2026, MariaDB plc.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA */


#include "mariadb.h"
#include "mysqld.h"
#include "sql_priv.h"
#include "sql_class.h"
#include "item.h"
#include "sql_parse.h" // For check_stack_overrun
#include "json_schema_helper.h"
#include "opt_range.h"          // RANGE_OPT_PARAM, SEL_ARG, SEL_TREE, GEOM_FLAG
#include "index/hlindex.h"      // hlindex (TABLE::hli)
#include "index/json.h"         // JSON_INDEX_KEY_MAX_LEN

static bool get_current_value(json_engine_t *, const uchar *&, size_t &);
static int check_overlaps(json_engine_t *, json_engine_t *, bool, MEM_ROOT*, json_engine_t *temp_je, MEM_ROOT_DYNAMIC_ARRAY *stack);
static int json_find_overlap_with_object(json_engine_t *,
                                         json_engine_t *, bool, MEM_ROOT*,
                                         json_engine_t *temp_je,
                                         MEM_ROOT_DYNAMIC_ARRAY *stack);
static bool handle_nested_value(json_engine_t *je);

#ifndef DBUG_OFF
int dbug_json_check_min_stack_requirement()
{
  my_error(ER_STACK_OVERRUN_NEED_MORE, MYF(ME_FATAL),
           my_thread_stack_size, my_thread_stack_size, STACK_MIN_SIZE);
  return 1;
}
#endif

extern void pause_execution(THD *thd, double timeout);

/*
  Allocating memory and *also* using it (reading and
  writing from it) because some build instructions cause
  compiler to optimize out stack_used_up. Since alloca()
  here depends on stack_used_up, it doesnt get executed
  correctly and causes json_debug_nonembedded to fail
  ( --error ER_STACK_OVERRUN_NEED_MORE does not occur).
*/

#define JSON_DO_PAUSE_EXECUTION(A, B) do \
                                 { \
                                  DBUG_EXECUTE_IF("json_pause_execution", \
                                  { pause_execution(A, B); }); \
                                 } while(0)

/*
  Compare ASCII string against the string with the specified
  character set.
  Only compares the equality, case insensitive.
*/
static bool eq_ascii_string(const CHARSET_INFO *cs,
                            const char *ascii,
                            const char *s,  uint32 s_len)
{
  const char *s_end= s + s_len;

  while (*ascii && s < s_end)
  {
    my_wc_t wc;
    int wc_len;

    wc_len= cs->mb_wc(&wc, (uchar *) s, (uchar *) s_end);
    if (wc_len <= 0 || (wc | 0x20) != (my_wc_t) *ascii)
      return 0;

    ascii++;
    s+= wc_len;
  }

  return *ascii == 0 && s >= s_end;
}


static bool __attribute__((warn_unused_result))
append_simple(String *s, const char *a, size_t a_len)
{
  if (!s->realloc_with_extra_if_needed(s->length() + a_len))
  {
    s->q_append(a, a_len);
    return FALSE;
  }

  return TRUE;
}


static inline bool __attribute__((warn_unused_result))
append_simple(String *s, const uchar *a, size_t a_len)
{
  return append_simple(s, (const char *) a, a_len);
}


/*
  Appends JSON string to the String object taking charsets in
  consideration.
*/
bool st_append_json(String *s,
             CHARSET_INFO *json_cs, const uchar *js, uint js_len)
{
  int str_len= js_len * s->charset()->mbmaxlen;

  if (s->reserve(str_len, 1024))
  {
    my_error(ER_OUTOFMEMORY, MYF(0), str_len);
    return false;
  }

  str_len= json_unescape(json_cs, js, js + js_len, s->charset(),
                         (uchar *) s->end(), (uchar *) s->end() + str_len);
  if (str_len > 0)
    s->length(s->length() + str_len);

  if (str_len >= 0)
    return false;

  if (current_thd)
  {
    if (str_len == JSON_ERROR_OUT_OF_SPACE)
      my_error(ER_OUTOFMEMORY, MYF(0), str_len);
    else if (str_len == JSON_ERROR_ILLEGAL_SYMBOL)
      push_warning_printf(current_thd, Sql_condition::WARN_LEVEL_WARN,
                          ER_JSON_BAD_CHR, ER_THD(current_thd, ER_JSON_BAD_CHR),
                          0, "st_append_json", 0);
  }

  return true;
}


/*
  Appends arbitrary String to the JSON string taking charsets in
  consideration.
*/
int st_append_escaped(String *s, const String *a)
{
  /*
    In the worst case one character from the 'a' string
    turns into '\uXXXX\uXXXX' which is 12.
  */
  int str_len= a->length() * 12 * s->charset()->mbmaxlen /
               a->charset()->mbminlen;
  if (!s->reserve(str_len, 1024) &&
      (str_len=
         json_escape(a->charset(), (uchar *) a->ptr(), (uchar *)a->end(),
                     s->charset(),
                     (uchar *) s->end(), (uchar *)s->end() + str_len)) > 0)
  {
    s->length(s->length() + str_len);
    return 0;
  }

  return a->length();
}


static const int TAB_SIZE_LIMIT= 8;
static const char tab_arr[TAB_SIZE_LIMIT+1]= "        ";

static int append_tab(String *js, int depth, int tab_size)
{
  if (js->append('\n'))
    return 1;
  for (int i=0; i<depth; i++)
  {
    if (js->append(tab_arr, tab_size))
      return 1;
  }
  return 0;
}

/*
  Compare the steps [a ... a_end] of a search path with the steps
  [b ... b_end] of the path to the current value.

  array_sizes[i] is the size of the array at step i of the b path. It is
  only needed for negative indexes and 'last' in the a path, and the
  caller only counts the sizes for such paths. So array_sizes is
  allowed to be NULL only if the a path has no negative indexes.
*/

int json_path_parts_compare(const MEM_ROOT_DYNAMIC_ARRAY *a_arr,
                            const json_path_step_t *a,
                            const json_path_step_t *a_end,
                            const MEM_ROOT_DYNAMIC_ARRAY *b_arr,
                            const json_path_step_t *b,
                            const json_path_step_t *b_end,
                            enum json_value_types vt,
                            MEM_ROOT_DYNAMIC_ARRAY *array_sizes)
{
 int res, res2;
  const json_path_step_t *temp_b= b;
  DBUG_EXECUTE_IF("json_check_min_stack_requirement",
                  return dbug_json_check_min_stack_requirement(););
  if (check_stack_overrun(current_thd, STACK_MIN_SIZE , NULL))
    return 1;
  while (a <= a_end)
  {
    if (b > b_end)
    {
      while (vt != JSON_VALUE_ARRAY &&
             (a->type & JSON_PATH_ARRAY_WILD) == JSON_PATH_ARRAY &&
             a->n_item == 0)
      {
        if (++a > a_end)
          return 0;
      }
      return -2;
    }
    DBUG_ASSERT((b->type & (JSON_PATH_WILD | JSON_PATH_DOUBLE_WILD)) == 0);
    if (a->type & JSON_PATH_ARRAY)
    {
      if (b->type & JSON_PATH_ARRAY)
      {
        int res = 0;
        if (a->type & JSON_PATH_WILD)
          res = 1;
        else if (a->type & JSON_PATH_ARRAY_RANGE)
        {
          /* A negative bound counts from the end of the array */
          int start= a->n_item, end= a->n_item_end;
          if (start < 0 || end < 0)
          {
            DBUG_ASSERT(array_sizes);
            if (start < 0)
              start+= *((int*)(array_sizes->buffer)+(b - temp_b));
            if (end < 0)
              end+= *((int*)(array_sizes->buffer)+(b - temp_b));
          }
          res= (b->n_item >= start && b->n_item <= end);
        }
        else if (a->n_item >= 0)
          res = (a->n_item == b->n_item);
        else
        {
          DBUG_ASSERT(array_sizes);
          res = (a->n_item == b->n_item - *((int*)(array_sizes->buffer)+(b - temp_b)));
        }

        if (res)
          goto step_fits;
        goto step_failed;
      }
      if ((a->type & JSON_PATH_WILD) == 0 && a->n_item == 0)
        goto step_fits_autowrap;
      goto step_failed;
    }
    else /* JSON_PATH_KEY */
    {
      if (!(b->type & JSON_PATH_KEY))
        goto step_failed;
      if (!(a->type & JSON_PATH_WILD) &&
          (a->key_end - a->key != b->key_end - b->key ||
           memcmp(a->key, b->key, a->key_end - a->key) != 0))
        goto step_failed;
      goto step_fits;
    }
step_failed:
    if (!(a->type & JSON_PATH_DOUBLE_WILD))
      return -1;
    b++;
    continue;
step_fits:
    b++;
    if (!(a->type & JSON_PATH_DOUBLE_WILD))
    {
      a++;
      continue;
    }
    /* Double wild handling needs recursions. */
    res= json_path_parts_compare(a_arr, a+1, a_end, b_arr, b, b_end,
                                 vt, array_sizes);
    if (res == 0)
      return 0;
    res2= json_path_parts_compare(a_arr, a, a_end, b_arr, b, b_end, vt,
                                  array_sizes);
    return (res2 >= 0) ? res2 : res;
step_fits_autowrap:
    if (!(a->type & JSON_PATH_DOUBLE_WILD))
    {
      a++;
      continue;
    }
    /* Double wild handling needs recursions. */
    res= json_path_parts_compare(a_arr, a+1, a_end, b_arr, b+1, b_end, vt,
                                 array_sizes);
    if (res == 0)
      return 0;
    res2= json_path_parts_compare(a_arr, a, a_end, b_arr, b+1, b_end, vt,
                                  array_sizes);
    return (res2 >= 0) ? res2 : res;
  }
  return b <= b_end;
}


int json_path_compare(const json_path_t *a, const json_path_t *b,
                      enum json_value_types vt,
                      MEM_ROOT_DYNAMIC_ARRAY *array_size)
{
  json_path_step_t *a_init= (json_path_step_t*)(a->steps.buffer),
                   *b_init= (json_path_step_t*)(b->steps.buffer),
                   *a_last_step= (json_path_step_t*)(a->steps.buffer)+ a->last_step_idx,
                   *b_last_step= (json_path_step_t*)(b->steps.buffer) + b->last_step_idx;

  return
     json_path_parts_compare(&(a->steps), a_init + 1,
                            a_last_step,
                             &(b->steps), b_init + 1,
                             b_last_step, vt, array_size);
}


static int json_nice(json_engine_t *je, String *nice_js,
                     Item_func_json_format::formats mode, int tab_size=4)
{
  int depth= 0;
  static const char *comma= ", ", *colon= "\": ";
  uint comma_len, colon_len;
  int first_value= 1;
  int value_size = 0;
  int curr_state= -1;
  int64_t value_len= 0;
  String curr_str{};

  nice_js->length(0);
  nice_js->set_charset(je->s.cs);

  if (nice_js->alloc(je->s.str_end - je->s.c_str + 32))
    goto error;
  
  DBUG_ASSERT(mode != Item_func_json_format::DETAILED ||
              (tab_size >= 0 && tab_size <= TAB_SIZE_LIMIT));

  if (mode == Item_func_json_format::LOOSE)
  {
    comma_len= 2;
    colon_len= 3;
  }
  else if (mode == Item_func_json_format::DETAILED)
  {
    comma_len= 1;
    colon_len= 3;
  }
  else
  {
    comma_len= 1;
    colon_len= 2;
  }

  do
  {
    curr_state= je->state;
    switch (je->state)
    {
    case JST_KEY:
      {
        const uchar *key_start= je->s.c_str;
        const uchar *key_end;

        do
        {
          key_end= je->s.c_str;
        } while (json_read_keyname_chr(je) == 0);
        
        if (unlikely(je->s.error))
          goto error;

        if (!first_value)
          nice_js->append(comma, comma_len);

        if (mode == Item_func_json_format::DETAILED &&
            append_tab(nice_js, depth, tab_size))
          goto error;

        nice_js->append('"');
        if (append_simple(nice_js, key_start, key_end - key_start))
          goto error;
        nice_js->append(colon, colon_len);
      }
      /* now we have key value to handle, so no 'break'. */
      DBUG_ASSERT(je->state == JST_VALUE);
      goto handle_value;

    case JST_VALUE:
      if (!first_value)
        nice_js->append(comma, comma_len);

      if (mode == Item_func_json_format::DETAILED &&
          depth > 0 &&
          append_tab(nice_js, depth, tab_size))
        goto error;

handle_value:
      if (json_read_value(je))
        goto error;
      if (json_value_scalar(je))
      {
        if (append_simple(nice_js, je->value_begin,
                          je->value_end - je->value_begin))
          goto error;
        
        curr_str.copy((const char *)je->value_begin,
                      je->value_end - je->value_begin, je->s.cs);
        value_len= je->value_end - je->value_begin;
        first_value= 0;
        if (value_size != -1)
          value_size++;
      }
      else
      {
        if (mode == Item_func_json_format::DETAILED &&
            depth > 0 && !(curr_state != JST_KEY) &&
            append_tab(nice_js, depth, tab_size))
          goto error;
        nice_js->append((je->value_type == JSON_VALUE_OBJECT) ? "{" : "[", 1);
        first_value= 1;
        value_size= (je->value_type == JSON_VALUE_OBJECT) ? -1: 0;
        depth++;
      }

      break;

    case JST_OBJ_END:
    case JST_ARRAY_END:
      depth--;
      if (mode == Item_func_json_format::DETAILED && (value_size > 1 || value_size == -1) &&
          append_tab(nice_js, depth, tab_size))
        goto error;
        
      if (mode == Item_func_json_format::DETAILED && 
          value_size == 1 && je->state != JST_OBJ_END)
      {
        nice_js->length(nice_js->length() - value_len);
        for (auto i = 0; i < (depth + 1) * tab_size + 1; i++)
          nice_js->chop();
        nice_js->append(curr_str);
      }
      
      nice_js->append((je->state == JST_OBJ_END) ? "}": "]", 1);
      first_value= 0;
      value_size= -1;
      break;

    default:
      break;
    };
  } while (json_scan_next(je) == 0);

  return je->s.error;

error:
  return 1;
}


#define report_path_error(js, je, n_param) \
  report_path_error_ex(js->ptr(), je, func_name(), n_param,\
      Sql_condition::WARN_LEVEL_WARN)
#define report_json_error(js, je, n_param) \
  report_json_error_ex(js->ptr(), je, func_name(), n_param, \
      Sql_condition::WARN_LEVEL_WARN)

void report_json_error_ex(const char *js, json_engine_t *je,
                          const char *fname, int n_param,
                          Sql_condition::enum_warning_level lv)
{
  THD *thd= current_thd;
  int position= (int)((const char *) je->s.c_str - js);
  uint code;

  n_param++;

  switch (je->s.error)
  {
  case JE_BAD_CHR:
    code= ER_JSON_BAD_CHR;
    break;

  case JE_NOT_JSON_CHR:
    code= ER_JSON_NOT_JSON_CHR;
    break;

  case JE_EOS:
    code= ER_JSON_EOS;
    break;

  case JE_SYN:
  case JE_STRING_CONST:
    code= ER_JSON_SYNTAX;
    break;

  case JE_ESCAPING:
    code= ER_JSON_ESCAPING;
    break;

  case JE_DEPTH:
    code= ER_JSON_DEPTH;
    if (lv == Sql_condition::WARN_LEVEL_ERROR)
      my_error(code, MYF(0), JSON_DEPTH_LIMIT, n_param, fname, position);
    else
      push_warning_printf(thd, lv, code, ER_THD(thd, code), JSON_DEPTH_LIMIT,
                          n_param, fname, position);
    return;

  case JE_KILLED:
    thd->send_kill_message();
    return;

  default:
    return;
  }

  if (lv == Sql_condition::WARN_LEVEL_ERROR)
    my_error(code, MYF(0), n_param, fname, position);
  else
    push_warning_printf(thd, lv, code, ER_THD(thd, code),
                        n_param, fname, position);
}



#define NO_WILDCARD_ALLOWED 1
#define SHOULD_END_WITH_ARRAY 2
#define TRIVIAL_PATH_NOT_ALLOWED 3

void report_path_error_ex(const char *ps, json_path_t *p,
                          const char *fname, int n_param,
                          Sql_condition::enum_warning_level lv)
{
  THD *thd= current_thd;
  int position= (int)((const char *) p->s.c_str - ps + 1);
  uint code;

  n_param++;

  switch (p->s.error)
  {
  case JE_BAD_CHR:
  case JE_NOT_JSON_CHR:
  case JE_SYN:
    code= ER_JSON_PATH_SYNTAX;
    break;

  case JE_EOS:
    code= ER_JSON_PATH_EOS;
    break;

  case JE_DEPTH:
    code= ER_JSON_PATH_DEPTH;
    if (lv == Sql_condition::WARN_LEVEL_ERROR)
      my_error(code, MYF(0), JSON_DEPTH_LIMIT, n_param, fname, position);
    else
      push_warning_printf(thd, lv, code, ER_THD(thd, code),
                          JSON_DEPTH_LIMIT, n_param, fname, position);
    return;

  case NO_WILDCARD_ALLOWED:
    code= ER_JSON_PATH_NO_WILDCARD;
    break;

  case TRIVIAL_PATH_NOT_ALLOWED:
    code= ER_JSON_PATH_EMPTY;
    break;


  default:
    return;
  }
  if (lv == Sql_condition::WARN_LEVEL_ERROR)
    my_error(code, MYF(0), n_param, fname, position);
  else
    push_warning_printf(thd, lv, code, ER_THD(thd, code),
                        n_param, fname, position);
}


/*
  Checks if the path has '.*' '[*]' or '**' constructions
  and sets the NO_WILDCARD_ALLOWED error if the case.
*/
__attribute__((nonnull, warn_unused_result))
static int path_setup_nwc(json_path_t *p, CHARSET_INFO *i_cs,
                          const uchar *str, const uchar *end)
{
  if (!json_path_setup(p, i_cs, str, end))
  {
    if ((p->types_used & (JSON_PATH_WILD | JSON_PATH_DOUBLE_WILD |
                          JSON_PATH_ARRAY_RANGE)) == 0)
      return 0;
    p->s.error= NO_WILDCARD_ALLOWED;
  }

  return 1;
}

static inline
CHARSET_INFO *def_path_charset(CHARSET_INFO *cs, CHARSET_INFO *alt)
{
  if (cs) return cs;
  if (alt) return alt;
  return &my_charset_utf8mb4_bin;
}


bool Item_func_json_valid::fix_length_and_dec(THD *thd)
{
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  if (Item_bool_func::fix_length_and_dec(thd))
    return TRUE;

  set_maybe_null();

  return FALSE;
}

bool Item_func_json_valid::val_bool()
{
  String *js= args[0]->val_json(&tmp_value);
  THD *thd;

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);
  je.killed_ptr= (uint32_t *) &thd->killed;

  if (json_valid(js->ptr(), js->length(), js->charset(), &je))
    return true;
  /* Sql_condition::WARN_LEVEL_WARN becomes an error in check constraints */
  report_json_error_ex(js->ptr(), &je, func_name(), 0, Sql_condition::WARN_LEVEL_NOTE);
  return false;
}


bool Item_func_json_equals::fix_length_and_dec(THD *thd)
{
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &temp_je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &stack, sizeof(struct json_norm_value*), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  if (Item_bool_func::fix_length_and_dec(thd))
    return TRUE;
  set_maybe_null();
  return FALSE;
}


bool Item_func_json_equals::val_bool()
{
  longlong result= 0;
  int arg_num= 0;
  String a_tmp, b_tmp;
  THD *thd;

  String *a= args[0]->val_json(&a_tmp);
  if ((null_value= a == nullptr || args[0]->null_value))
    return 1;
  String *b= args[1]->val_json(&b_tmp);
  if ((null_value= b == nullptr || args[1]->null_value))
    return 1;

  DYNAMIC_STRING a_res;
  if (init_dynamic_string(&a_res, NULL, 0, 0))
  {
    null_value= 1;
    return 1;
  }

  DYNAMIC_STRING b_res;
  if (init_dynamic_string(&b_res, NULL, 0, 0))
  {
    dynstr_free(&a_res);
    null_value= 1;
    return 1;
  }

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);
  temp_je.killed_ptr= (uint32_t *) &thd->killed;

  if (json_normalize(&a_res, a->ptr(), a->length(),
                     a->charset(), current_thd->mem_root, &temp_je, &stack))
    goto return_null;

  arg_num++;
  if (json_normalize(&b_res, b->ptr(), b->length(),
                     b->charset(), current_thd->mem_root, &temp_je, &stack))
    goto return_null;

  result= strcmp(a_res.str, b_res.str) ? 0 : 1;
  goto end;

return_null:
  null_value= 1;

end:
  if (temp_je.s.error)
  {
    /* looks convoluted, but report_json_error is a macro */
    if (arg_num != 0)
       a= b;
    report_json_error(a, &temp_je, arg_num);
  }
  dynstr_free(&b_res);
  dynstr_free(&a_res);
  return result;
}


bool Item_func_json_exists::fix_length_and_dec(THD *thd)
{
  if (Item_bool_func::fix_length_and_dec(thd))
    return TRUE;
  set_maybe_null();
  path.set_constant_flag(args[1]->const_item());

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &path.p.steps, sizeof(json_path_step_t), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  return FALSE;
}


bool Item_func_json_exists::val_bool()
{
  json_path_step_t *tmp_ptr= NULL;
  THD *thd= current_thd;

  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  String *js= args[0]->val_json(&tmp_js);

  if (!path.parsed)
  {
    String *s_p= args[1]->val_str(&tmp_path);
    if (s_p &&
        json_path_setup(&path.p, s_p->charset(), (const uchar *) s_p->ptr(),
                        (const uchar *) s_p->ptr() + s_p->length()))
      goto err_return;
    path.parsed= path.constant;
  }

  if ((null_value= args[0]->null_value || args[1]->null_value))
  {
    null_value= 1;
    return 0;
  }

  null_value= 0;
  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;

  path.cur_step= &path.p.steps;
  tmp_ptr= (json_path_step_t*)(path.cur_step->buffer);
  if (json_find_path(&je, &path.p, &(tmp_ptr), &json_depth_array))
  {
    if (je.s.error)
      goto js_error;
    return 0;
  }

  return 1;

js_error:
  report_json_error(js, &je, 0);
err_return:
  null_value= 1;
  return 0;
}


bool Item_func_json_value::fix_length_and_dec(THD *thd)
{
  func_name_str= {STRING_WITH_LEN("json_value") };

  collation.set(args[0]->collation);
  max_length= args[0]->max_length;
  set_constant_flag(args[1]->const_item());
  set_maybe_null();

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  Json_path_extractor::init_json_engine_stack(thd->mem_root);

  return FALSE;
}

String *Item_func_json_value::val_str(String *to)
{
  null_value= Json_path_extractor::extract(current_thd->mem_root, to, args[0],
                                       args[1],
                                       collation.collation,
                                       &json_depth_array,
                                       func_name_str.str, false);
  return null_value ? NULL : to;
}


bool Item_func_json_query::fix_length_and_dec(THD *thd)
{
  func_name_str= {STRING_WITH_LEN("json_query") };

  collation.set(args[0]->collation);
  max_length= args[0]->max_length;
  set_constant_flag(args[1]->const_item());
  set_maybe_null();

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  Json_path_extractor::init_json_engine_stack(current_thd->mem_root);

  return FALSE;
}

String *Item_func_json_query::val_str(String *to)
{
  null_value= Json_path_extractor::extract(current_thd->mem_root, to, args[0],
                                           args[1],
                                           collation.collation,
                                           &json_depth_array,
                                           func_name_str.str, true);
    return null_value ? NULL : to;
  }

void Json_path_extractor::init_json_engine_stack(MEM_ROOT *current_mem_root)
{
   mem_root_dynamic_array_init(current_mem_root, PSI_INSTRUMENT_MEM,
                               &je.stack, sizeof(int), NULL,
                               JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
   mem_root_dynamic_array_init(current_mem_root, PSI_INSTRUMENT_MEM,
                               &p.steps, sizeof(json_path_step_t), NULL,
                               JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
}

bool Json_path_extractor::extract(MEM_ROOT *mem_root, String *str,
                                  Item *item_js, Item *item_jp,
                                  CHARSET_INFO *cs,
                                  MEM_ROOT_DYNAMIC_ARRAY *array_counters,
                                  const char *func_name, bool allow_wildcard)
{
  String *js= item_js->val_json(&tmp_js);
  json_path_step_t *tmp_ptr= NULL;
  int error= 0;

  if (!parsed)
  {
    String *s_p= item_jp->val_str(&tmp_path);

    if (!s_p)
      return true;
    if (allow_wildcard)
    {
      if (!s_p->charset() ||
        json_path_setup(&p, s_p->charset(), (const uchar *) s_p->ptr(),
                       (const uchar *) s_p->ptr() + s_p->length()))
        error= true;
    }
    else
    {
      if (path_setup_nwc(&p, def_path_charset(s_p->charset(), cs),
                         (const uchar *) s_p->ptr(),
                         (const uchar *) s_p->ptr() + s_p->length()))
        error= true;
    }

    if (error)
    {
      report_path_error_ex(s_p->ptr(), &p, func_name, 1,
                           Sql_condition::WARN_LEVEL_WARN);
      return true;
    }

    parsed= constant;
  }

  if (item_js->null_value || item_jp->null_value)
    return true;

  json_scan_start(&je, js->charset(), (const uchar*)js->ptr(),
                                    (const uchar*)js->end());
  str->length(0);
  str->set_charset(cs);

  cur_step= &p.steps;
  tmp_ptr= (json_path_step_t*)(p.steps.buffer);
continue_search:
  if (json_find_path(&je, &p, &tmp_ptr, array_counters))
    goto error_return;

  if (json_read_value(&je))
    goto error_return;

  if (je.value_type == JSON_VALUE_NULL)
    goto error_return;

  if (unlikely(check_and_get_value(&je, str, &error)))
  {
    if (error)
      goto error_return;
    goto continue_search;
  }

  return false;

error_return:
  report_json_error_ex(js->ptr(), (json_engine_t*)&je,
                       func_name, 0,
                      Sql_condition::WARN_LEVEL_WARN);
  return true;
}


bool Json_engine_scan::check_and_get_value_scalar(String *res, int *error)
{
  CHARSET_INFO *json_cs;
  const uchar *js;
  uint js_len;

  if (!json_value_scalar(this))
  {
    /* We only look for scalar values! */
    if (json_skip_level(this) || json_scan_next(this))
      *error= 1;
    return true;
  }

  if (value_type == JSON_VALUE_TRUE ||
      value_type == JSON_VALUE_FALSE)
  {
    json_cs= &my_charset_utf8mb4_bin;
    js= (const uchar *) ((value_type == JSON_VALUE_TRUE) ? "1" : "0");
    js_len= 1;
  }
  else
  {
    json_cs= s.cs;
    js= value;
    js_len= value_len;
  }

  if (st_append_json(res, json_cs, js, js_len))
  {
    *error= 1;
    return true;
  }
  return false;
}


bool Json_engine_scan::check_and_get_value_complex(String *res, int *error,
                                                   json_value_types
                                                          cur_value_type)
{
  if (json_value_scalar(this))
  {
    /* We skip scalar values. */
    if (json_scan_next(this))
      *error= 1;
    return true;
  }

  const uchar *tmp_value= value;
  if (json_skip_level(this))
  {
    *error= 1;
    return true;
  }

  if (cur_value_type != JSON_VALUE_UNINITIALIZED &&
      value_type != cur_value_type)
  {
    *error= 1;
    return true;
  }

  res->set((const char *) value, (uint32)(s.c_str - tmp_value), s.cs);
  return false;
}


bool Item_func_json_quote::fix_length_and_dec(THD *thd)
{
  collation.set(&my_charset_utf8mb4_bin);
  /*
    Odd but realistic worst case is when all characters
    of the argument turn into '\uXXXX\uXXXX', which is 12.
  */
  fix_char_length_ulonglong((ulonglong) args[0]->max_char_length() * 12 + 2);
  return FALSE;
}


String *Item_func_json_quote::val_str(String *str)
{
  str->length(0);
  str->set_charset(&my_charset_utf8mb4_bin);

  /*
    Decide the result type before evaluating the argument, so that the
    argument is evaluated exactly once.  Evaluating it more than once would
    repeat side effects such as NEXTVAL(), @var:= or stored functions.

    Stored function calls can report ROW_RESULT with a single column; use
    the type of that column.
  */
  Item_result t= args[0]->result_type();
  if (t == ROW_RESULT && args[0]->cols() == 1)
    t= args[0]->element_index(0)->result_type();

  switch (t)
  {
  case STRING_RESULT:
  case TIME_RESULT:
  {
    String *s= args[0]->val_str(&tmp_s);
    if ((null_value= args[0]->null_value || !s))
      return 0;
    /*
      Strings are quoted and escaped.  Temporal values are already
      well-formatted text and need no escaping beyond the quotes.
    */
    if (str->append('"') ||
        (t == STRING_RESULT ? st_append_escaped(str, s) : str->append(*s)) ||
        str->append('"'))
      goto err;
    return str;
  }

  case INT_RESULT:
  {
    /*
      A number is a valid JSON value and is returned unquoted.
      Use val_int() rather than val_str() to avoid ZEROFILL padding.
    */
    longlong ival= args[0]->val_int();
    if ((null_value= args[0]->null_value))
      return 0;
    if (args[0]->unsigned_flag ? str->append_ulonglong((ulonglong) ival)
                               : str->append_longlong(ival))
      goto err;
    return str;
  }

  case DECIMAL_RESULT:
  {
    my_decimal dec_buf;
    my_decimal *dec= args[0]->val_decimal(&dec_buf);
    if ((null_value= args[0]->null_value || !dec))
      return 0;
    if (!dec->to_string(&tmp_s) || str->append(tmp_s))
      goto err;
    return str;
  }

  case REAL_RESULT:
  {
    /* my_gcvt() gives a shortest round-trip representation. */
    char rbuf[MY_GCVT_MAX_FIELD_WIDTH + 4];
    double rval= args[0]->val_real();
    if ((null_value= args[0]->null_value))
      return 0;
    size_t rlen= my_gcvt(rval, MY_GCVT_ARG_DOUBLE,
                         MY_GCVT_MAX_FIELD_WIDTH, rbuf, NULL);
    if (str->append(rbuf, rlen))
      goto err;
    return str;
  }

  case ROW_RESULT:
  default:
    break;
  }

err:
  null_value= 1;
  return 0;
}

bool Item_func_member_of_candidate::fix_length_and_dec(THD *thd)
{
  if (Item_func_json_quote::fix_length_and_dec(thd))
    return TRUE;
  /*
    A JSON-typed candidate is returned as is.  SQL NULL is returned as the
    4-character literal null, which must fit even when the argument length
    is 0 (e.g. a NULL literal).
  */
  ulonglong len= json_passthrough ? (ulonglong) args[0]->max_char_length()
                                  : (ulonglong) max_char_length();
  fix_char_length_ulonglong(MY_MAX(len, 4ULL));
  set_maybe_null();
  return FALSE;
}


String *Item_func_member_of_candidate::val_str(String *str)
{
  String *res= json_passthrough ? args[0]->val_str(&tmp_s)
                                : Item_func_json_quote::val_str(str);
  if (args[0]->null_value)
  {
    if (str->copy(STRING_WITH_LEN("null"), &my_charset_utf8mb4_bin))
    {
      null_value= 1;
      return 0;
    }
    null_value= 0;
    return str;
  }
  null_value= !res;
  return res;
}


bool Item_func_json_unquote::fix_length_and_dec(THD *thd)
{
  collation.set(&my_charset_utf8mb4_bin, DERIVATION_CAST, MY_REPERTOIRE_ASCII);
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  max_length= args[0]->max_char_length() * collation.collation->mbmaxlen;
  set_maybe_null();

  return FALSE;
}


String *Item_func_json_unquote::read_json(json_engine_t *je)
{
  String *js= args[0]->val_json(&tmp_s);

  if ((null_value= args[0]->null_value))
    return 0;

  /* no json_scan_next called so not interuptable */
  json_scan_start(je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());

  if (json_read_value(je))
    goto error;

  return js;

error:
  if (je->value_type == JSON_VALUE_STRING)
    report_json_error(js, je, 0);
  return js;
}


String *Item_func_json_unquote::val_str(String *str)
{
  int c_len= JSON_ERROR_OUT_OF_SPACE;
  String *js;

  if (!(js= read_json(&je)))
    return NULL;

  if (unlikely(je.s.error) || je.value_type != JSON_VALUE_STRING)
    return js;

  int buf_len= je.value_len;
  if (js->charset()->cset != my_charset_utf8mb4_bin.cset)
  {
    /*
      json_unquote() will be transcoding between charsets. We don't know
      how much buffer space we'll need. Assume that each byte in the source
      will require mbmaxlen bytes in the output.
    */
    buf_len *= my_charset_utf8mb4_bin.mbmaxlen;
  }

  str->length(0);
  str->set_charset(&my_charset_utf8mb4_bin);

  if (str->realloc_with_extra_if_needed(buf_len) ||
      (c_len= json_unescape(js->charset(),
        je.value, je.value + je.value_len,
        &my_charset_utf8mb4_bin,
        (uchar *) str->ptr(), (uchar *) (str->ptr() + buf_len))) < 0)
    goto error;

  str->length(c_len);
  return str;

error:
  if (current_thd)
  {
    if (c_len == JSON_ERROR_OUT_OF_SPACE)
      my_error(ER_OUTOFMEMORY, MYF(0), buf_len);
    else if (c_len == JSON_ERROR_ILLEGAL_SYMBOL)
      push_warning_printf(current_thd, Sql_condition::WARN_LEVEL_WARN,
                          ER_JSON_BAD_CHR, ER_THD(current_thd, ER_JSON_BAD_CHR),
                          0, "unquote", 0);
  }
  return js;
}


static int alloc_tmp_paths(uint n_paths,
                           json_path_with_flags **paths,
                           String **tmp_paths)
{
  if (n_paths > 0)
  {
    if (*tmp_paths == 0)
    {
      MEM_ROOT *root= _current_thd()->active_stmt_arena_to_use()->mem_root;

      *paths= (json_path_with_flags *) alloc_root(root,
          sizeof(json_path_with_flags) * n_paths);

      *tmp_paths= new (root) String[n_paths];
      if (*paths == 0 || *tmp_paths == 0)
        return 1;

      for (uint c_path=0; c_path < n_paths; c_path++)
        (*tmp_paths)[c_path].set_charset(&my_charset_utf8mb3_general_ci);
    }

    return 0;
  }

  /* n_paths == 0 */
  *paths= 0;
  *tmp_paths= 0;
  return 0;
}


static void mark_constant_paths(json_path_with_flags *p,
                                Item** args, uint n_args)
{
  uint n;
  for (n= 0; n < n_args; n++)
    p[n].set_constant_flag(args[n]->const_item());
}


Item_json_str_multipath::~Item_json_str_multipath()
{
  if (tmp_paths)
  {
    for (uint i= n_paths; i>0; i--)
      tmp_paths[i-1].free();
  }
}



bool Item_json_str_multipath::fix_fields(THD *thd, Item **ref)
{
  if (!tmp_paths)
  {
    /*
      Remember the number of paths and allocate required memory on first time
      the method fix_fields() is invoked. For prepared statements the method
      fix_fields can be called several times for the same item because its
      clean up is performed every item a prepared statement finishing its
      execution. In result, the data member fixed is reset and the method
      fix_field() is invoked on next time the same prepared statement be
      executed. On the other side, any memory allocations on behalf of
      the prepared statement must be performed only once on its first execution.
      The data member tmp_path is kind a guard to do these activities only once
      on first time the method fix_field() is called.
    */
    n_paths= get_n_paths();

    if (alloc_tmp_paths(n_paths, &paths, &tmp_paths))
      return true;
  }

#ifdef PROTECT_STATEMENT_MEMROOT
  /*
   Check that the number of paths remembered on first run of a statement
   never changed later.
  */
  DBUG_ASSERT(n_paths == get_n_paths());
#endif

  return Item_str_func::fix_fields(thd, ref);
}

bool Item_json_str_multipath::fix_length_and_dec(THD *thd)
{
  return false;
}

bool Item_func_json_extract::fix_length_and_dec(THD *thd)
{
  collation.set(args[0]->collation);

  /* *2 accounts for LOOSE json_nice() formatting (spaces after : and ,). */
  ulonglong char_length=
    (ulonglong) args[0]->max_char_length() * (arg_count - 1) * 2;

  if (arg_count > 2)
  {
    /* Multiple paths: result is wrapped as [val1, val2, ...]. */
    char_length+= 2 + (arg_count - 2) * 2;
  }

  fix_char_length_ulonglong(char_length);
  mark_constant_paths(paths, args+1, arg_count-1);
  set_maybe_null();

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &sav_je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  for (uint n_arg=1; n_arg < arg_count; n_arg++)
  {
    json_path_with_flags *c_path= paths + n_arg - 1;
    mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                                &(c_path->p.steps), sizeof(json_path_step_t),
                                NULL, JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  }
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &p.steps, sizeof(json_path_step_t), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  return FALSE;
}


static int path_exact(const json_path_with_flags *paths_list, int n_paths,
                       const json_path_t *p, json_value_types vt,
                       MEM_ROOT_DYNAMIC_ARRAY *array_size_counter)
{
  int count_path= 0;
  for (; n_paths > 0; n_paths--, paths_list++)
  {
    if (json_path_compare(&paths_list->p, p, vt, array_size_counter) == 0)
      count_path++;
  }
  return count_path;
}


static bool path_ok(const json_path_with_flags *paths_list, int n_paths,
                    const json_path_t *p, json_value_types vt,
                    MEM_ROOT_DYNAMIC_ARRAY *array_size_counter)
{
  for (; n_paths > 0; n_paths--, paths_list++)
  {
    if (json_path_compare(&paths_list->p, p, vt, array_size_counter) >= 0)
      return TRUE;
  }
  return FALSE;
}


String *Item_func_json_extract::read_json(String *str,
                                          json_value_types *type,
                                          char **out_val, int *value_len)
{
  String *js= args[0]->val_json(&tmp_js);
  const uchar *value;
  int not_first_value= 0, count_path= 0;
  uint n_arg;
  size_t v_len;
  int possible_multiple_values;
  uint has_negative_path= 0;
  THD *thd;

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;

  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  for (n_arg=1; n_arg < arg_count; n_arg++)
  {
    json_path_with_flags *c_path= paths + n_arg - 1;
    if (!c_path->parsed)
    {
      c_path->p.types_used= JSON_PATH_KEY_NULL;
      String *s_p= args[n_arg]->val_str(tmp_paths + (n_arg-1));
      if (s_p)
      {
       if (json_path_setup(&c_path->p,s_p->charset(),(const uchar *) s_p->ptr(),
                          (const uchar *) s_p->ptr() + s_p->length()))
       {
         report_path_error(s_p, &c_path->p, n_arg);
         goto return_null;
       }
       c_path->parsed= c_path->constant;
      }
    }

    if (args[n_arg]->null_value)
      goto return_null;
    has_negative_path|= c_path->p.types_used & JSON_PATH_NEGATIVE_INDEX;
  }

  possible_multiple_values= arg_count > 2 ||
    (paths[0].p.types_used & (JSON_PATH_WILD | JSON_PATH_DOUBLE_WILD |
                              JSON_PATH_ARRAY_RANGE));

  *type= possible_multiple_values ? JSON_VALUE_ARRAY : JSON_VALUE_NULL;

  if (str)
  {
    str->set_charset(js->charset());
    str->length(0);

    if (possible_multiple_values && str->append('['))
      goto error;
  }

  json_get_path_start(&je, js->charset(),(const uchar *) js->ptr(),
                      (const uchar *) js->ptr() + js->length(), &p);

  while (json_get_path_next(&je, &p) == 0)
  {
    int tmp= 0;
    /*
      json_get_path_next() returns an array before its elements, and
      has_negative_path doesn't change during the scan. So when it is
      set, the size of every array on the path to the current value was
      counted when that array was returned. The current value itself
      doesn't need its own size, only its parents.
    */
    if (has_negative_path && je.value_type == JSON_VALUE_ARRAY &&
        (json_skip_array_and_count(&je, &tmp) ||
         mem_root_dynamic_array_resize_and_set_val(&json_depth_array, &tmp,
                                        p.last_step_idx)))
      goto error;

    /* The array sizes are only counted for paths with negative indexes */
    if (!(count_path= path_exact(paths, arg_count-1, &p, je.value_type,
                                 has_negative_path ? &json_depth_array :
                                                     NULL)))
      continue;

    value= je.value_begin;

    if (*type == JSON_VALUE_NULL)
    {
      *type= je.value_type;
      *out_val= (char *) je.value;
      *value_len= je.value_len;
    }
    if (!str)
    {
      /* If str is NULL, we only care about the first found value. */
      goto return_ok;
    }

    if (json_value_scalar(&je))
      v_len= je.value_end - value;
    else
    {
      if (possible_multiple_values)
        sav_je= je;
      if (json_skip_level(&je))
        goto error;
      v_len= je.s.c_str - value;
      if (possible_multiple_values)
        je= sav_je;
    }

    if ((not_first_value && str->append(", ", 2)))
      goto error;
    while(count_path)
    {
      if (str->append((const char *) value, v_len))
        goto error;
      count_path--;
      if (count_path)
      {
        if (str->append(", ", 2))
          goto error;
      }
    }

    not_first_value= 1;

    if (!possible_multiple_values)
    {
      /* Loop to the end of the JSON just to make sure it's valid. */
      while (json_scan_next(&je) == 0) {}
      break;
    }
  }

  if (unlikely(je.s.error))
    goto error;

  if (!not_first_value)
  {
    /* Nothing was found. */
    goto return_null;
  }

  if (possible_multiple_values && str->append(']'))
    goto error; /* Out of memory. */

  js= str;
  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;

  if (json_nice(&je, &tmp_js, Item_func_json_format::LOOSE))
    goto error;

return_ok:
  return &tmp_js;

error:
  report_json_error(js, &je, 0);
return_null:
  null_value= 1;
  return 0;
}


String *Item_func_json_extract::val_str(String *str)
{
  json_value_types type;
  char *value;
  int value_len;
  return read_json(str, &type, &value, &value_len);
}


longlong Item_func_json_extract::val_int()
{
  json_value_types type;
  char *value;
  int value_len;
  longlong i= 0;

  if (read_json(NULL, &type, &value, &value_len) != NULL)
  {
    switch (type)
    {
      case JSON_VALUE_NUMBER:
      case JSON_VALUE_STRING:
      {
        char *end;
        int err;
        i= collation.collation->strntoll(value, value_len, 10, &end, &err);
        break;
      }
      case JSON_VALUE_TRUE:
        i= 1;
        break;
      default:
        i= 0;
        break;
    };
  }
  return i;
}


double Item_func_json_extract::val_real()
{
  json_value_types type;
  char *value;
  int value_len;
  double d= 0.0;

  if (read_json(NULL, &type, &value, &value_len) != NULL)
  {
    switch (type)
    {
      case JSON_VALUE_STRING:
      case JSON_VALUE_NUMBER:
      {
        char *end;
        int err;
        d= collation.collation->strntod(value, value_len, &end, &err);
        break;
      }
      case JSON_VALUE_TRUE:
        d= 1.0;
        break;
      default:
        break;
    };
  }

  return d;
}


my_decimal *Item_func_json_extract::val_decimal(my_decimal *to)
{
  json_value_types type;
  char *value;
  int value_len;

  if (read_json(NULL, &type, &value, &value_len) != NULL)
  {
    switch (type)
    {
      case JSON_VALUE_STRING:
      case JSON_VALUE_NUMBER:
      {
        my_decimal *res= decimal_from_string_with_check(to, collation.collation,
                                                        value,
                                                        value + value_len);
        null_value= res == NULL;
        return res;
      }
      case JSON_VALUE_TRUE:
        int2my_decimal(E_DEC_FATAL_ERROR, 1, false/*unsigned_flag*/, to);
        return to;
      case JSON_VALUE_OBJECT:
      case JSON_VALUE_ARRAY:
      case JSON_VALUE_FALSE:
      case JSON_VALUE_UNINITIALIZED:
      case JSON_VALUE_NULL:
        int2my_decimal(E_DEC_FATAL_ERROR, 0, false/*unsigned_flag*/, to);
        return to;
    };
  }
  DBUG_ASSERT(null_value);
  return 0;
}


bool Item_func_json_extract::val_bool()
{
  json_value_types type;
  char *value;
  int value_len;
  longlong i= 0;

  if (read_json(NULL, &type, &value, &value_len) != NULL)
  {
    switch (type)
    {
      case JSON_VALUE_NUMBER:
      case JSON_VALUE_STRING:
      {
        char *end;
        int err;
        i= collation.collation->strntoll(value, value_len, 10, &end, &err);
        break;
      }
      case JSON_VALUE_TRUE:
        i= 1;
        break;
      default:
        i= 0;
        break;
    };
  }
  return i != 0;
}

/*
  Parse `value' as a list of scalar elements using column's charset.
  Succeeds only if value is an array or a scalar.
*/
Json_range_elements json_get_range_elements(THD *thd, Item *value,
                                            CHARSET_INFO *cs,
                                            List<Item> *elements)
{
  StringBuffer<STRING_BUFFER_USUAL_SIZE> buf;
  String *js;
  json_engine_t je;
  bool is_array;

  if (!(js= value->val_json(&buf)) || value->null_value)
    return Json_range_elements::IS_NULL;
  if (!my_charset_same(js->charset(), cs) &&
      (cs->mbminlen > 1 || !js->is_ascii()))
    return Json_range_elements::NO_RANGE;

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM, &je.stack,
                              sizeof(int), NULL, JSON_DEPTH_DEFAULT,
                              JSON_DEPTH_INC, MYF(0));
  json_scan_start(&je, js->charset(), (const uchar *) js->ptr(),
                  (const uchar *) js->end());
  /* Check that value is not a json object */
  if (json_read_value(&je) || je.value_type == JSON_VALUE_OBJECT)
    return Json_range_elements::NO_RANGE;

  is_array= je.value_type == JSON_VALUE_ARRAY;
  for (;;)
  {
    if (is_array)
    {
      if (json_scan_next(&je))
        return Json_range_elements::NO_RANGE;
      if (je.state == JST_ARRAY_END)
        break;
      if (je.state != JST_VALUE || json_read_value(&je))
        return Json_range_elements::NO_RANGE;
    }
    if (!json_value_scalar(&je))
      return Json_range_elements::NO_RANGE;

    size_t len= (size_t) (je.value_end - je.value_begin);
    char *str= thd->strmake((const char *) je.value_begin, len);
    Item *elem;
    if (!str ||
        !(elem= new (thd->mem_root) Item_string(thd, str, len, cs)) ||
        elements->push_back(elem, thd->mem_root))
      return Json_range_elements::NO_RANGE;

    /* A scalar, expressed as a singleton */
    if (!is_array)
      break;
  }
  return Json_range_elements::OK;
}

bool Item_func_json_contains::fix_length_and_dec(THD *thd)
{
  a2_constant= args[1]->const_item();
  a2_parsed= FALSE;
  set_maybe_null();

  if (arg_count > 2)
    path.set_constant_flag(args[2]->const_item());

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &(path.p.steps), sizeof(json_path_step_t), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &ve.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  return Item_bool_func::fix_length_and_dec(thd);
}


static int find_key_in_object(json_engine_t *j, json_string_t *key)
{
  const uchar *c_str= key->c_str;

  while (json_scan_next(j) == 0 && j->state != JST_OBJ_END)
  {
    DBUG_ASSERT(j->state == JST_KEY);
    if (json_key_matches(j, key))
      return TRUE;
    if (json_skip_key(j))
      return FALSE;
    key->c_str= c_str;
  }

  return FALSE;
}


bool Item_func_json_contains::json_array_eq(json_engine_t *a, json_engine_t *b)
{
  json_engine_t loc_a= *a, loc_b= *b;
  while (json_scan_next(&loc_a) == 0 && json_scan_next(&loc_b) == 0)
  {
    if (loc_a.state == JST_ARRAY_END && loc_b.state == JST_ARRAY_END)
      return true;
    if (loc_a.state != JST_VALUE || loc_b.state != JST_VALUE)
      return false;
    if (json_read_value(&loc_a) || json_read_value(&loc_b))
      return false;
    if (!json_value_eq(&loc_a, &loc_b))
      return false;
    if (!json_value_scalar(&loc_a))
      json_skip_level(&loc_a);
    if (!json_value_scalar(&loc_b))
      json_skip_level(&loc_b);
  }
  return (loc_a.state == JST_ARRAY_END && loc_b.state == JST_ARRAY_END);
}

bool Item_func_json_contains::json_value_eq(json_engine_t *a, json_engine_t *b)
{
  if (a->value_type != b->value_type)
    return false;

  switch (a->value_type)
  {
  case JSON_VALUE_STRING:
    return json_string_compare(a->s.cs,
                               a->value, a->value_len, a->value_escaped,
                               b->value, b->value_len, b->value_escaped) == 0;
  case JSON_VALUE_NUMBER:
  {
    double d_a, d_b;
    char *end;
    int err;
    d_a= a->s.cs->strntod((char *) a->value, a->value_len, &end, &err);
    d_b= b->s.cs->strntod((char *) b->value, b->value_len, &end, &err);
    return (fabs(d_a - d_b) < 1e-12);
  }
  case JSON_VALUE_ARRAY:
    return json_array_eq(a, b);
  case JSON_VALUE_OBJECT:
    return check_contains(a, b);
  case JSON_VALUE_TRUE:
  case JSON_VALUE_FALSE:
  case JSON_VALUE_NULL:
    return true;
  default:
    break;
  }
  return false;
}


int Item_func_json_contains::check_contains(json_engine_t *js,
                                            json_engine_t *value)
{
  bool set_js;
  json_engine_t loc_js;
  mem_root_dynamic_array_init(current_thd->mem_root, PSI_INSTRUMENT_MEM | MY_INIT_BUFFER_USED,
                              &loc_js.stack, sizeof(int), &loc_js_stack_buffer,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  DBUG_EXECUTE_IF("json_check_min_stack_requirement",
                  return dbug_json_check_min_stack_requirement(););
  if (check_stack_overrun(current_thd, STACK_MIN_SIZE , NULL))
   {
    return 1;
   }

  switch (js->value_type)
  {
  case JSON_VALUE_OBJECT:
  {
    json_string_t key_name;

    if (value->value_type != JSON_VALUE_OBJECT)
    {
      return FALSE;
    }

    loc_js= *js;
    set_js= FALSE;
    json_string_set_cs(&key_name, value->s.cs);
    while (json_scan_next(value) == 0 && value->state != JST_OBJ_END)
    {
      const uchar *k_start, *k_end;

      DBUG_ASSERT(value->state == JST_KEY);
      k_start= value->s.c_str;
      do
      {
        k_end= value->s.c_str;
      } while (json_read_keyname_chr(value) == 0);

      if (unlikely(value->s.error) || json_read_value(value))
      {
        return FALSE;
      }

      if (set_js)
        *js= loc_js;
      else
        set_js= TRUE;

      json_string_set_str(&key_name, k_start, k_end);
      if (!find_key_in_object(js, &key_name) ||
          json_read_value(js) ||
          !check_contains(js, value))
      {
        return FALSE;
      }
    }

    return value->state == JST_OBJ_END && !json_skip_level(js);
  }
  case JSON_VALUE_ARRAY:
    if (value->value_type != JSON_VALUE_ARRAY || member_of)
    {
      loc_js= *value;
      set_js= FALSE;
      while (json_scan_next(js) == 0 && js->state != JST_ARRAY_END)
      {
        int c_level, v_scalar;
        DBUG_ASSERT(js->state == JST_VALUE);
        if (json_read_value(js))
        {
          return FALSE;
        }

        if (!(v_scalar= json_value_scalar(js)))
          c_level= json_get_level(js);

        if (set_js)
          *value= loc_js;
        else
          set_js= TRUE;

        if (member_of ? json_value_eq(js, value) : check_contains(js, value))
        {
          if (json_skip_level(js))
          {
            return FALSE;
          }
          return TRUE;
        }
        if (unlikely(value->s.error) || unlikely(js->s.error) ||
            (!v_scalar && json_skip_to_level(js, c_level)))
        {
          return FALSE;
        }
      }
      return FALSE;
    }
    /* else */
    loc_js= *js;
    set_js= FALSE;
    while (json_scan_next(value) == 0 && value->state != JST_ARRAY_END)
    {
      DBUG_ASSERT(value->state == JST_VALUE);
      if (json_read_value(value))
      {
        return FALSE;
      }

      if (set_js)
        *js= loc_js;
      else
        set_js= TRUE;
      if (!check_contains(js, value))
      {
        return FALSE;
      }
    }

    return value->state == JST_ARRAY_END;

  case JSON_VALUE_STRING:
    if (value->value_type != JSON_VALUE_STRING)
    {
      return FALSE;
    }
    return json_string_compare(js->s.cs,
                               js->value, js->value_len, js->value_escaped,
                               value->value, value->value_len,
                               value->value_escaped) == 0;
  case JSON_VALUE_NUMBER:
    if (value->value_type == JSON_VALUE_NUMBER)
    {
      double d_j, d_v;
      char *end;
      int err;

      d_j= js->s.cs->strntod((char *) js->value, js->value_len, &end, &err);;
      d_v= value->s.cs->strntod((char *) value->value, value->value_len, &end, &err);;

      return (fabs(d_j - d_v) < 1e-12);
    }
    else
    {
      return FALSE;
    }
  default:
    break;
  }

  /*
    We have these not mentioned in the 'switch' above:

    case JSON_VALUE_TRUE:
    case JSON_VALUE_FALSE:
    case JSON_VALUE_NULL:
  */
  return value->value_type == js->value_type;
}


bool Item_func_json_contains::val_bool()
{
  String *js= args[0]->val_json(&tmp_js);
  json_path_step_t *tmp_ptr= NULL;
  int result;
  THD *thd;

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  if (!a2_parsed)
  {
    val= args[1]->val_json(&tmp_val);
    a2_parsed= a2_constant;
  }

  if (val == 0)
  {
    null_value= 1;
    return 0;
  }

  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;

  if (arg_count>2) /* Path specified. */
  {
    if (!path.parsed)
    {
      String *s_p= args[2]->val_str(&tmp_path);
      if (!s_p)
        goto return_null;
      if (path_setup_nwc(&path.p,
                         def_path_charset(s_p->charset(), js->charset()),
                         (const uchar *) s_p->ptr(),
                         (const uchar *) s_p->end()))
      {
        report_path_error(s_p, &path.p, 2);
        goto return_null;
      }
      path.parsed= path.constant;
    }
    if (args[2]->null_value)
      goto return_null;

    path.cur_step= &path.p.steps;
    tmp_ptr= (json_path_step_t*)(path.p.steps.buffer);
    if (json_find_path(&je, &path.p,
                       &tmp_ptr, &json_depth_array))
    {
      if (je.s.error)
      {
        ve.s.error= 0;
        goto error;
      }

      return FALSE;
    }
  }

  json_scan_start(&ve, val->charset(),(const uchar *) val->ptr(),
                  (const uchar *) val->end());
  ve.killed_ptr= (uint32_t *) &thd->killed;

  if (json_read_value(&je) || json_read_value(&ve))
    goto error;

  result= check_contains(&je, &ve);

  if (unlikely(je.s.error || ve.s.error))
    goto error;

  return result;

error:
  if (je.s.error)
  {
    if (member_of)
      report_json_error_ex(js->ptr(), &je, "member of", 1,
          Sql_condition::WARN_LEVEL_WARN);
    else
      report_json_error(js, &je, 0);
  }
  if (ve.s.error)
  {
    if (member_of)
      report_json_error_ex(val->ptr(), &ve, "member of", 0,
          Sql_condition::WARN_LEVEL_WARN);
    else
      report_json_error(val, &ve, 1);
  }
return_null:
  null_value= 1;
  return 0;
}


bool Item_func_json_contains_path::fix_fields(THD *thd, Item **ref)
{
  /*
    See comments on Item_json_str_multipath::fix_fields regarding
    the aim of the condition 'if (!tmp_paths)'.
  */
  if (!tmp_paths)
  {
    if (alloc_tmp_paths(arg_count-2, &paths, &tmp_paths) ||
        (p_found=(bool *)
             alloc_root(_current_thd()->active_stmt_arena_to_use()->mem_root,
                        (arg_count-2)*sizeof(bool))) == NULL)
      return true;
  }

  return Item_int_func::fix_fields(thd, ref);
}


bool Item_func_json_contains_path::fix_length_and_dec(THD *thd)
{
  ooa_constant= args[1]->const_item();
  ooa_parsed= FALSE;
  set_maybe_null();

  mark_constant_paths(paths, args+2, arg_count-2);

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &(p.steps), sizeof(json_path_step_t), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  for (uint n_arg=2; n_arg < arg_count; n_arg++)
  {
    json_path_with_flags *c_path= paths + n_arg - 2;
    mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                                &c_path->p.steps,
                                sizeof(json_path_step_t), NULL,
                                JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  }

  return Item_bool_func::fix_length_and_dec(thd);
}

Item_func_json_contains_path::~Item_func_json_contains_path()
{
  if (tmp_paths)
  {
    for (uint i= arg_count-2; i>0; i--)
      tmp_paths[i-1].free();
    tmp_paths= 0;
  }
}


static int parse_one_or_all(const Item_func *f, Item *ooa_arg,
                            bool *ooa_parsed, bool ooa_constant, bool *mode_one)
{
  if (!*ooa_parsed)
  {
    char buff[20];
    String *res, tmp(buff, sizeof(buff), &my_charset_bin);
    if ((res= ooa_arg->val_str(&tmp)) == NULL)
      return TRUE;

    *mode_one=eq_ascii_string(res->charset(), "one",
                             res->ptr(), res->length());
    if (!*mode_one)
    {
      if (!eq_ascii_string(res->charset(), "all", res->ptr(), res->length()))
      {
        THD *thd= current_thd;
        push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN,
                            ER_JSON_ONE_OR_ALL, ER_THD(thd, ER_JSON_ONE_OR_ALL),
                            f->func_name());
        *mode_one= TRUE;
        return TRUE;
      }
    }
    *ooa_parsed= ooa_constant;
  }
  return FALSE;
}


#ifdef DUMMY
longlong Item_func_json_contains_path::val_int()
{
 String *js= args[0]->val_json(&tmp_js);
  uint n_arg;
  longlong result;
  THD *thd;

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  if (parse_one_or_all(this, args[1], &ooa_parsed, ooa_constant, &mode_one))
    goto return_null;

  result= !mode_one;
  for (n_arg=2; n_arg < arg_count; n_arg++)
  {
    json_path_with_flags *c_path= paths + n_arg - 2;
    if (!c_path->parsed)
    {
      String *s_p= args[n_arg]->val_str(tmp_paths + (n_arg-2));
      if (s_p)
      {
       if (json_path_setup(&c_path->p,s_p->charset(),(const uchar *) s_p->ptr(),
                          (const uchar *) s_p->ptr() + s_p->length()))
       {
         report_path_error(s_p, &c_path->p, n_arg);
         goto null_return;
       }
       c_path->parsed= c_path->constant;
       has_negative_path|= c_path->p.types_used & JSON_PATH_NEGATIVE_INDEX;
      }
    }

    if (args[n_arg]->null_value)
      goto return_null;

    json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                    (const uchar *) js->ptr() + js->length());
    je.killed_ptr= (uint32_t *) &thd->killed;

    c_path->cur_step= (json_path_step_t*)(c_path->p.steps.buffer);
    if (json_find_path(&je, &c_path->p, &c_path->cur_step, array_counters))
    {
      /* Path wasn't found. */
      if (je.s.error)
        goto js_error;

      if (!mode_one)
      {
        result= 0;
        break;
      }
    }
    else if (mode_one)
    {
      result= 1;
      break;
    }
  }


  return result;

js_error:
  report_json_error(js, &je, 0);
return_null:
  null_value= 1;
  return 0;
}
#endif /*DUMMY*/

bool Item_func_json_contains_path::val_bool()
{
  String *js= args[0]->val_json(&tmp_js);
  uint n_arg;
  longlong result;
  /*
    Initialization force not required after gcc 13.3 where it
    correctly sees that an uninitialized read of n_found doesn't occur
    with mode_one being true.
  */
  int UNINIT_VAR(n_found);
  uint has_negative_path= 0;
  THD *thd;

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  if (parse_one_or_all(this, args[1], &ooa_parsed, ooa_constant, &mode_one))
    goto null_return;;

  for (n_arg=2; n_arg < arg_count; n_arg++)
  {
    json_path_with_flags *c_path= paths + n_arg - 2;
    if (!c_path->parsed)
    {
      String *s_p= args[n_arg]->val_str(tmp_paths + (n_arg-2));
      if (s_p)
      {
       if (json_path_setup(&c_path->p,s_p->charset(),(const uchar *) s_p->ptr(),
                          (const uchar *) s_p->ptr() + s_p->length()))
       {
         report_path_error(s_p, &c_path->p, n_arg);
         goto null_return;
       }
       c_path->parsed= c_path->constant;
      }
    }
    if (args[n_arg]->null_value)
      goto null_return;
    has_negative_path|= c_path->p.types_used & JSON_PATH_NEGATIVE_INDEX;
  }

  json_get_path_start(&je, js->charset(),(const uchar *) js->ptr(),
                      (const uchar *) js->ptr() + js->length(), &p);
  je.killed_ptr= (uint32_t *) &thd->killed;

  if (!mode_one)
  {
    bzero(p_found, (arg_count-2) * sizeof(bool));
    n_found= arg_count - 2;
  }

  result= 0;
  while (json_get_path_next(&je, &p) == 0)
  {
    int n_path= arg_count - 2;

    int *value_ptr=
        (int *)mem_root_dynamic_array_resize_and_get_val(&json_depth_array,
                                                         p.last_step_idx);
    if (!value_ptr)
    {
      je.s.error= JE_EOS;
      break;
    }
    if (has_negative_path && je.value_type == JSON_VALUE_ARRAY &&
        json_skip_array_and_count(&je, value_ptr))
    {
      result= 1;
      break;
    }

    json_path_with_flags *c_path= paths;
    for (; n_path > 0; n_path--, c_path++)
    {
      if (json_path_compare(&c_path->p, &p, je.value_type,
                            has_negative_path ? &json_depth_array : NULL) >= 0)
      {
        if (mode_one)
        {
          result= 1;
          break;
        }
        /* mode_all */
        if (p_found[n_path-1])
          continue; /* already found */
        if (--n_found == 0)
        {
          result= 1;
          break;
        }
        p_found[n_path-1]= TRUE;
      }
    }
  }

  if (likely(je.s.error == 0))
    return result;

  report_json_error(js, &je, 0);
null_return:
  null_value= 1;
  return 0;
}


/*
  This reproduces behavior according to the former
  Item_func_conv_charset::is_json_type() which returned args[0]->is_json_type().
  JSON functions with multiple string input with different character sets
  wrap some arguments into Item_func_conv_charset. So the former
  Item_func_conv_charset::is_json_type() took the JSON properly from args[0],
  i.e. from the original argument before the conversion.
  This is probably not always correct because an *explicit*
  `CONVERT(arg USING charset)` is actually a general purpose string
  expression, not a JSON expression.
*/
bool is_json_type(const Item *item)
{
  for ( ; ; )
  {
    if (Type_handler_json_common::is_json_type_handler(item->type_handler()))
      return true;
    const Item_func_conv_charset *func;
    if (!(func= dynamic_cast<const Item_func_conv_charset*>(item->real_item())))
      return false;
    item= func->arguments()[0];
  }
  return false;
}


static int append_json_value(String *str, Item *item, String *tmp_val)
{
  if (item->type_handler()->is_bool_type())
  {
    longlong v_int= item->val_int();
    const char *t_f;
    int t_f_len;

    if (item->null_value)
      goto append_null;

    if (v_int)
    {
      t_f= "true";
      t_f_len= 4;
    }
    else
    {
      t_f= "false";
      t_f_len= 5;
    }

    return str->append(t_f, t_f_len);
  }
  {
    String *sv= item->val_json(tmp_val);
    if (item->null_value)
      goto append_null;
    if (is_json_type(item))
      return str->append(sv->ptr(), sv->length());

    if (item->result_type() == STRING_RESULT)
    {
      return str->append('"') ||
             st_append_escaped(str, sv) ||
             str->append('"');
    }
    return st_append_escaped(str, sv);
  }

append_null:
  return str->append(STRING_WITH_LEN("null"));
}


static int append_json_value_from_field(String *str,
  Item *i, Field *f, const uchar *key, size_t offset, String *tmp_val)
{
  if (i->type_handler()->is_bool_type())
  {
    longlong v_int= f->val_int(key + offset);
    const char *t_f;
    int t_f_len;

    if (f->is_null_in_record(key))
      goto append_null;

    if (v_int)
    {
      t_f= "true";
      t_f_len= 4;
    }
    else
    {
      t_f= "false";
      t_f_len= 5;
    }

    return str->append(t_f, t_f_len);
  }
  {
    String *sv= f->val_str(tmp_val, key + offset);
    if (f->is_null_in_record(key))
      goto append_null;
    if (is_json_type(i))
      return str->append(sv->ptr(), sv->length());

    if (i->result_type() == STRING_RESULT)
    {
      return str->append('"') ||
             st_append_escaped(str, sv) ||
             str->append('"');
    }
    return st_append_escaped(str, sv);
  }

append_null:
  return str->append(STRING_WITH_LEN("null"));
}


static int append_json_keyname(String *str, Item *item, String *tmp_val)
{
  String *sv= item->val_str(tmp_val);
  if (item->null_value)
    goto append_null;

  return str->append('"') ||
         st_append_escaped(str, sv) ||
         str->append("\": ", 3);

append_null:
  return str->append("\"\": ", 4);
}


bool Item_func_json_array::fix_length_and_dec(THD *thd)
{
  ulonglong char_length= 2;
  uint n_arg;

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  if (arg_count == 0)
  {
    THD* thd= current_thd;
    collation.set(thd->variables.collation_connection,
                  DERIVATION_COERCIBLE, MY_REPERTOIRE_ASCII);
    tmp_val.set_charset(thd->variables.collation_connection);
    max_length= 2;
    return FALSE;
  }

  result_limit= 0;

  if (agg_arg_charsets_for_string_result(collation, args, arg_count))
    return TRUE;

  /*
    The result also contains the hard-coded '[', ']', '{', '}', '"', ':',
    ',' and ' ' (this is also used by JSON_OBJECT).
  */
  collation.repertoire|= MY_REPERTOIRE_ASCII_NOT_IDENT;

  for (n_arg=0 ; n_arg < arg_count ; n_arg++)
  {
    ulonglong arg_length;
    Item *arg= args[n_arg];

    if (arg->result_type() == STRING_RESULT &&
        !Type_handler_json_common::is_json_type_handler(arg->type_handler()))
      arg_length= arg->max_char_length() * 2; /*escaping possible */
    else if (arg->type_handler()->is_bool_type())
      arg_length= 5;
    else
      arg_length= arg->max_char_length();

    if (arg_length < 4)
      arg_length= 4; /* can be 'null' */

    char_length+= arg_length + 4;
  }

  fix_char_length_ulonglong(char_length);
  tmp_val.set_charset(collation.collation);

  return FALSE;
}


String *Item_func_json_array::val_str(String *str)
{
  DBUG_ASSERT(fixed());
  uint n_arg;

  str->length(0);
  str->set_charset(collation.collation);

  if (str->append('[') ||
      ((arg_count > 0) && append_json_value(str, args[0], &tmp_val)))
    goto err_return;

  for (n_arg=1; n_arg < arg_count; n_arg++)
  {
    if (str->append(", ", 2) ||
        append_json_value(str, args[n_arg], &tmp_val))
      goto err_return;
  }

  if (str->append(']'))
    goto err_return;

  if (result_limit == 0)
    result_limit= current_thd->variables.max_allowed_packet;

  if (str->length() <= result_limit)
    return str;

  push_warning_printf(current_thd, Sql_condition::WARN_LEVEL_WARN,
      ER_WARN_ALLOWED_PACKET_OVERFLOWED,
      ER_THD(current_thd, ER_WARN_ALLOWED_PACKET_OVERFLOWED),
      func_name(), result_limit);

err_return:
  /*TODO: Launch out of memory error. */
  null_value= 1;
  return NULL;
}


bool Item_func_json_array_append::fix_length_and_dec(THD *thd)
{
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);
  uint n_arg;
  ulonglong char_length;

  collation.set(args[0]->collation);
  char_length= args[0]->max_char_length();

  for (n_arg= 1; n_arg < arg_count; n_arg+= 2)
  {
    paths[n_arg/2].set_constant_flag(args[n_arg]->const_item());
    char_length+=
        static_cast<ulonglong>(args[n_arg+1]->max_char_length()) + 4;
  }

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  for (uint n_arg=1, n_path=0; n_arg < arg_count; n_arg+=2, n_path++)
  {
    json_path_with_flags *c_path= paths + n_path;
    mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                                &c_path->p.steps,
                                sizeof(json_path_step_t), NULL,
                                JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  }

  fix_char_length_ulonglong(char_length);
  set_maybe_null();

  return FALSE;
}


String *Item_func_json_array_append::val_str(String *str)
{
  String *js= args[0]->val_json(&tmp_js);
  json_path_step_t *tmp_ptr;
  uint n_arg, n_path;
  size_t str_rest_len;
  const uchar *ar_end;
  THD *thd;

  DBUG_ASSERT(fixed());

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  for (n_arg=1, n_path=0; n_arg < arg_count; n_arg+=2, n_path++)
  {
    json_path_with_flags *c_path= paths + n_path;
    if (!c_path->parsed)
    {
      String *s_p= args[n_arg]->val_str(tmp_paths+n_path);
      if (!s_p)
        goto return_null;
      if (path_setup_nwc(&c_path->p,
                         def_path_charset(s_p->charset(), js->charset()),
                         (const uchar *) s_p->ptr(),
                         (const uchar *) s_p->ptr() + s_p->length()))
      {
        report_path_error(s_p, &c_path->p, n_arg);
        goto return_null;
      }
      c_path->parsed= c_path->constant;
    }
    if (args[n_arg]->null_value)
      goto return_null;

    json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                    (const uchar *) js->ptr() + js->length());
    je.killed_ptr= (uint32_t *) &thd->killed;

    c_path->cur_step= &c_path->p.steps;
    tmp_ptr= (json_path_step_t*)(c_path->p.steps.buffer);
    if (json_find_path(&je, &c_path->p,
                       &tmp_ptr, &json_depth_array))
    {
      if (je.s.error)
        goto js_error;

      goto return_null;
    }

    if (json_read_value(&je))
      goto js_error;

    str->length(0);
    str->set_charset(js->charset());
    if (str->reserve(js->length() + 8, 1024))
      goto return_null; /* Out of memory. */

    if (je.value_type == JSON_VALUE_ARRAY)
    {
      int n_items;
      if (json_skip_level_and_count(&je, &n_items))
        goto js_error;

      ar_end= je.s.c_str - je.sav_c_len;
      str_rest_len= js->length() - (ar_end - (const uchar *) js->ptr());
      str->q_append(js->ptr(), ar_end-(const uchar *) js->ptr());
      if (n_items)
        str->append(", ", 2);
      if (append_json_value(str, args[n_arg+1], &tmp_val))
        goto return_null; /* Out of memory. */

      if (str->reserve(str_rest_len, 1024))
        goto return_null; /* Out of memory. */
      str->q_append((const char *) ar_end, str_rest_len);
    }
    else
    {
      const uchar *c_from, *c_to;

      /* Wrap as an array. */
      str->q_append(js->ptr(), (const char *) je.value_begin - js->ptr());
      c_from= je.value_begin;

      if (je.value_type == JSON_VALUE_OBJECT)
      {
        if (json_skip_level(&je))
          goto js_error;
        c_to= je.s.c_str;
      }
      else
        c_to= je.value_end;

      if (str->append('[') ||
          str->append((const char *) c_from, c_to - c_from) ||
          str->append(", ", 2) ||
          append_json_value(str, args[n_arg+1], &tmp_val) ||
          str->append(']') ||
          str->append((const char *) je.s.c_str,
                      js->end() - (const char *) je.s.c_str))
        goto return_null; /* Out of memory. */
    }
    {
      /* Swap str and js. */
      if (str == &tmp_js)
      {
        str= js;
        js= &tmp_js;
      }
      else
      {
        js= str;
        str= &tmp_js;
      }
    }
  }

  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;
  if (json_nice(&je, str, Item_func_json_format::LOOSE))
    goto js_error;

  return str;

js_error:
  report_json_error(js, &je, 0);

return_null:
  null_value= 1;
  return 0;
}


String *Item_func_json_array_insert::val_str(String *str)
{
 String *js= args[0]->val_str(&tmp_js);
  uint n_arg, n_path;
  THD *thd;

  DBUG_ASSERT(fixed());

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  for (n_arg=1, n_path=0; n_arg < arg_count; n_arg+=2, n_path++)
  {
    json_path_with_flags *c_path= paths + n_path;
    const char *item_pos;
    int n_item, corrected_n_item;

    if (!c_path->parsed)
    {
      String *s_p= args[n_arg]->val_str(tmp_paths+n_path);
      if (!s_p)
        goto return_null;
      if (!s_p->charset())
         goto path_err;

      if (path_setup_nwc(&c_path->p,
                         def_path_charset(s_p->charset(), js->charset()),
                         (const uchar *) s_p->ptr(),
                         (const uchar *) s_p->ptr() + s_p->length()) ||
           (((json_path_step_t*) (c_path->p.steps.buffer)) +
                (c_path->p.last_step_idx) -1) < ((json_path_step_t*)(c_path->p.steps.buffer)) ||
           ((json_path_step_t*)(c_path->p.steps.buffer) + c_path->p.last_step_idx)->type != JSON_PATH_ARRAY)
      {
        if (c_path->p.s.error == 0)
          c_path->p.s.error= SHOULD_END_WITH_ARRAY;
path_err:
        report_path_error(s_p, &c_path->p, n_arg);

        goto return_null;
      }
      c_path->p.last_step_idx--;
    }
    if (args[n_arg]->null_value)
      goto return_null;

    json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                    (const uchar *) js->ptr() + js->length());
    je.killed_ptr= (uint32_t *) &thd->killed;

    c_path->cur_step= &c_path->p.steps;
    json_path_step_t *tmp_step= (json_path_step_t*)(c_path->cur_step->buffer);
    if (json_find_path(&je, &c_path->p, &tmp_step, &json_depth_array))
    {
      if (je.s.error)
        goto js_error;

      /* Can't find the array to insert. */
      continue;
    }

    if (json_read_value(&je))
      goto js_error;

    if (je.value_type != JSON_VALUE_ARRAY)
    {
      /* Must be an array. */
      continue;
    }

    item_pos= 0;
    n_item= 0;
    corrected_n_item= ((json_path_step_t*)(c_path->p.steps.buffer) +(c_path->p.last_step_idx))[1].n_item;
    if (corrected_n_item < 0)
    {
      int array_size;
      if (json_skip_array_and_count(&je, &array_size))
        goto js_error;
      corrected_n_item+= array_size + 1;
    }

    while (json_scan_next(&je) == 0 && je.state != JST_ARRAY_END)
    {
      DBUG_ASSERT(je.state == JST_VALUE);

      if (n_item == corrected_n_item)
      {
        item_pos= (const char *) je.s.c_str;
        break;
      }
      n_item++;

      if (json_read_value(&je) ||
          (!json_value_scalar(&je) && json_skip_level(&je)))
        goto js_error;
    }

    if (unlikely(je.s.error || *je.killed_ptr))
      goto js_error;

    str->length(0);
    str->set_charset(js->charset());
    if (item_pos)
    {
      my_ptrdiff_t size= item_pos - js->ptr();
      if (append_simple(str, js->ptr(), size))
      {
        my_error(ER_OUTOFMEMORY, MYF(0), (int) size);
        goto return_null; /* Out of memory. */
      }
      if (n_item > 0 && str->append(" ", 1))
      {
        my_error(ER_OUTOFMEMORY, MYF(0), 1);
        goto return_null; /* Out of memory. */
      }
      if (append_json_value(str, args[n_arg+1], &tmp_val))
      {
        my_error(ER_OUTOFMEMORY, MYF(0), tmp_val.length());
        goto return_null; /* Out of memory. */
      }
      if (str->append(",", 1))
      {
        my_error(ER_OUTOFMEMORY, MYF(0), 1);
        goto return_null; /* Out of memory. */
      }
      if (n_item == 0 && str->append(" ", 1))
      {
        my_error(ER_OUTOFMEMORY, MYF(0), 1);
        goto return_null; /* Out of memory. */
      }
      size= js->end() - item_pos;
      if (append_simple(str, item_pos, size))
      {
        my_error(ER_OUTOFMEMORY, MYF(0), (int) size);
        goto return_null; /* Out of memory. */
      }
    }
    else
    {
      my_ptrdiff_t size;
      /* Insert position wasn't found - append to the array. */
      DBUG_ASSERT(je.state == JST_ARRAY_END);
      item_pos= (const char *) (je.s.c_str - je.sav_c_len);
      size= item_pos - js->ptr();
      if (append_simple(str, js->ptr(), size))
      {
        my_error(ER_OUTOFMEMORY, MYF(0), (int) size);
        goto return_null; /* Out of memory. */
      }
      if (n_item > 0 && str->append(", ", 2))
      {
        my_error(ER_OUTOFMEMORY, MYF(0), 2);
        goto return_null; /* Out of memory. */
      }
      if (append_json_value(str, args[n_arg+1], &tmp_val))
      {
        my_error(ER_OUTOFMEMORY, MYF(0), tmp_val.length());
        goto return_null; /* Out of memory. */
      }
      size= js->end() - item_pos;
      if (append_simple(str, item_pos, size))
      {
         my_error(ER_OUTOFMEMORY, MYF(0), (int) size);
         goto return_null; /* Out of memory. */
      }
    }

    {
      /* Swap str and js. */
      if (str == &tmp_js)
      {
        str= js;
        js= &tmp_js;
      }
      else
      {
        js= str;
        str= &tmp_js;
      }
    }
  }

  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;
  if (json_nice(&je, str, Item_func_json_format::LOOSE))
    goto js_error;

  return str;

js_error:
  report_json_error(js, &je, 0);
return_null:
  thd->check_killed(); // to get the error message right
  null_value= 1;
  return 0;
}


String *Item_func_json_object::val_str(String *str)
{
  DBUG_ASSERT(fixed());
  uint n_arg;

  str->length(0);
  str->set_charset(collation.collation);

  if (str->append('{') ||
      (arg_count > 0 &&
       (append_json_keyname(str, args[0], &tmp_val) ||
        append_json_value(str, args[1], &tmp_val))))
    goto err_return;

  for (n_arg=2; n_arg < arg_count; n_arg+=2)
  {
    if (str->append(", ", 2) ||
        append_json_keyname(str, args[n_arg], &tmp_val) ||
        append_json_value(str, args[n_arg+1], &tmp_val))
      goto err_return;
  }

  if (str->append('}'))
    goto err_return;

  if (result_limit == 0)
    result_limit= current_thd->variables.max_allowed_packet;

  if (str->length() <= result_limit)
    return str;

  push_warning_printf(current_thd, Sql_condition::WARN_LEVEL_WARN,
      ER_WARN_ALLOWED_PACKET_OVERFLOWED,
      ER_THD(current_thd, ER_WARN_ALLOWED_PACKET_OVERFLOWED),
      func_name(), result_limit);

err_return:
  /*TODO: Launch out of memory error. */
  null_value= 1;
  return NULL;
}


static int do_merge(String *str, json_engine_t *je1, json_engine_t *je2)
{
  DBUG_EXECUTE_IF("json_check_min_stack_requirement",
                  return dbug_json_check_min_stack_requirement(););
  if (check_stack_overrun(current_thd, STACK_MIN_SIZE , NULL))
    return 1;

  if (json_read_value(je1) || json_read_value(je2))
    return 1;

  if (je1->value_type == JSON_VALUE_OBJECT &&
      je2->value_type == JSON_VALUE_OBJECT)
  {
    json_engine_t sav_je1= *je1;
    json_engine_t sav_je2= *je2;

    int first_key= 1;
    json_string_t key_name;
  
    json_string_set_cs(&key_name, je1->s.cs);

    if (str->append('{'))
      return 3;
    while (json_scan_next(je1) == 0 &&
           je1->state != JST_OBJ_END)
    {
      const uchar *key_start, *key_end;
      /* Loop through the Json_1 keys and compare with the Json_2 keys. */
      DBUG_ASSERT(je1->state == JST_KEY);
      key_start= je1->s.c_str;
      do
      {
        key_end= je1->s.c_str;
      } while (json_read_keyname_chr(je1) == 0);

      if (unlikely(je1->s.error))
        return 1;

      if (first_key)
        first_key= 0;
      else
      {
        if (str->append(", ", 2))
          return 3;
        *je2= sav_je2;
      }

      if (str->append('"') ||
          append_simple(str, key_start, key_end - key_start) ||
          str->append("\":", 2))
        return 3;

      while (json_scan_next(je2) == 0 &&
          je2->state != JST_OBJ_END)
      {
        int ires;
        DBUG_ASSERT(je2->state == JST_KEY);
        json_string_set_str(&key_name, key_start, key_end);
        if (!json_key_matches(je2, &key_name))
        {
          if (je2->s.error || json_skip_key(je2))
            return 2;
          continue;
        }

        /* Json_2 has same key as Json_1. Merge them. */
        if ((ires= do_merge(str, je1, je2)))
          return ires;
        goto merged_j1;
      }
      if (unlikely(je2->s.error))
        return 2;

      key_start= je1->s.c_str;
      /* Just append the Json_1 key value. */
      if (json_skip_key(je1))
        return 1;
      if (append_simple(str, key_start, je1->s.c_str - key_start))
        return 3;

merged_j1:
      continue;
    }

    *je2= sav_je2;
    /*
      Now loop through the Json_2 keys.
      Skip if there is same key in Json_1
    */
    while (json_scan_next(je2) == 0 &&
           je2->state != JST_OBJ_END)
    {
      const uchar *key_start, *key_end;
      DBUG_ASSERT(je2->state == JST_KEY);
      key_start= je2->s.c_str;
      do
      {
        key_end= je2->s.c_str;
      } while (json_read_keyname_chr(je2) == 0);

      if (unlikely(je2->s.error))
        return 1;

      *je1= sav_je1;
      while (json_scan_next(je1) == 0 &&
             je1->state != JST_OBJ_END)
      {
        DBUG_ASSERT(je1->state == JST_KEY);
        json_string_set_str(&key_name, key_start, key_end);
        if (!json_key_matches(je1, &key_name))
        {
          if (unlikely(je1->s.error || json_skip_key(je1)))
            return 2;
          continue;
        }
        if (json_skip_key(je2) || json_skip_level(je1))
          return 1;
        goto continue_j2;
      }

      if (unlikely(je1->s.error))
        return 2;

      if (first_key)
        first_key= 0;
      else if (str->append(", ", 2))
        return 3;

      if (json_skip_key(je2))
        return 1;

      if (str->append('"') ||
          append_simple(str, key_start, je2->s.c_str - key_start))
        return 3;

continue_j2:
      continue;
    }

    if (str->append('}'))
      return 3;
  }
  else
  {
    const uchar *end1, *beg1, *end2, *beg2;
    int n_items1=1, n_items2= 1;

    beg1= je1->value_begin;

    /* Merge as a single array. */
    if (je1->value_type == JSON_VALUE_ARRAY)
    {
      if (json_skip_level_and_count(je1, &n_items1))
        return 1;

      end1= je1->s.c_str - je1->sav_c_len;
    }
    else
    {
      if (str->append('['))
        return 3;
      if (je1->value_type == JSON_VALUE_OBJECT)
      {
        if (json_skip_level(je1))
          return 1;
        end1= je1->s.c_str;
      }
      else
        end1= je1->value_end;
    }

    if (str->append((const char*) beg1, end1 - beg1))
      return 3;

    if (json_value_scalar(je2))
    {
      beg2= je2->value_begin;
      end2= je2->value_end;
    }
    else
    {
      if (je2->value_type == JSON_VALUE_OBJECT)
      {
        beg2= je2->value_begin;
        if (json_skip_level(je2))
          return 2;
      }
      else
      {
        beg2= je2->s.c_str;
        if (json_skip_level_and_count(je2, &n_items2))
          return 2;
      }
      end2= je2->s.c_str;
    }

    if ((n_items1 && n_items2 && str->append(", ", 2)) ||
        str->append((const char*) beg2, end2 - beg2))
      return 3;

    if (je2->value_type != JSON_VALUE_ARRAY &&
        str->append(']'))
      return 3;
  }

  return 0;
}

bool Item_func_json_merge::fix_length_and_dec(THD *thd)
{
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je2.stack,
                              sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  return Item_func_json_array::fix_length_and_dec(thd);
}


String *Item_func_json_merge::val_str(String *str)
{
  DBUG_ASSERT(fixed());
  String *js1= args[0]->val_json(&tmp_js1), *js2=NULL;
  uint n_arg;
  THD *thd;

  if (args[0]->null_value)
    goto null_return;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  for (n_arg=1; n_arg < arg_count; n_arg++)
  {
    str->set_charset(js1->charset());
    str->length(0);

    js2= args[n_arg]->val_json(&tmp_js2);
    if (args[n_arg]->null_value)
      goto null_return;

    json_scan_start(&je, js1->charset(),(const uchar *) js1->ptr(),
                    (const uchar *) js1->ptr() + js1->length());
    je.killed_ptr= (uint32_t *) &thd->killed;

    json_scan_start(&je2, js2->charset(),(const uchar *) js2->ptr(),
                    (const uchar *) js2->ptr() + js2->length());
    je2.killed_ptr= (uint32_t *) &thd->killed;

    if (do_merge(str, &je, &je2))
      goto error_return;

    {
      /* Swap str and js1. */
      if (str == &tmp_js1)
      {
        str= js1;
        js1= &tmp_js1;
      }
      else
      {
        js1= str;
        str= &tmp_js1;
      }
    }
  }

  json_scan_start(&je, js1->charset(),(const uchar *) js1->ptr(),
                  (const uchar *) js1->ptr() + js1->length());
  je.killed_ptr= (uint32_t *) &thd->killed;

  if (json_nice(&je, str, Item_func_json_format::LOOSE))
    goto error_return;

  null_value= 0;
  return str;

error_return:
  if (je.s.error)
    report_json_error(js1, &je, 0);
  if (je2.s.error)
    report_json_error(js2, &je2, n_arg);
null_return:
  null_value= 1;
  return NULL;
}


static int copy_value_patch(String *str, json_engine_t *je)
{
  int first_key= 1;

  DBUG_EXECUTE_IF("json_check_min_stack_requirement",
                  return dbug_json_check_min_stack_requirement(););
  if (check_stack_overrun(current_thd, STACK_MIN_SIZE , NULL))
    return 1;

  if (je->value_type != JSON_VALUE_OBJECT)
  {
    const uchar *beg, *end;

    beg= je->value_begin;

    if (!json_value_scalar(je))
    {
      if (json_skip_level(je))
        return 1;
      end= je->s.c_str;
    }
    else
      end= je->value_end;

    if (append_simple(str, beg, end-beg))
      return 1;

    return 0;
  }
  /* JSON_VALUE_OBJECT */

  if (str->append('{'))
    return 1;
  while (json_scan_next(je) == 0 && je->state != JST_OBJ_END)
  {
    const uchar *key_start;
    /* Loop through the Json_1 keys and compare with the Json_2 keys. */
    DBUG_ASSERT(je->state == JST_KEY);
    key_start= je->s.c_str;

    if (json_read_value(je))
      return 1;

    if (je->value_type == JSON_VALUE_NULL)
      continue;

    if (!first_key)
    {
      if (str->append(", ", 2))
        return 3;
    }
    else
      first_key= 0;

    if (str->append('"') ||
        append_simple(str, key_start, je->value_begin - key_start) ||
        copy_value_patch(str, je))
      return 1;
  }
  if (str->append('}'))
    return 1;

  return 0;
}


static int do_merge_patch(String *str, json_engine_t *je1, json_engine_t *je2,
                          bool *empty_result)
{
  DBUG_EXECUTE_IF("json_check_min_stack_requirement",
                  return dbug_json_check_min_stack_requirement(););
  if (check_stack_overrun(current_thd, STACK_MIN_SIZE , NULL))
    return 1;

  if (json_read_value(je1) || json_read_value(je2))
    return 1;

  if (je1->value_type == JSON_VALUE_OBJECT &&
      je2->value_type == JSON_VALUE_OBJECT)
  {
    json_engine_t sav_je1= *je1;
    json_engine_t sav_je2= *je2;

    int first_key= 1;
    json_string_t key_name;
    size_t sav_len;
    bool mrg_empty;

    *empty_result= FALSE;
    json_string_set_cs(&key_name, je1->s.cs);

    if (str->append('{'))
      return 3;

    while (json_scan_next(je1) == 0 &&
           je1->state != JST_OBJ_END)
    {
      const uchar *key_start, *key_end;
      /* Loop through the Json_1 keys and compare with the Json_2 keys. */
      DBUG_ASSERT(je1->state == JST_KEY);
      key_start= je1->s.c_str;
      do
      {
        key_end= je1->s.c_str;
      } while (json_read_keyname_chr(je1) == 0);

      if (je1->s.error)
        return 1;

      sav_len= str->length();

      if (!first_key)
      {
        if (str->append(", ", 2))
          return 3;
        *je2= sav_je2;
      }

      if (str->append('"') ||
          append_simple(str, key_start, key_end - key_start) ||
          str->append("\":", 2))
        return 3;

      while (json_scan_next(je2) == 0 &&
          je2->state != JST_OBJ_END)
      {
        int ires;
        DBUG_ASSERT(je2->state == JST_KEY);
        json_string_set_str(&key_name, key_start, key_end);
        if (!json_key_matches(je2, &key_name))
        {
          if (je2->s.error || json_skip_key(je2))
            return 2;
          continue;
        }

        /* Json_2 has same key as Json_1. Merge them. */
        if ((ires= do_merge_patch(str, je1, je2, &mrg_empty)))
          return ires;

        if (mrg_empty)
          str->length(sav_len);
        else
          first_key= 0;

        goto merged_j1;
      }

      if (je2->s.error)
        return 2;

      key_start= je1->s.c_str;
      /* Just append the Json_1 key value. */
      if (json_skip_key(je1))
        return 1;
      if (append_simple(str, key_start, je1->s.c_str - key_start))
        return 3;
      first_key= 0;

merged_j1:
      continue;
    }

    *je2= sav_je2;
    /*
      Now loop through the Json_2 keys.
      Skip if there is same key in Json_1
    */
    while (json_scan_next(je2) == 0 &&
           je2->state != JST_OBJ_END)
    {
      const uchar *key_start, *key_end;
      DBUG_ASSERT(je2->state == JST_KEY);
      key_start= je2->s.c_str;
      do
      {
        key_end= je2->s.c_str;
      } while (json_read_keyname_chr(je2) == 0);

      if (je2->s.error)
        return 1;

      *je1= sav_je1;
      while (json_scan_next(je1) == 0 &&
             je1->state != JST_OBJ_END)
      {
        DBUG_ASSERT(je1->state == JST_KEY);
        json_string_set_str(&key_name, key_start, key_end);
        if (!json_key_matches(je1, &key_name))
        {
          if (je1->s.error || json_skip_key(je1))
            return 2;
          continue;
        }
        if (json_skip_key(je2) ||
            json_skip_level(je1))
          return 1;
        goto continue_j2;
      }

      if (je1->s.error)
        return 2;


      sav_len= str->length();

      if (!first_key && str->append(", ", 2))
        return 3;

      if (str->append('"') ||
          append_simple(str, key_start, key_end - key_start) ||
          str->append("\":", 2))
        return 3;

      if (json_read_value(je2))
        return 1;

      if (je2->value_type == JSON_VALUE_NULL)
        str->length(sav_len);
      else
      {
        if (copy_value_patch(str, je2))
          return 1;
        first_key= 0;
      }

continue_j2:
      continue;
    }

    if (str->append('}'))
      return 3;
  }
  else
  {
    if (!json_value_scalar(je1) && json_skip_level(je1))
      return 1;

    *empty_result= je2->value_type == JSON_VALUE_NULL;
    if (!(*empty_result) && copy_value_patch(str, je2))
      return 1;
  }

  return 0;
}


String *Item_func_json_merge_patch::val_str(String *str)
{
  DBUG_ASSERT(fixed());
  String *js1= args[0]->val_json(&tmp_js1), *js2=NULL;
  uint n_arg;
  bool empty_result, merge_to_null;
  THD *thd= current_thd;

  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  /* To report errors properly if some JSON is invalid. */
  je.s.error= je2.s.error= 0;
  merge_to_null= args[0]->null_value;

  for (n_arg=1; n_arg < arg_count; n_arg++)
  {
    js2= args[n_arg]->val_json(&tmp_js2);
    if (args[n_arg]->null_value)
    {
      merge_to_null= true;
      goto cont_point;
    }

    json_scan_start(&je2, js2->charset(),(const uchar *) js2->ptr(),
                    (const uchar *) js2->ptr() + js2->length());
    je2.killed_ptr= (uint32_t *) &thd->killed;

    if (merge_to_null)
    {
      if (json_read_value(&je2))
        goto error_return;
      if (je2.value_type == JSON_VALUE_OBJECT)
        goto cont_point;

      merge_to_null= false;
      str->set(js2->ptr(), js2->length(), js2->charset());
      goto cont_point;
    }

    str->set_charset(js1->charset());
    str->length(0);


    json_scan_start(&je, js1->charset(),(const uchar *) js1->ptr(),
                    (const uchar *) js1->ptr() + js1->length());
    je.killed_ptr= (uint32_t *) &thd->killed;

    if (do_merge_patch(str, &je, &je2, &empty_result))
      goto error_return;

    if (empty_result)
      str->append(STRING_WITH_LEN("null"));

cont_point:
    {
      /* Swap str and js1. */
      if (str == &tmp_js1)
      {
        str= js1;
        js1= &tmp_js1;
      }
      else
      {
        js1= str;
        str= &tmp_js1;
      }
    }
  }

  if (merge_to_null)
    goto null_return;

  json_scan_start(&je, js1->charset(),(const uchar *) js1->ptr(),
                  (const uchar *) js1->ptr() + js1->length());
  je.killed_ptr= (uint32_t *) &thd->killed;
  if (json_nice(&je, str, Item_func_json_format::LOOSE))
    goto error_return;

  null_value= 0;
  return str;

error_return:
  if (je.s.error)
    report_json_error(js1, &je, 0);
  if (je2.s.error)
    report_json_error(js2, &je2, n_arg);
null_return:
  null_value= 1;
  return NULL;
}


bool Item_func_json_length::fix_length_and_dec(THD *thd)
{
  if (arg_count > 1)
    path.set_constant_flag(args[1]->const_item());
  set_maybe_null();
  max_length= 10;

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array,
                              sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &(path.p.steps),
                              sizeof(json_path_step_t), NULL,
                                 JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack,
                              sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  return FALSE;
}


longlong Item_func_json_length::val_int()
{
  String *js= args[0]->val_json(&tmp_js);
  json_path_step_t *tmp_ptr= NULL;
  uint length= 0;
  int err;
  THD *thd;

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;

  if (arg_count > 1)
  {
    /* Path specified - let's apply it. */
    if (!path.parsed)
    {
      String *s_p= args[1]->val_str(&tmp_path);
      if (!s_p)
        goto null_return;
      if (path_setup_nwc(&path.p,
                         def_path_charset(s_p->charset(), js->charset()),
                         (const uchar *) s_p->ptr(),
                         (const uchar *) s_p->ptr() + s_p->length()))
      {
        report_path_error(s_p, &path.p, 1);
        goto null_return;
      }
      path.parsed= path.constant;
    }
    if (args[1]->null_value)
      goto null_return;

    path.cur_step= &path.p.steps;
    tmp_ptr= (json_path_step_t*)(path.cur_step->buffer);
    if (json_find_path(&je, &path.p, &tmp_ptr, &json_depth_array))
    {
      if (je.s.error)
        goto err_return;
      goto null_return;
    }
  }
  

  if (json_read_value(&je))
    goto err_return;

  if (json_value_scalar(&je))
    return 1;

  while (!(err= json_scan_next(&je)) &&
         je.state != JST_OBJ_END && je.state != JST_ARRAY_END)
  {
    switch (je.state)
    {
    case JST_VALUE:
    case JST_KEY:
      length++;
      break;
    case JST_OBJ_START:
    case JST_ARRAY_START:
      if (json_skip_level(&je))
        goto err_return;
      break;
    default:
      break;
    };
  }

  if (!err)
  {
    /* Parse to the end of the JSON just to check it's valid. */
    while (json_scan_next(&je) == 0) {}
  }

  if (likely(!je.s.error))
    return length;

err_return:
  report_json_error(js, &je, 0);
null_return:
  null_value= 1;
  return 0;
}

bool Item_func_json_depth::fix_length_and_dec(THD *thd)
{
  max_length= 10;

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  return false;
}

longlong Item_func_json_depth::val_int()
{
  String *js= args[0]->val_json(&tmp_js);
  uint depth= 0, c_depth= 0;
  bool inc_depth= TRUE;
  THD *thd;

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;

  do
  {
    switch (je.state)
    {
    case JST_VALUE:
    case JST_KEY:
      if (inc_depth)
      {
        c_depth++;
        inc_depth= FALSE;
        if (c_depth > depth)
          depth= c_depth;
      }
      break;
    case JST_OBJ_START:
    case JST_ARRAY_START:
      inc_depth= TRUE;
      break;
    case JST_OBJ_END:
    case JST_ARRAY_END:
      if (!inc_depth)
        c_depth--;
      inc_depth= FALSE;
      break;
    default:
      break;
    }
  } while (json_scan_next(&je) == 0);

  if (likely(!je.s.error))
    return depth;

  report_json_error(js, &je, 0);
  null_value= 1;
  return 0;
}


bool Item_func_json_type::fix_length_and_dec(THD *thd)
{
  collation.set(&my_charset_utf8mb3_general_ci);
  max_length= 12 * collation.collation->mbmaxlen;
  set_maybe_null();

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  return FALSE;
}


String *Item_func_json_type::val_str(String *str)
{
  String *js= args[0]->val_json(&tmp_js);
  const char *type;

  if ((null_value= args[0]->null_value))
    return 0;

  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &current_thd->killed;

  if (json_read_value(&je))
    goto error;

  switch (je.value_type)
  {
  case JSON_VALUE_OBJECT:
    type= "OBJECT";
    break;
  case JSON_VALUE_ARRAY:
    type= "ARRAY";
    break;
  case JSON_VALUE_STRING:
    type= "STRING";
    break;
  case JSON_VALUE_NUMBER:
    type= (je.num_flags & JSON_NUM_FRAC_PART) ?  "DOUBLE" : "INTEGER";
    break;
  case JSON_VALUE_TRUE:
  case JSON_VALUE_FALSE:
    type= "BOOLEAN";
    break;
  default:
    type= "NULL";
    break;
  }

  /* ensure the json is at least valid. */
  while(json_scan_next(&je) == 0) {}

  if (je.s.error)
    goto error;

  str->set(type, strlen(type), &my_charset_utf8mb3_general_ci);
  return str;

error:
  report_json_error(js, &je, 0);
  null_value= 1;
  return 0;
}


bool Item_func_json_insert::fix_length_and_dec(THD *thd)
{
  uint n_arg;
  ulonglong char_length;

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  collation.set(args[0]->collation);
  char_length= args[0]->max_char_length();

  for (uint n_arg=1, n_path=0; n_arg < arg_count; n_arg+=2, n_path++)
  {
    json_path_with_flags *c_path= paths + n_path;
    mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                                &c_path->p.steps,
                                sizeof(json_path_step_t),
                                NULL, JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  }

  for (n_arg= 1; n_arg < arg_count; n_arg+= 2)
  {
    paths[n_arg/2].set_constant_flag(args[n_arg]->const_item());
    /*
      In the resulting JSON we can insert the property
      name from the path, and the value itself.
    */
    char_length+= args[n_arg/2]->max_char_length() + 6;
    char_length+= args[n_arg/2+1]->max_char_length() + 4;
  }

  fix_char_length_ulonglong(char_length);
  set_maybe_null();
  return FALSE;
}


String *Item_func_json_insert::val_str(String *str)
{
  String *js= args[0]->val_json(&tmp_js);
  json_path_step_t *tmp_ptr= NULL;
  uint n_arg, n_path;
  json_string_t key_name;
  THD *thd;

  DBUG_ASSERT(fixed());

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  str->set_charset(collation.collation);
  tmp_js.set_charset(collation.collation);
  json_string_set_cs(&key_name, collation.collation);

  for (n_arg=1, n_path=0; n_arg < arg_count; n_arg+=2, n_path++)
  {
    json_path_with_flags *c_path= paths + n_path;
    const char *v_to;
    json_path_step_t *lp= NULL, *last_step=NULL, *initial_step= NULL;
    int corrected_n_item;

    if (!c_path->parsed)
    {
      String *s_p= args[n_arg]->val_str(tmp_paths+n_path);
      if (s_p)
      {
        if (path_setup_nwc(&c_path->p,
                           def_path_charset(s_p->charset(), js->charset()),
                           (const uchar *) s_p->ptr(),
                           (const uchar *) s_p->ptr() + s_p->length()))
        {
          report_path_error(s_p, &c_path->p, n_arg);
          goto return_null;
        }

        /* We search to the last step. */
        c_path->p.last_step_idx--;
      }
      else
        goto return_null;
      c_path->parsed= c_path->constant;
    }
    if (args[n_arg]->null_value)
      goto return_null;

    json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                    (const uchar *) js->ptr() + js->length());
    je.killed_ptr= (uint32_t *) &thd->killed;

    initial_step= (json_path_step_t*)(c_path->p.steps.buffer);
    if (c_path->p.last_step_idx < 0)
    {
      last_step= (json_path_step_t*)(c_path->p.steps.buffer)-1;
    }
    else
    {
      last_step= (json_path_step_t*)(c_path->p.steps.buffer) + (c_path->p.last_step_idx);
    }
    if (last_step < initial_step)
      goto v_found;

    c_path->cur_step= &(c_path->p.steps);
    tmp_ptr= initial_step;
    if (last_step >= initial_step &&
        json_find_path(&je, &c_path->p, &tmp_ptr, &json_depth_array))
    {
      if (je.s.error)
        goto js_error;
      continue;
    }

    if (json_read_value(&je))
      goto js_error;

    lp= (json_path_step_t*)
        (c_path->p.steps.buffer)+(c_path->p.last_step_idx+1);
    if (lp->type & JSON_PATH_ARRAY)
    {
      int n_item= 0;

      if (je.value_type != JSON_VALUE_ARRAY)
      {
        const uchar *v_from= je.value_begin;
        int do_array_autowrap;

        if (mode_insert)
        {
          if (mode_replace)
            do_array_autowrap= lp->n_item > 0;
          else
          {
            if (lp->n_item == 0)
              continue;
            do_array_autowrap= 1;
          }
        }
        else
        {
          if (lp->n_item)
            continue;
          do_array_autowrap= 0;
        }


        str->length(0);
        /* Wrap the value as an array. */
        if (append_simple(str, js->ptr(), (const char *) v_from - js->ptr()) ||
            (do_array_autowrap && str->append('[')))
          goto js_error; /* Out of memory. */

        if (je.value_type == JSON_VALUE_OBJECT)
        {
          if (json_skip_level(&je))
            goto js_error;
        }

        if ((do_array_autowrap &&
             (append_simple(str, v_from, je.s.c_str - v_from) ||
              str->append(", ", 2))) ||
            append_json_value(str, args[n_arg+1], &tmp_val) ||
            (do_array_autowrap && str->append(']')) ||
            append_simple(str, je.s.c_str, js->end()-(const char *) je.s.c_str))
          goto js_error; /* Out of memory. */

        goto continue_point;
      }
      corrected_n_item= lp->n_item;
      if (corrected_n_item < 0)
      {
        int array_size;
        if (json_skip_array_and_count(&je, &array_size))
          goto js_error;
        corrected_n_item+= array_size;
      }

      while (json_scan_next(&je) == 0 && je.state != JST_ARRAY_END)
      {
        switch (je.state)
        {
        case JST_VALUE:
          if (n_item == corrected_n_item)
            goto v_found;
          n_item++;
          if (json_skip_array_item(&je))
            goto js_error;
          break;
        default:
          break;
        }
      }

      if (unlikely(je.s.error))
        goto js_error;

      if (!mode_insert)
        continue;

      v_to= (const char *) (je.s.c_str - je.sav_c_len);
      str->length(0);
      if (append_simple(str, js->ptr(), v_to - js->ptr()) ||
          (n_item > 0 && str->append(", ", 2)) ||
          append_json_value(str, args[n_arg+1], &tmp_val) ||
          append_simple(str, v_to, js->end() - v_to))
        goto js_error; /* Out of memory. */
    }
    else /*JSON_PATH_KEY*/
    {
      uint n_key= 0;

      if (je.value_type != JSON_VALUE_OBJECT)
        continue;

      while (json_scan_next(&je) == 0 && je.state != JST_OBJ_END)
      {
        switch (je.state)
        {
        case JST_KEY:
          json_string_set_str(&key_name, lp->key, lp->key_end);
          if (json_key_matches(&je, &key_name))
            goto v_found;
          n_key++;
          if (json_skip_key(&je))
            goto js_error;
          break;
        default:
          break;
        }
      }

      if (unlikely(je.s.error))
        goto js_error;

      if (!mode_insert)
        continue;

      v_to= (const char *) (je.s.c_str - je.sav_c_len);
      str->length(0);
      if (append_simple(str, js->ptr(), v_to - js->ptr()) ||
          (n_key > 0 && str->append(", ", 2)) ||
          str->append('"') ||
          append_simple(str, lp->key, lp->key_end - lp->key) ||
          str->append("\":", 2) ||
          append_json_value(str, args[n_arg+1], &tmp_val) ||
          append_simple(str, v_to, js->end() - v_to))
        goto js_error; /* Out of memory. */
    }

    goto continue_point;

v_found:

    if (!mode_replace)
      continue;

    if (json_read_value(&je))
      goto js_error;

    v_to= (const char *) je.value_begin;
    str->length(0);
    if (!json_value_scalar(&je))
    {
      if (json_skip_level(&je))
        goto js_error;
    }

    if (append_simple(str, js->ptr(), v_to - js->ptr()) ||
        append_json_value(str, args[n_arg+1], &tmp_val) ||
        append_simple(str, je.s.c_str, js->end()-(const char *) je.s.c_str))
      goto js_error; /* Out of memory. */
continue_point:
    {
      /* Swap str and js. */
      if (str == &tmp_js)
      {
        str= js;
        js= &tmp_js;
      }
      else
      {
        js= str;
        str= &tmp_js;
      }
    }
  }

  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;
  if (json_nice(&je, str, Item_func_json_format::LOOSE))
    goto js_error;

  return str;

js_error:
  report_json_error(js, &je, 0);
return_null:
  null_value= 1;
  return 0;
}


bool Item_func_json_remove::fix_length_and_dec(THD *thd)
{
  collation.set(args[0]->collation);
  max_length= args[0]->max_length;

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  for (uint n_arg=1, n_path=0; n_arg < arg_count; n_arg++, n_path++)
  {
    json_path_with_flags *c_path= paths + n_path;
    mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                                &c_path->p.steps, sizeof(json_path_step_t),
                                NULL, JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  }
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  mark_constant_paths(paths, args+1, arg_count-1);
  set_maybe_null();

  return FALSE;
}


String *Item_func_json_remove::val_str(String *str)
{
  String *js= args[0]->val_json(&tmp_js);
  json_path_step_t *tmp_ptr= NULL;
  uint n_arg, n_path;
  json_string_t key_name;
  THD *thd;

  DBUG_ASSERT(fixed());

  if (!js || args[0]->null_value)
    goto null_return;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  str->set_charset(js->charset());
  json_string_set_cs(&key_name, js->charset());

  for (n_arg=1, n_path=0; n_arg < arg_count; n_arg++, n_path++)
  {
    json_path_with_flags *c_path= paths + n_path;
    const char *rem_start= 0, *rem_end;
    json_path_step_t *lp;
    int n_item= 0;

    if (!c_path->parsed)
    {
      String *s_p= args[n_arg]->val_str(tmp_paths+n_path);
      st_json_path_step_t* last_step= NULL, *initial_step= NULL;
      if (s_p)
      {
        if (path_setup_nwc(&c_path->p,
                           def_path_charset(s_p->charset(), js->charset()),
                           (const uchar *) s_p->ptr(),
                           (const uchar *) s_p->ptr() + s_p->length()))
        {
          report_path_error(s_p, &c_path->p, n_arg);
          goto null_return;
        }

        /* We search to the last step. */
        c_path->p.last_step_idx--;
        initial_step= (json_path_step_t*)(c_path->p.steps.buffer);

        if (c_path->p.last_step_idx < 0)
        {
          last_step= (json_path_step_t*)(c_path->p.steps.buffer)-1;
        }
        else
        {
         last_step= (json_path_step_t*)(c_path->p.steps.buffer) + (c_path->p.last_step_idx);
        }

        if (last_step < initial_step)
        {
          c_path->p.s.error= TRIVIAL_PATH_NOT_ALLOWED;
          report_path_error(s_p, &c_path->p, n_arg);
          goto null_return;
        }
      }
      else
        goto null_return;
      c_path->parsed= c_path->constant;
    }
    if (args[n_arg]->null_value)
      goto null_return;

    json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                    (const uchar *) js->ptr() + js->length());
    je.killed_ptr= (uint32_t *) &thd->killed;

    c_path->cur_step= &(c_path->p.steps);
    tmp_ptr= (json_path_step_t*)(c_path->p.steps.buffer);

    if (json_find_path(&je, &c_path->p, &tmp_ptr, &json_depth_array))
    {
      if (je.s.error)
        goto js_error;
      continue;
    }

    if (json_read_value(&je))
      goto js_error;

    lp= (json_path_step_t*)
            (c_path->p.steps.buffer)+(c_path->p.last_step_idx+1);

    if (lp->type & JSON_PATH_ARRAY)
    {
      int corrected_n_item;
      if (je.value_type != JSON_VALUE_ARRAY)
        continue;

      corrected_n_item= lp->n_item;
      if (corrected_n_item < 0)
      {
        int array_size;
        if (json_skip_array_and_count(&je, &array_size))
          goto js_error;
        corrected_n_item+= array_size;
      }

      while (json_scan_next(&je) == 0 && je.state != JST_ARRAY_END)
      {
        switch (je.state)
        {
        case JST_VALUE:
          if (n_item == corrected_n_item)
          {
            rem_start= (const char *) (je.s.c_str -
                         (n_item ? je.sav_c_len : 0));
            goto v_found;
          }
          n_item++;
          if (json_skip_array_item(&je))
            goto js_error;
          break;
        default:
          break;
        }
      }

      if (unlikely(je.s.error))
        goto js_error;

      continue;
    }
    else /*JSON_PATH_KEY*/
    {
      if (je.value_type != JSON_VALUE_OBJECT)
        continue;

      while (json_scan_next(&je) == 0 && je.state != JST_OBJ_END)
      {
        switch (je.state)
        {
        case JST_KEY:
          if (n_item == 0)
            rem_start= (const char *) (je.s.c_str - je.sav_c_len);
          json_string_set_str(&key_name, lp->key, lp->key_end);
          if (json_key_matches(&je, &key_name))
            goto v_found;

          if (json_skip_key(&je))
            goto js_error;

          rem_start= (const char *) je.s.c_str;
          n_item++;
          break;
        default:
          break;
        }
      }

      if (unlikely(je.s.error))
        goto js_error;

      continue;
    }

v_found:

    if (json_skip_key(&je) || json_scan_next(&je))
      goto js_error;

    rem_end= (je.state == JST_VALUE && n_item == 0) ? 
      (const char *) je.s.c_str : (const char *) (je.s.c_str - je.sav_c_len);

    str->length(0);

    if (append_simple(str, js->ptr(), rem_start - js->ptr()) ||
        (je.state == JST_KEY && n_item > 0 && str->append(",", 1)) ||
        append_simple(str, rem_end, js->end() - rem_end))
          goto js_error; /* Out of memory. */

    {
      /* Swap str and js. */
      if (str == &tmp_js)
      {
        str= js;
        js= &tmp_js;
      }
      else
      {
        js= str;
        str= &tmp_js;
      }
    }
  }

  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;
  if (json_nice(&je, str, Item_func_json_format::LOOSE))
    goto js_error;

  null_value= 0;
  return str;

js_error:
  report_json_error(js, &je, 0);
null_return:
  null_value= 1;
  return 0;
}


bool Item_func_json_keys::fix_length_and_dec(THD *thd)
{
  collation.set(args[0]->collation);
  max_length= args[0]->max_length;

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &path.p.steps, sizeof(json_path_step_t), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  set_maybe_null();
  if (arg_count > 1)
    path.set_constant_flag(args[1]->const_item());

  return FALSE;
}


/*
  That function is for Item_func_json_keys::val_str exclusively.
  It utilizes the fact the resulting string is in specific format:
        ["key1", "key2"...]
*/
static int check_key_in_list(String *res,
                             const uchar *key, int key_len)
{
  const uchar *c, *end;

  if (!res || res->length() < 2)
    return 0;

  c= (const uchar *) res->ptr() + 1;
  end= (const uchar *) res->end();

  while (c < end)
  {
    while (c < end && *c != '"')
      c++;
    if (c >= end)
      break;
    c++;

    const uchar *key_start= c;
    int n_char= 0;
    while (c + n_char < end && c[n_char] != '"')
    {
      n_char++;
    }

    if (n_char == key_len &&
        (key_len == 0 || memcmp(key_start, key, key_len) == 0))
      return 1;

    c+= n_char + 1;
  }
  return 0;
}


String *Item_func_json_keys::val_str(String *str)
{
  String *js= args[0]->val_json(&tmp_js);
  json_path_step_t *tmp_ptr= NULL;
  uint n_keys= 0;
  THD *thd;

  if ((args[0]->null_value))
    goto null_return;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  json_scan_start(&je, js->charset(),(const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;

  if (arg_count < 2)
    goto skip_search;

  if (!path.parsed)
  {
    String *s_p= args[1]->val_str(&tmp_path);
    if (!s_p)
      goto null_return;
    if (path_setup_nwc(&path.p,
                       def_path_charset(s_p->charset(), js->charset()),
                       (const uchar *) s_p->ptr(),
                       (const uchar *) s_p->ptr() + s_p->length()))
    {
      report_path_error(s_p, &path.p, 1);
      goto null_return;
    }
    path.parsed= path.constant;
  }

  if (args[1]->null_value)
    goto null_return;

  path.cur_step= &path.p.steps;
  tmp_ptr= (json_path_step_t*)(path.cur_step->buffer);

  if (json_find_path(&je, &path.p,
                     &tmp_ptr, &json_depth_array))
  {
    if (je.s.error)
      goto err_return;

    goto null_return;
  }

skip_search:
  if (json_read_value(&je))
    goto err_return;

  if (je.value_type != JSON_VALUE_OBJECT)
    goto null_return;
  
  str->length(0);
  str->set_charset(collation.collation);
  if (str->append('['))
    goto err_return; /* Out of memory. */
  /* Parse the OBJECT collecting the keys. */
  while (json_scan_next(&je) == 0 && je.state != JST_OBJ_END)
  {
    const uchar *key_start, *key_end;
    int key_len;

    switch (je.state)
    {
    case JST_KEY:
      key_start= je.s.c_str;
      do
      {
        key_end= je.s.c_str;
      } while (json_read_keyname_chr(&je) == 0);
      if (unlikely(je.s.error))
        goto err_return;
      key_len= (int)(key_end - key_start);

      if (!check_key_in_list(str, key_start, key_len))
      {
        if ((n_keys > 0 && str->append(", ", 2)) ||
          str->append('"') ||
          append_simple(str, key_start, key_len) ||
          str->append('"'))
        {
         goto err_return;
        }
        n_keys++;
      }
      break;
    case JST_OBJ_START:
    case JST_ARRAY_START:
      if (json_skip_level(&je))
        break;
      break;
    default:
      break;
    }
  }

  if (unlikely(je.s.error || str->append(']')))
    goto err_return;

  null_value= 0;
  return str;

err_return:
  report_json_error(js, &je, 0);
null_return:
  null_value= 1;
  return 0;
}


bool Item_func_json_search::fix_fields(THD *thd, Item **ref)
{
  if (Item_json_str_multipath::fix_fields(thd, ref))
    return TRUE;

  if (arg_count < 4)
  {
    escape= '\\';
    return FALSE;
  }

  return fix_escape_item(thd, args[3], &tmp_js, true,
                         args[0]->collation.collation, &escape);
}


static const uint SQR_MAX_BLOB_WIDTH= (uint) sqrt(MAX_BLOB_WIDTH);

bool Item_func_json_search::fix_length_and_dec(THD *thd)
{
  collation.set(args[0]->collation);

  /*
    It's rather difficult to estimate the length of the result.
    I believe arglen^2 is the reasonable upper limit.
  */

  if (args[0]->max_length > SQR_MAX_BLOB_WIDTH)
    max_length= MAX_BLOB_WIDTH;
  else
  {
    max_length= args[0]->max_length;
    max_length*= max_length;
  }

  ooa_constant= args[1]->const_item();
  ooa_parsed= FALSE;

  if (arg_count > 4)
    mark_constant_paths(paths, args+4, arg_count-4);
  set_maybe_null();

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &p.steps, sizeof(json_path_step_t), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &sav_path.steps, sizeof(json_path_step_t), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  for (uint n_arg=4; n_arg < arg_count; n_arg++)
  {
    json_path_with_flags *c_path= paths + n_arg - 4;
    mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                                &c_path->p.steps, sizeof(json_path_step_t), NULL,
                                JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  }

  return FALSE;
}


int Item_func_json_search::compare_json_value_wild(json_engine_t *je,
                                                   const String *cmp_str)
{
  if (je->value_type != JSON_VALUE_STRING || !je->value_escaped)
    return collation.collation->wildcmp(
        (const char *) je->value, (const char *) (je->value + je->value_len),
        cmp_str->ptr(), cmp_str->end(), escape, wild_one, wild_many) ? 0 : 1;

  {
    int esc_len;
    if (esc_value.alloced_length() < (uint) je->value_len &&
        esc_value.alloc((je->value_len / 1024 + 1) * 1024))
      return 0;

    esc_len= json_unescape(je->s.cs, je->value, je->value + je->value_len,
                           je->s.cs, (uchar *) esc_value.ptr(),
                           (uchar *) (esc_value.ptr() + 
                                      esc_value.alloced_length()));
    if (esc_len <= 0)
    {
      if (current_thd)
      {
        if (esc_len == JSON_ERROR_OUT_OF_SPACE)
          my_error(ER_OUTOFMEMORY, MYF(0), je->value_len);
        else if (esc_len == JSON_ERROR_ILLEGAL_SYMBOL)
        {
          push_warning_printf(current_thd, Sql_condition::WARN_LEVEL_WARN,
                              ER_JSON_BAD_CHR, ER_THD(current_thd, ER_JSON_BAD_CHR),
                              0, "comparison",
                              (int)(je->s.c_str - je->value));
        }
      }
      return 0;
    }

    return collation.collation->wildcmp(
        esc_value.ptr(), esc_value.ptr() + esc_len,
        cmp_str->ptr(), cmp_str->end(), escape, wild_one, wild_many) ? 0 : 1;
  }
}


static int append_json_path(String *str, const json_path_t *p)
{
  json_path_step_t *c;

  if (str->append("\"$", 2))
    return TRUE;

  json_path_step_t *step= (json_path_step_t*)
                            (p->steps.buffer),
                   *last_step= (json_path_step_t*)
                          (p->steps.buffer) + p->last_step_idx;
  for (c= step+1; c <= last_step; c++)
  {
    if (c->type & JSON_PATH_KEY)
    {
      if (str->append(".", 1) ||
          append_simple(str, c->key, c->key_end-c->key))
        return TRUE;
    }
    else /*JSON_PATH_ARRAY*/
    {

      if (str->append('[') ||
          str->append_ulonglong(c->n_item) ||
          str->append(']'))
        return TRUE;
    }
  }

  return str->append('"');
}


String *Item_func_json_search::val_str(String *str)
{
  String *js= args[0]->val_json(&tmp_js);
  String *s_str= args[2]->val_str(&tmp_path);
  uint n_arg;
  uint has_negative_path= 0;
  bool has_multi_value= false;

  temp.length(0);

  if (!js || !js->length())
    goto null_return;

  if (args[0]->null_value || args[2]->null_value)
    goto null_return;

  if (parse_one_or_all(this, args[1], &ooa_parsed, ooa_constant, &mode_one))
    goto null_return;

  n_path_found= 0;
  str->set_charset(js->charset());
  str->length(0);

  for (n_arg=4; n_arg < arg_count; n_arg++)
  {
    json_path_with_flags *c_path= paths + n_arg - 4;
    if (!c_path->parsed)
    {
      String *s_p= args[n_arg]->val_str(tmp_paths + (n_arg-4));
      if (s_p)
      {
       if (json_path_setup(&c_path->p,s_p->charset(),(const uchar *) s_p->ptr(),
                          (const uchar *) s_p->ptr() + s_p->length()))
       {
         report_path_error(s_p, &c_path->p, n_arg);
         goto null_return;
       }
       c_path->parsed= c_path->constant;
      }
    }
    if (args[n_arg]->null_value)
      goto null_return;
    has_negative_path|= c_path->p.types_used & JSON_PATH_NEGATIVE_INDEX;
  }

  json_get_path_start(&je, js->charset(),(const uchar *) js->ptr(),
                      (const uchar *) js->ptr() + js->length(), &p);

  while (json_get_path_next(&je, &p) == 0)
  {
    int value= 0;
    if (has_negative_path && je.value_type == JSON_VALUE_ARRAY &&
        (json_skip_array_and_count(&je, &value) ||
        mem_root_dynamic_array_resize_and_set_val(&json_depth_array, &value,
                                        p.last_step_idx)))
      goto js_error;

    if (json_value_scalar(&je))
    {
      if ((arg_count < 5 ||
           path_ok(paths, arg_count - 4, &p, je.value_type,
                   has_negative_path ? &json_depth_array : NULL)) &&
          compare_json_value_wild(&je, s_str) != 0)
      {
        ++n_path_found;
        if (n_path_found == 1)
        {
           if (append_json_path(&temp, &p))
             goto js_error;
        }
        else
        {
          has_multi_value= true;
          if (temp.append(", ", 2) || append_json_path(&temp, &p))
            goto js_error;
        }
        if (mode_one)
          goto end;
      }
    }
  }

  if (unlikely(je.s.error))
    goto js_error;

end:
  if (n_path_found == 0)
    goto null_return;

  if (has_multi_value)
  {
    str->append('[');
    str->append(temp);
    str->append(']');
  }
  else
  {
    str->append(temp);
  }
  null_value= 0;
  return str;


js_error:
  report_json_error(js, &je, 0);
null_return:
  null_value= 1;
  return 0;
}


LEX_CSTRING Item_func_json_format::func_name_cstring() const
{
  switch (fmt)
  {
  case COMPACT:
    return { STRING_WITH_LEN("json_compact") };
  case LOOSE:
    return { STRING_WITH_LEN("json_loose") };
  case DETAILED:
    return { STRING_WITH_LEN("json_detailed") };
  default:
    DBUG_ASSERT(0);
  };

  return NULL_clex_str;
}


bool Item_func_json_format::fix_length_and_dec(THD *thd)
{
  decimals= 0;
  collation.set(args[0]->collation);
  switch (fmt)
  {
  case COMPACT:
    max_length= args[0]->max_length;
    break;
  case LOOSE:
    max_length= args[0]->max_length * 2;
    break;
  case DETAILED:
    max_length= MAX_BLOB_WIDTH;
    break;
  default:
    DBUG_ASSERT(0);
  };
  set_maybe_null();

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  return FALSE;
}


String *Item_func_json_format::val_str(String *str)
{
  String *js= args[0]->val_json(&tmp_js);
  int tab_size= 4;
  THD *thd;

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  if (fmt == DETAILED)
  {
    if (arg_count > 1)
    {
      tab_size= (int)args[1]->val_int();
      if (args[1]->null_value)
      {
        null_value= 1;
        return 0;
      }
    }
    if (tab_size < 0)
      tab_size= 0;
    else if (tab_size > TAB_SIZE_LIMIT)
      tab_size= TAB_SIZE_LIMIT;
  }

  json_scan_start(&je, js->charset(), (const uchar *) js->ptr(),
                  (const uchar *) js->ptr()+js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;

  if (json_nice(&je, str, fmt, tab_size))
  {
    null_value= 1;
    report_json_error(js, &je, 0);
    return 0;
  }

  return str;
}


String *Item_func_json_format::val_json(String *str)
{
  String *js= args[0]->val_json(&tmp_js);
  if ((null_value= args[0]->null_value))
    return 0;
  return js;
}

int Arg_comparator::compare_json_str_basic(Item *j, Item *s)
{
  String *js,*str;
  int c_len;
  json_engine_t je;

  mem_root_dynamic_array_init(current_thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  if ((js= j->val_str(&value1)))
  {
    /* doesn't appear to json_scan_next so not interuptable */
    json_scan_start(&je, js->charset(), (const uchar *) js->ptr(),
                    (const uchar *) js->ptr()+js->length());
     if (json_read_value(&je))
       goto error;
     if (je.value_type == JSON_VALUE_STRING)
     {
       if (value2.realloc_with_extra_if_needed(je.value_len))
       {
         my_error(ER_OUTOFMEMORY, MYF(0), je.value_len);
         goto error;
       }
       if ((c_len= json_unescape(js->charset(), je.value,
                               je.value + je.value_len,
                               &my_charset_utf8mb4_bin,
                               (uchar *) value2.ptr(),
                               (uchar *) (value2.ptr() + je.value_len))) < 0)
       {
         if (current_thd)
         {
           if (c_len == JSON_ERROR_OUT_OF_SPACE)
             my_error(ER_OUTOFMEMORY, MYF(0), je.value_len);
           else if (c_len == JSON_ERROR_ILLEGAL_SYMBOL)
           {
             push_warning_printf(current_thd, Sql_condition::WARN_LEVEL_WARN,
                                 ER_JSON_BAD_CHR, ER_THD(current_thd, ER_JSON_BAD_CHR),
                                 0, "comparison", (int)((const char *) je.s.c_str - js->ptr()));
           }
         }
         goto error;
       }

       value2.length(c_len);
       js= &value2;
       str= &value1;
     }
     else
     {
       str= &value2;
     }


     if ((str= s->val_str(str)))
     {
       if (set_null)
         owner->null_value= 0;
       return sortcmp(js, str, compare_collation());
     }
  }

error:
  if (set_null)
    owner->null_value= 1;
  return -1;
}


int Arg_comparator::compare_e_json_str_basic(Item *j, Item *s)
{
  String *res1,*res2;
  json_value_types type;
  char *value;
  int value_len, c_len;
  Item_func_json_extract *e= (Item_func_json_extract *) j;

  res1= e->read_json(&value1, &type, &value, &value_len);
  res2= s->val_str(&value2);

  if (!res1 || !res2)
    return MY_TEST(res1 == res2);

  if (type == JSON_VALUE_STRING)
  {
    if (value1.realloc_with_extra_if_needed(value_len))
    {
      my_error(ER_OUTOFMEMORY, MYF(0), value_len);
      return 1;
    }
    if ((c_len= json_unescape(value1.charset(), (uchar *) value,
                              (uchar *) value+value_len,
                              &my_charset_utf8mb4_bin,
                              (uchar *) value1.ptr(),
                              (uchar *) (value1.ptr() + value_len))) < 0)
    {
      if (current_thd)
      {
        if (c_len == JSON_ERROR_OUT_OF_SPACE)
          my_error(ER_OUTOFMEMORY, MYF(0), value_len);
        else if (c_len == JSON_ERROR_ILLEGAL_SYMBOL)
        {
          push_warning_printf(current_thd, Sql_condition::WARN_LEVEL_WARN,
                              ER_JSON_BAD_CHR, ER_THD(current_thd, ER_JSON_BAD_CHR),
                              0, "equality comparison", 0);
        }
       }
       return 1;
    }
    value1.length(c_len);
    res1= &value1;
  }

  return MY_TEST(sortcmp(res1, res2, compare_collation()) == 0);
}

bool Item_func_json_arrayagg::fix_fields(THD *thd, Item **ref)
{
  bool res= Item_func_group_concat::fix_fields(thd, ref);
  m_tmp_json.set_charset(collation.collation);
  /* account for opening and closing brackets */
  max_length= MY_MIN(max_length + 2*collation.collation->mbminlen, UINT_MAX32);
  return res;
}


String *Item_func_json_arrayagg::get_str_from_item(Item *i, String *tmp)
{
  m_tmp_json.length(0);
  if (append_json_value(&m_tmp_json, i, tmp))
    return NULL;
  return &m_tmp_json;
}


String *Item_func_json_arrayagg::get_str_from_field(Item *i,Field *f,
    String *tmp, const uchar *key, size_t offset)
{
  m_tmp_json.length(0);

  if (append_json_value_from_field(&m_tmp_json, i, f, key, offset, tmp))
    return NULL;

  return &m_tmp_json;

}


void Item_func_json_arrayagg::cut_max_length(String *result,
       uint old_length, uint max_length) const
{
  if (result->length() == 0)
    return;

  if (result->end()[-1] != '"' || old_length == max_length)
  {
    Item_func_group_concat::cut_max_length(result, old_length, max_length);
    return;
  }

  Item_func_group_concat::cut_max_length(result, old_length, max_length-1);
  result->append('"');
}


Item *Item_func_json_arrayagg::copy_or_same(THD* thd)
{
   return new (thd->mem_root) Item_func_json_arrayagg(thd, this);
}


String* Item_func_json_arrayagg::val_str(String *str)
{
  if ((str= Item_func_group_concat::val_str(str)))
  {
    String s;
    s.append('[');
    s.swap(*str);
    str->append(s);
    str->append(']');
  }
  return str;
}


Item_func_json_objectagg::
Item_func_json_objectagg(THD *thd, Item_func_json_objectagg *item)
  :Item_sum(thd, item)
{
  quick_group= FALSE;
  result.set_charset(collation.collation);
  result.append('{');
}


bool
Item_func_json_objectagg::fix_fields(THD *thd, Item **ref)
{
  uint i;                       /* for loop variable */
  DBUG_ASSERT(fixed() == 0);

  memcpy(orig_args, args, sizeof(Item*) * arg_count);

  if (init_sum_func_check(thd))
    return TRUE;

  set_maybe_null();

  /*
    Fix fields for select list and ORDER clause
  */

  for (i=0 ; i < arg_count ; i++)
  {
    if (args[i]->fix_fields_if_needed_for_scalar(thd, &args[i]))
      return TRUE;
    with_flags|= args[i]->with_flags;
  }

  /* skip charset aggregation for order columns */
  if (agg_arg_charsets_for_string_result(collation, args, arg_count))
    return 1;

  /* The result also contains the hard-coded '{', '}', '"', ':', ',' and ' ' */
  collation.repertoire|= MY_REPERTOIRE_ASCII_NOT_IDENT;

  result.set_charset(collation.collation);
  result_field= 0;
  null_value= 1;
  max_length= (uint32) MY_MIN((ulonglong) thd->gconcat_max_len()
                               / collation.collation->mbminlen
                               * collation.collation->mbmaxlen, UINT_MAX32);


  if (fix_filter(thd))
    return TRUE;

  if (check_sum_func(thd, ref))
    return TRUE;

  base_flags|= item_base_t::FIXED;
  return FALSE;
}


void Item_func_json_objectagg::cleanup()
{
  DBUG_ENTER("Item_func_json_objectagg::cleanup");
  Item_sum::cleanup();

  result.length(1);
  DBUG_VOID_RETURN;
}


Item *Item_func_json_objectagg::copy_or_same(THD* thd)
{
  return new (thd->mem_root) Item_func_json_objectagg(thd, this);
}


void Item_func_json_objectagg::clear()
{
  result.length(1);
  null_value= 1;
}


bool Item_func_json_objectagg::add()
{
  StringBuffer<MAX_FIELD_WIDTH> buf;
  String *key;

  key= args[0]->val_str(&buf);
  if (args[0]->is_null() || !filter_passed())
    return 0;

  null_value= 0;
  if (result.length() > 1)
    result.append(STRING_WITH_LEN(", "));

  result.append('"');
  st_append_escaped(&result,key);
  result.append(STRING_WITH_LEN("\":"));

  buf.length(0);
  append_json_value(&result, args[1], &buf);

  return 0;
}


String* Item_func_json_objectagg::val_str(String* str)
{
  DBUG_ASSERT(fixed());
  if (null_value)
    return 0;

  result.append('}');
  return &result;
}


String *Item_func_json_normalize::val_str(String *buf)
{
  String tmp;
  THD *thd;
  String *raw_json= args[0]->val_str(&tmp);

  null_value= args[0]->null_value;
  if (null_value)
    return NULL;

  DYNAMIC_STRING normalized_json;
  if (init_dynamic_string(&normalized_json, NULL, 0, 0))
  {
    null_value= 1;
    return NULL;
  }

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);
  temp_je.killed_ptr= (uint32_t *) &thd->killed;

  if (json_normalize(&normalized_json,
                     raw_json->ptr(), raw_json->length(),
                     raw_json->charset(), current_thd->mem_root,
                     &temp_je, &stack))
    goto null_return;

  buf->length(0);
  buf->set_charset(collation.collation);
  if (buf->append(normalized_json.str, normalized_json.length))
    goto null_return;

  goto end;

null_return:
  null_value= 1;

  if (temp_je.s.error)
    report_json_error(raw_json, &temp_je, 0);
end:
  dynstr_free(&normalized_json);
  return null_value ? NULL : buf;
}


bool Item_func_json_normalize::fix_length_and_dec(THD *thd)
{
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &stack, sizeof(struct json_norm_value*), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &temp_je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  collation.set(&my_charset_utf8mb4_bin);
  /* 0 becomes 0.0E0, thus one character becomes 5 chars */
  fix_char_length_ulonglong((ulonglong) args[0]->max_char_length() * 5);
  set_maybe_null();
  return FALSE;
}


/*
  When the two values match or don't match we need to return true or false.
  But we can have some more elements in the array left or some more keys
  left in the object that we no longer want to compare. In this case,
  we want to skip the current item.
*/
static void json_skip_current_level(json_engine_t *js, json_engine_t *value)
{
  json_skip_level(js);
  json_skip_level(value);
}


/* At least one of the two arguments is a scalar. */
static bool json_find_overlap_with_scalar(json_engine_t *js, json_engine_t *value)
{
  if (json_value_scalar(value))
  {
    if (js->value_type == value->value_type)
    {
      if (js->value_type == JSON_VALUE_NUMBER)
      {
        double d_j, d_v;
        char *end;
        int err;

        d_j= js->s.cs->strntod((char *) js->value, js->value_len, &end, &err);
        d_v= value->s.cs->strntod((char *) value->value, value->value_len,
                                   &end, &err);

        return (fabs(d_j - d_v) < 1e-12);
      }
      else if (js->value_type == JSON_VALUE_STRING)
      {
        return json_string_compare(js->s.cs,
                                   js->value, js->value_len, js->value_escaped,
                                   value->value, value->value_len,
                                   value->value_escaped) == 0;
      }
    }
    return value->value_type == js->value_type;
  }
  else if (value->value_type == JSON_VALUE_ARRAY)
  {
    while (json_scan_next(value) == 0 && value->state == JST_VALUE)
    {
      if (json_read_value(value))
        return FALSE;
      if (js->value_type == value->value_type)
      {
        int res1= json_find_overlap_with_scalar(js, value);
        if (res1)
          return TRUE;
      }
      if (!json_value_scalar(value))
        json_skip_level(value);
    }
  }
  return FALSE;
}


/*
  Compare when one is object and other is array. This means we are looking
  for the object in the array. Hence, when value type of an element of the
  array is object, then compare the two objects entirely. If they are
  equal return true else return false.
*/
static bool json_compare_arr_and_obj(json_engine_t *js, json_engine_t *value,
                                     MEM_ROOT *current_mem_root,
                                     json_engine_t *temp_je,
                                     MEM_ROOT_DYNAMIC_ARRAY *stack)
{
  st_json_engine_t loc_val= *value;
  while (json_scan_next(js) == 0 && js->state == JST_VALUE)
  {
    if (json_read_value(js))
      return FALSE;
    if (js->value_type == JSON_VALUE_OBJECT)
    {
      int res1= json_find_overlap_with_object(js, value, true,
                                              current_mem_root,
                                              temp_je,
                                              stack);
      if (res1)
        return TRUE;
      *value= loc_val;
    }
    if (js->value_type == JSON_VALUE_ARRAY)
      json_skip_level(js);
  }
  return FALSE;
}


bool json_compare_arrays_in_order(json_engine_t *js, json_engine_t *value,
                                  MEM_ROOT *current_mem_root, json_engine_t *temp_je,
                                  MEM_ROOT_DYNAMIC_ARRAY *stack)
{
  /*
    Remember the array levels for json_skip_to_level(): after ']' is
    scanned, stack_p already points to the parent, where
    json_skip_level() could incorrectly consume parent elements.
  */
  const int js_level= json_get_level(js);
  const int value_level= json_get_level(value);
  bool res= false;
  while (json_scan_next(js) == 0 && json_scan_next(value) == 0 &&
         js->state == JST_VALUE && value->state == JST_VALUE)
  {
    if (json_read_value(js) || json_read_value(value))
      return FALSE;
    if (js->value_type != value->value_type)
    {
      json_skip_to_level(js, js_level);
      json_skip_to_level(value, value_level);
      return FALSE;
    }
    res= check_overlaps(js, value, true, current_mem_root, temp_je, stack);
    if (!res)
    {
      json_skip_to_level(js, js_level);
      json_skip_to_level(value, value_level);
      return FALSE;
    }
  }
  res= (js->state == JST_ARRAY_END && value->state == JST_ARRAY_END);
  json_skip_to_level(js, js_level);
  json_skip_to_level(value, value_level);
  return res;
}


static int json_find_overlap_with_array(json_engine_t *js, json_engine_t *value,
                                        bool compare_whole,
                                        MEM_ROOT *current_mem_root,
                                        json_engine_t *temp_je, MEM_ROOT_DYNAMIC_ARRAY *stack)
{
  if (value->value_type == JSON_VALUE_ARRAY)
  {
    if (compare_whole)
      return json_compare_arrays_in_order(js, value, current_mem_root, temp_je, stack);

    json_engine_t loc_value= *value, current_js= *js;

    while (json_scan_next(js) == 0 && js->state == JST_VALUE)
    {
      if (json_read_value(js))
        return FALSE;
      current_js= *js;
      while (json_scan_next(value) == 0 && value->state == JST_VALUE)
      {
        if (json_read_value(value))
          return FALSE;
        if (js->value_type == value->value_type)
        {
          int res1= check_overlaps(js, value, true, current_mem_root, temp_je, stack);
          if (res1)
            return TRUE;
        }
        else
        {
          if (!json_value_scalar(value))
            json_skip_level(value);
        }
        *js= current_js;
      }
      *value= loc_value;
      if (!json_value_scalar(js))
        json_skip_level(js);
    }
    return FALSE;
  }
  else if (value->value_type == JSON_VALUE_OBJECT)
  {
    if (compare_whole)
    {
      json_skip_current_level(js, value);
      return FALSE;
    }
    return json_compare_arr_and_obj(js, value, current_mem_root, temp_je, stack);
  }
  else
    return json_find_overlap_with_scalar(value, js);
}


int compare_nested_object(json_engine_t *js, json_engine_t *value,
                          MEM_ROOT *current_mem_root,
                          json_engine_t *temp_je,
                          MEM_ROOT_DYNAMIC_ARRAY *stack)
{
  int result= 0;
  const char *value_begin= (const char*)value->s.c_str-1;
  const char *js_begin= (const char*)js->s.c_str-1;
  json_skip_level(value);
  json_skip_level(js);
  const char *value_end= (const char*)value->s.c_str;
  const char *js_end= (const char*)js->s.c_str;
  temp_je->killed_ptr= js->killed_ptr;

  String a(value_begin, value_end-value_begin,value->s.cs);
  String b(js_begin, js_end-js_begin, js->s.cs);

  DYNAMIC_STRING a_res, b_res;
  if (init_dynamic_string(&a_res, NULL, BLOCK_SIZE_JSON_DYN_ARRAY, 1024) ||
      init_dynamic_string(&b_res, NULL, BLOCK_SIZE_JSON_DYN_ARRAY, 1024))
  {
    goto error;
  }
  if (json_normalize(&a_res, a.ptr(), a.length(), value->s.cs,
                     current_mem_root, temp_je, stack))
  {
    value->s.error= temp_je->s.error;
    goto error;
  }
  if (json_normalize(&b_res, b.ptr(), b.length(), value->s.cs,
                     current_mem_root, temp_je, stack))
  {
    js->s.error= temp_je->s.error;
    goto error;
  }

  result= strcmp(a_res.str, b_res.str) ? 0 : 1;

error:
  dynstr_free(&a_res);
  dynstr_free(&b_res);

  return MY_TEST(result);
}


static int json_find_overlap_with_object(json_engine_t *js,
                                         json_engine_t *value,
                                         bool compare_whole,
                                         MEM_ROOT *current_mem_root,
                                         json_engine_t *temp_je,
                                         MEM_ROOT_DYNAMIC_ARRAY *stack)
{
  if (value->value_type == JSON_VALUE_OBJECT)
  {
    if (compare_whole)
    {
      return compare_nested_object(js, value, current_mem_root, temp_je, stack);
    }
    else
    {
      /* Find at least one common key-value pair */
      json_string_t key_name;
      bool found_key= false, found_value= false;
      json_engine_t loc_js= *js;
      const uchar *k_start, *k_end;

      json_string_set_cs(&key_name, value->s.cs);

      while (json_scan_next(value) == 0 && value->state == JST_KEY)
      {
        k_start= value->s.c_str;
        do
        {
          k_end= value->s.c_str;
        } while (json_read_keyname_chr(value) == 0);

        if (unlikely(value->s.error))
          return FALSE;

        json_string_set_str(&key_name, k_start, k_end);
        found_key= find_key_in_object(js, &key_name);
        found_value= 0;

        if (found_key)
        {
          if (json_read_value(js) || json_read_value(value))
            return FALSE;

          /*
            The value of key-value pair can be an be anything. If it is an object
            then we need to compare the whole value and if it is an array then
            we need to compare the elements in that order. So set compare_whole
            to true.
          */
          if (js->value_type == value->value_type)
            found_value= check_overlaps(js, value, true, current_mem_root, temp_je, stack);
          if (found_value)
          {
            /*
             We have found at least one common key-value pair now.
             No need to check for more key-value pairs. So skip remaining
             jsons and return TRUE.
            */
            json_skip_current_level(js, value);
            return TRUE;
          }
          else
          {
            /*
              Key is found but value is not found. We have already
              exhausted both values for current key. Hence "reset"
              only js (first argument i.e json document) and
              continue.
            */
            *js= loc_js;
            continue;
          }
        }
        else
        {
          /*
            key is not found. So no need to check for value for that key.
            Read the value anyway so we get the "type" of json value.
            If is is non-scalar then skip the entire value
            (scalar values get exhausted while reading so no need to skip them).
            Then reset the json doc again.
          */
          if (json_read_value(value))
            return FALSE;
          if (!json_value_scalar(value))
            json_skip_level(value);
          *js= loc_js;
        }
      }
      /*
        At this point we have already returned true if any intersection exists.
        So skip jsons if not exhausted and return false.
      */
      json_skip_current_level(js, value);
      return FALSE;
    }
  }
  else if (value->value_type == JSON_VALUE_ARRAY)
  {
    if (compare_whole)
    {
      json_skip_current_level(js, value);
      return FALSE;
    }
    return json_compare_arr_and_obj(value, js, current_mem_root, temp_je, stack);
  }
  return FALSE;
}


/*
  Find if two json documents overlap

  SYNOPSIS
    check_overlaps()
    js     - json document
    value  - value
    compare_whole - If true then find full overlap with the document in case of
                    object and comparing in-order in case of array.
                    Else find at least one match between two objects or array.

  IMPLEMENTATION
  We can compare two json datatypes if they are of same type to check if
  they are equal. When comparing between a json document and json value,
  there can be following cases:
  1) When at least one of the two json documents is of scalar type:
     1.a) If value and json document both are scalar, then return true
          if they have same type and value.
     1.b) If json document is scalar but other is array (or vice versa),
          then return true if array has at least one element of same type
          and value as scalar.
     1.c) If one is scalar and other is object, then return false because
          it can't be compared.

  2) When both arguments are of non-scalar type:
      2.a) If both arguments are arrays:
           Iterate over the value and json document. If there exists at least
           one element in other array of same type and value as that of
           element in value, then return true else return false.
      2.b) If both arguments are objects:
           Iterate over value and json document and if there exists at least
           one key-value pair common between two objects, then return true,
           else return false.
      2.c) If either of json document or value is array and other is object:
           Iterate over the array, if an element of type object is found,
           then compare it with the object (which is the other argument).
           If the entire object matches i.e all they key value pairs match,
           then return true else return false.

  When we are comparing an object which is nested in other object or nested
  in an array, we need to compare all the key-value pairs, irrespective of
  what order they are in as opposed to non-nested where we return true if
  at least one match is found. However, if we have an array nested in another
  array, then we compare two arrays in that order i.e we compare
  i-th element of array 1 with i-th element of array 2.

  RETURN
    FALSE - If two json documents do not overlap
    TRUE  - if two json documents overlap
*/
static int check_overlaps(json_engine_t *js, json_engine_t *value,
                          bool compare_whole, MEM_ROOT *current_mem_root,
                          json_engine_t *temp_je,
                          MEM_ROOT_DYNAMIC_ARRAY *stack)
{
  DBUG_EXECUTE_IF("json_check_min_stack_requirement",
                  return dbug_json_check_min_stack_requirement(););
  if (check_stack_overrun(current_thd, STACK_MIN_SIZE , NULL))
    return 1;

  switch (js->value_type)
  {
  case JSON_VALUE_OBJECT:
    return json_find_overlap_with_object(js, value, compare_whole,
                                         current_mem_root, temp_je,
                                         stack);
  case JSON_VALUE_ARRAY:
    return json_find_overlap_with_array(js, value, compare_whole,
                                        current_mem_root, temp_je, stack);
  default:
    return json_find_overlap_with_scalar(js, value);
  }
}

bool Item_func_json_overlaps::val_bool()
{
  String *js= args[0]->val_json(&tmp_js);
  int result;
  THD *thd;

  if ((null_value= (js == nullptr) || args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  if (!a2_parsed)
  {
    val= args[1]->val_json(&tmp_val);
    a2_parsed= a2_constant;
  }

  if (val == 0)
  {
    null_value= 1;
    return 0;
  }

  json_scan_start(&je, js->charset(), (const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;

  json_scan_start(&ve, val->charset(), (const uchar *) val->ptr(),
                  (const uchar *) val->end());
  ve.killed_ptr= (uint32_t *) &thd->killed;

  if (json_read_value(&je) || json_read_value(&ve))
    goto error;

  result= check_overlaps(&je, &ve, false, current_thd->mem_root, &temp_je, &stack);

  if (unlikely(je.s.error || ve.s.error))
    goto error;

  return result;

error:
  if (je.s.error)
    report_json_error(js, &je, 0);
  if (ve.s.error)
    report_json_error(val, &ve, 1);
  return 0;
}

bool Item_func_json_overlaps::fix_length_and_dec(THD *thd)
{
  a2_constant= args[1]->const_item();
  a2_parsed= FALSE;
  set_maybe_null();

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &ve.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &temp_je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &stack, sizeof(struct json_norm_value*), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  return Item_bool_func::fix_length_and_dec(thd);
}

bool Item_func_json_schema_valid::val_bool()
{
  THD *thd;
  int is_valid= 1;

  if (!schema_parsed)
  {
    null_value= 1;
    return 0;
  }

   val= args[1]->val_json(&tmp_val);

  if (!val)
  {
    null_value= 1;
    return 0;
  }
  null_value= 0;

  if (!val->length())
    return 1;

  json_scan_start(&ve, val->charset(), (const uchar *) val->ptr(),
                  (const uchar *) val->end());
  thd= current_thd;
  ve.killed_ptr= (uint32_t *) &thd->killed;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  if (json_read_value(&ve))
    goto end;

  if (!keyword_list.is_empty())
  {
    List_iterator <Json_schema_keyword> it(keyword_list);;
    Json_schema_keyword* curr_keyword= NULL;
    while ((curr_keyword=it++))
    {
      if (curr_keyword->validate(&ve, current_thd->mem_root, NULL, NULL))
      {
        is_valid= 0;
        break;
      }
    } 
  }

  if (is_valid && !ve.s.error && !json_scan_ended(&ve))
  {
    while (json_scan_next(&ve) == 0) /* no-op */;
  }

end:
  if (unlikely(ve.s.error))
  {
    is_valid= 0;
    report_json_error(val, &ve, 1);
  }

  return is_valid;
}

/*
Idea behind implementation:
JSON schema basically has same structure as that of json object, consisting of
key-value pairs. So it can be parsed in the same manner as any json object.

However, none of the keywords are mandatory, so making guess about the json value
type based only on the keywords would be incorrect. Hence we need separate objects
denoting each keyword.

So during create_object_and_handle_keyword() we create appropriate objects
based on the keywords and validate each of them individually on the json
document by calling respective validate() function if the type matches.
If any of them fails, return false, else return true.
*/
bool Item_func_json_schema_valid::fix_length_and_dec(THD *thd)
{
  json_engine_t je;
  bool res= 0, is_schema_constant= args[0]->const_item();

  String *js= NULL;

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &ve.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  if (!is_schema_constant)
  {
    my_error(ER_JSON_NO_VARIABLE_SCHEMA, MYF(0));
    null_value= 1;
    return 0;
  }
  null_value= args[0]->null_value;
  js= args[0]->val_json(&tmp_js);

  if (!js)
  {
    null_value= 1;
    return 0;
  }
  json_scan_start(&je, js->charset(), (const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je.killed_ptr= (uint32_t *) &thd->killed;
  if (!create_object_and_handle_keyword(thd, current_thd->mem_root, &je,
                                        &keyword_list,
                                        &all_keywords))
    schema_parsed= true;
  else
    schema_parsed= false;

  /*
    create_object_and_handle_keyword fails when either the json value for
    keyword is invalid or when there is syntax error. Return NULL in both
    these cases.
  */
  if (!schema_parsed)
  {
    if (je.s.error)
     report_json_error(js, &je, 0);
    set_maybe_null();
  }

  return res || Item_bool_func::fix_length_and_dec(thd);
}

void Item_func_json_schema_valid::cleanup()
{
  DBUG_ENTER("Item_func_json_schema_valid::cleanup");
  Item_bool_func::cleanup();

  List_iterator<Json_schema_keyword> it2(all_keywords);
  Json_schema_keyword *curr_schema;
  while ((curr_schema= it2++))
  {
    delete curr_schema;
    curr_schema= nullptr;
  }
  all_keywords.empty();
  keyword_list.empty();

  Item_bool_func::cleanup();

  DBUG_VOID_RETURN;
}


bool Item_func_json_key_value::get_key_value(json_engine_t *je, String *str)
{
  int level= je->stack_p;

  if (str->append('['))
    goto error_return;

  while (json_scan_next(je) == 0 && je->stack_p >= level)
  {
    const uchar *key_start, *key_end, *value_begin;
    size_t v_len;

    switch (je->state)
    {
      case JST_KEY:

        key_start= je->s.c_str;
        do
        {
          key_end= je->s.c_str;
        } while (json_read_keyname_chr(je) == 0);

        if (unlikely(je->s.error))
          goto error_return;

        if (json_read_value(je))
          goto error_return;

        value_begin= je->value_begin;
        if (json_value_scalar(je))
          v_len= je->value_end - value_begin;
        else
        {
          if (json_skip_level(je))
           goto error_return;
          v_len= je->s.c_str - value_begin;
        }

        size_t key_len= (size_t)(key_end-key_start);

        if (str->append('{') ||
            str->append('"') || str->append("key", 3) || str->append('"') ||
            str->append(": ", 2) ||
            str->append('"') || str->append((const char*)key_start, key_len) || str->append('"') ||
            str->append(", ",2) ||
            str->append('"') || str->append("value", 5) || str->append('"') ||
            str->append(": ", 2) ||
            str->append((const char*)value_begin, v_len) ||
            str->append('}') ||
            str->append(", ", 2))
          goto error_return;
    }
  }

  if (je->s.error)
    goto error_return;

  if (str->length() > 1)
  {
    /* remove the last comma and space. */
    str->chop();
    str->chop();
  }

  /* close the array */
  if (str->append(']'))
   goto error_return;

  return false;

error_return:
  str->length(0);
  return true;
}

String* Item_func_json_key_value::val_str(String *str)
{

  if ((null_value= args[0]->null_value || args[1]->null_value))
    return NULL;

  null_value= Json_path_extractor::extract(current_thd->mem_root, &tmp_str,
                                           args[0], args[1],
                                           collation.collation,
                                           &json_depth_array,
                                           func_name_str.str, true);
 if (null_value)
    return NULL;

  json_scan_start(&je, tmp_str.charset(), (const uchar *) tmp_str.ptr(),
                  (const uchar *) tmp_str.ptr() + tmp_str.length());
  if (json_read_value(&je))
    goto return_error;

  str->length(0);
  if (get_key_value(&je, str))
    goto return_error;

  return str;
return_error:
  report_json_error(str, &je, 0);

  null_value= 1;
  return NULL;
}


bool Item_func_json_key_value::fix_length_and_dec(THD *thd)
{
  func_name_str= {STRING_WITH_LEN("json_key_value") };

  collation.set(args[0]->collation);

  tmp_str.set("", 0, collation.collation);

  max_length= args[0]->max_length*2;
  set_constant_flag(args[1]->const_item());
  set_maybe_null();

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &json_depth_array,
                              sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &p.steps,
                              sizeof(json_path_step_t), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack,
                              sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je_scan.stack,
                              sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  Json_path_extractor::init_json_engine_stack(current_thd->mem_root);
  return FALSE;
}


static bool create_hash(json_engine_t *value, HASH *items,
                        bool &item_hash_inited,
                        MEM_ROOT *hash_root, MEM_ROOT *current_mem_root,
                        json_engine_t *temp_je, MEM_ROOT_DYNAMIC_ARRAY *stack)
{
  int level= value->stack_p;
  if (my_hash_init(PSI_INSTRUMENT_ME, items, value->s.cs, 0, 0, 0,
                   get_key_name, NULL, 0))
    return true;
  item_hash_inited= true;

  while (json_scan_next(value) == 0 && value->stack_p >= level)
  {
    const uchar *value_start= NULL;
    size_t value_len= 0;
    DYNAMIC_STRING norm_val;

    if (json_read_value(value) ||
        get_current_value(value, value_start, value_len) ||
        init_dynamic_string(&norm_val, NULL, 0, 0))
      return true;

    temp_je->killed_ptr= value->killed_ptr;
    if (json_normalize(&norm_val, (const char*) value_start,
                       value_len, value->s.cs, current_mem_root,
                       temp_je, stack))
    {
      value->s.error= temp_je->s.error;
      value->s.c_str= temp_je->s.c_str;
      dynstr_free(&norm_val);
      return true;
    }

    char *new_entry= (char*)alloc_root(hash_root,
                                       norm_val.length+1);
    if (!new_entry)
    {
      dynstr_free(&norm_val);
      return true;
    }
    else
    {
      strncpy(new_entry, norm_val.str, norm_val.length);
      new_entry[norm_val.length]='\0';

      dynstr_free(&norm_val);

      if (my_hash_insert(items, (const uchar *) new_entry))
      {
        my_free(new_entry);
        return true;
      }
    }
  }
  return false;
}


/*
  Get the starting pointer and length of the value of the current layer.
  RETURN
    FALSE - The function was successfully completed without errors.
    TRUE  - An error occurred while running.
*/
static bool get_current_value(json_engine_t *js, const uchar *&value_start,
                              size_t &value_len)
{
  value_start= js->value_begin;

  if (json_value_scalar(js))
  {
    value_len= js->value_end - value_start;
  }
  else
  {
    if (json_skip_level(js))
      return true;
    value_len= js->s.c_str - value_start;
  }
  return false;
}

static my_bool restore_entry(void *element, void *arg)
{
    HASH *items = (HASH*) arg;
    return my_hash_insert(items, (const uchar*) element);
}

/*
  If the outermost layer of JSON is an array,
  the intersection of arrays is independent of order.
  Create a hash containing all elements in the array,
  iterate over another array and add the common elements
  to the result.

  RETURN
    FALSE  - if two array documents have intersection
    TRUE   - If two array documents do not have intersection
*/
bool Item_func_json_array_intersect::
     get_intersect_between_arrays(String *str, json_engine_t *value,
                                  HASH *items,
                                  MEM_ROOT *current_mem_root,
                                  json_engine_t *temp_je,
                                  MEM_ROOT_DYNAMIC_ARRAY *stack, HASH *seen)
{
  bool res= true, has_value= false;
  int level= value->stack_p;

  temp_str.length(0);
  temp_str.append('[');

  while (json_scan_next(value) == 0 && value->stack_p >= level)
  {
    const uchar *value_start= NULL;
    size_t value_len= 0;
    DYNAMIC_STRING norm_val;

    if (json_read_value(value) ||
        get_current_value(value, value_start, value_len) ||
        init_dynamic_string(&norm_val, NULL, 0, 0))
      goto error;

    temp_je->killed_ptr= value->killed_ptr;
    if (json_normalize(&norm_val, (const char*) value_start,
                         value_len, value->s.cs, current_mem_root, temp_je, stack))
    {
      value->s.error= temp_je->s.error;
      value->s.c_str= temp_je->s.c_str;
      dynstr_free(&norm_val);
      goto error;
    }

    char *new_entry= (char*)malloc(norm_val.length+1);
    if (!new_entry)
    {
      dynstr_free(&norm_val);
      goto error;
    }
    strncpy(new_entry, norm_val.str, norm_val.length);
    new_entry[norm_val.length]='\0';

    dynstr_free(&norm_val);

    /*
      If the same value is found in the hash table, add
      that value to str. At the same time, update the number
      of times the value appears in the hash table.
    */
    uchar * found= NULL;
    if ((found= my_hash_search(items,
                                (const uchar *) new_entry,
                                strlen(new_entry))))
    {
      has_value= true;
      temp_str.append( (const char*) value_start, value_len);
      temp_str.append(',');
      if (my_hash_delete(items, found) || my_hash_insert(seen, (const uchar *)found))
      {
        free(new_entry);
        goto error;
      }
    }
    free(new_entry);
  }

  res= value->s.error != 0;

  if (has_value && !res)
  {
    temp_str.chop(); /* remove last comma because there are no values after that. */
    temp_str.append(']');
    str->append(temp_str.ptr(), temp_str.length());
  }

error:
  my_hash_iterate(seen, restore_entry, items);
  my_hash_reset(seen);
  return res;
}


String* Item_func_json_array_intersect::val_str(String *str)
{
  THD *thd;
  DBUG_ASSERT(fixed());

  String *js2= args[1]->val_json(&tmp_js2), *js1= args[0]->val_json(&tmp_js1);

  if (!js1 || !js2)
    goto null_return;

  if (parse_for_each_row)
  {
    if (args[0]->null_value)
      goto null_return;
    if (item_hash_inited)
      my_hash_free(&items);
    if (seen_hash_inited)
      my_hash_free(&seen);
    if (hash_root_inited)
      free_root(&hash_root, MYF(0));
    hash_root_inited= false;
    item_hash_inited= false;
    prepare_json_and_create_hash(&je1, js1);
  }

  if (!is_array || args[1]->null_value)
    goto null_return;

  str->set_charset(js2->charset());
  str->length(0);

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);
  json_scan_start(&je2, js2->charset(), (const uchar *) js2->ptr(),
                  (const uchar *) js2->ptr() + js2->length());
  je2.killed_ptr= (uint32_t *) &thd->killed;


  if (json_read_value(&je2))
    goto je2_error_return;

  if (je2.value_type != JSON_VALUE_ARRAY)
  {
    je2.s.error= JE_SYN;
    goto je2_error_return;
  }

  if (get_intersect_between_arrays(str, &je2, &items, current_thd->mem_root, &temp_je, &stack, &seen))
    goto error_return;

  if (str->length())
  {
    json_scan_start(&res_je, str->charset(), (const uchar *) str->ptr(),
                  (const uchar *) str->ptr() + str->length());
    res_je.killed_ptr= (uint32_t *) &thd->killed;
    str= &tmp_js1;
    if (json_nice(&res_je, str, Item_func_json_format::LOOSE))
      goto error_return;

    null_value= 0;
    return str;
  }
  else
  {
    goto null_return;
  }

error_return:
  if (je2.s.error)
je2_error_return:
    report_json_error(js2, &je2, 1);
null_return:
  null_value= 1;
  return NULL;
}

bool Item_func_json_array_intersect::prepare_json_and_create_hash(json_engine_t *je1, String *js)
{
  THD *thd= current_thd;
  json_scan_start(je1, js->charset(), (const uchar *) js->ptr(),
                  (const uchar *) js->ptr() + js->length());
  je1->killed_ptr= (uint32_t *) &thd->killed;
  /*
    Scan value uses the hash table to get the intersection of two arrays.
  */

  if (my_hash_init(PSI_INSTRUMENT_ME, &seen, je1->s.cs, 0, 0, 0,
                   get_key_name, NULL, 0))
    return true;
  seen_hash_inited= true;

  if (!hash_root_inited)
    init_alloc_root(PSI_NOT_INSTRUMENTED, &hash_root, 1024, 0, MYF(0));
  hash_root_inited= true;

  if (!json_read_value(je1) && je1->value_type == JSON_VALUE_ARRAY)
  {
    is_array= true;

    if (create_hash(je1, &items, item_hash_inited, &hash_root,
                  current_thd->mem_root, &temp_je, &stack))
    {
      if (je1->s.error)
        report_json_error(js, je1, 0);
    }
  }

  return false;
}

bool Item_func_json_array_intersect::fix_length_and_dec(THD *thd)
{
  String *js1= args[0]->val_json(&tmp_js1);;

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je1.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &res_je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je2.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &temp_je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &stack, sizeof(struct json_norm_value*), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  if (!args[0]->const_item())
  {
    if (args[1]->const_item())
    {
      std::swap(args[0], args[1]);
    }
    else
    {
      parse_for_each_row= true;
      goto end;
    }
  }

  if (js1 && prepare_json_and_create_hash(&je1, js1))
  {
    return TRUE;
  }

end:
  collation.set(args[0]->collation);
  fix_char_length_ulonglong((ulonglong)
                            2* MY_MIN(args[0]->max_char_length(),
                                      args[1]->max_char_length()));
  set_maybe_null();
  return FALSE;
}


static bool filter_keys(json_engine_t *je1, String *str, HASH items)
{
  int level= je1->stack_p;
  String temp_str(0);
  bool res= true, has_value= false;

  temp_str.append('{');
  while (json_scan_next(je1)==0 && level <= je1->stack_p)
  {
    switch(je1->state)
    {
      case JST_KEY:
      {
        const uchar *key_start= je1->s.c_str;
        const uchar *key_end;
        String str("", 0, je1->s.cs);
        str.append('"');

        do
        {
          key_end= je1->s.c_str;
        } while (json_read_keyname_chr(je1) == 0);

        if (unlikely(je1->s.error))
          goto error;
        if (json_read_value(je1))
          goto error;

        const uchar* value_start= NULL;
        size_t value_len= 0;
        if (get_current_value(je1, value_start, value_len))
          goto error;

        str.append((const char*)key_start, (size_t)(key_end-key_start));
        str.append('"');
        str.append('\0');

        char *curr_key= (char*)malloc((size_t)(str.length()+3));
        strncpy(curr_key, str.ptr(), str.length());

        if (my_hash_search(&items, (const uchar*)curr_key, strlen(curr_key)))
        {
          has_value= true;

          temp_str.append('"');
          temp_str.append((const char*)key_start, (size_t)(key_end-key_start));
          temp_str.append('"');

          temp_str.append(':');

          temp_str.append((const char*)value_start, value_len);

          temp_str.append(',');
        }
        free(curr_key);
      }
    }
  }

  res= false;

  if (has_value)
  {
    temp_str.chop();
    temp_str.append('}');
    str->append(temp_str.ptr(), temp_str.length());
  }

error:
  return res;
}

String* Item_func_json_object_filter_keys::val_str(String *str)
{
  DBUG_ASSERT(fixed());

  String *js1= args[0]->val_json(&tmp_js1);

  if (null_value || args[0]->null_value)
    goto null_return;

  str->set_charset(js1->charset());
  str->length(0);

  json_scan_start(&je1, js1->charset(),(const uchar *) js1->ptr(),
                  (const uchar *) js1->ptr() + js1->length());

  if (json_read_value(&je1) || je1.value_type != JSON_VALUE_OBJECT)
    goto error_return;

  if(filter_keys(&je1, str, items))
    goto null_return;

   if (str->length())
   {
    json_scan_start(&je_res, str->charset(), (const uchar *) str->ptr(),
                  (const uchar *) str->ptr() + str->length());
    str= &tmp_js1;
    if (json_nice(&je_res, str, Item_func_json_format::LOOSE))
      goto error_return;

    null_value= 0;
    return str;
  }
  else
  {
    goto null_return;
  }


error_return:
  if (je1.s.error)
    report_json_error(js1, &je1, 0);
null_return:
  null_value= 1;
  return NULL;
}


bool Item_func_json_object_filter_keys::fix_length_and_dec(THD *thd)
{
  String *js2= args[1]->val_json(&tmp_js2);

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je1.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je_res.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &temp_je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &temp_je2.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &stack, sizeof(struct json_norm_value*), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  if (args[1]->null_value)
  {
    null_value= 1;
    return FALSE;
  }

  json_scan_start(&temp_je, js2->charset(),(const uchar *) js2->ptr(),
                  (const uchar *) js2->ptr() + js2->length());
  if (!hash_root_inited)
    init_alloc_root(PSI_NOT_INSTRUMENTED, &hash_root, 1024, 0, MYF(0));
  hash_root_inited= true;

  if (json_read_value(&temp_je) || temp_je.value_type != JSON_VALUE_ARRAY ||
      create_hash(&temp_je, &items, hash_inited, &hash_root, current_thd->mem_root, &temp_je2, &stack))
  {
    if (temp_je.s.error)
      report_json_error(js2, &temp_je, 0);
    null_value= 1;
    return FALSE;
  }

  max_length= args[0]->max_length;
  set_maybe_null();

  return FALSE;
}

static bool convert_to_array(json_engine_t *je, String *str)
{
  int level= je->stack_p;
  String temp_str(0);
  temp_str.append('[');

  while (json_scan_next(je)==0 && level <= je->stack_p)
  {
    switch(je->state)
    {
      case JST_KEY:
      {
        temp_str.append('[');

        const uchar *key_start= je->s.c_str;
        const uchar *key_end;

        do
        {
          key_end= je->s.c_str;
        } while (json_read_keyname_chr(je) == 0);

        if (unlikely(je->s.error))
          return true;

        temp_str.append('"');
        temp_str.append((const char*)key_start, (size_t)(key_end-key_start));
        temp_str.append('"');

        temp_str.append(',');

        int v_len= 0;
        const uchar *value= NULL;

        if (json_read_value(je))
          return true;
        value= je->value_begin;
        if (json_value_scalar(je))
          v_len= (int)(je->value_end - value);
        else
        {
          if (json_skip_level(je))
            return true;
          v_len= (int)(je->s.c_str - value);
        }
        temp_str.append((const char *) value, v_len);

        temp_str.append(']');
        temp_str.append(',');
      }
    }
  }
  if (je->s.error)
    return true;

  temp_str.chop(); /* remove the last comma. */
  temp_str.append(']');
  str->append(temp_str.ptr(), temp_str.length());
  return false;
}

String* Item_func_json_object_to_array::val_str(String *str)
{
  THD *thd;
  DBUG_ASSERT(fixed());

  String *js1= args[0]->val_str(&tmp);

  if (args[0]->null_value)
    goto null_return;

  str->set_charset(js1->charset());
  str->length(0);

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);
  json_scan_start(&je, js1->charset(),(const uchar *) js1->ptr(),
                  (const uchar *) js1->ptr() + js1->length());
  je.killed_ptr= (uint32_t *) &thd->killed;

  if (json_read_value(&je))
    goto error_return;
  if (je.value_type != JSON_VALUE_OBJECT)
    goto null_return;

  if (convert_to_array(&je, str))
    goto error_return;

  if (str->length())
  {
    json_scan_start(&je, str->charset(), (const uchar *) str->ptr(),
                  (const uchar *) str->ptr() + str->length());
    str= &tmp;
    if (json_nice(&je, str, Item_func_json_format::LOOSE))
      goto error_return;

    null_value= 0;
    return str;
  }
  else
  {
    goto null_return;
  }

error_return:
  if (je.s.error)
    report_json_error(js1, &je, 0);
null_return:
  null_value= 1;
  return NULL;
}


bool Item_func_json_object_to_array::fix_length_and_dec(THD *thd)
{
  max_length= args[0]->max_length + (args[0]->max_length/2);
  set_maybe_null();

  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  return FALSE;
}


static bool check_unique_keys(json_engine_t *je)
{
  HASH unique_keys;
  int level= je->stack_p;

  DBUG_EXECUTE_IF("json_check_min_stack_requirement",
                  return dbug_json_check_min_stack_requirement(););
  if (check_stack_overrun(current_thd, STACK_MIN_SIZE , NULL))
    return false;

  if (my_hash_init(PSI_INSTRUMENT_ME, &unique_keys, je->s.cs,
                   0, 0, 0, get_key_name, my_free, 0))
    return false;

  while (json_scan_next(je) == 0 && je->stack_p >= level)
  {
    if (je->state == JST_KEY)
    {
      const uchar *key_start, *key_end;
      int key_len;

      key_start= je->s.c_str;
      do
      {
        key_end= je->s.c_str;
      } while (json_read_keyname_chr(je) == 0);

      if (unlikely(je->s.error))
      {
        my_hash_free(&unique_keys);
        return false;
      }

      key_len= (int)(key_end - key_start);

      char *curr_key= (char*)my_malloc(PSI_NOT_INSTRUMENTED, key_len + 1, MYF(0));
      if (!curr_key)
      {
        my_hash_free(&unique_keys);
        return false;
      }

      memcpy(curr_key, key_start, key_len);
      curr_key[key_len]= '\0';

      if (my_hash_search(&unique_keys, (const uchar*)curr_key, key_len))
      {
        my_free(curr_key);
        my_hash_free(&unique_keys);
        return false;
      }

      if (my_hash_insert(&unique_keys, (const uchar*)curr_key))
      {
        my_free(curr_key);
        my_hash_free(&unique_keys);
        return false;
      }

      if (json_read_value(je))
      {
        my_hash_free(&unique_keys);
        return false;
      }

      // Handle nested structures: delegate to value handler
      if (!json_value_scalar(je))
      {
        if (!handle_nested_value(je))
        {
          my_hash_free(&unique_keys);
          return false;
        }
      }
    }
  }
  my_hash_free(&unique_keys);

  if (je->s.error)
    return false;

  return true;
}


// Checks type and delegates to appropriate function
static bool handle_nested_value(json_engine_t *je)
{
  int level= je->stack_p;

  DBUG_EXECUTE_IF("json_check_min_stack_requirement",
                  return dbug_json_check_min_stack_requirement(););
  if (check_stack_overrun(current_thd, STACK_MIN_SIZE , NULL))
    return false;

  if (je->value_type == JSON_VALUE_OBJECT)
    return check_unique_keys(je);

  if (je->value_type == JSON_VALUE_ARRAY)
  {
    // If value is an array, iterate through elements and handle each value
    while (json_scan_next(je) == 0 && je->stack_p >= level)
    {
      if (je->state == JST_VALUE)
      {
        if (json_read_value(je))
          return false;

        // Handle nested structures: delegate to value handler recursively
        if (!json_value_scalar(je))
        {
          if (!handle_nested_value(je))
            return false;
        }
      }
    }

    if (je->s.error)
      return false;

    return true;
  }

  return json_skip_level(je) == 0;
}


bool Item_func_is_json::val_bool()
{
  bool result= true;
  bool unique_keys= true;
  THD *thd;
  String *js= args[0]->val_json(&tmp_value);

  if ((null_value= args[0]->null_value))
    return 0;

  thd= current_thd;
  JSON_DO_PAUSE_EXECUTION(thd, 0.0002);

  json_scan_start(&je, js->charset(), (const uchar*)js->ptr(),
                  (const uchar*)js->end());
  je.killed_ptr= (uint32_t *) &thd->killed;

  if (json_read_value(&je))
    goto js_error;

  switch (type_constraint)
  {
  case JSON_VALUE_ANY:
    result= true;
    break;
  case JSON_ARRAY:
    result= (je.value_type == JSON_VALUE_ARRAY);
    break;
  case JSON_OBJECT:
    result= (je.value_type == JSON_VALUE_OBJECT);
    break;
  case JSON_SCALAR:
    result= (json_value_scalar(&je));
    break;
  }

  if (with_unique_keys &&
     (je.value_type == JSON_VALUE_OBJECT || je.value_type == JSON_VALUE_ARRAY))
  {
    if (je.value_type == JSON_VALUE_OBJECT)
      unique_keys= check_unique_keys(&je);
    else
      // For arrays, use handle_nested_value which will iterate through elements
      unique_keys= handle_nested_value(&je);

    if (je.s.error)
      goto js_error;
  }
  else
  {
    // verify JSON is well-formed
    while (json_scan_next(&je) == 0) {}
    if (je.s.error)
      goto js_error;
  }

  return negated ? !(result && unique_keys) : (result && unique_keys);
js_error:
  if (je.s.error != JE_KILLED)
    return negated;
  report_json_error(js, &je, 0);
  null_value= true;
  return 0;
}


bool Item_func_is_json::fix_length_and_dec(THD *thd)
{
  mem_root_dynamic_array_init(thd->mem_root, PSI_INSTRUMENT_MEM,
                              &je.stack, sizeof(int), NULL,
                              JSON_DEPTH_DEFAULT, JSON_DEPTH_INC, MYF(0));

  if (Item_bool_func::fix_length_and_dec(thd))
    return TRUE;
  set_maybe_null();

  return FALSE;
}


void Item_func_is_json::print(String *str, enum_query_type query_type)
{
  args[0]->print_parenthesised(str, query_type, precedence());
  
  if (negated)
    str->append(STRING_WITH_LEN(" IS NOT JSON"));
  else
    str->append(STRING_WITH_LEN(" IS JSON"));
  
  switch (type_constraint)
  {
  case JSON_ARRAY:
    str->append(STRING_WITH_LEN(" ARRAY"));
    break;
  case JSON_OBJECT:
    str->append(STRING_WITH_LEN(" OBJECT"));
    break;
  case JSON_SCALAR:
    str->append(STRING_WITH_LEN(" SCALAR"));
    break;
  case JSON_VALUE_ANY:
    break;
  }
  
  if (with_unique_keys)
    str->append(STRING_WITH_LEN(" WITH UNIQUE KEYS"));
}


bool Item_func_member_of::val_bool()
{
  DBUG_ASSERT(fixed());

  bool res= json_contains_item->val_bool();
  /*
    Note: MariaDB intentionally diverges from MySQL's documented behavior
    ("If value is NULL, returns NULL"). MariaDB evaluates SELECT NULL MEMBER OF
    ('[null]') as 1 and SELECT NULL MEMBER OF ('[1,2,3]') as 0. When args[0] is
    SQL NULL, json_quote_item returns the string "null" (per MDEV-13645), which
    json_contains_item matches against JSON null in the array. Container NULL
    (args[1] IS NULL) still propagates SQL NULL via json_contains_item->null_value.
  */
  if (json_contains_item->null_value)
  {
    null_value= 1;
    return false;
  }
  null_value= 0;
  return negated ? !res : res;
}

bool Item_func_member_of::fix_length_and_dec(THD *thd)
{
  /*
    Item 7: Call through the explicit immediate parent (Item_func_opt_neg).
    Item_func_opt_neg does not itself override fix_length_and_dec — the call
    resolves through Item_bool_func::fix_length_and_dec — but naming the
    direct parent makes the inheritance intent explicit and consistent with
    the walk() and transform() overrides below.
  */
  if (Item_func_opt_neg::fix_length_and_dec(thd))
    return true;

  set_maybe_null();
  return create_helpers(thd);
}


/*
  Build the hidden JSON_QUOTE(args[0]) and JSON_CONTAINS(args[1], ...)
  items that val_bool() evaluates.  They are not in args[], so each copy
  of this item needs its own (see deep_copy()).
*/
bool Item_func_member_of::create_helpers(THD *thd)
{
  /*
    JSON_CONTAINS compares bytes, so it gets the array in utf8mb4.  args[1]
    itself is not replaced, so that this item still equals the same
    expression written elsewhere, e.g. in GROUP BY.
  */
  Item *container= args[1];
  container_conv= NULL;
  if (args[1]->collation.collation != &my_charset_utf8mb4_bin &&
      args[1]->needs_charset_converter(&my_charset_utf8mb4_bin))
  {
    Item *conv= new (thd->mem_root)
      Item_func_conv_charset(thd, args[1], &my_charset_utf8mb4_bin);
    if (!conv || conv->fix_fields(thd, &conv))
      return true;
    container_conv= static_cast<Item_func *>(conv);
    container= conv;
  }

  List<Item> contains_args;
  if (contains_args.push_back(container, thd->mem_root))
    return true;

  /*
    Convert the candidate to a JSON value.  A JSON-typed candidate passes
    through unchanged; SQL NULL becomes the JSON null literal.
  */
  Item_func_json_quote *jq= new (thd->mem_root)
    Item_func_member_of_candidate(thd, args[0], is_json_type(args[0]));
  if (!jq)
    return true;
  if (jq->fix_length_and_dec(thd))
    return true;

  jq->used_tables_and_const_cache_init();
  jq->used_tables_and_const_cache_join(args[0]);
  json_quote_item= jq;
  if (contains_args.push_back(json_quote_item, thd->mem_root))
    return true;

  Item_func_json_contains *jc= new (thd->mem_root) Item_func_json_contains(thd, contains_args, true);
  if (!jc)
    return true;
  if (jc->fix_length_and_dec(thd))
    return true;
  /* Propagate used-tables/const state from the freshly fixed arguments. */
  jc->used_tables_and_const_cache_init();
  jc->used_tables_and_const_cache_join(container);
  jc->used_tables_and_const_cache_join(json_quote_item);
  json_contains_item= jc;

  return false;
}


/*
  The copy gets its own helper items, built from its own copied arguments,
  like Item_func_in::deep_copy() does for its comparators.  With shared
  helpers, walk() on the copy reached the original's arguments: condition
  pushdown into a derived table cleans up the pushed copy, and that also
  cleaned up the original select-list columns.
*/
Item *Item_func_member_of::deep_copy(THD *thd) const
{
  Item_func_member_of *copy=
    static_cast<Item_func_member_of *>(Item_func_opt_neg::deep_copy(thd));
  if (copy && copy->create_helpers(thd))
    return nullptr;
  return copy;
}


bool Item_func_member_of::walk(Item_processor processor, void *arg, item_walk_flags flags)
{
  /*
    Item 9: Explicitly walk json_contains_item (and transitively json_quote_item
    which lives inside it) because these internal helper items are NOT in the
    args[] array that Item_func_or_sum::walk() iterates via walk_args().
    Item_func_member_of::args[] contains only {args[0]=candidate, args[1]=container};
    the helper items are hidden children that would be completely skipped without
    this explicit call.  Removing it causes processors such as used_tables and
    equal-field propagation to miss those items.

    Call through Item_func_opt_neg (immediate parent) instead of Item_bool_func
    for the same reason as fix_length_and_dec and transform.
  */
  if (json_contains_item && json_contains_item->walk(processor, arg, flags))
    return true;
  return Item_func_opt_neg::walk(processor, arg, flags);
}

Item *Item_func_member_of::transform(THD *thd, Item_transformer transformer, uchar *arg)
{
  DBUG_ASSERT(!thd->stmt_arena->is_stmt_prepare());
  Item *res= Item_bool_func::transform(thd, transformer, arg);
  if (res && res == this)
  {
    if (json_quote_item && json_quote_item->type() == Item::FUNC_ITEM)
      static_cast<Item_func*>(json_quote_item)->arguments()[0]= args[0];
    if (json_contains_item && json_contains_item->type() == Item::FUNC_ITEM)
    {
      if (container_conv)
        container_conv->arguments()[0]= args[1];
      else
        static_cast<Item_func*>(json_contains_item)->arguments()[0]= args[1];
      static_cast<Item_func*>(json_contains_item)->arguments()[1]= json_quote_item;
    }
  }
  return res;
}



void Item_func_member_of::update_used_tables()
{
  Item_func_opt_neg::update_used_tables();
  if (json_quote_item)
  {
    if (json_quote_item->type() == Item::FUNC_ITEM)
      static_cast<Item_func*>(json_quote_item)->arguments()[0]= args[0];
    json_quote_item->update_used_tables();
  }
  if (json_contains_item)
  {
    if (json_contains_item->type() == Item::FUNC_ITEM)
    {
      if (container_conv)
        container_conv->arguments()[0]= args[1];
      else
        static_cast<Item_func*>(json_contains_item)->arguments()[0]= args[1];
      static_cast<Item_func*>(json_contains_item)->arguments()[1]= json_quote_item;
    }
    json_contains_item->update_used_tables();
  }
}


void Item_func_member_of::print(String *str, enum_query_type query_type)
{
  args[0]->print_parenthesised(str, query_type, higher_precedence());
  if (negated)
    str->append(STRING_WITH_LEN(" not"));
  str->append(STRING_WITH_LEN(" member of ("));
  args[1]->print(str, query_type);
  str->append(')');
}


/*
  Range-optimizer hooks, following the same pattern
  Item_func_spatial_rel::get_mm_leaf() uses to hook spatial predicates onto
  RTREE indexes (sql/item_geofunc.cc), adapted for a JSON array
  (HA_KEY_ALG_ARRAY / hlindex) index: args[1] (the array/field side) is
  fixed -- MEMBER OF has no reversed "array MEMBER OF value" form -- so
  this mirrors Item_func_between's get_mm_tree()/get_func_mm_tree() shape
  rather than Item_bool_func2_with_rev's.
*/

SEL_TREE *Item_func_member_of::get_mm_tree(RANGE_OPT_PARAM *param,
                                           Item **cond_ptr)
{
  DBUG_ENTER("Item_func_member_of::get_mm_tree");
  /*
    A range built from get_mm_leaf() below is a point lookup for rows whose
    array *contains* the value -- the correct (and only) shape for MEMBER
    OF. NOT MEMBER OF asks for rows whose array does *not* contain it,
    which is not expressible as a range against this index at all,
    so let it fall back to a full scan + row filter, same as before this
    range-optimizer hookup existed.
  */
  if (negated)
    DBUG_RETURN(NULL);
  DBUG_RETURN(get_full_func_mm_tree_for_args(param, args[1], args[0]));
}

SEL_TREE *Item_func_member_of::get_func_mm_tree(RANGE_OPT_PARAM *param,
                                                Field *field, Item *value)
{
  DBUG_ENTER("Item_func_member_of::get_func_mm_tree");
  DBUG_RETURN(get_mm_parts(param, field, functype(), value));
}

static SEL_ARG sel_arg_impossible_member_of(SEL_ARG::IMPOSSIBLE);

static SEL_ARG *json_array_point_leaf(RANGE_OPT_PARAM *param, Field *field,
                                      KEY_PART *key_part, Item *json_value)
{
  if (key_part->image_type != Field::itMVI)
    return 0;

  uint keynr= param->real_keynr[key_part->key];
  if (param->table->hlindex_open(keynr) || param->table->hlindex_lock(keynr))
    return 0;

  uchar *key_buf= (uchar*) alloc_root(param->mem_root, JSON_INDEX_KEY_MAX_LEN);
  if (!key_buf)
    return 0; // out of memory

  if (param->table->hli->make_key(param->thd, json_value, key_buf))
    return &sel_arg_impossible_member_of; // NULL, or a JSON object/array

  SEL_ARG *tree;
  if (!(tree= new (param->mem_root) SEL_ARG(field, key_buf, key_buf)))
    return 0; // out of memory

  /*
    This constructor sets maybe_null from field->real_maybe_null(), i.e.
    whether the JSON column itself is nullable -- not whether key_buf is a
    null-indicator-prefixed key image the way a real nullable key part's
    min_value/max_value would be. key_buf is always a real {typ, value}
    key built by make_key() (typ is never 0, see
    json_index_encode_token()), never a null marker, regardless of the
    column's own nullability -- a NULL row simply has no hlindex entry to
    find (json_index::insert_row() skips it), so this tree is never used
    to search for NULL. Leaving maybe_null set would make
    SEL_ARG::is_null_interval() and friends misread that always-nonzero
    typ byte as "NULL", corrupting every lookup once the column is
    nullable (see also key_parts->null_bit in test_quick_select(),
    opt_range.cc, same reasoning).
  */
  tree->maybe_null= false;

  /*
    Reuse GEOM_FLAG as the generic "opaque, don't combine algebraically"
    marker (SEL_ARG::min_flag/max_flag are uint8 and GEOM_FLAG=128 is
    already the top bit): key_and()/key_or()'s refusal to AND/OR-combine
    two GEOM_FLAG ranges on the same keypart applies here too, and is the
    correct, conservative behavior for MEMBER OF -- two differently-valued
    membership tests against the same array are not contradictory the way
    two differently-valued equalities on a scalar field would be.
  */
  tree->min_flag= GEOM_FLAG;
  tree->max_flag= NO_MAX_RANGE;
  return tree;
}

SEL_ARG *
Item_func_member_of::get_mm_leaf(RANGE_OPT_PARAM *param, Field *field,
                                 KEY_PART *key_part, Item_func::Functype,
                                 Item *value)
{
  DBUG_ENTER("Item_func_member_of::get_mm_leaf");
  /*
    json_quote_item (built once in fix_length_and_dec(), for the same
    args[0]) already renders the candidate as JSON text -- the same
    rendering val_bool()'s JSON_CONTAINS(array, JSON_QUOTE(value)) uses.
    Reuse it instead of building another Item_func_json_quote here.
  */
  DBUG_ASSERT(value == args[0]);
  Item *json_value= json_quote_item ? (Item *) json_quote_item : value;
  DBUG_RETURN(json_array_point_leaf(param, field, key_part, json_value));
}

SEL_ARG *
Item_func_json_overlaps::get_mm_leaf(RANGE_OPT_PARAM *param, Field *field,
                                     KEY_PART *key_part, Item_func::Functype,
                                     Item *value)
{
  return json_array_point_leaf(param, field, key_part, value);
}

SEL_TREE *Item_func_json_contains::get_mm_tree(RANGE_OPT_PARAM *param,
                                               Item **)
{
  /* Cannot handle when a third (path) argument is supplied */
  if (arg_count != 2)
    return NULL;
  return get_full_func_mm_tree_for_args(param, args[0], args[1]);
}

SEL_ARG *
Item_func_json_contains::get_mm_leaf(RANGE_OPT_PARAM *param, Field *field,
                                     KEY_PART *key_part, Item_func::Functype,
                                     Item *value)
{
  return json_array_point_leaf(param, field, key_part, value);
}

bool Item_func_json_contains::count_sargable_conds(void *arg)
{
  /* Item_func_json_contains::add_key_fields writes up to one entry */
  ((SELECT_LEX*) arg)->cond_count++;
  return 0;
}
