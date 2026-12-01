/*
   Copyright (c) 2026, MariaDB

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335
   USA */

/**
  @file

  Running a query in the parallel worker threads: giving each worker a private
  copy of the plan it needs -- its tables, its join tabs, its conditions and its
  result container -- running the join over a worker's chunk, and collecting
  the result rows on the manager.

  Deciding whether the workers can run it is in sql_parallel_planner.cc. The
  workers themselves, the channel they ship rows through and their lifetime
  are in sql_parallel_workers.cc.
*/


#include "mariadb.h"
#include "mysqld_error.h"
#include "sql_priv.h"
#include "unireg.h"
#include "sql_select.h"
#include "sql_parallel_workers.h"
#include "transaction.h"
#include "debug_sync.h"


//  _scan_ functions are for the PROTOTYPE test, no worker side join

bool pwt_manager::begin_scan_receive(THD *thd)
{
  return layout.begin_receive(thd, exec.tables, exec.n_tables);
}


void pwt_manager::end_scan_receive()
{
  layout.end_receive(exec.tables, exec.n_tables);
}


int pwt_manager::next_scanned_row()
{
  int rc= source->next_row(layout.recv_record());
  if (rc < 0)
    return -1;                                   // every worker is done
  if (rc > 0)
    return 1;                                    // killed, or a worker failed
  /*
    Put the shipped columns where the plan expects to read them: the manager's
    own record buffer for this table. From here the executor cannot tell the
    row came from a worker rather than from the handler.
  */
  layout.copy_back_row();
  return 0;
}


/* The manager for the join this table belongs to. */
static pwt_manager *pwt_mgr_of(TABLE *table)
{
  JOIN_TAB *tab= table->reginfo.join_tab;
  DBUG_ASSERT(tab && tab->join && tab->join->parallel_work_manager);
  return (pwt_manager*) tab->join->parallel_work_manager;
}


static int pwt_mgr_scan_read_record(READ_RECORD *info)
{
  int rc= pwt_mgr_of(info->table)->next_scanned_row();
  THD *thd= info->table->in_use;
  if (rc > 0 && info->print_error && !thd->is_error())
  {
    /*
      Killed -- this query, or a worker, whose kill type was passed on to
      this THD: ER_QUERY_INTERRUPTED, as a worker of the full path reports
      it. The connection itself is dropped later for a KILL CONNECTION.
    */
    if (thd->killed)
      my_error(ER_QUERY_INTERRUPTED, MYF(0));
    else
      my_error(ER_INTERNAL_ERROR, MYF(0), "parallel scan: worker failed");
  }
  return rc;
}


static int pwt_mgr_scan_init_read_record(JOIN_TAB *tab)
{
  pwt_manager *mgr= pwt_mgr_of(tab->table);
  if (mgr->begin_scan_receive(tab->join->thd))
    return 1;
  tab->read_record.table= tab->table;
  tab->read_record.read_record_func= pwt_mgr_scan_read_record;
  tab->read_record.read_record_func_and_unpack_calls= pwt_mgr_scan_read_record;
  /* read_first_record means "and read the first row" -- see
     join_init_read_record(). */
  return tab->read_record.read_record();
}


int pwt_manager::start_scan_only(THD *thd, JOIN *join, JOIN_TAB *scan_tab)
{
  DBUG_ENTER("pwt_manager::start_scan_only");
  scan_only= true;

  int err= init_parallel_workers(thd, join, scan_tab);
  if (err == HA_ERR_UNSUPPORTED)
    DBUG_RETURN(-1);                             // engine declined
  if (err)
    DBUG_RETURN(1);

  status_var_increment(thd->status_var.parallel_queries_executed);

  /*
    And divert the plan's read of this table. Everything after it -- the join,
    the conditions this thread still owns, the terminals -- is the executor's
    own, untouched.
  */
  scan_only_tab= scan_tab;
  saved_read_first_record= scan_tab->read_first_record;
  scan_tab->read_first_record= pwt_mgr_scan_init_read_record;

  /*
    push_index_cond() left this tab filtering by the remainder, with the rest
    in the manager handler's pushed_idx_cond. That handler no longer produces
    the rows, so the pushed half would be applied nowhere and this thread would
    see rows the serial plan rejects. Give the tab the whole condition back for
    the length of the scan -- the same reason pwt_table_cond() prefers
    pre_idx_push_select_cond in the full path, reached from the other side.
  */
  if (scan_tab->pre_idx_push_select_cond)
  {
    saved_select_cond= scan_tab->select_cond;
    scan_tab->set_select_cond(scan_tab->pre_idx_push_select_cond, __LINE__);
  }
  DBUG_RETURN(0);
}


/*
  @brief
    Scan-only PROTOTYPE: set the workers scanning, and leave do_select() to run
    the plan normally on top of them.

  @return  0 if the workers are running, -1 to run serially, 1 on error.
*/

int run_scan_only_workers(JOIN *join, JOIN_TAB *scan_tab)
{
  DBUG_ENTER("run_scan_only_workers");
  THD *thd= join->thd;
  pwt_manager *mgr= new (thd->mem_root) pwt_manager;
  if (!mgr)
  {
    my_error(ER_OUTOFMEMORY, MYF(0), (int) sizeof(pwt_manager));
    DBUG_RETURN(1);
  }
  join->parallel_work_manager= mgr;

  int rc= mgr->start_scan_only(thd, join, scan_tab);
  if (rc < 0)
    join->parallel_work_manager= nullptr;
  DBUG_RETURN(rc);
}


/**
  @brief
    Drive worker-side execution from do_select_parallel()
    spin up the workers, collect and send their result rows.

  @return
    0 = handled (result sent)
    1 = error
   -1 = the engine declined the parallel scan
          (caller should run the query serially instead).
*/

int run_worker_side_join(JOIN *join, JOIN_TAB *scan_tab)
{
  DBUG_ENTER("run_worker_side_join");
  DBUG_PRINT("info",  ("parallel scan on %s", scan_tab->table->alias.ptr()));
  THD *thd= join->thd;
  pwt_manager *mgr= new (thd->mem_root) pwt_manager;
  if (!mgr)
  {
    my_error(ER_OUTOFMEMORY, MYF(0), (int) sizeof(pwt_manager));
    DBUG_RETURN(1);
  }
  join->parallel_work_manager= mgr;

  int err= mgr->init_parallel_workers(thd, join, scan_tab);
  if (err == HA_ERR_UNSUPPORTED)
  {
    /*
      The engine declined the parallel scan -- e.g. this is a locking read, so
      not a consistent read (see parallel_init_coordinator). Nothing was set up
      and no error was raised: return the "declined" code so do_select() runs
      the query serially. Returning an error here would fail the statement with
      an empty diagnostics area.
    */
    DBUG_PRINT("info", ("engine declined the parallel scan, running serially"));
    join->parallel_work_manager= nullptr;
    DBUG_RETURN(-1);
  }
  if (err)
    DBUG_RETURN(1);           // init_parallel_workers has raised the error

  status_var_increment(thd->status_var.parallel_queries_executed);

  DBUG_RETURN(mgr->drain_and_send(join));
}


/**
  @brief
    Visitor that rebinds an Item_field from a manager join table to the
    worker's private copy of that table.

  @description
    A deep_copy of a WHERE/ref/select-list Item tree carries Item_field nodes
    whose Field* still points into a manager join table. We walk the clone with
    enumerate_field_refs_processor and, for every field that belongs to one of
    the parallel-scanned tables (from_tables[i]), repoint it at the same column
    of the worker's copy (to_tables[i]).

    A field of any other table is left untouched, and there must not be one:
    the worker would read a record the manager owns, which is what the in_use
    assertion in Field::val_int() catches. The gate has already refused any
    expression that reaches one, so the case cannot arise here -- see
    pwt_item_reads_a_foreign_table().
*/

class Pwt_field_rebinder : public Field_enumerator
{
  TABLE **from_tables, **to_tables;
  uint  n;
public:
  Pwt_field_rebinder(TABLE **from, TABLE **to, uint n_arg)
    : from_tables(from), to_tables(to), n(n_arg) {}
  void visit_field(Item_field *item) override
  {
    if (!item->field)
      return;
    for (uint i= 0; i < n; i++)
    {
      if (item->field->table == from_tables[i])
      {
        item->field= to_tables[i]->field[item->field->field_index];
        /*
          Item_field::save_in_field() (used when this field is a top-level
          projection item) copies from result_field, not field. The worker's
          value for this column lives in the rebound source field, so point
          result_field there too. Harmless for fields used only in val_*()
          (conditions, ref values and sub-expressions read field directly).
        */
        item->result_field= item->field;
        return;
      }
    }
  }
};


/**
  @brief
    Deep-clone an Item tree and rebind its join-table field references to the
    worker's private table copies.

  @return
        our cloned Item
        nullptr if the item is not clonable (deep_copy declined)
*/

static Item *pwt_clone_rebind(THD *thd, Item *src,
                              TABLE **from, TABLE **to, uint n)
{
  if (!src)
    return nullptr;

  Item *clone= src->deep_copy_with_checks(thd);
  if (!clone)
    return nullptr;

  /*
    1. Rebind every field reference to the worker's table copy. The fields stay
       fixed and keep their column position, so no name re-resolution happens.
       The gate rejected anything whose copy is not independent, so the walk
       below can only reach fields this clone owns.
  */
  DBUG_ASSERT(!item_clone_shares_nodes(src, clone));
  Pwt_field_rebinder rebinder(from, to, n);
  clone->walk(&Item::enumerate_field_refs_processor, (void*) &rebinder, 0);

  /*
    2. deep_copy duplicates the tree structurally but does not rebuild the
       fix-time caches some predicates hold (e.g. Item_func_in's in_vector,
       a comparator's collation/cmp_item) -- those would still compare against
       the original args and read the wrong table. Reset those caches on the
       non-field items (cleanup_excluding_fields_processor leaves the rebound,
       still-fixed fields alone) and re-fix the tree so they rebuild against the
       rebound args. A bare field clone is already fixed and needs no re-fix.
       (Same protocol the optimizer uses for re-evaluable clones, e.g.
       opt_rewrite_remove_casefold.cc.)
  */
  clone->walk(&Item::cleanup_excluding_fields_processor, (void*) nullptr, 0);
  if (!clone->fixed() && clone->fix_fields(thd, &clone))
    return nullptr;

  return clone;
}


