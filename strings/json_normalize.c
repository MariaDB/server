/* Copyright (c) 2021, Eric Herman and MariaDB Foundation.
   Copyright (c) 2026, MariaDB plc.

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

#include <my_global.h>
#include <json_lib.h>

#ifndef PSI_JSON
#define PSI_JSON PSI_NOT_INSTRUMENTED
#endif

#ifndef JSON_MALLOC_FLAGS
#define JSON_MALLOC_FLAGS MYF(MY_THREAD_SPECIFIC|MY_WME)
#endif


enum json_norm_visit_state {
  UNPROCESSED,
  CLOSE_NON_SCALAR,
  WRITE_KEY,
  WRITE_ITEM_SEPARATOR
};

/*
  The json_norm_frame is used to simulate recurssion using iterative fashion.

  -> val: Which json node we are processing.
  -> index: Which child we are on.
     For object, eg: {"a":1, "b":2 } then a is child 0 and b is child 1.
     For array, eg: [1, 2, 3] 1 is child 0, 2 is child 1, 3 is child 2.
  -> visited: Which phase of processing we are at. Mainly used for printing.
      UNPROCESSED: First time we saw this node. If it is an object or array,
         set to 1 and push the frame in the stack.
      CLOSE_NON_SCALAR: You are seeing the node after processing the children
      WRITE_KEY: print object key for index
      WRITE_ITEM_SEPARATOR: print array comma for index
*/
struct json_norm_frame
{
  struct json_norm_value *val;
  size_t index;
  enum json_norm_visit_state visited;
};

/*
From the EXPIRED DRAFT JSON Canonical Form
https://datatracker.ietf.org/doc/html/draft-staykov-hu-json-canonical-form-00

2. JSON canonical form

  The canonical form is defined by the following rules:
  *  The document MUST be encoded in UTF-8 [UTF-8]
  *  Non-significant(1) whitespace characters MUST NOT be used
  *  Non-significant(1) line endings MUST NOT be used
  *  Entries (set of name/value pairs) in JSON objects MUST be sorted
     lexicographically(2) by their names
  *  Arrays MUST preserve their initial ordering

  (1)As defined in JSON data-interchange format [JSON], JSON objects
     consists of multiple "name"/"value" pairs and JSON arrays consists
     of multiple "value" fields. Non-significant means not part of
     "name" or "value".


  (2)Lexicographic comparison, which orders strings from least to
     greatest alphabetically based on the UCS (Unicode Character Set)
     codepoint values.
*/


struct json_norm_array {
  DYNAMIC_ARRAY values;
};


struct json_norm_object {
  DYNAMIC_ARRAY kv_pairs;
};


struct json_norm_value {
  enum json_value_types type;
  union {
    DYNAMIC_STRING number;
    LEX_STRING string;
    struct json_norm_array array;
    struct json_norm_object object;
  } value;
};


struct json_norm_kv {
  LEX_STRING key;
  struct json_norm_value  value;
};


static void *
json_norm_malloc(size_t size)
{
  return my_malloc(PSI_JSON, size, JSON_MALLOC_FLAGS);
}


int
json_norm_string_init(LEX_STRING *string, const char *str, size_t len)
{
  string->length= len + 1;
  string->str= json_norm_malloc(string->length);
  if (!string->str)
  {
    string->length= 0;
    return 1;
  }
  strncpy(string->str, str, len);
  string->str[len]= 0;
  return 0;
}


void
json_norm_string_free(LEX_STRING *string)
{
  my_free(string->str);
  string->str= NULL;
  string->length= 0;
}


void
json_norm_number_free(DYNAMIC_STRING *number)
{
  dynstr_free(number);
  number->length= 0;
}


