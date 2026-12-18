/*
   Copyright (c) 2026, MariaDB Corporation.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1335 USA */

/****************************************************************************
  Range optimizer support for JSON array (HA_KEY_ALG_ARRAY, hlindex) indexes.

  This file is not compiled on its own: it is #included from opt_range.cc
  (like opt_range_mrr.cc), so it can use that file's static functions and
  classes.

  Overview
  --------
  A JSON array index (INDEX(json_col ARRAY), HA_KEY_ALG_ARRAY) is stored
  as an hlindex: a separate table with one (typ, value, rowid) row per
  element of each row's array (see sql/index/json.cc). It is not a key of
  the table's own handler, so the range optimizer handles it specially:

  1. Key setup. test_quick_select() only loops over ordinary keys.
     add_json_index_key_part() then adds the ARRAY key as one more candidate
     with a single KEY_PART of image_type=itMVI.

  2. Ranges. MEMBER OF, JSON_CONTAINS and JSON_OVERLAPS implement
     get_func_mm_tree()/get_mm_leaf(), which call json_array_leaf(). Each
     lookup element is encoded with hlindex::make_key() into a "point".
     Points are kept in a SEL_ARG_ARRAY (a SEL_ARG subclass, recognized by
     min_flag == GEOM_FLAG exactly; spatial SEL_ARGs also have GEOM_FLAG but
     always OR'ed with a nonzero HA_READ_MBR_* mode, see is_array()).
     A SEL_ARG_ARRAY means "the array contains ANY of the points":
     - JSON_OVERLAPS: all points in one SEL_ARG_ARRAY.
     - MEMBER OF, JSON_CONTAINS ("contains ALL"): only the single point
       with the fewest rows is kept; the WHERE clause is re-checked anyway.
     Other conditions on the ARRAY key part (e.g. IS NULL) produce no range.

  3. AND/OR. key_and() and key_or() dispatch two SEL_ARG_ARRAYs to
     key_and_array() (keep the more selective one) and key_or_array()
     (union of the points).

  4. Estimates. SEL_ARG_ARRAY::estimate() sorts/de-duplicates the points
     and calls hlindex records_in_range() for each point, or for a sample of
     eq_range_index_dive_limit points, scaling up the result.
     check_quick_select() hands ARRAY keys to check_quick_select_array(),
     which fills param->quick_rows and table->opt_range[] like a range scan
     would (never ROR, no MRR).

  5. Execution. TRP_RANGE::make_quick() calls get_quick_select_json_index()
     to build a QUICK_JSON_INDEX_SELECT. It reads all points in one
     hlindex_read_first()/hlindex_read_next() scan. With several points a row
     may be found more than once, so rowids are first collected in a Unique
     and then rows are read in rowid order. Being a QUICK_MERGEABLE_SELECT,
     it can also take part in index_merge (in rowid-only mode).

  6. Optimizer trace: ranges are shown as
     "(value) MEMBER OF json_col" (trace_json_index_ranges()).

 ****************************************************************************/

static SEL_ARG sel_arg_json_impossible(SEL_ARG::IMPOSSIBLE);

/* A SEL_ARG_ARRAY with the single point key_buf */
static SEL_ARG_ARRAY *json_point_array(RANGE_OPT_PARAM *param, Field *field,
                                       uint keynr, const uchar *key_buf)
{
  SEL_ARG_ARRAY *arr;
  if (!(arr= new (param->mem_root) SEL_ARG_ARRAY(param->mem_root, field,
                                                 key_buf,
                                                 JSON_INDEX_KEY_MAX_LEN,
                                                 keynr)) ||
      arr->points.push_back(key_buf))
    return 0; // out of memory
  return arr;
}