/**
  @brief
    Build a worker-bound clone of a ref-access descriptor (mirrors the store_key
    setup in create_ref_for_key). The cloned ref has its own key buffer and a
    store_key per key part that evaluates the worker-bound key-value items into
    that buffer; cp_buffer_from_ref() then builds the lookup key from it.

  All key parts (even constant ones) get a runtime store_key -- we set
  const_ref_part_map to 0 so cp_buffer_from_ref recomputes every part each
  lookup. Re-evaluating a constant per lookup is cheap and avoids the
  "filled once at setup" bookkeeping.

  @return  true on error.
*/

static bool clone_table_ref(THD *thd, TABLE_REF *src, KEY *keyinfo,
                            TABLE **from, TABLE **to, uint n, TABLE_REF *dst)
{
  const uint kp= src->key_parts;
  const uint len= src->key_length;

  dst->key_parts= kp;
  dst->key_length= len;
  dst->key= src->key;
  dst->key_err= 1;
  dst->has_record= FALSE;
  dst->null_rejecting= src->null_rejecting;
  dst->disable_cache= FALSE;
  dst->null_ref_part= NO_REF_PART;
  dst->null_ref_key= nullptr;
  dst->const_ref_part_map= 0;            // recompute every part each lookup
  dst->uses_splitting= FALSE;
  dst->use_count= 0;
  dst->cond_guards= nullptr;             // gated: no subquery trigger guards
  dst->depend_map= src->depend_map;

  if (!(dst->key_buff= thd->calloc<uchar>(ALIGN_SIZE(len) * 2)) ||
      !(dst->key_copy= thd->alloc<store_key*>(kp + 1)) ||
      !(dst->items= thd->alloc<Item*>(kp)))
    return true;
  dst->key_buff2= dst->key_buff + ALIGN_SIZE(len);

  store_key **ref_key= dst->key_copy;
  uchar *key_buff= dst->key_buff;
  for (uint i= 0; i < kp; i++)
  {
    Item *it= pwt_clone_rebind(thd, src->items[i], from, to, n);
    if (!it)
      return true;
    dst->items[i]= it;

    KEY_PART_INFO *kpi= keyinfo->key_part + i;
    const uint maybe_null= MY_TEST(kpi->null_bit);
    Item *real= it->real_item();
    store_key *sk;
    if (real->type() == Item::FIELD_ITEM)
      sk= new store_key_field(thd, kpi->field, key_buff + maybe_null,
                              maybe_null ? key_buff : 0, kpi->length,
                              ((Item_field*) real)->field, real->full_name());
    else
      sk= new store_key_item(thd, kpi->field, key_buff + maybe_null,
                             maybe_null ? key_buff : 0, kpi->length, it, FALSE);
    if (!sk)
      return true;
    *ref_key++= sk;
    key_buff+= kpi->store_length;
  }
  *ref_key= nullptr;                     // end marker
  return false;
}


/**
  @brief
    The key a hash join is keyed by, over this worker's copy of the table.

  @description
    A hash join's key is not one of the table's: create_hj_key_for_table()
    built a KEY for the manager's table, with key parts naming the manager's
    fields, and the ref and the hashed join buffer read it through
    JOIN_TAB::get_keyinfo_by_key_no(). The same descriptor, with each part
    naming the field of the same index in the worker's table.
*/

static KEY *pwt_clone_hj_key(THD *thd, const KEY *src, TABLE *wtable)
{
  const uint parts= src->user_defined_key_parts;
  KEY *key= thd->alloc<KEY>(1);
  KEY_PART_INFO *kp= thd->alloc<KEY_PART_INFO>(parts);
  if (!key || !kp)
    return nullptr;
  *key= *src;
  key->key_part= kp;
  for (uint i= 0; i < parts; i++)
  {
    kp[i]= src->key_part[i];
    kp[i].field= wtable->field[src->key_part[i].field->field_index];
  }
  return key;
}


static void close_one_worker_table(TABLE **t)
{
  if (*t)
  {
    (*t)->file->update_global_table_stats();
    closefrm(*t);
    my_free(*t);
    *t= nullptr;
  }
}


/**
  @brief
    Open this worker's private copy of every non-const join table from the
    shared TABLE_SHARE.

  @description
    open_table_from_share() runs here on the manager thread, so the open must
    happen with in_use == current_thd (handler::ha_thd() asserts that, and
    ha_innobase::open() calls it); we repoint in_use at the worker afterwards.
    InnoDB caches the THD lazily (update_thd() on first use), not at open, so
    each worker gets a private handler and they scan concurrently without a
    shared-scan lock. exec.tables[0] is the parallel-scanned driving table
    (also kept as exec.scan_table). Self-cleans on failure.

  @return  true on error.
*/
bool pwt_manager::open_worker_tables(THD *thd, pwt_worker *worker)
{
  worker->exec.n_tables= exec.n_tables;
  /* the table array, plus the ANALYZE counters this worker will fill in */
  if (!(worker->exec.tables= thd->alloc<TABLE*>(exec.n_tables)) ||
      !(worker->exec.tab_stats= thd->calloc<Table_access_tracker>(exec.n_tables)) ||
      !(worker->exec.tab_hstats= thd->calloc<ha_handler_stats>(exec.n_tables)) ||
      !(worker->exec.tab_trackers=
          thd->calloc<Exec_time_tracker>(exec.n_tables)) ||
      !(worker->exec.tab_jbuf_stats=
          thd->calloc<Table_access_tracker>(exec.n_tables)) ||
      !(worker->exec.tab_jbuf_loops=
          thd->calloc<Counter_tracker>(exec.n_tables)) ||
      !(worker->exec.tab_jbuf_unpack=
          thd->alloc<Time_and_counter_tracker>(exec.n_tables)))
    return true;
  /* Not calloc: the unpack tracker's 'timed' is const, set by construction. */
  for (uint t= 0; t < exec.n_tables; t++)
    new (&worker->exec.tab_jbuf_unpack[t])
      Time_and_counter_tracker(thd->lex->analyze_stmt);

  for (uint t= 0; t < exec.n_tables; t++)
    worker->exec.tables[t]= nullptr;

  for (uint t= 0; t < exec.n_tables; t++)
  {
    TABLE *src= exec.tables[t];
    TABLE *st= (TABLE*) my_malloc(key_memory_TABLE, sizeof(TABLE),
                                  MYF(MY_WME | MY_ZEROFILL));
    if (!st)
      goto err;

    if (open_table_from_share(thd, src->s, &src->s->table_name,
                              HA_OPEN_KEYFILE | HA_TRY_READ_ONLY,
                              EXTRA_RECORD, thd->open_options, st,
                              false, nullptr))
    {
      my_free(st);
      goto err;
    }
    st->in_use= worker->thd;
    st->file->ha_handler_stats_reset();
    /*
      The manager's tables have the ANALYZE time trackers the optimizer hung
      off the plan; these copies are opened after the plan was made and have
      none, so the handler would time nothing. Give each one a tracker of its
      own, which snapshot_table_stats() folds into this worker's engine_time.
    */
    st->file->set_time_tracker(&worker->exec.tab_trackers[t]);
    /*
      Give the copy the manager table's place in the join: its bit in the table
      map and its join position. Items cloned onto this table take used_tables()
      from TABLE::map, so with a zero map a rebound predicate looks like a
      constant -- Item_cond::fix_fields() then evaluates it while we are still
      cloning it (can_eval_in_optimize()), reading a record buffer that no row
      has been read into yet.
    */
    st->map= src->map;
    st->tablenr= src->tablenr;
    /*
      Mirror the manager table's column bitmaps into the copy's own, rather than
      marking every column: the optimizer has already marked exactly the columns
      this query reads, and the engine builds its fetch template from read_set,
      so a blanket all-columns read_set would convert every column of every row
      to MySQL format instead of just the ones the worker evaluates. Copying
      also keeps write_set empty for a table we only read, so a store into a
      source field still trips marked_for_write().

      The copy owns these bitmaps, so nothing is shared with the manager. Done
      here, before the conditions and the select list are cloned onto these
      tables, so the read_set is already in place if anything evaluates a field
      during cloning. open_worker_tables() runs after the optimizer has
      finished, so src's bitmaps are final.
    */
    bitmap_copy(&st->def_read_set, src->read_set);
    bitmap_copy(&st->def_write_set, src->write_set);
    st->column_bitmaps_set(&st->def_read_set, &st->def_write_set);
    worker->exec.tables[t]= st;
  }
  worker->exec.scan_table= worker->exec.tables[0];   // the driving table
  return false;

err:
  my_error(ER_INTERNAL_ERROR, MYF(0),
           "init_parallel_workers: failed to open worker table from share");
  worker->close_tables();
  return true;
}


/**
  @brief
    Take the engine's per-table counters out of the tables while they are still
    open, so the manager can add them to what ANALYZE reads.
*/