int
json_normalize_number(DYNAMIC_STRING *out, const char *str, size_t str_len)
{
  int err= 0;
  long int magnitude= 0;
  int negative= 0;
  size_t i= 0;
  size_t j= 0;
  size_t k= 0;
  char *buf= NULL;
  size_t buf_size = str_len + 1;

  buf= json_norm_malloc(buf_size);
  if (!buf)
    return 1;

  memset(buf, 0x00, buf_size);

  if (str[0] == '-')
  {
    negative= 1;
    ++i;
  }

  /* grab digits preceding the decimal */
  for (; i < str_len && str[i] != '.' && str[i] != 'e' && str[i] != 'E'; ++i)
    buf[j++] = str[i];

  magnitude = (long)(j - 1);

  if (i < str_len)
  {
    /* skip the . */
    if (str[i] == '.')
      ++i;

    /* grab rest of digits before the E */
    for (; i < str_len && str[i] != 'e' && str[i] != 'E'; ++i)
      buf[j++] = str[i];
  }

  /* trim trailing zeros */
  for (k = j - 1; k && buf[k] == '0'; --k, --j)
    buf[k] = '\0';

  /* trim the leading zeros */
  for (k = 0; buf[k] && buf[k] == '0'; ++k);
  if (k)
  {
    memmove(buf, buf + k, j - k);
    j = j - k;
    buf[j] = '\0';
    magnitude -= (long)k;
  }

  if (!j)
  {
    err= dynstr_append_mem(out, STRING_WITH_LEN("0.0E0"));
    my_free(buf);
    return err;
  }

  if (negative)
    err|= dynstr_append_mem(out, STRING_WITH_LEN("-"));
  err|= dynstr_append_mem(out, buf, 1);
  err|= dynstr_append_mem(out, STRING_WITH_LEN("."));
  if (j == 1)
    err|= dynstr_append_mem(out, STRING_WITH_LEN("0"));
  else
    err|= dynstr_append(out, buf + 1);

  err|= dynstr_append_mem(out, STRING_WITH_LEN("E"));

  if (i < str_len && (str[i] == 'e' || str[i] == 'E'))
  {
    char *endptr = NULL;
    /* skip the [eE] */
    ++i;
    /* combine the exponent with current magnitude */
    magnitude += strtol(str + i, &endptr, 10);
  }
  snprintf(buf, buf_size, "%ld", magnitude);
  err|= dynstr_append(out, buf);

  my_free(buf);
  return err ? 1 : 0;
}


static int
json_norm_object_append_key_value(struct json_norm_object *obj,
                                  DYNAMIC_STRING *key,
                                  struct json_norm_value *val)
{
  struct json_norm_kv pair;
  int err= json_norm_string_init(&pair.key, key->str, key->length);

  if (err)
    return 1;

  pair.value= *val;

  err|= insert_dynamic(&obj->kv_pairs, &pair);
  if (err)
  {
    json_norm_string_free(&pair.key);
    return 1;
  }

  return 0;
}


static struct json_norm_kv*
json_norm_object_get_last_element(struct json_norm_object *obj)
{
  struct json_norm_kv *kv;

  DBUG_ASSERT(obj->kv_pairs.elements > 0);
  kv= dynamic_element(&obj->kv_pairs,
                      obj->kv_pairs.elements - 1,
                      struct json_norm_kv*);
  return kv;
}


static struct json_norm_value*
json_norm_array_get_last_element(struct json_norm_array *arr)
{
  struct json_norm_value *val;

  DBUG_ASSERT(arr->values.elements > 0);
  val= dynamic_element(&arr->values,
                       arr->values.elements - 1,
                       struct json_norm_value*);
  return val;
}


static int
json_norm_array_append_value(struct json_norm_array *arr,
                             struct json_norm_value *val)
{
  return insert_dynamic(&arr->values, val);
}


int
json_norm_init_dynamic_array(size_t element_size, void *where)
{
  const size_t init_alloc= JSON_DEPTH_INC;
  const size_t alloc_increment= JSON_DEPTH_INC;
  return my_init_dynamic_array(PSI_JSON, where, element_size,
                               init_alloc, alloc_increment,
                               JSON_MALLOC_FLAGS);
}


int
json_norm_value_object_init(struct json_norm_value *val)
{
  const size_t element_size= sizeof(struct json_norm_kv);
  struct json_norm_object *obj= &val->value.object;

  val->type= JSON_VALUE_OBJECT;

  return json_norm_init_dynamic_array(element_size, &obj->kv_pairs);
}


int
json_norm_value_array_init(struct json_norm_value *val)
{
  const size_t element_size= sizeof(struct json_norm_value);
  struct json_norm_array *array= &val->value.array;

  val->type= JSON_VALUE_ARRAY;

  return json_norm_init_dynamic_array(element_size, &array->values);
}


static int
json_norm_value_string_init(struct json_norm_value *val,
                            const char *str, size_t len)
{
  val->type= JSON_VALUE_STRING;
  return json_norm_string_init(&val->value.string, str, len);
}

struct qsort_param { uint recurse_level; int err; };

static int json_norm_kv_comp(void *param, const void *a_, const void *b_);