/*
  The get_mm_leaf() of MEMBER OF / JSON_CONTAINS / JSON_OVERLAPS: build the
  SEL_ARG for the JSON value `value' (a scalar or an array of scalars) on
  the ARRAY key part `key_part'.

  Each element of `value' becomes a point, encoded by hlindex::make_key().
  A SEL_ARG_ARRAY is a disjunction of points ("the array contains any of
  them"), so:

  - disjunctive (JSON_OVERLAPS): all points go into one SEL_ARG_ARRAY.
  - conjunctive (JSON_CONTAINS, MEMBER OF): "contains all of them" has no
    exact SEL_ARG_ARRAY, so return the single point with the fewest rows,
    a superset of the matching rows (the WHERE condition is still checked).
    Like key_and_array() for an AND of SEL_ARG_ARRAYs, and only looking at
    the first eq_range_index_dive_limit elements, since each costs a dive.

  @return
    SEL_ARG_ARRAY
    &sel_arg_json_impossible  `value' is SQL NULL, or no row can match
    NULL                      no range (e.g. `value' is not a scalar or an
                              array of scalars, conjunctive with an empty
                              array), or out of memory
*/
static SEL_ARG *json_array_leaf(RANGE_OPT_PARAM *param, Field *field,
                                KEY_PART *key_part, Item *value,
                                bool conjunctive)
{
  DBUG_ENTER("json_array_leaf");
  if (key_part->image_type != Field::itMVI)
    DBUG_RETURN(0);

  uint keynr= param->real_keynr[key_part->key];
  if (param->table->hlindex_open(keynr) || param->table->hlindex_lock(keynr))
    DBUG_RETURN(0);

  CHARSET_INFO *cs= field->charset();
  List<LEX_CSTRING> elements;
  switch (json_get_range_elements(param->thd, value, cs, &elements)) {
  case Json_range_elements::NO_RANGE:
    DBUG_RETURN(0);
  case Json_range_elements::IS_NULL:
    DBUG_RETURN(&sel_arg_json_impossible);
  case Json_range_elements::OK:
    break;
  }

  SEL_ARG_ARRAY *res= 0;
  uint limit= param->thd->variables.eq_range_index_dive_limit;
  uint n_elements= 0;
  List_iterator_fast<LEX_CSTRING> it(elements);
  LEX_CSTRING *elem;
  while ((elem= it++))
  {
    if (conjunctive && limit && n_elements++ >= limit)
      break;
    uchar *key_buf= (uchar*) alloc_root(param->mem_root,
                                        JSON_INDEX_KEY_MAX_LEN);
    if (!key_buf)
      DBUG_RETURN(0); // out of memory
    if (param->table->hli->make_key(param->thd, *elem, cs, key_buf))
    {
      /* This element can't match: no row can, or just drop the point */
      if (conjunctive)
        DBUG_RETURN(&sel_arg_json_impossible);
      continue;
    }
    if (res && !conjunctive)
    {
      if (res->points.push_back(key_buf))
        DBUG_RETURN(0); // out of memory
      res->normalized= false;
      res->estimated= false;
      continue;
    }
    SEL_ARG_ARRAY *point= json_point_array(param, field, keynr, key_buf);
    if (!point)
      DBUG_RETURN(0); // out of memory
    if (!res || point->get_rows(param) < res->get_rows(param))
      res= point;
  }

  if (!res)
  {
    /*
      No points: JSON_CONTAINS(col, '[]') is always true, JSON_OVERLAPS
      with no element that can match is always false
    */
    DBUG_RETURN(conjunctive ? 0 : &sel_arg_json_impossible);
  }
  DBUG_RETURN(res);
}


/*
  The get_func_mm_tree() of MEMBER OF / JSON_CONTAINS / JSON_OVERLAPS below
  pass `value' to get_mm_parts() as a whole (json_array_leaf() splits it
  into points), and only if it can be evaluated now: get_mm_parts() would
  otherwise build MAYBE_KEY trees for values read later.
*/

SEL_TREE *Item_func_member_of::get_func_mm_tree(RANGE_OPT_PARAM *param,
                                                Field *field, Item *value)
{
  DBUG_ENTER("Item_func_member_of::get_func_mm_tree");
  Item *json_value= json_quote_item ? (Item *) json_quote_item : value;
  if (json_value->used_tables() & ~param->read_tables)
    DBUG_RETURN(NULL);
  DBUG_RETURN(get_mm_parts(param, field, functype(), json_value));
}