void pwt_worker::snapshot_table_stats()
{
  for (uint i= 0; i < exec.n_tables; i++)
  {
    handler *file= exec.tables[i]->file;
    ha_handler_stats *hs= file->handler_stats;
    if (!hs)
      continue;
    /*
      Time in the engine is normally folded in from the handler's tracker when
      the table is closed, by close_thread_table(), and a worker's tables are
      closed after this snapshot and without going through that path. So fold
      it in here, or the worker's engine_time would always be zero.
    */
    if (hs->active)
      if (Exec_time_tracker *tracker= file->get_time_tracker())
        hs->engine_time+= tracker->get_cycles();
    exec.tab_hstats[i].add(hs);
  }
}


void pwt_worker::close_tables()
{
  /*
    The join buffers before the tables they scan. JOIN_CACHE::free() releases
    the buffer init() my_malloc'd; the cache object is on a mem_root. The tab
    array is zeroed at allocation, so a tab setup never reached has no cache.
  */
  if (exec.jointabs)
    for (uint i= 0; i < exec.n_tables; i++)
      if (exec.jointabs[i].cache)
      {
        exec.jointabs[i].cache->free();
        exec.jointabs[i].cache= nullptr;
      }
  if (exec.tables)
    for (uint i= 0; i < exec.n_tables; i++)
      close_one_worker_table(&exec.tables[i]);
  exec.scan_table= nullptr;       // == exec.tables[0], closed above
}


void pwt_manager::free_containers(THD *thd)
{
  for (uint i= 0; i < nworkers(); i++)
  {
    layout.free_container(thd, &workers[i]->exec.result);
  }
  /*
    The sort result reads through the container, so it goes first. Both are
    ours alone: nothing outside this thread ever saw either.
  */
  delete sort_result;
  sort_result= nullptr;
  layout.free_container(thd, &sort_container);
  layout.cleanup(thd);
}


#ifndef DBUG_OFF
/*
  Every JOIN_TAB field the worker's executor could reach that the gate is
  supposed to have made inert. Checked on the manager's tab before it is copied,
  so relaxing a gate without teaching the copy about the field it lets through
  fails here rather than silently executing with the manager's state -- a copy
  keeps the manager's pointer in anything the copy does not overwrite, which is
  the same trap TABLE::map and TABLE::in_use were.

  This is not only a guard. Writing it is what found the BNL scan filter: the
  question "is JOIN_TAB::cache_select inert?" turned out to have the answer no,
  and a wrong result behind it. Anything added here should be *checked* against
  the suite, not assumed.
*/
static void pwt_assert_tab_inert(JOIN_TAB *tab, bool is_driving)
{
  /* Outer joins: the gate refuses join->outer_join outright. */
  DBUG_ASSERT(!tab->first_inner);
  DBUG_ASSERT(!tab->last_inner);
  DBUG_ASSERT(!tab->first_upper);
  DBUG_ASSERT(!tab->on_expr_ref || !*tab->on_expr_ref);
  DBUG_ASSERT(!tab->on_precond);

  /*
    Semijoin strategies and semijoin materialization. FirstMatch is the one
    the gate admits: do_firstmatch, first_sj_inner_tab and last_sj_inner_tab
    are remapped onto the worker's array by setup_worker_jointabs(), and
    emb_sj_nest is the plan's nest, which the executor reads only for the
    materialized shapes refused here.
  */
  DBUG_ASSERT(!tab->bush_children);
  DBUG_ASSERT(tab->sj_strategy == SJ_OPT_NONE ||
              tab->sj_strategy == SJ_OPT_FIRST_MATCH);
  DBUG_ASSERT(!tab->loosescan_match_tab);
  DBUG_ASSERT(!tab->flush_weedout_table);
  DBUG_ASSERT(!tab->check_weed_out_table);
  DBUG_ASSERT(!tab->first_weedout_table);

  /*
    Rowid filters and range/index_merge access. The driving table may carry a
    quick select -- its intervals are what the engine partitions -- but the
    worker never reads through it: setup_worker_jointabs() clears the copy's
    'select', and the worker filters by the cloned condition instead.
  */
  DBUG_ASSERT(!tab->rowid_filter);
  DBUG_ASSERT(is_driving || !tab->select || !tab->select->quick);
  /*
    "Range checked for each record": the reader builds a quick select per outer
    row out of tab->select, which a worker does not have. Asserted next to the
    quick above because it is the same rule -- an inner tab reads through no
    quick select of its own -- and the one the quick test cannot see, there
    being nothing built yet at this point.
  */
  DBUG_ASSERT(is_driving || tab->use_quick != 2);

  /*
    Join buffers: a BNL/BNLH cache stays on the manager's tab and the worker
    is built one of its own by setup_worker_jointabs(). BKA is refused.
  */
  DBUG_ASSERT(!tab->cache ||
              tab->cache->get_join_alg() == JOIN_CACHE::BNL_JOIN_ALG ||
              tab->cache->get_join_alg() == JOIN_CACHE::BNLH_JOIN_ALG);

  /*
    A sort is only ever the driving table's -- pwt_manager_sort_order() takes
    that plan shape, and the manager runs the sort -- and no sort has run yet.
  */
  DBUG_ASSERT(is_driving || !tab->filesort);
  DBUG_ASSERT(!tab->filesort_result);

  /* Materialized derived tables, CTEs and split materialization. */
  DBUG_ASSERT(!tab->split_derived_to_update);

  /* DISTINCT and HAVING are refused, so neither shortcut applies. */
  DBUG_ASSERT(!tab->shortcut_for_distinct);
  DBUG_ASSERT(!tab->having);

  /* The driving table is scanned; the tables after it are looked up, scanned
     or hash-joined. */
  DBUG_ASSERT(is_driving || tab->type == JT_ALL || tab->type == JT_REF ||
              tab->type == JT_EQ_REF || tab->type == JT_HASH);
}
#endif


#ifndef DBUG_OFF
/*
  Every JOIN field the worker's executor could reach that the gate is supposed to
  have made inert. Same purpose as pwt_assert_tab_inert(), one level up: relaxing
  a gate without teaching setup_worker_join() about the field it lets through
  fails here rather than running with a field this worker's JOIN does not carry.
*/
static void pwt_assert_join_inert(JOIN *join, bool grouped)
{
  DBUG_ASSERT(!join->outer_join);
  DBUG_ASSERT(!join->select_distinct);
//  DBUG_ASSERT(!join->order);
  /*
    A pre-aggregating plan does have a temp table, a group and a sort-and-group
    terminal: they belong to the aggregation stage, which the manager runs and
    a worker does not. What matters is that the worker's own JOIN does not
    carry them, and it cannot -- setup_worker_join() builds a fresh one and
    names every field it copies.
  */
  if (!grouped)
  {
    DBUG_ASSERT(!join->need_tmp);
    DBUG_ASSERT(!join->group && !join->group_list);
    DBUG_ASSERT(!join->sort_and_group);
  }
  DBUG_ASSERT(!join->having && !join->tmp_having);
  DBUG_ASSERT(!join->procedure);
  DBUG_ASSERT(!join->group_optimized_away);
  DBUG_ASSERT(!(join->select_options & OPTION_FOUND_ROWS));
}
#endif


/*
  @brief
    Build the JOIN this worker's JOIN_TABs belong to.

  @description
    Only the fields the executor reads are carried over, by name. The rest are
    whatever JOIN's own constructor makes them, which is why the constructor is
    used rather than a copy of the manager's object: JOIN declares its copy
    constructor and assignment private and unimplemented, so copying it means
    copying bytes past a deliberate prohibition, and every field this code did
    not think about would then hold a value that looks chosen. Built by the
    constructor, an unconsidered field holds JOIN::init()'s default, and the
    static_assert below makes a field added upstream a compile-time prompt to
    decide which of the two it should be.

    What the executor reads, established by walking sub_select() and
    evaluate_join_record() for the shapes the gate allows: thd, join_tab,
    return_tab and found_records. map2table is read only for
    split_derived_to_update, join_tab_execution_startup() only inside its two
    semijoin-materialization branches, and JOIN_TAB::preread_init() returns
    before touching join->thd unless the table is a materialized derived -- all
    of which pwt_assert_tab_inert() asserts away.

    result is deliberately left null. It is the manager's connection to the
    client, and drain_and_send() is the only thing that may send a
    row; a worker that reached for it should crash rather than write to a socket
    two threads share.

  @return  true on error.
*/
bool pwt_manager::setup_worker_join(THD *thd, pwt_worker *worker)
{
#ifndef DBUG_OFF
  pwt_assert_join_inert(exec.join, layout.plan_aggregates);
#endif

  if (!(worker->exec.join= new (thd->mem_root)
          JOIN(worker->thd, exec.join->fields_list, exec.join->select_options,
               nullptr)))
    return true;

  /*
    The worker's JOIN describes the worker's array, which holds the join's
    non-const tables and nothing else. Not the manager's counts: the manager
    counts the const tables it resolved before the join started, and
    JOIN_TAB::pfs_batch_update() finds the innermost table by
    join_tab + table_count - 1, which with the manager's count lands past the
    end of a worker's array. join_tab itself is set by setup_worker_jointabs(),
    once there is an array to point at.
  */
  worker->exec.join->table_count= exec.n_tables;
  worker->exec.join->top_join_tab_count= exec.n_tables;
  worker->exec.join->const_tables= 0;
  worker->exec.join->select_lex= exec.join->select_lex;
  /*
    And the unit, which the JOIN constructor leaves alone. The executor reads
    the statement's row limit through it -- join_init_read_record() asks
    join->unit->lim for one before it opens a scan -- and a JOIN built by hand
    here would otherwise reach that with whatever the mem_root held.

    The manager's own unit, not a copy: it is read, never written, and the
    manager holds it until every worker has been joined. What it says is also
    what the workers need to hear, since the gate refuses a select that carries
    a limit at all.
  */
  worker->exec.join->unit= exec.join->unit;
  /*
    And the table list, read but never written: next_linear_tab() ends its
    walk at exec_join_tab_cnt(), which is top_join_tab_count when the JOIN
    has a table list and zero when it has none. A join buffer's init() walks
    the worker's tabs that way (JOIN_CACHE::calc_record_fields()) and, left
    at zero, would step past the array's end. The manager's list, like the
    unit above.
  */
  worker->exec.join->tables_list= exec.join->tables_list;
  return false;
}