static int json_norm_value_comp(struct qsort_param *param,
                                const struct json_norm_value *a,
                                const struct json_norm_value *b)
{
  if (a->type != b->type)
    return (int) a->type - b->type;

  switch (a->type)
  {
  case JSON_VALUE_OBJECT:
  {
    const DYNAMIC_ARRAY *ao= &a->value.object.kv_pairs;
    const DYNAMIC_ARRAY *bo= &b->value.object.kv_pairs;
    int ret;
    if (ao->elements != bo->elements)
      return ao->elements < bo->elements ? -1 : 1;

    if (my_string_stack_guard && my_string_stack_guard(param->recurse_level++))
      return param->err= 1;
    for (size_t i= 0; i < ao->elements; ++i)
    {
      const struct json_norm_kv *akv=
        dynamic_element(ao, i, struct json_norm_kv*);
      const struct json_norm_kv *bkv=
        dynamic_element(bo, i, struct json_norm_kv*);
      if ((ret= json_norm_kv_comp(param, akv, bkv)))
        return ret;
    }
    param->recurse_level--;
    return 0;
  }
  case JSON_VALUE_ARRAY:
  {
    const DYNAMIC_ARRAY *aa= &a->value.array.values;
    const DYNAMIC_ARRAY *ba= &b->value.array.values;
    int ret;

    if (aa->elements != ba->elements)
      return aa->elements < ba->elements ? -1 : 1;

    if (my_string_stack_guard && my_string_stack_guard(param->recurse_level++))
      return param->err= 1;
    for (size_t i= 0; i < aa->elements; ++i)
    {
      const struct json_norm_value *aval=
        dynamic_element(aa, i, struct json_norm_value*);
      const struct json_norm_value *bval=
        dynamic_element(ba, i, struct json_norm_value*);
      if ((ret= json_norm_value_comp(param, aval, bval)))
        return ret;
    }
    param->recurse_level--;
    return 0;
  }
  case JSON_VALUE_STRING:
  {
    const LEX_STRING *as= &a->value.string;
    const LEX_STRING *bs= &b->value.string;
    if (as->length != bs->length)
      return as->length < bs->length ? -1 : 1;

    return my_strnncoll(&my_charset_utf8mb4_bin,
                        (const uchar *)as->str, as->length,
                        (const uchar *)bs->str, bs->length);
  }
  case JSON_VALUE_NUMBER:
  {
    const DYNAMIC_STRING *anum= &a->value.number;
    const DYNAMIC_STRING *bnum= &b->value.number;
    if (anum->length != bnum->length)
      return anum->length < bnum->length ? -1 : 1;
    return strncmp(anum->str, bnum->str, anum->length);
  }
  case JSON_VALUE_NULL:
  case JSON_VALUE_TRUE:
  case JSON_VALUE_FALSE:
  case JSON_VALUE_UNINITIALIZED:
  default:
    return 0;
  }
}


static int json_norm_kv_comp(void *param_, const void *a_, const void *b_)
{
  const struct json_norm_kv *a= a_, *b= b_;
  struct qsort_param *param= param_;
  int ret;
  if (param->err)
    return 0;
  if (!(ret= my_strnncoll(&my_charset_utf8mb4_bin,
                          (const uchar *)a->key.str, a->key.length,
                          (const uchar *)b->key.str, b->key.length)))
    return json_norm_value_comp(param, &a->value, &b->value);
  return ret;
}


/*
  The function is an iterative DFS, walks the entire json and
  sorts the key-value iteratively. Arrays are only traversed, only
  objects are sorted.
*/
static int json_normalize_sort(struct json_norm_value *root)
{
  DYNAMIC_ARRAY stack;
  struct json_norm_frame frame, child;
  struct json_norm_value *val;
  size_t i;

  if (json_norm_init_dynamic_array(sizeof(struct json_norm_frame), &stack))
    return 1;

  frame.val= root;
  frame.index= 0;
  frame.visited= UNPROCESSED;
  push_dynamic(&stack, &frame);

  do
  {
    frame= *(struct json_norm_frame *)pop_dynamic(&stack);
    val= frame.val;

    if (!val)
      continue;

    if (frame.visited > UNPROCESSED)
    {
      if (val->type == JSON_VALUE_OBJECT)
      {
        struct qsort_param param= {0, 0};
        my_qsort2(dynamic_element(&val->value.object.kv_pairs, 0,
                  struct json_norm_kv*), val->value.object.kv_pairs.elements,
                  sizeof(struct json_norm_kv), json_norm_kv_comp,
                  &param);
        if (param.err)
        {
          delete_dynamic(&stack);
          return 1;
        }
      }
      continue;
    }

    frame.visited= CLOSE_NON_SCALAR;
    push_dynamic(&stack, &frame);

    switch (val->type)
    {
      case JSON_VALUE_OBJECT:
      {
        DYNAMIC_ARRAY *pairs= &val->value.object.kv_pairs;
        for (i= pairs->elements; i > 0; i--)
        {
          struct json_norm_kv *kv=
                dynamic_element(pairs, i-1, struct json_norm_kv*);
          child.val= &kv->value;
          child.index= 0;
          child.visited= UNPROCESSED;
          push_dynamic(&stack, &child);
        }
        break;
      }

      case JSON_VALUE_ARRAY:
      {
        DYNAMIC_ARRAY *values= &val->value.array.values;
        for (i= values->elements; i > 0; i--)
        {
          struct json_norm_value *child_val=
             dynamic_element(values, i-1, struct json_norm_value*);
          child.val= child_val;
          child.index= 0;
          child.visited= UNPROCESSED;
          push_dynamic(&stack, &child);
        }
        break;
      }

      default:
        break;
    }
  } while (stack.elements);

  delete_dynamic(&stack);

  return 0;
}