SEL_ARG *
Item_func_member_of::get_mm_leaf(RANGE_OPT_PARAM *param, Field *field,
                                 KEY_PART *key_part, Item_func::Functype,
                                 Item *value)
{
  DBUG_ENTER("Item_func_member_of::get_mm_leaf");
  DBUG_RETURN(json_array_leaf(param, field, key_part, value, true));
}

/*
  @detail
    Produce range access SEL_TREE plan for JSON Array Multi-Value Index.
    We handle cases like:

      JSON_OVERLAPS(json_doc, '"lookup_scalar"')
      JSON_OVERLAPS(json_doc, '["foo", "bar", "baz", ...]')
      JSON_OVERLAPS(json_doc, '[]') -> 0 (IMPOSSIBLE SEL_TREE)

    and one can also swap the argument order.

    JSON array index enforces that json_doc is a JSON array and it contains
    only scalar values. (TODO: but one can violate this with INSERT IGNORE?)

    The predicate evaluates to 1 if there is an overlap between json_doc
    array elements and elements in the second argument.

    To read the matches we generate lookups for each array value ("foo",
    "bar", ...) and then compute their union.

    If one of the lookup values is not a scalar:
      JSON_OVERLAPS(json_doc, '["foo", ["bar"], {...}, ]')
    then we return no query plan.
*/

SEL_TREE *Item_func_json_overlaps::get_func_mm_tree(RANGE_OPT_PARAM *param,
                                                    Field *field, Item *value)
{
  DBUG_ENTER("Item_func_json_overlaps::get_func_mm_tree");
  if (value->used_tables() & ~param->read_tables)
    DBUG_RETURN(NULL);
  DBUG_RETURN(get_mm_parts(param, field, functype(), value));
}

SEL_ARG *
Item_func_json_overlaps::get_mm_leaf(RANGE_OPT_PARAM *param, Field *field,
                                     KEY_PART *key_part, Item_func::Functype,
                                     Item *value)
{
  DBUG_ENTER("Item_func_json_overlaps::get_mm_leaf");
  DBUG_RETURN(json_array_leaf(param, field, key_part, value, false));
}

/*
  @detail
    Produce range access SEL_TREE for JSON Array Multi-Value Index.

    We handle cases with one lookup value or an array of lookup values:
      JSON_CONTAINS(json_doc, '"lookup_scalar"')
      JSON_CONTAINS(json_doc, '["foo", "bar", ...]')
      JSON_CONTAINS(json_doc, '[]') -> 1 (NULL SEL_TREE*)

    JSON_CONTAINS returns 1 if each of the lookup values has a match in
    json_doc. We use the lookup value with the fewest rows.

    The lookup side must be a scalar or an array of scalars. If we find a
    non-scalar there, we return no query plan, even if it's possible to
    construct one. For example, for
      JSON_CONTAINS(json_doc,'[["foo"], "bar"]')
    we could have ignored the "[foo]" part, or unwrapped it and added a
    lookup on "foo" as a possible plan.
*/

SEL_TREE *Item_func_json_contains::get_func_mm_tree(RANGE_OPT_PARAM *param,
                                                    Field *field, Item *value)
{
  DBUG_ENTER("Item_func_json_contains::get_func_mm_tree");
  if (value->used_tables() & ~param->read_tables)
    DBUG_RETURN(NULL);
  DBUG_RETURN(get_mm_parts(param, field, functype(), value));
}

SEL_ARG *
Item_func_json_contains::get_mm_leaf(RANGE_OPT_PARAM *param, Field *field,
                                     KEY_PART *key_part, Item_func::Functype,
                                     Item *value)
{
  DBUG_ENTER("Item_func_json_contains::get_mm_leaf");
  DBUG_RETURN(json_array_leaf(param, field, key_part, value, true));
}