/*
  The executor plumbing this function installs on each tab. Defined below, with
  the rest of what runs on a worker thread.
*/
static int pwt_pscan_init_read_record(JOIN_TAB *tab);
static enum_nested_loop_state pwt_end_send(JOIN *join, JOIN_TAB *join_tab,
                                           bool end_of_records);

/**
  @brief
    Give this worker its own copy of each of the join's non-const JOIN_TABs,
    rebound to the worker: its private TABLE copies, its cloned conditions and
    refs, its own trackers. Tables are taken in join order, which is the order a
    worker joins them in, because a ref value reads the tables before it.

    The tabs are copied rather than built from nothing so that a field this code
    does not know about holds the value the optimizer chose instead of a zero
    that would look deliberate. What must not survive the copy is anything that
    points into the manager's execution state, so every such field is either
    overwritten below or asserted inert by pwt_assert_tab_inert().

  @return  true on error.
*/
bool pwt_manager::setup_worker_jointabs(THD *thd, pwt_worker *worker)
{
  /* Zeroed, so that close_tables() can tell a tab this loop never reached. */
  if (!(worker->exec.jointabs= thd->calloc<JOIN_TAB>(exec.n_tables)))
    return true;
  worker->exec.join->join_tab= worker->exec.jointabs;

  for (uint k= 0; k < exec.n_tables; k++)
  {
    JOIN_TAB *mtab= exec.jointabs[k];
    JOIN_TAB *wtab= &worker->exec.jointabs[k];

#ifndef DBUG_OFF
    pwt_assert_tab_inert(mtab, k == 0);
#endif
    *wtab= *mtab;

    wtab->table= worker->exec.tables[k];

    /*
      The whole condition, so select_cond alone is what this table is filtered
      by. The places the optimizer had moved parts of it to are then cleared:
      they name items belonging to the manager, and a worker that read them
      would be evaluating another thread's Items.
    */
    if (Item *cond= pwt_table_cond(mtab))
    {
      if (!(wtab->select_cond= pwt_clone_rebind(thd, cond, exec.tables,
                                                worker->exec.tables,
                                                exec.n_tables)))
        return true;
    }
    else
      wtab->select_cond= nullptr;
    wtab->pre_idx_push_select_cond= nullptr;
    /*
      A BNL/BNLH join buffer evaluates two conditions the nested loop does
      not: the scan filter, against each row of this table as the buffer
      scans it (JOIN_TAB_SCAN::next(), through cache_select), and the rest of
      the table's condition, against each buffered prefix row the scanned row
      is matched with (JOIN_CACHE::check_match(), through select->cond rather
      than select_cond). Each gets a worker-side SQL_SELECT over this worker's
      table, holding the clone; neither carries a quick, and a tab with no
      buffer gets neither, since nothing of a worker's reads them then.
    */
    wtab->cache_select= nullptr;
    wtab->select= nullptr;
    if (mtab->cache)
    {
      if (Item *scan_cond= pwt_cache_scan_cond(mtab))
      {
        Item *clone= pwt_clone_rebind(thd, scan_cond, exec.tables,
                                      worker->exec.tables, exec.n_tables);
        if (!clone || !(wtab->cache_select= new (thd->mem_root) SQL_SELECT))
          return true;
        wtab->cache_select->head= wtab->table;
        wtab->cache_select->cond= clone;
      }
      if (wtab->select_cond)
      {
        if (!(wtab->select= new (thd->mem_root) SQL_SELECT))
          return true;
        wtab->select->head= wtab->table;
        wtab->select->cond= wtab->select_cond;
      }
    }
    /*
      The plan's sort is the manager's to run (sort_and_send()) and the
      Filesort is the manager's to free: JOIN_TAB::cleanup() deletes both the
      filesort and, through it, the SQL_SELECT holding the plan's condition, so
      a worker's copy must not carry pointers a second cleanup would delete
      again. Nothing in a worker reads them either -- the driving tab reads
      through the chunk reader, not join_init_read_record().
    */
    wtab->filesort= nullptr;
    wtab->filesort_result= nullptr;

    /* ANALYZE reads these back off the manager, see quiesce_workers(). */
    wtab->tracker= &worker->exec.tab_stats[k];

    wtab->join= worker->exec.join;

    /*
      And the way back. join_read_next_same() and its relatives find the
      JOIN_TAB they are reading for through TABLE::reginfo.join_tab, at
      execution time, so a worker's table has to point at the worker's tab: the
      optimizer set this on the manager's tables and open_table_from_share()
      leaves a copy without it. Third field of TABLE to need this after map and
      in_use -- assume anything the optimizer sets on a TABLE is missing on the
      copy until checked.
    */
    wtab->table->reginfo.join_tab= wtab;

    /*
      Where a row goes once every table has matched: on to the next table, and
      off the end of the last one into pwt_end_send() rather than end_send().
      That is the whole of the difference between what a worker runs and what a
      serial plan runs.
    */
    wtab->next_select= (k + 1 < exec.n_tables) ? sub_select : pwt_end_send;

    /*
      The driving table comes from the engine's chunk reader. The others keep
      the record source make_join_readinfo() chose, which the struct copy
      brought with it: those functions take the JOIN_TAB they are called with,
      so they read this worker's table through this worker's ref and its own
      read_record.
    */
    if (!k)
      wtab->read_first_record= pwt_pscan_init_read_record;

    /*
      READ_RECORD mixes plan and per-scan state. make_join_readinfo() sets the
      row-fetching function and the unlock function at optimize time -- for a
      ref table join_read_next_same, for eq_ref join_no_more_records -- while
      the buffers and cursors are filled by read_first_record() when the scan
      starts. So clear it, which drops any state a previous execution of this
      statement left, and put the plan half back by hand. Zeroing all of it left
      null function pointers for sub_select() to call.
    */
    bzero((char*) &wtab->read_record, sizeof(wtab->read_record));
    wtab->read_record.read_record_func= mtab->read_record.read_record_func;
    wtab->read_record.read_record_func_and_unpack_calls=
      mtab->read_record.read_record_func_and_unpack_calls;
    wtab->read_record.unlock_row= mtab->read_record.unlock_row;
    wtab->read_record.table= wtab->table;
    wtab->read_record.thd= worker->thd;
    wtab->read_record.print_error= TRUE;

    if (k && (wtab->type == JT_EQ_REF || wtab->type == JT_REF ||
              wtab->type == JT_HASH))
    {
      KEY *keyinfo;
      if (mtab->is_ref_for_hash_join())
      {
        if (!(keyinfo= pwt_clone_hj_key(thd, mtab->hj_key, wtab->table)))
          return true;
        wtab->hj_key= keyinfo;
      }
      else
        keyinfo= wtab->table->key_info + mtab->ref.key;
      if (clone_table_ref(thd, &mtab->ref, keyinfo,
                          exec.tables, worker->exec.tables, exec.n_tables,
                          &wtab->ref))
        return true;
    }

    /*
      FirstMatch: the tab the executor backs out to when the nest's last
      table matches is the manager's, and the comparison it makes --
      join->return_tab against the tabs of the array it is walking -- is only
      meaningful within one array. The same tab of this worker's array, then;
      the gate has checked it is not a const table. The nest bounds are
      remapped with it, though nothing a worker runs reads them.
    */
    if (mtab->do_firstmatch)
      wtab->do_firstmatch= worker->exec.jointabs +
                           (mtab->do_firstmatch - exec.jointabs[0]);
    if (mtab->first_sj_inner_tab)
      wtab->first_sj_inner_tab= worker->exec.jointabs +
                                (mtab->first_sj_inner_tab - exec.jointabs[0]);
    if (mtab->last_sj_inner_tab)
      wtab->last_sj_inner_tab= worker->exec.jointabs +
                               (mtab->last_sj_inner_tab - exec.jointabs[0]);

    /*
      Recomputed, not copied: it answers "is this the innermost table", which
      sub_select() asserts against the live answer, and the worker's array is
      not the manager's. Last, because it reads the condition and the type set
      above.
    */
    wtab->cached_pfs_batch_update= wtab->pfs_batch_update();

    /*
      The join buffer, this worker's own. The manager's JOIN_CACHE was built
      over the manager's tabs and holds the manager's buffer; the worker gets
      a new one of the same kind over its own tabs, so that what it stores
      and reads back are the fields of its own table copies, chained to the
      previous tab's buffer the way the manager's is. The tab before it is
      then pointed at the buffer rather than at the nested loop
      (sub_select_cache()), which fills the buffer row by row and flushes it
      when full and on the end-of-records call the worker's driver makes.

      Only the object is built here. init(), which sizes the buffer and
      allocates it along with the field descriptors, runs on the worker's
      thread (execute_and_handoff()): it allocates through the cache's JOIN,
      this worker's, so its memory lands on the worker's THD, and a
      thread-specific allocation is charged to the thread that makes it and
      credited to the one that frees it. Made here, by the manager's thread,
      and freed by the worker's (close_tables(), and the worker THD's mem_root
      at its teardown) the two THDs' memory counts would each be off by the
      buffer, which ~THD asserts on in a debug build.
    */
    wtab->cache= nullptr;
    if (mtab->cache)
    {
      DBUG_ASSERT(k > 0);
      JOIN_CACHE *prev= mtab->cache->prev_cache ? wtab[-1].cache : nullptr;
      DBUG_ASSERT(!mtab->cache->prev_cache || prev);
      switch (mtab->cache->get_join_alg()) {
      case JOIN_CACHE::BNL_JOIN_ALG:
        wtab->cache= new (thd->mem_root) JOIN_CACHE_BNL(worker->exec.join,
                                                        wtab, prev);
        break;
      case JOIN_CACHE::BNLH_JOIN_ALG:
        wtab->cache= new (thd->mem_root) JOIN_CACHE_BNLH(worker->exec.join,
                                                         wtab, prev);
        break;
      default:
        DBUG_ASSERT(0);                       // the gate refuses BKA and BKAH
        return true;
      }
      if (!wtab->cache)
        return true;
      wtab[-1].next_select= sub_select_cache;
      /* The buffer's own counters, summed into the manager's by quiesce_workers(). */
      wtab->jbuf_tracker= &worker->exec.tab_jbuf_stats[k];
      wtab->jbuf_loops_tracker= &worker->exec.tab_jbuf_loops[k];
      wtab->jbuf_unpack_tracker= &worker->exec.tab_jbuf_unpack[k];
    }
  }
  return false;
}