/*
  Free the entire JSON tree iteratively.
*/
static void json_norm_value_free(struct json_norm_value *root)
{
  DYNAMIC_ARRAY stack;
  struct json_norm_frame frame;
  struct json_norm_value *val;
  size_t i;

  if (json_norm_init_dynamic_array(sizeof(struct json_norm_frame), &stack))
    return;

  frame.val= root;
  frame.index= 0;
  frame.visited= UNPROCESSED;
  push_dynamic(&stack, &frame);

  do
  {
    frame= *(struct json_norm_frame *)pop_dynamic(&stack);
    val= frame.val;

    if (!val)
      continue;

    if (frame.visited > UNPROCESSED)
    {
      switch (val->type)
      {
        case JSON_VALUE_OBJECT:
          delete_dynamic(&val->value.object.kv_pairs);
          break;

        case JSON_VALUE_ARRAY:
          delete_dynamic(&val->value.array.values);
          break;

        case JSON_VALUE_STRING:
          json_norm_string_free(&val->value.string);
          break;

        case JSON_VALUE_NUMBER:
          json_norm_number_free(&val->value.number);
          break;

        default: break;
      }
      val->type= JSON_VALUE_UNINITIALIZED;
      continue;
    }

    frame.visited= CLOSE_NON_SCALAR;
    push_dynamic(&stack, &frame);

    switch (val->type)
    {
      case JSON_VALUE_OBJECT:
      {
        DYNAMIC_ARRAY *pairs= &val->value.object.kv_pairs;
        for (i= 0; i < pairs->elements; i++)
        {
          struct json_norm_kv *kv=
            dynamic_element(pairs, i, struct json_norm_kv*);
          json_norm_string_free(&kv->key);
          frame.val= &kv->value;
          frame.visited= UNPROCESSED;
          push_dynamic(&stack, &frame);
        }
        break;
      }

      case JSON_VALUE_ARRAY:
      {
        DYNAMIC_ARRAY *values= &val->value.array.values;
        for (i= 0; i < values->elements; i++)
        {
          struct json_norm_value *child=
            dynamic_element(values, i, struct json_norm_value*);
          frame.val= child;
          frame.visited= UNPROCESSED;
          push_dynamic(&stack, &frame);
        }
        break;
      }

      case JSON_VALUE_STRING:
        json_norm_string_free(&val->value.string);
        break;

      case JSON_VALUE_NUMBER:
        json_norm_number_free(&val->value.number);
        break;

      default: break;
    }
  } while (stack.elements);

  delete_dynamic(&stack);

  return;
}


/*
  We use "visited" to keep track of where we are while appending the JSON,
  since we are doing this without real recursion.

  0: Seeing this first time. If it's an object or array, we will append the
     opening bracket as needed and then push its children.
  1: We are done appending all children. Now we just need to append the
     closing bracket.
  2: Only for objects. It means we still have to append the key and ':'
     before appending the child value.
  3: Only for arrays. We might need to append a ',' before the next element.

  This lets us simulate recursive JSON appending using our own stack.

  return values:
  1: failure
  0: success
*/
static int json_norm_to_string(DYNAMIC_STRING *buf,
                               struct json_norm_value *root)
{
  DYNAMIC_ARRAY stack;
  struct json_norm_frame frame, child_frame;
  struct json_norm_value *val;
  size_t i;

  if (json_norm_init_dynamic_array(sizeof(struct json_norm_frame), &stack))
    return 1;

  frame.val= root;
  frame.index= 0;
  frame.visited= UNPROCESSED;

  push_dynamic(&stack, &frame);