/*
  Merge two SEL_ARG_ARRAYs.
  Cost estimation and de-duplication will be done later.
*/
static SEL_ARG *key_or_array(RANGE_OPT_PARAM *param, SEL_ARG_ARRAY *key1,
                             SEL_ARG_ARRAY *key2)
{
  if (key1 == key2)
  {
    key1->use_count++;
    return key1;
  }
  if (key2->points.size() > key1->points.size())
    swap_variables(SEL_ARG_ARRAY *, key1, key2);
  if (key1->use_count > 0)
  {
    if (!(key1= static_cast<SEL_ARG_ARRAY*>(key1->clone_node(param->mem_root))))
      return 0;
  }
  else
    key1->use_count++;
  if (key1->add_points(key2))
    return 0;
  return key1;
}


void SEL_ARG_ARRAY::normalize()
{
  if (normalized)
    return;
  uint len= point_len;
  std::sort(points.begin(), points.end(),
            [len](const uchar *a, const uchar *b)
            { return memcmp(a, b, len) < 0; });
  const uchar **end= std::unique(points.begin(), points.end(),
                                 [len](const uchar *a, const uchar *b)
                                 { return !memcmp(a, b, len); });
  size_t n= (size_t) (end - points.begin());
  if (n < points.size())
    points.chop(n);
  normalized= true;
}


void SEL_ARG_ARRAY::estimate(RANGE_OPT_PARAM *param)
{
  TABLE *table= param->table;
  uint limit= param->thd->variables.eq_range_index_dive_limit;
  size_t n, dives;

  normalize();
  n= points.size();
  dives= (limit && n >= limit) ? limit : n;
  estimated= true;
  rows= 0;
  cost.reset();
  for (size_t i= 0; i < dives; i++)
  {
    Cost_estimate point_cost;
    /*
      TODO: records_in_range() both gets the row estimates and
      computes the cost estimates. It would be cleaner and more
      efficient for it to get row estimates only (just like the
      handler method of the same name), and split off a
      json_index::range_cost method to get the cost, called once in
      check_quick_select_array().
    */
    ha_rows point_rows= hook_hl_records_in_range(param->thd, table, keynr,
                                                 points.at(i * n / dives),
                                                 point_len, &point_cost);
    if (point_rows == HA_POS_ERROR)
    {
      rows= HA_POS_ERROR;
      return;
    }
    rows+= point_rows;
    cost.add(&point_cost);
  }
  if (dives < n)
  {
    double scale= (double) n / dives;
    rows= (ha_rows) (rows2double(rows) * scale);
    cost.index_cost.io*= scale;
    cost.index_cost.cpu*= scale;
    cost.row_cost.io*= scale;
    cost.row_cost.cpu*= scale;
    cost.copy_cost*= scale;
    cost.comp_cost*= scale;
    cost.cpu_cost*= scale;
  }
}


/*
  ARRAY-index counterpart of check_quick_select().

  @param keynr  JSON array/hlindex key

  @return Estimated number of rows, or HA_POS_ERROR on failure.
*/
static
ha_rows check_quick_select_array(PARAM *param, uint keynr, SEL_ARG *tree,
                                 bool update_tbl_stats, uint *mrr_flags,
                                 uint *bufsize, Cost_estimate *cost,
                                 bool *is_ror_scan)
{
  TABLE::OPT_RANGE *range= param->table->opt_range + keynr;
  ha_rows rows;

  if (!SEL_ARG_ARRAY::is_array(tree))
    return HA_POS_ERROR;
  SEL_ARG_ARRAY *array= static_cast<SEL_ARG_ARRAY*>(tree);

  if (param->table->hlindex_open(keynr) || param->table->hlindex_lock(keynr))
    return HA_POS_ERROR;

  rows= array->get_rows(param);
  param->quick_rows[keynr]= rows;
  if (rows == HA_POS_ERROR)
    return HA_POS_ERROR;
  *cost= array->cost;

  *is_ror_scan= FALSE;
  *mrr_flags= HA_MRR_USE_DEFAULT_IMPL;
  *bufsize= 0;
  param->possible_keys.set_bit(keynr);
  cost->comp_cost= rows2double(rows) * param->table->file->WHERE_COST;
  range->max_index_blocks= 0; // no file-block-based cost model for hlindex
  range->max_row_blocks= 0;
  if (update_tbl_stats)
  {
    param->table->set_opt_range_condition_rows(rows);
    if (!param->range_keys_seen.is_set(keynr) ||
        cost->total_cost() < range->cost.total_cost())
    {
      param->range_keys_seen.set_bit(keynr);
      param->table->opt_range_keys.set_bit(keynr);
      range->key_parts= 1;
      range->ranges= (uint) array->points.size();
      range->rows= rows;
      range->cost= *cost;
      range->first_key_part_has_only_one_value= array->points.size() == 1;
      range->selectivity= rows ?
        (double) param->table->opt_range_condition_rows / rows : 1.0;
    }
  }
  return rows;
}