/**
  @brief
    Build this worker's private clones of the driving table's WHERE condition
    and the select list, rebinding their field references to the worker's table
    copies.

  @return  true  error
           false clone built
*/
bool pwt_manager::clone_worker_exprs(THD *thd, pwt_worker *worker)
{
  TABLE **from= exec.tables;
  TABLE **to= worker->exec.tables;

  // shipped columns -> per-item projection into the container's field[i]
  worker->exec.proj_count= layout.ship_list.elements;
  worker->exec.proj=
    (Item**) thd->alloc(worker->exec.proj_count * sizeof(Item*));
  if (!worker->exec.proj)
    return true;

  List_iterator_fast<Item> li(layout.ship_list);
  Item *src;
  uint i= 0;
  while ((src= li++))
  {
    if (!(worker->exec.proj[i++]= pwt_clone_rebind(thd, src, from, to,
                                                     exec.n_tables)))
      return true;
  }
  return false;
}


/*
  The worker whose thread we are on. sub_select() drives the join through
  function pointers whose signatures are fixed -- READ_RECORD::Read_func takes a
  READ_RECORD and Next_select_func takes a JOIN and a JOIN_TAB -- and neither
  reaches the pwt_worker, so the callbacks below find it here. A worker is
  exactly one thread, which is what makes this sound; the pattern is mysqld.cc's
  THR_THD. Set for the length of execute_and_handoff() and cleared after, so a
  callback reached from anywhere else finds nothing rather than a stale worker.
*/
static thread_local pwt_worker *pwt_self;


/* Next row of this worker's chunk of the driving table. */
int pwt_worker::pscan_next_row()
{
  return exec.scan_table->file->ha_parallel_get_next_row(exec.handler_ctx);
}


/**
  @brief
    Give this worker its own grouping table, aggregates and group key.

  @description
    Runs on the manager's thread, with the rest of this worker's setup, because
    every container is built there -- see pwt_row_container.

    The aggregate is cloned and its argument is cloned and rebound separately,
    by the same route the row transport rebinds any expression: the aggregate
    must not go through fix_fields() again, because Item_sum::fix_fields()
    registers it with the select_lex the manager is also using. So the shell is
    copied, the rebound argument is grafted in, and setup_caches() rebuilds
    whatever the shell derived from the old argument -- for MIN and MAX the
    Item_cache pair and the comparator bound to them, for the others nothing.

    The clone then accumulates into a column of this worker's grouping table
    rather than into itself, which is the binding create_tmp_table() makes for
    the query's own aggregates and what reset_field()/update_field() use.

    The key entries had to name the layout's definition items while
    create_tmp_table() ran, because that is how it finds which column each key
    part covers. What they have to name from here on is something that reads
    the row the key is being built for, and a definition item does not: it is a
    clone of an Item_field over the *manager's* copy of the base table, which
    no worker ever fills. Left that way, every row keys on NULL and the whole
    chunk becomes one group.

  @return true on error.
*/

bool pwt_manager::setup_worker_preagg(THD *thd, pwt_worker *worker)
{
  if (!layout.grouped)
    return false;

  /*
    The columns of this worker's grouping table, defined by items that read
    this worker's tables. That is what makes end_update() usable unmodified:
    it fills the table with copy_fields(), through the Copy_field pairs
    create_tmp_table() derives from these very items, and it builds the group
    key with save_org_in_field() from the same items. Define the columns from
    the manager's items instead and both would read records no worker fills.
  */
  List<Item> defn;
  {
    List_iterator_fast<Item> li(layout.ship_list);
    Item *src;
    while ((src= li++))
    {
      Item *c= pwt_clone_rebind(thd, src, exec.tables, worker->exec.tables,
                                exec.n_tables);
      if (!c || defn.push_back(c, thd->mem_root))
        return true;
    }
  }

  /*
    Then this worker's own aggregate Items. Cloned, and their arguments
    cloned and rebound separately, by the same route the row transport
    rebinds any expression.
    The aggregate must not go through fix_fields() again, because
    Item_sum::fix_fields() registers it with the select_lex the manager is also
    using. So the shell is copied, the rebound argument is grafted in, and
    setup_caches() rebuilds whatever the shell derived from the old argument
    for MIN and MAX the Item_cache pair and the comparator bound to them.
  */
  if (!(worker->exec.sums= thd->alloc<Item_sum*>(layout.n_sums + 1)))
    return true;
  worker->exec.sums[layout.n_sums]= nullptr;     // sum_funcs is NULL-terminated

  for (uint i= 0; i < layout.n_sums; i++)
  {
    Item *item_clone= layout.mgr_sums[i]->deep_copy_with_checks(thd);
    if (!item_clone)
      return true;

    Item_sum *item_sum= (Item_sum *) item_clone;
    Item *arg= pwt_clone_rebind(thd, layout.mgr_sums[i]->get_arg(0),
                                exec.tables, worker->exec.tables,
                                exec.n_tables);
    if (!arg)
      return true;

    item_sum->arguments()[0]= arg;
    item_sum->get_orig_args()[0]= arg;
    item_sum->setup_caches(thd);

    /*
      Its own aggregator, so that reset_field() has the kind it asserts on and
      it is not the one the query's own aggregate is using.
    */
    if (item_sum->set_aggregator(thd, Aggregator::SIMPLE_AGGREGATOR))
      return true;

    if (defn.push_back(item_sum, thd->mem_root))
      return true;

    worker->exec.sums[i]= item_sum;
  }

  /*
    The group key, over this worker's definition items. create_tmp_table()
    reads them to find which column each key part covers, and end_update()
    reads them again per row to build the key -- from the worker's tables,
    which is where the row it is keying actually is.
  */
  ORDER *group= thd->calloc<ORDER>(layout.n_group);
  if (!group)
    return true;

  for (uint k= 0; k < layout.n_group; k++)
  {
    List_iterator_fast<Item> di(defn);
    Item *it= nullptr;
    for (uint j= 0; j <= layout.group_pos[k]; j++)
      it= di++;
    group[k].item_ptr=  it;
    group[k].item=      &group[k].item_ptr;
    group[k].direction= ORDER::ORDER_ASC;
    group[k].next=      k + 1 < layout.n_group ? &group[k + 1] : nullptr;
  }


  /*
    Aggregates accumulate into this table which the manager reads.
    A pre-aggregating worker produces one row per group.
  */
  if (layout.make_container_from(thd, defn, &worker->exec.result,
                                 /*for_worker=*/ true, group))
    return true;

  /*
    The manager reads it as its own recv container, so the two layouts have to
    agree. They are built from different item lists -- this one from the
    worker's, that one from the manager's -- so they agree by both deriving
    from the same columns, not by construction.
  */
  DBUG_ASSERT(worker->exec.result.table->s->reclength == layout.reclength);
  DBUG_ASSERT(worker->exec.result.table->s->fields ==
              layout.recv.table->s->fields);

#ifndef DBUG_OFF
  /*
    An AVG partial is only mergeable if the container holds its count beside
    its sum. Item_sum_avg::create_tmp_field() packs the two into one binary
    string field -- but only when the table has a group, which is the whole
    reason the whole-table shape is given a constant group. Nothing else
    enforces that, so check it here: the unpacked form is a plain double or
    decimal field, and the manager would read it as a sum with no count.
  */
  for (uint i= 0; i < layout.n_sums; i++)
  {
    Item_sum *s= worker->exec.sums[i];
    if (s->sum_func() != Item_sum::AVG_FUNC)
      continue;
    Item_sum_avg *avg= (Item_sum_avg *) s;
    Field *f= worker->exec.result.table->field[layout.n_ship_base + i];
    DBUG_ASSERT(f->type() == MYSQL_TYPE_STRING &&
                f->charset() == &my_charset_bin &&
                f->pack_length() ==
                  sizeof(longlong) +
                  (avg->result_type() == DECIMAL_RESULT ? avg->dec_bin_size
                                                        : sizeof(double)));
  }
#endif

  /*
    Aggregation JOIN_TAB send to end_update().
    It reads the table, the param (for the key buffer, the Copy_field pairs and
    items_to_copy), the aggregate list off the JOIN, and its own AGGR_OP for
    the one branch that switches write function. Everything else it touches is
    a counter.
  */
  JOIN_TAB *aggr_tab= thd->calloc<JOIN_TAB>(1);
  if (!aggr_tab)
    return true;
  aggr_tab->join=             worker->exec.join;
  aggr_tab->table=            worker->exec.result.table;
  aggr_tab->tmp_table_param=  worker->exec.result.param;
  if (!(aggr_tab->aggr= new (thd->mem_root) AGGR_OP(aggr_tab)))
    return true;
  aggr_tab->aggr->set_write_func(end_update);
  worker->exec.aggr_tab= aggr_tab;

  /* The aggregates end_update() folds into are the JOIN's, so they are ours. */
  worker->exec.join->sum_funcs= worker->exec.sums;
  return false;
}