  do
  {
    frame= *(struct json_norm_frame *)pop_dynamic(&stack);
    val= frame.val;

    if (!val)
      continue;

    if (frame.visited == CLOSE_NON_SCALAR)
    {
      if (val->type == JSON_VALUE_OBJECT)
      {
        if (dynstr_append_mem(buf, STRING_WITH_LEN("}")))
          goto error;
      }
      else if (val->type == JSON_VALUE_ARRAY)
      {
        if (dynstr_append_mem(buf, STRING_WITH_LEN("]")))
          goto error;
      }
      continue;
    }
    else if (frame.visited == WRITE_KEY)
    {
      struct json_norm_object *obj= &val->value.object;
      struct json_norm_kv *kv=
          dynamic_element(&obj->kv_pairs, frame.index, struct json_norm_kv*);

      if (frame.index > 0 && dynstr_append_mem(buf, STRING_WITH_LEN(",")))
        goto error;

      if (dynstr_append_mem(buf, STRING_WITH_LEN("\"")) ||
          dynstr_append(buf, kv->key.str) ||
          dynstr_append_mem(buf, STRING_WITH_LEN("\":")))
        goto error;
      continue;

    }
    else if (frame.visited == WRITE_ITEM_SEPARATOR)
    {
      if (frame.index > 0 && dynstr_append_mem(buf, STRING_WITH_LEN(",")))
        goto error;
      continue;
    }

    if (val->type != JSON_VALUE_OBJECT && val->type != JSON_VALUE_ARRAY)
    {
      switch (val->type)
      {
        case JSON_VALUE_STRING:
          if (dynstr_append(buf, val->value.string.str))
            goto error;
          break;

        case JSON_VALUE_NUMBER:
          if (dynstr_append(buf, val->value.number.str))
            goto error;
          break;

        case JSON_VALUE_NULL:
          if (dynstr_append_mem(buf, STRING_WITH_LEN("null")))
            goto error;
          break;

        case JSON_VALUE_TRUE:
          if (dynstr_append_mem(buf, STRING_WITH_LEN("true")))
            goto error;
          break;

        case JSON_VALUE_FALSE:
          if (dynstr_append_mem(buf, STRING_WITH_LEN("false")))
            goto error;
          break;

        default: DBUG_ASSERT(0);
          break;
      }
      continue;
    }

    frame.visited= CLOSE_NON_SCALAR;
    push_dynamic(&stack, &frame);

    if (val->type == JSON_VALUE_OBJECT)
    {
      struct json_norm_object *obj= &val->value.object;
      DYNAMIC_ARRAY *pairs= &obj->kv_pairs;

      if (dynstr_append_mem(buf, STRING_WITH_LEN("{")))
        goto error;

      for (i= pairs->elements; i > 0; i--)
      {
        size_t current_index= i-1;
        struct json_norm_kv *kv=
              dynamic_element(pairs, current_index, struct json_norm_kv*);

        child_frame.val= &kv->value;
        child_frame.index= 0;
        child_frame.visited= UNPROCESSED;
        push_dynamic(&stack, &child_frame);

        child_frame.val= val;
        child_frame.index= current_index;
        child_frame.visited= WRITE_KEY;
        push_dynamic(&stack, &child_frame);
      }
    }
    else
    {
      struct json_norm_array *arr= &val->value.array;
      DYNAMIC_ARRAY *values= &arr->values;

      if (dynstr_append_mem(buf, STRING_WITH_LEN("[")))
        goto error;

      for (i= values->elements; i > 0; i--)
      {
        size_t current_index= i-1;
        struct json_norm_value *child=
              dynamic_element(values, current_index, struct json_norm_value*);

        child_frame.val= child;
        child_frame.index= 0;
        child_frame.visited= UNPROCESSED;
        push_dynamic(&stack, &child_frame);

        child_frame.val= val;
        child_frame.index= current_index;
        child_frame.visited= WRITE_ITEM_SEPARATOR;
        push_dynamic(&stack, &child_frame);
      }
    }
  } while (stack.elements);

  delete_dynamic(&stack);
  return 0;
error:
  delete_dynamic(&stack);
  return 1;
}


static int
json_norm_value_number_init(struct json_norm_value *val,
                            const char *number, size_t num_len)
{
  int err;
  val->type= JSON_VALUE_NUMBER;
  err= init_dynamic_string(&val->value.number, NULL, 0, 0);
  if (err)
    return 1;
  err= json_normalize_number(&val->value.number, number, num_len);
  if (err)
    dynstr_free(&val->value.number);
  return err;
}


static void
json_norm_value_null_init(struct json_norm_value *val)
{
  val->type= JSON_VALUE_NULL;
}