/*
  Create a QUICK_JSON_INDEX_SELECT for the points in a SEL_ARG_ARRAY.
  This is the HA_KEY_ALG_ARRAY counterpart of get_quick_select().

  @return NULL on error
*/
QUICK_JSON_INDEX_SELECT *get_quick_select_json_index(PARAM *param, uint idx,
                                                     SEL_ARG *key_tree,
                                                     MEM_ROOT *parent_alloc)
{
  QUICK_JSON_INDEX_SELECT *quick;
  DBUG_ENTER("get_quick_select_json_index");
  DBUG_ASSERT(param->table->key_info[param->real_keynr[idx]].algorithm ==
              HA_KEY_ALG_ARRAY);

  if (!SEL_ARG_ARRAY::is_array(key_tree))
  {
    DBUG_ASSERT(0);
    DBUG_RETURN(NULL);
  }

  if (!(quick= new QUICK_JSON_INDEX_SELECT(param->thd, param->table,
                                           param->real_keynr[idx],
                                           MY_TEST(parent_alloc),
                                           parent_alloc)))
    DBUG_RETURN(NULL);

  SEL_ARG_ARRAY *array= static_cast<SEL_ARG_ARRAY*>(key_tree);
  array->normalize();
  uint len= array->point_len;
  size_t n= array->points.size();
  DBUG_ASSERT(n >= 1);

  /*
    If parent_alloc is NULL, the constructor initialised quick->alloc
    (and made it thd->mem_root); otherwise it left quick->alloc unused
    and the caller's parent_alloc is to be used instead.
  */
  if (!(quick->points= (uchar*) alloc_root(parent_alloc ? parent_alloc
                                                       : &quick->alloc,
                                           n * len)))
  {
    delete quick;
    DBUG_RETURN(NULL);
  }
  for (size_t i= 0; i < n; i++)
    memcpy(quick->points + i * len, array->points.at(i), len);
  quick->n_points= (uint) n;
  quick->point_len= len;
  quick->max_used_key_length= len;
  quick->used_key_parts= 1;
  DBUG_RETURN(quick);
}


/*
  @brief  [Re]start the index scan. This is called before get_next() calls.

  @note
    A previous scan may have been stopped before the end (e.g. by LIMIT),
    so end it first.
*/
int QUICK_JSON_INDEX_SELECT::reset()
{
  range_end();
  return 0;
}


/*
  End the current scan, if any: stop reading rows from the Unique and/or
  from the hlindex.
*/
void QUICK_JSON_INDEX_SELECT::range_end()
{
  end_unique_read();
  if (head->hli && head->hli->reading())
    head->hlindex_read_end();
  point_read_started= false;
  scan_started= false;
}


/* Stop reading rows from the Unique, if we are doing that */
void QUICK_JSON_INDEX_SELECT::end_unique_read()
{
  if (reading_from_unique)
  {
    end_read_record(&read_record); // also ends head->file's rnd scan
    unique->sort.reset();          // free the sorted rowids early
    reading_from_unique= false;
  }
}