int pwt_worker::emit_joined_row()
{
  DBUG_ENTER("pwt_worker::emit_joined_row");
  /*
    Evaluate each cloned select-list item (which reads from the worker's table
    copies, now holding the current matching row of every table) and store it
    into the matching exec.result field. Evaluation errors are
    intercepted by PWT_error_handler, which trips fatal_error; the caller
    checks that.
  */
  for (uint i= 0; i < exec.proj_count; i++)
    exec.proj[i]->save_in_field(exec.result.table->field[i], false);

  if (manager->is_fatal_error())               // projection raised an error
    DBUG_RETURN(PWT_EMIT_ERROR);

  DBUG_RETURN(sink->emit_row(exec.result.record()));
}


/**
  @brief
    Read the next row of this worker's chunk of the driving table.

  @description
    The driving table's record source. Every other table in the join keeps the
    one make_join_readinfo() chose, because those read through the worker's own
    handler and its own ref; only this one has to come from the engine's chunk
    reader instead of a plain scan.

  @return  0 a row, -1 end of this worker's chunks, > 0 error. The contract
           READ_RECORD::Read_func has, see rr_handle_error().
*/
static int pwt_pscan_read_record(READ_RECORD *info)
{
  int err= pwt_self->pscan_next_row();
  if (!err)
    return 0;
  if (err == HA_ERR_END_OF_FILE)
    return -1;
  if (info->print_error)
    info->table->file->print_error(err, MYF(0));
  return 1;
}


/**
  @brief
    Point the driving table's JOIN_TAB at the chunk reader.

  @return  0 always: parallel_init_worker() is called once by
           execute_and_handoff() before the join starts, not here, because a
           failure to get a chunk has to be told apart from a failure to read
           one.
*/
static int pwt_pscan_init_read_record(JOIN_TAB *tab)
{
  /*
    Only the row-fetching half. setup_worker_jointabs() has already put the rest
    in place, unlock_row included, and evaluate_join_record() calls that.
  */
  tab->read_record.read_record_func= pwt_pscan_read_record;
  tab->read_record.read_record_func_and_unpack_calls= pwt_pscan_read_record;
  /*
    And read the first row, which is what read_first_record() means -- see the
    tail of join_init_read_record(). Returning without reading leaves
    evaluate_join_record() to run once on a record buffer nothing has filled,
    which shows up as one extra row per worker.
  */
  return tab->read_record.read_record();
}


/**
  @brief
    What the worker does with a fully joined row: the end of its nested loop.

  @description
    Stands where end_send() stands in a serial plan. The manager, not this, is
    what talks to the client.

  @return  NESTED_LOOP_OK to keep going, NESTED_LOOP_QUERY_LIMIT when the
           manager has asked this worker to stop, NESTED_LOOP_ERROR on a failed
           projection.
*/
static enum_nested_loop_state pwt_end_send(JOIN *join, JOIN_TAB *join_tab,
                                           bool end_of_records)
{
  DBUG_ENTER("pwt_end_send");
  if (end_of_records)
    DBUG_RETURN(NESTED_LOOP_OK);

  /*
    A pre-aggregating worker hands the row to the server's own grouped
    aggregation, over its own tab: AGGR_OP::put_record() prepares the table on
    first use and then calls end_update(), unmodified. Its result is already
    the enum this function returns.
  */
  if (pwt_self->manager->row_layout().grouped)
    DBUG_RETURN(pwt_self->exec.aggr_tab->aggr->put_record());

  switch (pwt_self->emit_joined_row()) {
  case PWT_EMIT_OK:   DBUG_RETURN(NESTED_LOOP_OK);
  case PWT_EMIT_STOP: DBUG_RETURN(NESTED_LOOP_QUERY_LIMIT);
  default:            DBUG_RETURN(NESTED_LOOP_ERROR);
  }
}


/**
  @brief
    Scan-only PROTOTYPE: project the row now in this worker's copy of the
    driving table into the result container and ship it.

  @description
    The full path evaluates a clone of the query's select list here. Scanning
    needs no such thing: the shipped columns are the columns themselves, so the
    projection is one Item_field per column, built over this worker's own table
    in setup_scan_only_worker().

  @return  pwt_emit_result.
*/

int pwt_worker::emit_scanned_row()
{
  for (uint i= 0; i < exec.scan_proj_count; i++)
    exec.scan_proj[i]->save_in_field(exec.result.table->field[i], false);

  if (manager->is_fatal_error())
    return PWT_EMIT_ERROR;
  return sink->emit_row(exec.result.record());
}


/**
  @brief
    End this worker's parallel scan of its copy of the driving table.

  @description
    Called on every way out of a worker, at the exit label, so a failed
    parallel_init_worker() -- "no chunk left" among its failures -- still
    has its scan ended while the handler is open. Left for the handler, the
    scan is ended by ha_innobase::close(), which a debug build asserts the
    SQL layer never relies on.

    pwt_leave_scan_for_close leaves that to close() for a worker that holds
    no cursor, which is the worker that was handed no chunk: the shape this
    function exists for, and the one close() and the destructor have to
    survive. A worker that did scan still has its cursor open, and unlocking
    the table with it open would assert first.
*/

static void pwt_end_worker_scan(TABLE *src)
{
  if (src->file->inited == handler::NONE &&
      DBUG_IF("pwt_leave_scan_for_close"))
    return;
  src->file->parallel_end_worker();
}

/**
  @brief
    Scan-only PROTOTYPE: read this worker's chunks and ship every row.

  @description
    execute_and_handoff() without the join. No inner tables to lock or index,
    no grouping table, no nested loop -- the chunk reader, and the transport.
    The manager applies the query's conditions, because in this mode it runs
    the whole plan.

  @return  0, or a handler error code.
*/

int pwt_worker::execute_scan_only()
{
  DBUG_ENTER("pwt_worker::execute_scan_only");
  TABLE *src= exec.scan_table;
  int err= 0;
  bool killed= false;

  exec.result.table->use_all_columns();

  if (sink->begin())
    DBUG_RETURN(HA_ERR_GENERIC);

  /* The manager's snapshot, for the same reason as the full path. */
  if (ha_clone_consistent_snapshot(thd, manager->thd))
  {
    my_error(ER_INTERNAL_ERROR, MYF(0),
             "parallel worker: cannot read the manager's snapshot");
    DBUG_RETURN(HA_ERR_UNSUPPORTED);
  }

  if ((err= src->file->ha_external_lock(thd, F_RDLCK)))
    DBUG_RETURN(err);

  if ((err= src->file->parallel_init_worker(exec.handler_ctx)))
    goto scan_exit;

  for (;;)
  {
    if (thd->killed || manager->is_fatal_error())
    {
      killed= true;
      break;
    }
    if ((err= pscan_next_row()))
    {
      /*
        Normalised here rather than at the exit label: running out of chunks is
        how this loop ends, and everything after it -- the flush that publishes
        the container to the manager above all -- tests for success.
      */
      if (err == HA_ERR_END_OF_FILE)
        err= 0;
      break;
    }

    int rc= emit_scanned_row();
    if (rc == PWT_EMIT_STOP)                     // the manager has had enough
      break;
    if (rc == PWT_EMIT_ERROR)
    {
      err= thd->is_error() ? thd->get_stmt_da()->sql_errno() : HA_ERR_GENERIC;
      break;
    }
  }

  if (!err && !killed)
    sink->flush();

scan_exit:
  /*
    The other end of file: parallel_init_worker() reports it when there is no
    chunk left for this worker at all, which is success -- it has nothing to
    scan and nothing to publish. The full path normalises it in the same place
    and for the same reason.
  */
  if (err == HA_ERR_END_OF_FILE)
    err= 0;
  /*
    Ended here, on every way out, rather than after the loop: a failed
    parallel_init_worker() -- "no chunk left" among its failures -- jumps
    straight to this label, and the engine may already have set the scan up.
    Ending one that was never begun is harmless.
  */
  pwt_end_worker_scan(src);
  src->file->ha_index_or_rnd_end();
  src->file->ha_external_lock(thd, F_UNLCK);
  DBUG_RETURN(err);
}


/**
  @brief
    Run the query over the worker's private chunk of the driving table, joining
    the other tables, and hand the *result* rows to the manager through this
    worker's end of the transport.

  The worker scans its own copy of the driving table (exec.scan_table, opened
  with in_use == this worker's thd) so the workers scan concurrently with no
  shared-scan lock. The join itself is the server's own nested loop:
  sub_select() is driven over this worker's JOIN_TABs, reading the driving
  table through the engine's chunk reader and every other table through this
  worker's handler, and each fully joined row leaves the last table through
  pwt_end_send(), which projects the shipped columns into exec.result and
  hands that record to exec's sink. The manager (drain_and_send) only
  concatenates these final rows.

  @return
  0 on success, or a handler error code. A clean stop requested by the manager
  (PWT_EMIT_STOP) also returns success: the manager is done, not in error.
*/