static void
json_norm_value_false_init(struct json_norm_value *val)
{
  val->type= JSON_VALUE_FALSE;
}


static void
json_norm_value_true_init(struct json_norm_value *val)
{
  val->type= JSON_VALUE_TRUE;
}


/*
  Store the raw (unprocessed) string value from the JSON engine
  into a normalized value. Used as a fallback when escape decoding fails.
*/
static int
json_norm_value_raw_string_init(struct json_norm_value *val, json_engine_t *je)
{
  const char *je_value_begin= (const char *)je->value_begin;
  size_t je_value_len= (size_t)(je->value_end - je->value_begin);
  return json_norm_value_string_init(val, je_value_begin, je_value_len);
}


static int
json_norm_value_init(struct json_norm_value *val, json_engine_t *je)
{
  int err= 0;
  switch (je->value_type) {
  case JSON_VALUE_STRING:
  {
    if (je->value_escaped)
    {
      /*
        The string contains escape sequences (e.g. \u0041).
        Decode and re-encode to get a canonical form so that
        semantically equal strings like "A" and "\u0041" normalize
        to the same representation.
      */
      uchar stack_buf[256];
      uchar *unescaped= stack_buf;
      int unesc_len;

      if ((size_t)je->value_len > sizeof(stack_buf))
      {
        unescaped= (uchar *) my_malloc(PSI_JSON, je->value_len, MYF(0));
        if (!unescaped)
        {
          err= json_norm_value_raw_string_init(val, je);
          break;
        }
      }

      unesc_len= json_unescape(je->s.cs,
                                je->value, je->value + je->value_len,
                                je->s.cs, unescaped,
                                unescaped + je->value_len);
      if (unesc_len < 0)
      {
        if (unescaped != stack_buf)
          my_free(unescaped);
        err= json_norm_value_raw_string_init(val, je);
      }
      else
      {
        /*
          Re-escape the decoded string. The escaped form can be at most
          6x the unescaped length (\uXXXX) plus quotes.
        */
        size_t esc_buf_len= (size_t)unesc_len * 6 + 3;
        uchar esc_stack_buf[1536];
        uchar *esc_buf= esc_stack_buf;
        int esc_len;

        if (esc_buf_len > sizeof(esc_stack_buf))
        {
          esc_buf= (uchar *) my_malloc(PSI_JSON, esc_buf_len, MYF(0));
          if (!esc_buf)
          {
            if (unescaped != stack_buf)
              my_free(unescaped);
            err= json_norm_value_raw_string_init(val, je);
            break;
          }
        }

        esc_buf[0]= '"';
        esc_len= json_escape(je->s.cs, unescaped, unescaped + unesc_len,
                             je->s.cs, esc_buf + 1,
                             esc_buf + esc_buf_len - 1);
        if (unescaped != stack_buf)
          my_free(unescaped);

        if (esc_len < 0)
        {
          if (esc_buf != esc_stack_buf)
            my_free(esc_buf);
          err= json_norm_value_raw_string_init(val, je);
        }
        else
        {
          esc_buf[1 + esc_len]= '"';
          err= json_norm_value_string_init(val, (const char *)esc_buf,
                                           (size_t)(esc_len + 2));
          if (esc_buf != esc_stack_buf)
            my_free(esc_buf);
        }
      }
    }
    else
    {
      err= json_norm_value_raw_string_init(val, je);
    }
    break;
  }
  case JSON_VALUE_NULL:
  {
    json_norm_value_null_init(val);
    break;
  }
  case JSON_VALUE_TRUE:
  {
    json_norm_value_true_init(val);
    break;
  }
  case JSON_VALUE_FALSE:
  {
    json_norm_value_false_init(val);
    break;
  }
  case JSON_VALUE_ARRAY:
  {
    err= json_norm_value_array_init(val);
    break;
  }
  case JSON_VALUE_OBJECT:
  {
    err= json_norm_value_object_init(val);
    break;
  }
  case JSON_VALUE_NUMBER:
  {
    const char *je_number_begin= (const char *)je->value_begin;
    size_t je_number_len= (je->value_end - je->value_begin);
    err= json_norm_value_number_init(val, je_number_begin, je_number_len);
    break;
  }
  default:
    DBUG_ASSERT(0);
    return 1;
  }
  return err;
}


static int
json_norm_append_to_array(struct json_norm_value *val,
                          json_engine_t *je)
{
  int err= 0;
  struct json_norm_value tmp;

  DBUG_ASSERT(val->type == JSON_VALUE_ARRAY);
  DBUG_ASSERT(je->value_type != JSON_VALUE_UNINITIALIZED);

  err= json_norm_value_init(&tmp, je);

  if (err)
    return 1;

  err= json_norm_array_append_value(&val->value.array, &tmp);

  if (err)
    json_norm_value_free(&tmp);

  return err;
}