/*
  Read the next row matching any of the points from the hlindex: look
  up the points one after another, starting with cur_point. With
  rowid_only, only put the row's rowid into file->ref.

  The caller sets cur_point= 0 to start from the first point. Rows
  matching several points are returned once for each of them.

  @return 0, HA_ERR_END_OF_FILE after the last point, or an error
*/
int QUICK_JSON_INDEX_SELECT::read_hlindex_row(bool rowid_only)
{
  for (;;)
  {
    int err;
    if (!point_read_started)
    {
      if (cur_point == n_points)
        return HA_ERR_END_OF_FILE;
      point_read_started= true;
      err= head->hlindex_read_first(index, points + cur_point * point_len,
                                    point_len, HA_POS_ERROR, rowid_only);
    }
    else
      err= head->hlindex_read_next();

    if (err != HA_ERR_END_OF_FILE)
      return err;

    /* Done with this point, go on to the next one */
    head->hlindex_read_end();
    point_read_started= false;
    cur_point++;
  }
}


/*
  Scan the hlindex for all points, put the found rowids into the Unique
  object, then set up read_record to read the base table rows in (sorted,
  de-duplicated) rowid order. See read_keys_and_merge_scans() for the same
  approach in index_merge.

  The hlindex scan is finished before any base table row is returned, so
  the hlindex is not being read when the caller updates/deletes the rows.
*/
int QUICK_JSON_INDEX_SELECT::collect_rowids()
{
  handler *file= head->file;
  int err;
  DBUG_ENTER("QUICK_JSON_INDEX_SELECT::collect_rowids");

  if (!unique)
  {
    if (!(unique= new Unique(refpos_order_cmp, (void*) file,
                             file->ref_length,
                             (size_t) thd->variables.sortbuff_size)))
      DBUG_RETURN(HA_ERR_OUT_OF_MEM);
  }
  else
    unique->reset();
  DBUG_ASSERT(thd->variables.sortbuff_size == unique->get_max_in_memory_size());

  DBUG_ASSERT(file->ref_length == unique->get_size());

  /* rowid_only: get rowids in file->ref, don't read the base table rows */
  cur_point= 0;
  while (!(err= read_hlindex_row(true)))
  {
    if (thd->killed)
    {
      err= HA_ERR_ABORTED_BY_USER;
      break;
    }
    if (unique->unique_add((char*) file->ref))
    {
      err= HA_ERR_OUT_OF_MEM;
      break;
    }
  }
  if (err != HA_ERR_END_OF_FILE)
  {
    head->hlindex_read_end();
    point_read_started= false;
    DBUG_RETURN(err);
  }

  if (unique->get(head))
    DBUG_RETURN(1);
  if (init_read_record(&read_record, thd, head, (SQL_SELECT*) 0,
                       &unique->sort, 1, 1, TRUE))
  {
    unique->sort.reset();
    DBUG_RETURN(HA_ERR_OUT_OF_MEM);
  }
  reading_from_unique= true;
  DBUG_RETURN(0);
}


/*
  Get next for a JSON array (HA_KEY_ALG_ARRAY / hlindex) "index": drives
  TABLE::hlindex_read_first()/hlindex_read_next(), which look up the
  hlindex table and translate hits back into base table rows (see
  json_index::read_first/read_next in sql/index/json.cc). Rows are read
  straight into head->record[0].

  The hlindex is looked up one point at a time. With one point, rows are
  returned as the hlindex finds them. With several points, the same row
  may match more than one of them, so the rowids are first collected and
  de-duplicated in collect_rowids() -- except in rowid-only mode, where
  the caller (index_merge) removes duplicates itself.
*/
int QUICK_JSON_INDEX_SELECT::get_next()
{
  int result;
  DBUG_ENTER("QUICK_JSON_INDEX_SELECT::get_next");
  DBUG_ASSERT(n_points >= 1 && points);

  if (n_points > 1 && !ref_only)
  {
    if (!scan_started)
    {
      scan_started= true;
      if ((result= collect_rowids()))
      {
        scan_started= false;
        DBUG_RETURN(result);
      }
    }
    if ((result= read_record.read_record()) == -1)
    {
      result= HA_ERR_END_OF_FILE;
      end_unique_read();
      scan_started= false;
    }
    DBUG_RETURN(result);
  }

  /*
    One point (no duplicates are possible), or rowid-only mode: return
    rows as we find them
  */
  if (!scan_started)
  {
    scan_started= true;
    cur_point= 0;
  }
  if ((result= read_hlindex_row(ref_only)) == HA_ERR_END_OF_FILE)
    scan_started= false;
  DBUG_RETURN(result);
}