int pwt_worker::execute_and_handoff()
{
  DBUG_ENTER("pwt_worker::execute_and_handoff");
  if (manager->is_scan_only())
    DBUG_RETURN(execute_scan_only());
  TABLE *src= exec.scan_table;
  //pwt_manager *mgr= manager;
  const uint nt= exec.n_tables;
  int err= 0;
  uint i;
  bool killed= false;
  bool result_closed= false;      // see the hand-off below

  // the source tables were marked in open_worker_tables; this one is ours
  exec.result.table->use_all_columns();         // we write every result column

  /*
    First thing on this thread: let the transport claim whatever it holds per
    producer. Before this, everything it owns was built by the manager.
  */
  if (sink->begin())
    DBUG_RETURN(HA_ERR_GENERIC);

  /*
    Adopt the manager's snapshot before touching any table. We run in our own
    THD, hence in our own transaction, so without this every worker would open
    its own read view at its first read: the workers, and the manager they work
    for, could each see a different version of the tables, and the chunk
    boundaries the manager's engine computed would not even belong to the
    snapshot we scan. The manager pinned its snapshot in
    parallel_init_coordinator() before any worker was created, and holds it
    until the workers have been reaped (quiesce_workers), which is also what
    keeps purge from removing the versions we still need.

    This covers every table we read, not just the parallel-scanned one: the
    snapshot belongs to the transaction, so the inner tables of the join are
    read at the same point in time as the driving table.
  */
  if (ha_clone_consistent_snapshot(thd, manager->thd))
  {
    my_error(ER_INTERNAL_ERROR, MYF(0),
             "parallel worker: cannot read the manager's snapshot");
    DBUG_RETURN(HA_ERR_UNSUPPORTED);
  }

  /*
    Size and allocate our join buffers, here rather than where the manager
    built the cache objects (setup_worker_jointabs()), so the thread that
    allocates them is the one that frees them: the buffer in close_tables(),
    the field descriptors with this THD's mem_root. In tab order, since a
    buffer chained to the previous tab's reads that one's layout. Nothing is
    locked yet, so there is nothing to undo on failure.
  */
  for (i= 1; i < nt; i++)
    if (exec.jointabs[i].cache && exec.jointabs[i].cache->init(false))
    {
      my_error(ER_OUTOFMEMORY, MYF(0),
               (int) thd->variables.join_buff_size);
      DBUG_RETURN(HA_ERR_OUT_OF_MEM);
    }

  /*
    Our handles bypassed lock_tables(), so take the engine-level read lock on
    every table ourselves; InnoDB needs this to register a table with its trx
    before reading it. All-or-nothing: unlock the locked prefix on failure.
  */
  uint locked= 0;
  while (locked < nt)
  {
    if ((err= exec.tables[locked]->file->ha_external_lock(thd, F_RDLCK)))
    {
      while (locked--)
        exec.tables[locked]->file->ha_external_lock(thd, F_UNLCK);
      DBUG_RETURN(err);
    }
    locked++;
  }

  // Initialise the index on each ref/eq_ref inner table; reused across lookups.
  for (i= 1; i < nt; i++)
  {
    JOIN_TAB *it= &exec.jointabs[i];
    if ((it->type == JT_EQ_REF || it->type == JT_REF) &&
        (err= it->table->file->ha_index_init(it->ref.key, it->sorted)))
      break;
  }

  if (err)
    goto exec_exit;

  /*
    src is this worker's own copy of the driving table, opened from the share by
    open_worker_tables(), so its handler is not the one the coordinator was
    initialised on. The scan parameters live on the master's handler, and reach
    this one through exec.handler_ctx, which the master made.
  */
  if ((err= src->file->parallel_init_worker(exec.handler_ctx)))
    goto exec_exit;

  {
    /*
      Run the join the way do_select() runs it: once to produce the rows, then
      once more to signal end of records, which is what lets an operator that
      buffers flush. The chunk reader, the conditions, the refs and the trackers
      all hang off this worker's own JOIN_TABs, so the executor never touches
      the manager's. pwt_end_send() takes each finished row.
    */
    pwt_self= this;
    enum_nested_loop_state rc= sub_select(exec.join, exec.jointabs, FALSE);
    if (rc >= NESTED_LOOP_OK && !thd->killed)
      rc= sub_select(exec.join, exec.jointabs, TRUE);
    pwt_self= nullptr;

    if (rc == NESTED_LOOP_ERROR)
      err= thd->is_error() ? thd->get_stmt_da()->sql_errno() : HA_ERR_GENERIC;
    else if (thd->killed && !thd->is_error())
      my_error(ER_QUERY_INTERRUPTED, MYF(0));
    killed= thd->killed;
  }

  /*
    Close the container's index before the transport is told this producer is
    finished. A pre-aggregating worker leaves it open -- AGGR_OP::put_record()
    opened it and nothing since has closed it -- and the manager scans the
    container as soon as it is marked done, which it does on another thread and
    with a handler that asserts nothing else has the table open. So this has to
    happen on this side of the hand-off, not in the tidy-up below.
  */
  if (manager->row_layout().grouped && exec.result.table)
    exec.result.table->file->ha_index_or_rnd_end();
  result_closed= true;

  /*
    Nothing to flush for a pre-aggregating worker: the rows it aggregated are
    already in the container the manager reads.

    hand over whatever the transport is still holding for us
  */
  if (!err && !killed)
    sink->flush();
#ifdef ENABLED_DEBUG_SYNC
  /*
    NO_CLEAR_EVENT: a satisfied wait consumes its signal by default, and the
    manager signals once, so every worker but the first would wait out the
    timeout.
  */
  DBUG_EXECUTE_IF("pwt_handoff_sync",
    DBUG_ASSERT(!debug_sync_set_action(thd, STRING_WITH_LEN(
      "now WAIT_FOR pwt_container_scanning NO_CLEAR_EVENT"))););
#endif

exec_exit:
  if (err == HA_ERR_END_OF_FILE)
    err= 0;

  /* Ended here, on every way out, as in the scan-only path; see there. */
  pwt_end_worker_scan(src);

  // end any open index/rnd scans (no-op for tables left in NONE state), unlock
  for (i= 1; i < nt; i++)
    exec.jointabs[i].table->file->ha_index_or_rnd_end();
  /*
    Again, for the paths that jumped here past the close above. Only for
    those: once the hand-off has been reached, the container may be the
    manager's, scanned by the manager's own ha_rnd_init(), and ending it
    here would end the manager's scan under it.
  */
  if (!result_closed && manager->row_layout().grouped && exec.result.table)
    exec.result.table->file->ha_index_or_rnd_end();
  for (i= 0; i < nt; i++)
    exec.tables[i]->file->ha_external_lock(thd, F_UNLCK);
#ifdef ENABLED_DEBUG_SYNC
  DBUG_EXECUTE_IF("pwt_handoff_sync",
    DBUG_ASSERT(!debug_sync_set_action(thd, STRING_WITH_LEN(
      "now SIGNAL pwt_worker_tidied"))););
#endif

  DBUG_RETURN(err);
}


/**
   @brief  Run the query for this worker, ship the result rows to the manager,
           then tidy up.
*/

void pwt_worker::execute_and_signal_manager()
{
  DBUG_ENTER("pwt_worker::execute_and_signal_manager");

  err= execute_and_handoff();

  /*
    End the worker's read transaction now, while we are still on the worker
    thread. destroy_background_thd() -> THD::cleanup() rolls the transaction
    back and asserts (trans_check) that the statement transaction is already
    empty, so we must close it out here. Any commit failure is captured by the
    installed PWT_error_handler.
  */
  trans_commit_stmt(thd);
  trans_commit(thd);


  if (err)
    exec.scan_table->file->print_error(err, MYF(0));

  DBUG_VOID_RETURN;
}


/*
  @brief
    Scan-only PROTOTYPE: the worker's projection.

  @description
    pwt_row_layout::build() ships every column of the driving table whose
    read_set bit is set, in table order, and open_worker_tables() copies that
    read_set onto the worker's table. So walking the worker's own fields the
    same way visits the same columns in the same order, and column i of the
    container is the i-th of them.

  @return  true on error (my_error() called).
*/

bool pwt_manager::setup_scan_only_proj(THD *thd, pwt_worker *worker)
{
  TABLE *wt= worker->exec.scan_table;
  const uint n= layout.ship_list.elements;

  if (!(worker->exec.scan_proj= thd->alloc<Item*>(n)))
  {
    my_error(ER_OUTOFMEMORY, MYF(0), (int) (n * sizeof(Item*)));
    return true;
  }

  uint k= 0;
  for (Field **f= wt->field; *f && k < n; f++)
  {
    if (!bitmap_is_set(wt->read_set, (*f)->field_index))
      continue;
    if (!(worker->exec.scan_proj[k]= new (thd->mem_root) Item_field(thd, *f)))
    {
      my_error(ER_OUTOFMEMORY, MYF(0), (int) sizeof(Item_field));
      return true;
    }
    k++;
  }
  /*
    A query that reads no column at all still has a row shape -- build() ships
    a constant so that the transport has something to measure -- and there is
    no field to project into it. Nothing downstream reads that column's value,
    only the arrival of the record, so leave it as the container's default.
  */
  worker->exec.scan_proj_count= k;
  DBUG_ASSERT(k == n || k == 0);
  return false;
}


/**
  @brief
    The container the drain collects into when the plan's sort is ours.

  @description
    One more container of the transport's own layout, so a drained record can
    be written into it as it stands. It is this thread's alone -- written,
    sorted and read here -- unlike the workers', which cross a thread boundary.

  @return  true on error (my_error() called).
*/

bool pwt_manager::setup_sort_stage(THD *thd)
{
  if (layout.make_container(thd, &sort_container, /*for_worker=*/ false))
  {
    my_error(ER_INTERNAL_ERROR, MYF(0),
             "parallel query: could not build the sort container");
    return true;
  }
  return false;
}


/**
  @brief
    Collect the record just drained.

  @description
    The container has the layout's own shape, so the record is written as it
    arrived, with no projection: the columns are already the ones the sort and
    the copy-back name. A heap table that fills is rebuilt on disk, the same
    way a worker's container is, except that this one never leaves this thread
    and so needs none of the cross-thread accounting.

  @return  0 on success, 1 on error.
*/