static int
json_norm_append_to_object(struct json_norm_value *val,
                           DYNAMIC_STRING *key, json_engine_t *je)
{
  int err= 0;
  struct json_norm_value tmp;

  DBUG_ASSERT(val->type == JSON_VALUE_OBJECT);
  DBUG_ASSERT(je->value_type != JSON_VALUE_UNINITIALIZED);

  err= json_norm_value_init(&tmp, je);

  if (err)
    return 1;

  err= json_norm_object_append_key_value(&val->value.object, key, &tmp);

  if (err)
    json_norm_value_free(&tmp);

  return err;
}


static int
json_norm_parse(struct json_norm_value *root, json_engine_t *je, MEM_ROOT *current_mem_root, MEM_ROOT_DYNAMIC_ARRAY *stack)
{
  size_t current = 0;
  int err = 0;
  DYNAMIC_STRING key;
  struct json_norm_value* root_ptr = root;

  // Set the root pointer in the stack
  mem_root_dynamic_array_set_val(stack, &root_ptr, current);

  err = init_dynamic_string(&key, NULL, 0, 0);
  if (err)
  {
    goto json_norm_parse_end;
  }

  do {
    switch (je->state)
    {
    case JST_KEY:
    {
      const uchar *key_start = je->s.c_str;
      const uchar *key_end;
      struct json_norm_value* new_val_ptr= NULL;
      struct json_norm_value** curr_val_ptr =
            (struct json_norm_value**)(stack->buffer) + current;
      struct json_norm_value* curr_val = *curr_val_ptr;
      DBUG_ASSERT(curr_val->type == JSON_VALUE_OBJECT);

      do
      {
        key_end = je->s.c_str;
      } while (json_read_keyname_chr(je) == 0);

      /* we have the key name */
      /* reset the dynstr: */
      dynstr_trunc(&key, key.length);

      {
        /*
          Decode the key to resolve any Unicode escape sequences
          (e.g. \u006B\u0065\u0079 -> "key"), so that semantically
          equal keys normalize to the same representation.
        */
        size_t raw_len= (size_t)(key_end - key_start);
        uchar key_stack_buf[256];
        uchar *decoded= key_stack_buf;
        int use_heap= (raw_len > sizeof(key_stack_buf));

        if (use_heap)
        {
          decoded= (uchar *) my_malloc(PSI_JSON, raw_len, MYF(0));
          if (!decoded)
          {
            dynstr_append_mem(&key, (char*)key_start, raw_len);
            use_heap= 0;
          }
        }

        if (decoded)
        {
          int dec_len= json_unescape(je->s.cs, key_start,
                                     key_start + raw_len,
                                     je->s.cs, decoded,
                                     decoded + raw_len);
          if (dec_len >= 0)
            dynstr_append_mem(&key, (char*)decoded, (size_t)dec_len);
          else
            dynstr_append_mem(&key, (char*)key_start, raw_len);
        }

        if (use_heap)
          my_free(decoded);
      }

      /* After reading the key, we have a follow-up value. */
      err = json_read_value(je);
      if (err)
        goto json_norm_parse_end;

      err = json_norm_append_to_object(curr_val, &key, je);
      if (err)
        goto json_norm_parse_end;

      if (je->value_type == JSON_VALUE_ARRAY ||
          je->value_type == JSON_VALUE_OBJECT)
      {
        struct json_norm_kv* kv;
        kv = json_norm_object_get_last_element(&curr_val->value.object);
        new_val_ptr = &kv->value;
        if (mem_root_dynamic_array_resize_and_set_val(stack, &new_val_ptr,
                                                      ++current))
        {
          if (mem_root_dynamic_array_resize_not_allowed(stack))
            je->s.error= JE_DEPTH;
          err= 1;
          goto json_norm_parse_end;
        }
      }
      break;
    }
    case JST_VALUE:
    {
      struct json_norm_value** curr_val_ptr =
             (struct json_norm_value**)(stack->buffer) + current;
      struct json_norm_value* curr_val = *curr_val_ptr;
      struct json_norm_array* current_arr = &curr_val->value.array;

      err = json_read_value(je);
      if (err)
        goto json_norm_parse_end;

      DBUG_ASSERT(curr_val->type == JSON_VALUE_ARRAY);

      err = json_norm_append_to_array(curr_val, je);
      if (err)
        goto json_norm_parse_end;

      if (je->value_type == JSON_VALUE_ARRAY ||
          je->value_type == JSON_VALUE_OBJECT)
      {
        struct json_norm_value* element =
                json_norm_array_get_last_element(current_arr);
        if (mem_root_dynamic_array_resize_and_set_val(stack, &element,
                                                      ++current))
        {
          if (mem_root_dynamic_array_resize_not_allowed(stack))
            je->s.error= JE_DEPTH;
          err= 1;
          goto json_norm_parse_end;
        }
      }
      break;
    }
    case JST_OBJ_START:
      /* parser found an object (the '{' in JSON) */
      break;
    case JST_OBJ_END:
      /* parser found the end of the object (the '}' in JSON) */
      /* pop stack */
      --current;
      break;
    case JST_ARRAY_START:
     /* parser found an array (the '[' in JSON) */
      break;
    case JST_ARRAY_END:
      /* parser found the end of the array (the ']' in JSON) */
      /* pop stack */
      --current;
      break;
    }
  } while (json_scan_next(je) == 0);

json_norm_parse_end:
  dynstr_free(&key);
  return err || je->s.error;
}