void QUICK_JSON_INDEX_SELECT::add_used_key_part_to_set()
{
  /* The only key part is the indexed JSON column */
  Field *field= head->field[head->key_info[index].key_part->field->field_index];
  field->register_field_in_read_map();
}


#ifndef DBUG_OFF
void QUICK_JSON_INDEX_SELECT::dbug_dump(int indent, bool verbose)
{
  fprintf(DBUG_FILE, "%*squick json index select, key %s, length: %d, "
          "points: %u\n", indent, "", head->key_info[index].name.str,
          max_used_key_length, n_points);
}
#endif


QUICK_JSON_INDEX_SELECT::~QUICK_JSON_INDEX_SELECT()
{
  range_end();
  delete unique;
}


/*
  @brief
    Call hli->records_in_range(). If necessary,
    - Replace its return value and cost from Optimizer Context, and/or
    - Save them in the Optimizer Context we're recording.

  @detail
    This is the hlindex counterpart of hook_records_in_range().
*/
ha_rows hook_hl_records_in_range(THD *thd, TABLE *table, uint keynr,
                                 const uchar *value, size_t value_len,
                                 Cost_estimate *cost)
{
  ha_rows records= table->hli->records_in_range(table, table->key_info + keynr,
                                                value, value_len, cost);

  if (Optimizer_context_replay *repl= thd->opt_ctx_replay)
    repl->infuse_hl_records_in_range(table, keynr, value, value_len, &records,
                                     cost);

  if (Optimizer_context_recorder *recorder= thd->opt_ctx_recorder)
    recorder->record_hl_records_in_range(table, keynr, value, value_len,
                                         records, cost);
  return records;
}