int pwt_manager::sort_collect(THD *thd)
{
  TABLE *t= sort_container.table;
  memcpy(t->record[0], layout.recv_record(), layout.reclength);

  int err= t->file->ha_write_tmp_row(t->record[0]);
  if (likely(!err))
    return 0;
  if (err != HA_ERR_RECORD_FILE_FULL)
  {
    t->file->print_error(err, MYF(0));
    return 1;
  }
  /* Rebuilds on disk and writes the row that did not fit. */
  bool is_duplicate;
  if (create_internal_tmp_table_from_heap(thd, t,
                                          sort_container.param->start_recinfo,
                                          &sort_container.param->recinfo,
                                          err, 0, &is_duplicate, NULL))
    return 1;                                    // already reported
  return 0;
}


/**
  @brief
    Sort what was collected and send it to the client.

  @description
    The plan's own Filesort cannot be reused: its order names the manager's
    base-table fields, and the rows are in the container. build_sort_order()
    gives the equivalent order over the container's own fields, and the sort
    runs there. Nothing filters -- the workers applied the condition -- so the
    Filesort is built without a select.

    Reading back is the ordinary way a sorted result is read, and each row then
    takes the path a drained row would have taken: back into the manager's
    base-table records, where this query's items read it, and out.

  @return  0 on success, 1 on error.
*/

int pwt_manager::sort_and_send(JOIN *join)
{
  DBUG_ENTER("pwt_manager::sort_and_send");
  THD *thd= join->thd;
  TABLE *t= sort_container.table;
  int ret= 0;

  ORDER *so= layout.build_sort_order(thd, t);
  if (!so)
    DBUG_RETURN(1);

  Filesort *fs= new (thd->mem_root) Filesort(so, HA_ROWS_MAX, false, nullptr);
  if (!fs)
  {
    my_error(ER_OUTOFMEMORY, MYF(0), (int) sizeof(Filesort));
    DBUG_RETURN(1);
  }
  fs->accepted_rows= &join->accepted_rows;       // for ROWNUM

  /*
    The plan's tracker, so ANALYZE reports this sort as the plan's sort, which
    is what it is. A plan that was never asked to explain itself has none.
  */
  Filesort_tracker *tracker= exec.scan_tab->filesort
                             ? exec.scan_tab->filesort->tracker : nullptr;
  if (!tracker &&
      !(tracker= new (thd->mem_root) Filesort_tracker(thd->lex->analyze_stmt)))
  {
    my_error(ER_OUTOFMEMORY, MYF(0), (int) sizeof(Filesort_tracker));
    DBUG_RETURN(1);
  }

  t->file->info(HA_STATUS_VARIABLE);             // filesort wants the count
  if (!(sort_result= filesort(thd, t, fs, tracker, join, 0)))
    DBUG_RETURN(1);
  t->file->ha_index_or_rnd_end();

  READ_RECORD info;
  if (init_read_record(&info, thd, t, nullptr, sort_result, 0, true, false))
    DBUG_RETURN(1);

  for (;;)
  {
    int err= info.read_record();
    if (err)
    {
      ret= err > 0;                              // < 0 is end of records
      break;
    }
    if (unlikely(thd->killed))
    {
      thd->send_kill_message();
      ret= 1;
      break;
    }

    memcpy(layout.recv_record(), t->record[0], layout.reclength);
    layout.copy_back_row();

    int serr= join->result->send_data_with_check(join->fields_list, join->unit,
                                                 join->send_records);
    if (unlikely(serr))
    {
      if (serr > 0)
      {
        ret= 1;
        break;
      }
      join->duplicate_rows++;                    // serr < 0: duplicate row
    }
    join->send_records++;
    join->accepted_rows++;
  }
  end_read_record(&info);
  DBUG_RETURN(ret);
}


/**
  @brief
    Drain the workers' result rows and send them to the client.

  @description
  The workers ran the whole select-project query over their disjoint chunks
  and produced the final result rows; the manager just takes them from the
  transport, in whatever order it delivers them, and sends each to the client. The select-list metadata was
  already sent (from the query's own field list) before do_select() ran, so we
  only supply the row values here -- the select list is evaluated against the
  manager's own records, which the drain has filled from the shipped columns.
  send_records is advanced so do_select() can set limit_found_rows.

  @return
    0 success (all rows sent)
    1 error.
*/

int pwt_manager::drain_and_send(JOIN *join)
{
  DBUG_ENTER("pwt_manager::drain_and_send");
  uchar *dst= layout.recv_record();
  int ret= 0;

  if (layout.begin_receive(thd, exec.tables, exec.n_tables))
    DBUG_RETURN(1);

  if (layout.plan_aggregates)
  {
    // the plan aggregates, so last_tab is the worker row destination
    JOIN_TAB *last_tab= join->join_tab + join->top_join_tab_count - 1;

    for (;;)
    {
      int rc= source->next_row(dst);
      if (rc < 0)
        break;                                      // -1: all rows drained
      if (rc > 0)
      {
        ret= 1;                                     // killed / worker error
        break;
      }

      layout.copy_back_row();
      /*
        Hand the row to the plan's own terminal, which is end_update(): it
        knows which group the row belongs to.

        When the workers pre-aggregated, the row is one worker's partials for
        that group, so prime the query's aggregates with them first -- folding
        a partial in is exactly what end_update() then does, because the
        update_field() (or, for a group it has not seen, reset_field()) it
        calls per aggregate takes the direct value in place of the row.

        When they did not -- the fall-back out of pre-aggregation -- the row is
        a plain joined row, and the terminal counts it. That is the same
        grouping, done a row at a time instead of a group at a time.
      */
      if (layout.grouped)
        layout.direct_add_partials();
      enum_nested_loop_state nls=
                           (*last_tab->next_select) (join, last_tab + 1, FALSE);
      if (nls < NESTED_LOOP_OK)                   // ERROR or KILLED
      {
        ret= 1;
        break;
      }
    }
    /*
      End of records. For a grouped query this is the call that makes the
      aggregation stage read back what it accumulated and send it; there is
      nothing to do for a query whose rows went straight to the client.
    */
    if (!ret)
    {
      enum_nested_loop_state nls= (*last_tab->next_select)(join, last_tab + 1,
                                                          TRUE);
      if (nls < NESTED_LOOP_OK)
        ret= 1;
    }
    layout.end_receive(exec.tables, exec.n_tables);

    DBUG_PRINT("info", ("join records:%llu", join->send_records));
    DBUG_RETURN(ret);
  }

  for (;;)
  {
    int rc= source->next_row(dst);
    if (rc < 0)
      break;                                      // -1: all rows drained
    if (rc > 0)
    {
      ret= 1;                                     // killed / worker error
      break;
    }

    /*
      A plan whose sort is ours collects the row instead of sending it: the
      order it goes out in is not the order it arrived in, so nothing can be
      sent until every worker has finished. sort_and_send() does the rest.
    */
    if (layout.plan_sorts)
    {
      if (sort_collect(thd))
      {
        ret= 1;
        break;
      }
      continue;
    }

    /* Put the shipped columns back where the query expects to find them. */
    layout.copy_back_row();

    int err= join->result->send_data_with_check(join->fields_list, join->unit,
                                                 join->send_records);
    if (unlikely(err))
    {
      if (err > 0)
      {
        ret= 1;
        break;
      }
      join->duplicate_rows++;                     // err < 0: duplicate row
    }
    join->send_records++;
    join->accepted_rows++;
  }

  if (!ret && layout.plan_sorts)
    ret= sort_and_send(join);

  layout.end_receive(exec.tables, exec.n_tables);

  DBUG_PRINT("info", ("join records:%llu", join->send_records));
  DBUG_RETURN(ret);
}


/**
  @brief

  Called from do_select() in sql_select.cc, run either the worker side
  join, the scan only in the workers, or set declined
*/

enum_nested_loop_state do_select_parallel(JOIN *join, bool *declined)
{
  *declined= true;

  if (!join->worker_side_parallel)
    return NESTED_LOOP_ERROR;

  /*
    PROTOTYPE, behind debug_dbug='+d,pwt_scan_only'. The workers are a
    parallel reader for the driving table and nothing more: no join runs in
    them, so nothing here is diverted. The plan below is the one a serial
    execution would run, and the only difference is where join_tab's first
    table gets its rows. See pwt_scan_only_enabled().
  */
  if (pwt_scan_only_enabled())
  {
    int rc;
    JOIN_TAB *scan_tab= first_linear_tab(join, WITH_BUSH_ROOTS,
                                         WITHOUT_CONST_TABLES);
    join->worker_side_parallel= false;
    rc= run_scan_only_workers(join, scan_tab);
    if (rc > 0)
    {
      *declined= false;
      return NESTED_LOOP_ERROR;
    }
    /*
      Left declined either way, so do_select() runs the plan: on 0 over the
      diverted reader, on -1 (the engine declined) serially.
    */
    return NESTED_LOOP_OK;
  }
  else
  {
    JOIN_TAB *scan_tab= first_linear_tab(join, WITH_BUSH_ROOTS,
                                         WITHOUT_CONST_TABLES);
    /*
      Instantiate the parallel worker thread manager and
      Initialize our workers (test for engine support)
      Run the join on the workers, -1 if init_parallel_workers failed
    */
    int wr= run_worker_side_join(join, scan_tab);
    if (wr >= 0)
    {
      *declined= false;
      return wr ? NESTED_LOOP_ERROR : NESTED_LOOP_OK;
    }
    else
      join->worker_side_parallel= false;  // declined, run serially
  }

  return NESTED_LOOP_ERROR;
}