static int
json_norm_build(struct json_norm_value *root,
                const char *s, size_t size, CHARSET_INFO *cs,
                MEM_ROOT *current_mem_root,
                json_engine_t *je,
                MEM_ROOT_DYNAMIC_ARRAY *stack)
{
  int err= 0;
  volatile const uint32_t *killed_ptr= je->killed_ptr;

  DBUG_ASSERT(s);

  memset(root, 0x00, sizeof(struct json_norm_value));
  root->type= JSON_VALUE_UNINITIALIZED;

  /* json_scan_start clears the killed_ptr */
  err= json_scan_start(je, cs, (const uchar *)s, (const uchar *)(s + size));
  je->killed_ptr= killed_ptr;
  if (json_read_value(je))
  {
    return err;
  }
  err= json_norm_value_init(root, je);

  if (root->type == JSON_VALUE_OBJECT ||
      root->type == JSON_VALUE_ARRAY)
  {
    err= json_norm_parse(root, je, current_mem_root, stack);
    if (err)
    {
      return err;
    }
  }
  else
  {
    while(json_scan_next(je) == 0) /*no-op*/;
  }

  return err;
}


int
json_normalize(DYNAMIC_STRING *result,
               const char *s, size_t size, CHARSET_INFO *cs,
               MEM_ROOT *current_mem_root,
               json_engine_t *temp_je,
               MEM_ROOT_DYNAMIC_ARRAY *stack)
{
  int err= 0;
  uint convert_err= 0;
  struct json_norm_value root;
  char *s_utf8= NULL;
  size_t in_size;
  const char *in;

  DBUG_ASSERT(result);

  memset(&root, 0x00, sizeof(root));
  root.type = JSON_VALUE_UNINITIALIZED;

  /*
     Convert the incoming string to utf8mb4_bin before doing any other work.
     According to JSON RFC 8259, between systems JSON must be UTF-8
     https://datatracker.ietf.org/doc/html/rfc8259#section-8.1
  */
  if (cs == &my_charset_utf8mb4_bin)
  {
    in= s;
    in_size= size;
  }
  else
  {
    in_size= (size * my_charset_utf8mb4_bin.mbmaxlen) + 1;
    s_utf8= json_norm_malloc(in_size);
    if (!s_utf8)
      return 1;
    memset(s_utf8, 0x00, in_size);
    my_convert(s_utf8, (uint32)in_size, &my_charset_utf8mb4_bin,
               s, (uint32)size, cs, &convert_err);
    if (convert_err)
    {
       my_free(s_utf8);
       return 1;
    }
    in= s_utf8;
    in_size= strlen(s_utf8);
  }

  err= json_norm_build(&root, in, in_size,
                    &my_charset_utf8mb4_bin, current_mem_root, temp_je, stack);
  if (root.type == JSON_VALUE_UNINITIALIZED || temp_je->s.error)
    err= 1;
  if (err)
    goto json_normalize_end;

  err= json_normalize_sort(&root) || json_norm_to_string(result, &root);

json_normalize_end:
  json_norm_value_free(&root);
  if (err)
    dynstr_free(result);
  if (s_utf8)
  {
    /* resulting error offset is mapped to original string */
    if (temp_je->s.error)
      temp_je->s.c_str= (const uchar *) (s + (ptrdiff_t)(temp_je->s.c_str - (const uchar *) s_utf8));
    my_free(s_utf8);
  }
  return err;
}