/*
  test_quick_select()'s loop over the table's keys only considers
  "ordinary" keys (idx < head->s->keys).
  A JSON array (HA_KEY_ALG_ARRAY) index is an hlindex key
  (head->s->keys <= idx < head->s->total_keys) -- its physical storage
  is a separate table, not a real key of this table's own handler.
  Unlike VECTOR (HA_KEY_ALG_VECTOR), which is only ever used via its own
  dedicated ORDER BY ... LIMIT rewrite and must stay out of this loop, an
  ARRAY key is eligible for the classic range optimizer via
  json_array_leaf(); add it here as one more candidate
  key, since that loop's bound (idx < head->s->keys) would otherwise
  never reach it.

  Called by test_quick_select() after that loop, with key_info pointing
  at the table's ARRAY key. Appends that key's single
  KEY_PART at *key_parts (advancing it) and registers it in param.
*/
static void add_json_index_key_part(THD *thd, PARAM *param, KEY *key_info,
                                    const key_map &keys_to_use,
                                    KEY_PART **key_parts, uint *max_key_len)
{
  TABLE *head= param->table;
  DBUG_ASSERT(key_info->algorithm == HA_KEY_ALG_ARRAY);
  Json_writer_object trace_idx_details(thd);
  trace_idx_details.add("index", key_info->name);
  if (!keys_to_use.is_set(head->s->keys))
    trace_idx_details.add("usable", false).add("cause", "not applicable");
  else if (hint_key_state(thd, head, head->s->keys, NO_RANGE_HINT_ENUM, 0))
    trace_idx_details.add("usable", false)
                     .add("cause", "no_range_optimization hint");
  else
  {
    trace_idx_details.add("usable", true);
    param->key[param->keys]= *key_parts;
    Json_writer_array trace_keypart(thd, "key_parts");
    (*key_parts)->key= param->keys;
    (*key_parts)->part= 0;
    /*
      key_info->key_part->{length,store_length} describe the underlying
      JSON column's own (large) key length, not the small, fixed-format
      {typ, value} encoding json_array_leaf() and
      json_index_encode_value() actually produce and, via key_copy(), store
      in SEL_ARG::min_value/max_value as a key spanning the hlindex table's
      `typ tinyint unsigned` and `value varbinary(JSON_INDEX_VALUE_MAX_LEN)`
      columns. get_quick_keys()/store_min_max() copy exactly
      key_parts->store_length bytes out of that buffer, so this must match
      the key_copy()-encoded size (JSON_INDEX_KEY_MAX_LEN, prefixes
      included), not the JSON column's own length -- else it would read
      past that small buffer.
    */
    (*key_parts)->length= JSON_INDEX_VALUE_MAX_LEN;
    (*key_parts)->store_length= JSON_INDEX_KEY_MAX_LEN;
    (*key_parts)->field= key_info->key_part->field;
    /*
      Not key_info->key_part->null_bit: that's the underlying (now
      nullable, see sql_table.cc's Key::ARRAY case) JSON column's own
      null_bit, but this key part's bytes are never a null-indicator
      byte followed by a value the way a normal nullable key part's are
      -- json_index::make_key() always writes a real {typ, value} key
      starting at byte 0 (typ is never 0: JSON_VALUE_UNINITIALIZED/
      OBJECT/ARRAY are rejected before encoding, see
      json_index_encode_token()). A nonzero null_bit here would make
      null_part_in_key()/QUICK_RANGE_SELECT::cmp_next() misread that
      always-nonzero typ byte as "this key part is NULL", breaking every
      MEMBER OF lookup. NULL rows have no hlindex entry to find in the
      first place (json_index::insert_row() skips them), so this key
      part is never actually used to search for NULL.
    */
    (*key_parts)->null_bit= 0;
    (*key_parts)->image_type= Field::image_type(key_info->algorithm);
    (*key_parts)->flag= (uint8) key_info->key_part->key_part_flag;
    trace_keypart.add((*key_parts)->field->field_name);
    (*key_parts)->claimed= false;
    (*key_parts)++;
    trace_keypart.end();
    param->real_keynr[param->keys++]= head->s->keys;
    if (JSON_INDEX_KEY_MAX_LEN > *max_key_len)
      *max_key_len= JSON_INDEX_KEY_MAX_LEN;
  }
}


/*
  For two SEL_ARG_ARRAYs under a common AND, keep the more restrictive one.
  This is JSON index counterpart of key_and().
*/
static SEL_ARG *key_and_array(RANGE_OPT_PARAM *param, SEL_ARG_ARRAY *key1,
                              SEL_ARG_ARRAY *key2)
{
  if (key2->get_rows(param) < key1->get_rows(param))
    swap_variables(SEL_ARG_ARRAY *, key1, key2);
  key2->use_count--;
  return key1;
}


/*
  print_range() for a JSON array index range:
  "(value) MEMBER OF json_array_column", not "col (value)"
*/
static void print_json_index_range(String *out, const KEY_PART_INFO *key_part,
                                   const KEY_MULTI_RANGE *range,
                                   uint n_key_parts)
{
  DBUG_ASSERT(0);
  out->append('(');
  key_part->field->table->hli->print_key(out, range->start_key.key,
                                         range->start_key.length);
  out->append(STRING_WITH_LEN(") MEMBER OF "));
  print_keyparts_name(out, key_part, n_key_parts,
                      range->start_key.keypart_map);
}


/*
  trace_ranges() for a JSON array index: one
  "(value) MEMBER OF json_array_column" entry per point.
*/
static void trace_json_index_ranges(Json_writer_array *range_trace,
                                    const SEL_ARG_ARRAY *array,
                                    const KEY_PART_INFO *key_parts)
{
  hlindex *hli= key_parts->field->table->hli;
  for (size_t i= 0; i < array->points.size(); i++)
  {
    StringBuffer<128> str;
    str.append('(');
    hli->print_key(&str, array->points.at(i), array->point_len);
    str.append(STRING_WITH_LEN(") MEMBER OF "));
    str.append(key_parts->field->field_name);
    range_trace->add(str.ptr(), str.length());
  }
}
