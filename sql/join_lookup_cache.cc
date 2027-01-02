/* Copyright (c) 2026, MariaDB Corporation.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
   MA 02110-1335  USA */

#include "mariadb.h"
#include "sql_priv.h"
#include "sql_select.h"
#include "sql_statistics.h"
#include "sql_table.h"
#include "join_lookup_cache.h"
#include "my_json_writer.h"
#include "optimizer_defaults.h"
#include "opt_hints.h"
#include "filesort.h"
#include "item_subselect.h"
#include "opt_range.h"

namespace {

constexpr double MIN_HIT_RATIO= 0.2;
constexpr uint CHECK_INTERVAL= 200;
constexpr uint MAX_WARMUP_MISSES= 4096;
constexpr size_t BLOCK_BYTES= 8192;

// Plan and execute with the same record layout. Coalesce adjacent columns
// so that a narrow projection is usually just one copy. Bound the number of
// copies even for tables with thousands of alternating read/unread fields.
class Row_layout
{
  struct Span
  {
    uint offset, length;
    const Field_varstring *var;

    // NULL has no defined length prefix. The null map comes first, so
    // it is also available when decoding the packed image.
    uint size(const uchar *record, const uchar *src) const
    {
      if (!var)
        return length;
      if (var->is_null_in_record(record))
        return 0;
      return var->length_bytes + var->get_length(src);
    }
  };
  Span spans[8];
  uint count= 0;
  bool packed= false;
  bool variable= false;
  MY_BITMAP columns{};

  bool add(uint offset, uint length, uint record_length,
           const Field_varstring *var= nullptr)
  {
    if (!length)
      return true;
    if (offset > record_length || length > record_length - offset)
      return false;
    if (!var && count && !spans[count-1].var &&
        spans[count-1].offset + spans[count-1].length == offset)
      spans[count-1].length+= length;
    else if (count == array_elements(spans))
      return false;
    else
      spans[count++]= {offset, length, var};
    return true;
  }

public:
  uint bytes= 0;

  void plan(TABLE *table)
  {
    const TABLE_SHARE *s= table->s;
    bytes= s->reclength;
    // Prefer a single record copy for narrow rows. The null map also
    // contains the uneven bits of BIT fields. Old end-of-row maps and
    // unusual field layouts stay on the full record path.
    if (bytes < 64 || !s->null_field_first || table->vfield ||
        (!s->varchar_fields && bitmap_is_set_all(table->read_set)))
      return;
    if (!add(0, s->null_bytes, bytes))
      return;
    uint length= s->null_bytes;
    uint end= length;
    for (Field **p= table->field; *p; ++p)
    {
      Field *field= *p;
      if (!bitmap_is_set(table->read_set, field->field_index))
        continue;
      const uint size= field->pack_length_in_rec();
      const uint offset= field->offset(table->record[0]);
      const Field_varstring *var= nullptr;
      if (field->real_type() == MYSQL_TYPE_VARCHAR &&
          field->type_handler() == &type_handler_varchar)
        var= static_cast<Field_varstring*>(field);
      if (offset < end || !add(offset, size, bytes, var))
        return;
      end= offset + size;
      length+= size;
      if (var)
      {
        variable= true;
        // Statistics affect selection only. Never size a write from an
        // average, and retain the declared width if statistics are absent.
        Column_statistics *stats= field->read_stats;
        if (table->stats_is_read &&
            table->in_use->variables.use_stat_tables != NEVER && stats &&
            !stats->is_null(COLUMN_STAT_AVG_LENGTH))
        {
          const double avg= ceil(stats->get_avg_length());
          if (avg >= 0 && avg < field->field_length)
            length-= field->field_length - (uint) avg;
        }
      }
    }
    if (length && (variable || length < bytes))
    {
      bytes= length;
      packed= true;
    }
  }

  uint image_size(const uchar *record) const
  {
    if (!packed || !variable)
      return bytes;
    uint total= 0;
    for (uint i= 0; i < count; ++i)
    {
      const Span &span= spans[i];
      const uint length= span.size(record, record + span.offset);
      if (unlikely(length > span.length))
        return UINT_MAX;
      total+= length;
    }
    return total;
  }

  // Even a full record copy may contain fields the engine did not read.
  // Only a request for every field is immune to later widening.
  bool bind(TABLE *table, MEM_ROOT *root)
  {
    if (bitmap_is_set_all(table->read_set))
      return false;
    auto *buf= static_cast<my_bitmap_map*>(
      alloc_root(root, my_bitmap_buffer_size(table->read_set)));
    if (!buf)
      return true;
    my_bitmap_init(&columns, buf, table->read_set->n_bits);
    bitmap_copy(&columns, table->read_set);
    return false;
  }

  bool covers(TABLE *table) const
  {
    return !columns.bitmap || bitmap_is_subset(table->read_set, &columns);
  }

  template<bool replay>
  void copy(uchar *record, uchar *image) const
  {
    if (!packed)
    {
      memcpy(replay ? record : image, replay ? image : record, bytes);
      return;
    }
    for (uint i= 0; i < count; ++i)
    {
      const Span &span= spans[i];
      uchar *field= record + span.offset;
      const uchar *src= replay ? image : field;
      const uint length= span.size(record, src);
      DBUG_ASSERT(length <= span.length);
      memcpy(replay ? field : image, src, length);
      image+= length;
    }
  }
};

// The server HASH grows a separate dynamic array outside our storage budget.
// Keep the index and row batches in the same bounded block allocator instead.
class Jlc_store : private THD::Join_lookup_budget::Allocation
{
  struct Block
  {
    Block *next;
    size_t remaining;
  };

public:
  struct Row
  {
    Row *next;
    uchar *data() { return reinterpret_cast<uchar*>(this + 1); }
  };

  struct Entry
  {
    Entry *next;
    Row *first;
    uchar *key() { return reinterpret_cast<uchar*>(this + 1); }
  };

private:
  Block *blocks= nullptr;
  Entry **buckets= nullptr;
  const size_t limit;
  const size_t bucket_count;
  const uint key_length;
  const size_t row_bytes;
  const double records_read;
  const double required_keys;
  THD::Join_lookup_budget *budget;
  bool exhausted= false;
  Block *mark= nullptr;
  size_t remaining_at_mark= 0;
  size_t used_at_mark= 0;

  // Small caches need not reserve a full block. Charge unused space and
  // block headers as well as live records against both limits.
  void *allocate(size_t bytes)
  {
    const size_t size= ALIGN_SIZE(bytes);
    if (!blocks || size > blocks->remaining)
    {
      DBUG_ASSERT(budget && budget->used <= budget->limit);
      // A later JOIN (e.g. a scalar subquery) can become active before
      // the first read. Share new blocks fairly, without revoking blocks
      // that may still hold a live replay cursor.
      size_t share= budget->limit / budget->peak_users;
      share-= share % ALIGN_SIZE(1);
      const size_t cap= MY_MIN(limit, share);
      const size_t available= used < cap ?
        MY_MIN(cap - used, budget->limit - budget->used) : 0;
      if (available < sizeof(Block) || size > available - sizeof(Block))
      {
        exhausted= true;
        return nullptr;
      }
      const size_t length= MY_MIN(available,
                                  MY_MAX(size + sizeof(Block), BLOCK_BYTES));
      DBUG_ASSERT(length == ALIGN_SIZE(length));
      Block *block= static_cast<Block*>(
        my_malloc(PSI_INSTRUMENT_ME, length, MYF(MY_THREAD_SPECIFIC)));
      if (!block)
        return nullptr;
      // The session memory limit can kill a query on a successful malloc.
      if (unlikely(current_thd->killed))
      {
        my_free(block);
        return nullptr;
      }
      block->next= blocks;
      block->remaining= length - sizeof(Block);
      blocks= block;
      used+= length;
      budget->used+= length;
    }
    blocks->remaining-= size;
    return reinterpret_cast<uchar*>(blocks + 1) + blocks->remaining;
  }

public:
  static double entry_size(uint key_length, double records, size_t row_bytes)
  {
    return ALIGN_SIZE(sizeof(Entry) + key_length) + MY_MAX(records, 1.0) *
           ALIGN_SIZE(sizeof(Row) + row_bytes);
  }

  // Size the index for distinct keys, not probes. Cap it at 512 KiB
  // on 64-bit hosts, or 32 KiB for a hint without useful statistics.
  static size_t buckets_for(const JOIN_TAB *tab, size_t bytes, double ndv,
                            size_t row_bytes)
  {
    const double target= ndv > 0 ? ndv : MY_MIN(tab->join_loops, 4096.0);
    const size_t cap= MY_MIN(bytes / (8 * sizeof(Entry*)), (size_t) 65536);
    const double entries= bytes / entry_size(tab->ref.key_length,
                                             tab->records_read, row_bytes);
    size_t n= 1;
    while (n < target && n * 2 <= cap && n * 2 <= entries)
      n*= 2;
    return n;
  }

  // Costing uses the same layout without acquiring an execution budget.
  Jlc_store(JOIN_TAB *tab, size_t bytes, size_t count, size_t payload,
            THD::Join_lookup_budget *account= nullptr, double keys= 0)
   : limit(bytes - bytes % ALIGN_SIZE(1)),
     bucket_count(count), key_length(tab->ref.key_length), row_bytes(payload),
     records_read(tab->records_read), required_keys(keys), budget(account)
  {
    if (!budget)
      return;
    budget->active.append(this);
    ++budget->users;
    budget->peak_users= MY_MAX(budget->peak_users, budget->users);
    if (budget->users == 1)
    {
      // Objects grow backwards from the end of each block. A nested
      // store may take the entire remainder, so align the shared cap too.
      size_t total= tab->join->thd->variables.max_join_lookup_cache_size;
      budget->limit= total - total % ALIGN_SIZE(1);
      // Simulate an outer store that grew before the next JOIN was planned.
      DBUG_EXECUTE_IF("jlc_early_block",
                      buckets= static_cast<Entry**>(allocate(bucket_bytes()));
                      if (buckets)
                        memset(buckets, 0, bucket_bytes()););
    }
  }

  ~Jlc_store() { clear(); }

  void clear()
  {
    mark= nullptr;
    used_at_mark= 0;
    discard();
    buckets= nullptr;
    // A bypassed cache no longer competes with other active stores.
    if (!budget)
      return;
    unlink();
    if (!--budget->users)
    {
      DBUG_ASSERT(!budget->used && budget->active.is_empty());
      budget->limit= 0;
      budget->peak_users= 0;
    }
    budget= nullptr;
  }

  bool can_start(size_t bytes) const
  {
    return bytes >= sizeof(Block) + ALIGN_SIZE(bucket_bytes()) +
                    ALIGN_SIZE(sizeof(Entry) + key_length);
  }

  // A later query block must not invalidate an earlier automatic choice.
  // The index size and copy costs are already fixed; only capacity changes.
  // Hints waive the working-set check, never the physical minimum.
  static bool fit_share(THD::Join_lookup_budget *account, size_t share)
  {
    share-= share % ALIGN_SIZE(1);
    I_List_iterator<THD::Join_lookup_budget::Allocation> it(account->active);
    while (auto *allocation= it++)
    {
      const auto *store= static_cast<const Jlc_store*>(allocation);
      if (store->used > share || !store->can_start(share) ||
          (store->required_keys && store->capacity(share) < store->required_keys))
        return false;
    }
    return true;
  }

  bool out_of_budget() const { return exhausted; }

  // A lookup is recorded serially. Roll back only its private allocations;
  // published batches and the bucket array precede the checkpoint.
  void discard()
  {
    while (blocks != mark)
    {
      Block *next= blocks->next;
      my_free(blocks);
      blocks= next;
    }
    if (blocks)
      blocks->remaining= remaining_at_mark;
    if (budget)
    {
      DBUG_ASSERT(budget->used >= used - used_at_mark);
      budget->used-= used - used_at_mark;
    }
    used= used_at_mark;
  }

  size_t memory() const { return used; }

  size_t bucket_bytes() const { return bucket_count * sizeof(Entry*); }

  // A split batch leaves a partial block for the next key. Its entry
  // can displace a whole row, even when it is only a few bytes long.
  // Follow allocate() in entry/row order without visiting individual rows.
  double split_capacity(size_t free_bytes, size_t available, size_t row,
                        size_t rows) const
  {
    const size_t header= sizeof(Block);
    const size_t entry= ALIGN_SIZE(sizeof(Entry) + key_length);
    const size_t block= MY_MAX(BLOCK_BYTES, header + row);
    const size_t slots= (block - header) / row;
    // Bound planning time independently of the session's memory limit.
    const uint max_batches= 64;
    for (uint i= 0; i < max_batches; ++i)
    {
      if (free_bytes < entry)
      {
        const size_t bytes= MY_MIN(available,
                                   MY_MAX(BLOCK_BYTES, header + entry));
        if (bytes < header + entry)
          return i;
        available-= bytes;
        free_bytes= bytes - header;
      }
      free_bytes-= entry;
      if (rows <= free_bytes / row)
      {
        free_bytes-= rows * row;
        continue;
      }

      // Skip full row blocks, leaving the last (possibly short) block.
      const size_t left= rows - free_bytes / row;
      const size_t skip= (left - 1) / slots;
      if (skip > available / block)
        return i;
      available-= skip * block;
      const size_t bytes= MY_MIN(available, block);
      const size_t last= left - skip * slots;
      if (bytes < header + last * row)
        return i;
      available-= bytes;
      free_bytes= bytes - header - last * row;
    }

    // For small batches, count only complete batches in each remaining
    // block. Larger batches can always use dedicated blocks.
    const size_t payload= BLOCK_BYTES - header;
    if (entry < payload && rows <= (payload - entry) / row)
    {
      const size_t batch= entry + rows * row;
      const size_t tail= available % BLOCK_BYTES;
      return max_batches + free_bytes / batch +
             (available / BLOCK_BYTES) * (payload / batch) +
             (tail > header ? (tail - header) / batch : 0);
    }
    const double dedicated= MY_MAX(BLOCK_BYTES, header + entry) +
                            ceil((double) rows / slots) * block;
    return max_batches + floor(available / dedicated);
  }

  // Count complete batches rather than dividing the total budget by
  // average bytes. A block may end with too little space for the next
  // entry and row together.
  double capacity(size_t bytes) const
  {
    const size_t header= sizeof(Block);
    const size_t buckets_size= ALIGN_SIZE(bucket_bytes());
    const size_t first= MY_MIN(bytes, MY_MAX(BLOCK_BYTES, header + buckets_size));
    if (first < header + buckets_size)
      return 0;

    const double batch= entry_size(key_length, records_read, row_bytes);
    const size_t remaining= bytes - first;
    const double payload= BLOCK_BYTES - header;
    // Even when one batch fits, two batches can share a block by
    // splitting the second row sequence. Reserve whole rows for each
    // estimated batch; fractional row sizes hide block boundaries.
    if (batch > payload || records_read > 1)
    {
      const size_t row= ALIGN_SIZE(sizeof(Row) + row_bytes);
      const double rows= ceil(MY_MAX(records_read, 1.0));
      if (!std::isfinite(rows) || rows > (double) (bytes / row))
        return 0;
      return split_capacity(first - header - buckets_size, remaining, row,
                            (size_t) rows);
    }

    const size_t tail= remaining % BLOCK_BYTES;
    return floor((first - header - buckets_size) / batch) +
           (remaining / BLOCK_BYTES) * floor(payload / batch) +
           (tail > header ? floor((tail - header) / batch) : 0);
  }

  size_t bucket(const uchar *key) const
  {
    return my_checksum(0, key, key_length) & (bucket_count - 1);
  }

  Entry *find(size_t index, const uchar *key) const
  {
    for (Entry *it= buckets ? buckets[index] : nullptr; it; it= it->next)
      if (!memcmp(it->key(), key, key_length))
        return it;
    return nullptr;
  }

  Entry *start(const uchar *key)
  {
    if (!buckets)
    {
      DBUG_EXECUTE_IF("jlc_fail_buckets", return nullptr;);
      const size_t bytes= bucket_bytes();
      buckets= static_cast<Entry**>(allocate(bytes));
      if (!buckets)
        return nullptr;
      memset(buckets, 0, bytes);
    }
    mark= blocks;
    remaining_at_mark= blocks->remaining;
    used_at_mark= used;
    DBUG_EXECUTE_IF("jlc_fail_entry", return nullptr;);
    Entry *entry= static_cast<Entry*>(allocate(sizeof(Entry) + key_length));
    if (entry)
    {
      memcpy(entry->key(), key, key_length);
      entry->first= nullptr;
    }
    return entry;
  }

  void publish(size_t index, Entry *entry)
  {
    entry->next= buckets[index];
    buckets[index]= entry;
  }

  Row *copy_row(TABLE *table, const Row_layout &layout)
  {
    const uint length= layout.image_size(table->record[0]);
    if (unlikely(length == UINT_MAX))
      return nullptr;
    Row *row= static_cast<Row*>(allocate(sizeof(Row) + length));
    if (row)
    {
      row->next= nullptr;
      layout.copy<false>(table->record[0], row->data());
    }
    return row;
  }
};

// Keep cost details local to planning. Only the ratio and net saving
// survive in EXPLAIN; trace also reports why an alternative was rejected.
struct Lookup_cost
{
  uint row_bytes= 0;
  size_t bytes= 0;
  size_t buckets= 0;
  double ratio= 0;
  double probes= 0;
  double distinct= 0;
  double capacity= 0;
  double hits= 0;
  double saved= 0;
  double lookup= 0;
  double insert= 0;
  double replay= 0;
  double setup= 0;
  double net= 0;
};

// A clustered full scan groups the leading primary-key field even when
// EXPLAIN says ALL. Only infer probe order for an adjacent lookup: a join
// buffer, a partition boundary or a first-table sort can change the order.
bool clustered_probes(JOIN_TAB *first, JOIN_TAB *tab, const Field *field)
{
  JOIN *join= tab->join;
  TABLE *driver= first->table;
  if (first->type != JT_ALL || first->read_first_record != join_init_read_record ||
      first->use_quick == 2 || (first->select && first->select->quick) ||
      first->filesort ||
      next_top_level_tab(join, first) != tab)
    return false;
#ifdef WITH_PARTITION_STORAGE_ENGINE
  if (driver->part_info)
    return false;
#endif
  const uint pk= driver->s->primary_key;
  if (!driver->file->pk_is_clustering_key(pk) ||
      !(driver->file->ha_table_flags() & HA_TABLE_SCAN_ON_INDEX))
    return false;
  const KEY &key= driver->key_info[pk];
  return Lex_ident_column(key.name).streq(primary_key_name) &&
         key.key_part[0].field == field &&
         !(key.key_part[0].key_part_flag & HA_PART_KEY_SEG);
}

// Inspect the reader that survived skip-sort and temporary-table planning.
// A sort on an aggregate table does not order the input to this lookup.
bool ordered_probes(JOIN_TAB *first, JOIN_TAB *tab, Item *item, Field *field)
{
  if (first + 1 != tab || first->use_quick == 2)
    return false;
  if (first->filesort)
  {
    ORDER *order= first->filesort->order;
    return order && (*order->item)->real_item()->eq(item, false);
  }
  TABLE *driver= first->table;
#ifdef WITH_PARTITION_STORAGE_ENGINE
  if (driver->part_info)
    return false;
#endif
  uint index, part= 0;
  if (first->type == JT_NEXT)
    index= first->index;
  else if (first->type == JT_REF)
  {
    index= first->ref.key;
    part= first->ref.key_parts;
    if (!first->ref.items || first->ref.is_access_triggered())
      return false;
    for (uint i= 0; i < part; ++i)
      if (!(first->ref.const_ref_part_map & (key_part_map(1) << i)) ||
          !first->ref.items[i] || !first->ref.items[i]->basic_const_item())
        return false;
  }
  else if ((first->type == JT_RANGE || first->type == JT_ALL) &&
           first->select && first->select->quick)
  {
    QUICK_SELECT_I *quick= first->select->quick;
    if ((quick->get_type() != QUICK_SELECT_I::QS_TYPE_RANGE &&
         quick->get_type() != QUICK_SELECT_I::QS_TYPE_RANGE_DESC) ||
        !(static_cast<QUICK_RANGE_SELECT*>(quick)->mrr_flags & HA_MRR_SORTED))
      return false;
    index= quick->index;
  }
  else
    return false;
  if (index >= driver->s->keys)
    return false;
  const KEY &key= driver->key_info[index];
  return part < key.user_defined_key_parts &&
         key.key_part[part].field == field &&
         !(key.key_part[part].key_part_flag & HA_PART_KEY_SEG) &&
         (driver->file->index_flags(index, part, true) & HA_READ_ORDER);
}

// Estimate changed-key probes of a direct driving field. Predicates can
// reduce the number of probes without reducing NDV proportionally.
const char *estimate_reuse(JOIN_TAB *tab, JOIN_TAB *first, Lookup_cost *cost)
{
  if (tab->join_loops < 2 || !std::isfinite(tab->join_loops) ||
      !tab->ref.key_parts || !tab->ref.items)
    return "insufficient probes or unsupported key";
  const uint last= tab->ref.key_parts - 1;
  const KEY &lookup= tab->table->key_info[tab->ref.key];
  for (uint i= 0; i <= last; ++i)
  {
    if (!tab->ref.items[i] || (lookup.key_part[i].key_part_flag & HA_PART_KEY_SEG))
      return "unsupported key part";
    if (i != last &&
        (!(tab->ref.const_ref_part_map & (key_part_map(1) << i)) ||
         !tab->ref.items[i]->basic_const_item()))
      return "not a constant prefix";
  }
  Item *item= tab->ref.items[last]->real_item();
  if (item->type() != Item::FIELD_ITEM)
    return "not a field";
  Field *field= static_cast<Item_field*>(item)->field;
  TABLE *driver= field->table;
  if (driver != first->table)
    return "not a driving field";
  if (field->charset() != lookup.key_part[last].field->charset())
    return "different key collations";

  cost->probes= tab->join_loops;
  if (tab->type == JT_EQ_REF)
  {
    // Consecutive probes are already served by the native one-row cache.
    for (uint i= tab->join->const_tables; i < tab->join->table_count; ++i)
    {
      const POSITION &pos= tab->join->best_positions[i];
      if (pos.table && pos.table->table == tab->table)
      {
        cost->probes/= MY_MAX(pos.identical_keys, 1.0);
        break;
      }
    }
    // Native eq_ref compares key bytes, not collation weights. Equal
    // strings in index order can still alternate different byte images.
    const bool byte_ordered= field->result_type() == INT_RESULT;
    if (byte_ordered && ordered_probes(first, tab, item, field))
      return "ordered eq_ref probes";
    if (byte_ordered && clustered_probes(first, tab, field))
      return "clustered primary key eq_ref probes";
  }

  for (uint i= 0; i < driver->s->keys; ++i)
  {
    KEY *key= driver->key_info + i;
    if (key->key_part[0].field != field ||
        key->key_part[0].length < field->key_length())
      continue;
    if ((key->flags & HA_NOSAME) && key->user_defined_key_parts == 1)
      return "unique driving field";
    const double frequency= key->actual_rec_per_key(0);
    if (frequency < 1 || !std::isfinite(frequency) || !driver->stat_records())
      continue;
    double records= driver->stat_records();
    double null_key= 0;
    // EITS counts only non-NULL rows in its prefix frequency. A null-safe
    // comparison may also probe one distinct NULL key.
    if (field->real_maybe_null() && key->is_statistics_from_stat_tables &&
        field->read_stats && !field->read_stats->is_null(COLUMN_STAT_NULLS_RATIO))
    {
      const double nulls= field->read_stats->get_nulls_ratio();
      records*= 1 - nulls;
      if (nulls > 0 && !(tab->ref.null_rejecting & (key_part_map(1) << last)))
        null_key= 1;
    }
    cost->distinct= MY_MAX(cost->distinct, ceil(records / frequency) + null_key);
  }
  if (!cost->distinct)
    return "unknown distinct keys";
  if (cost->probes < 2 || cost->probes <= cost->distinct)
    return "no estimated reuse";

  return nullptr;
}

// Trial allocations must not change EXPLAIN or the active budget.
const char *cost_lookup(JOIN_TAB *tab, Lookup_cost *cost)
{
  Jlc_store layout(tab, cost->bytes, cost->buckets, cost->row_bytes);
  cost->capacity= layout.capacity(cost->bytes);
  // A frozen cache may still hit, but do not assume a favorable key order.
  if (cost->capacity < cost->distinct)
    return "working set exceeds capacity";
  cost->hits= cost->probes - cost->distinct;
  cost->ratio= cost->hits / cost->probes;

  // Costs are in optimizer milliseconds. Credit only the index seek and
  // index steps: join_read_time includes WHERE and filter setup, which
  // replay does not save. Do not assume physical I/O on repeated probes.
  handler *file= tab->table->file;
  const double rows= MY_MAX(tab->records_read, 1.0);
  // Mirror cost_for_index_read(): ref also reads past the last match.
  const bool clustered= file->is_clustering_key(tab->ref.key);
  const double seek= clustered ? file->ROW_LOOKUP_COST : file->KEY_LOOKUP_COST;
  const double next= clustered ? file->ROW_NEXT_FIND_COST :
                                 file->KEY_NEXT_FIND_COST;
  cost->saved= cost->hits * (seek + (rows - 1 + (tab->type == JT_REF)) * next);
  // Charge one copy per KiB of the actual cached image.
  const double copy= ROW_COPY_COST_THD(tab->join->thd) *
                     JOIN_CACHE_ROW_COPY_COST_FACTOR(tab->join->thd);
  const double batch= rows * copy * ceil(cost->row_bytes / 1024.0);
  cost->lookup= cost->probes * (HEAP_TEMPTABLE_LOOKUP_COST +
                                default_optimizer_costs.key_cmp_cost);
  cost->insert= cost->distinct * (default_optimizer_costs.key_copy_cost + batch);
  cost->replay= cost->hits * batch;
  cost->setup= HEAP_TEMPTABLE_LOOKUP_COST +
               ceil(layout.bucket_bytes() / 1024.0) * copy;
  cost->net= cost->saved - cost->lookup - cost->insert - cost->replay -
             cost->setup;
  if (!std::isfinite(cost->net))
  {
    cost->net= 0;
    return "invalid cost";
  }
  if (cost->ratio < MIN_HIT_RATIO)
    return "low estimated reuse";
  return cost->net > COST_EPS ? nullptr : "no net savings";
}

// Missing position state, changing inputs and locking reads are hard
// exclusions. A hint cannot override them.
const char *reject_reason(JOIN_TAB *tab, JOIN_TAB *first, hint_state hint,
                          const char *block_reason)
{
  THD *thd= tab->join->thd;
  if (hint == hint_state::DISABLED)
    return "disabled by NO_JOIN_LOOKUP_CACHE hint";
  if (!thd->variables.max_join_lookup_cache_size)
    return "memory limit is zero";
  if (block_reason)
    return block_reason;
  if (tab == first)
    return "first non-const table";
  if (tab->type != JT_REF && tab->type != JT_EQ_REF)
    return "not ref or eq_ref access";
  if (tab->used_join_cache_level || tab->use_join_cache)
    return "join buffer is selected";
  if (tab->bush_children || tab->bush_root_tab)
    return "bush join tab is not supported";
  if (tab->is_inner_table_of_outer_join())
    return "outer join inner table is not supported";
  if (tab->is_inner_table_of_semijoin())
    return "semi join inner table is not supported";
  // DuplicateWeedout may need position() even for a non-semijoin table.
  // MATCH may consult the handler's current document id (MyISAM lastpos).
  if (tab->keep_current_rowid || tab->table->fulltext_searched)
    return "handler row position required";
  TABLE *table= tab->table;
  // A remote handler can see a new value on each read, even under a
  // local snapshot. Honor its explicit cache veto for hints as well.
  if (table->file->table_cache_type() == HA_CACHE_TBL_NOCACHE)
    return "engine disallows caching";
  if (tab->ref.disable_cache || table->file->pushed_idx_cond ||
      table->file->pushed_cond || tab->cache_idx_cond)
    return "ref cache disabled or condition pushed";
  if (tab->ref.is_access_triggered() || !tab->ref.key_length ||
      tab->is_split_derived || tab->ref.uses_splitting ||
      table->s->tmp_table != NO_TMP_TABLE || table->vfield)
    return "unstable ref or row";
  if (table->s->blob_fields)
    return "BLOB row is not supported";
  if (thd->lex->sql_command != SQLCOM_SELECT ||
      thd->locked_tables_mode != LTM_NONE ||
      thd->tx_isolation == ISO_SERIALIZABLE ||
      thd->tx_isolation == ISO_READ_UNCOMMITTED ||
      (table->reginfo.lock_type != TL_READ &&
       table->reginfo.lock_type != TL_READ_HIGH_PRIORITY))
    return "locking or non-snapshot read";

  return nullptr;
}

} // namespace

class Join_lookup_cache : public Sql_alloc
{
  enum class State { IDLE, RECORDING, REPLAYING, DISABLED };
  State state= State::IDLE;
  Jlc_store store;
  const Row_layout &layout;
  STATUS_VAR *status;
  bool frozen= false;
  bool published= false;
  ha_rows window_hits= 0;
  uint window_misses= 0;
  const uint warmup_misses;
  size_t index= 0;
  Jlc_store::Entry *pending= nullptr;
  Jlc_store::Row **tail= nullptr;
  Jlc_store::Row *cursor= nullptr;
  ha_rows pending_rows= 0;
  Join_lookup_cache_stats local;
  Join_lookup_cache_stats *stats= &local;

  void disable()
  {
    state= State::DISABLED;
    store.clear();
    pending= nullptr;
    tail= nullptr;
    cursor= nullptr;
    stats->mem_used= 0;
    stats->bypass++;
    status_var_increment(status->join_lookup_cache_bypass);
  }

  // Never freeze an empty store or retain blocks after a real OOM.
  void stop_inserting()
  {
    if (!published || !store.out_of_budget())
    {
      disable();
      return;
    }
    store.discard();
    pending= nullptr;
    tail= nullptr;
    pending_rows= 0;
    state= State::IDLE;
    frozen= true;
    window_misses= 0;
    stats->mem_used= store.memory();
    stats->full++;
    status_var_increment(status->join_lookup_cache_full);
  }

  // Old hits must not mask a change of working set after freezing.
  void account_miss(JOIN_TAB *tab)
  {
    stats->miss++;
    status_var_increment(status->join_lookup_cache_miss);
    if (++window_misses < CHECK_INTERVAL)
      return;
    window_misses= 0;
    // A cyclic stream may have no hits until its first full pass. Give
    // cost-selected caches one estimated working set, not an unbounded
    // grace period for bad estimates. Frozen caches cannot learn new keys.
    if (!frozen && stats->miss <= warmup_misses)
    {
      // A physically grouped driver may have no declared ordering.
      // If fewer than 1 in 64 scans even reach this reader, native
      // eq_ref reuse already dominates. Do not grow a zero-hit store.
      if (tab->type != JT_EQ_REF || stats->hit || !tab->tracker ||
          tab->tracker->r_scans / 64 < stats->miss)
        return;
    }
    const ha_rows hits= frozen ? window_hits : stats->hit;
    const ha_rows misses= frozen ? CHECK_INTERVAL : stats->miss;
    window_hits= 0;
    if (hits / ((double) hits + misses) < MIN_HIT_RATIO)
      disable();
  }

  // The current batch is private until a definitive end of scan. A new
  // probe (e.g. after EXISTS short-circuits) abandons any partial batch.
  void finish()
  {
    store.publish(index, pending);
    published= true;
    stats->rows_cached+= pending_rows;
    status_var_add(status->join_lookup_cache_rows_cached, pending_rows);
    pending= nullptr;
    tail= nullptr;
    state= State::IDLE;
  }

  void append(TABLE *table)
  {
    Jlc_store::Row *row= store.copy_row(table, layout);
    DBUG_EXECUTE_IF("jlc_fail_next_row", if (pending_rows) row= nullptr;);
    if (!row)
    {
      stop_inserting();
      return;
    }
    *tail= row;
    tail= &row->next;
    pending_rows++;
    stats->mem_used= store.memory();
  }

  int replay(TABLE *table, int end)
  {
    if (!cursor)
    {
      table->status= STATUS_NOT_FOUND;
      return end;
    }
    layout.copy<true>(table->record[0], cursor->data());
    cursor= cursor->next;
    table->status= 0;
    table->null_row= 0;
    stats->rows_replayed++;
    status_var_increment(status->join_lookup_cache_rows_replayed);
    return 0;
  }

public:
  Join_lookup_cache(JOIN_TAB *tab, const Lookup_cost &cost,
                    const Row_layout &image, bool forced)
   : store(tab, cost.bytes, cost.buckets, cost.row_bytes,
           &tab->join->thd->join_lookup_budget, forced ? 0 : cost.distinct),
     layout(image), status(&tab->join->thd->status_var),
     warmup_misses(forced ? 0 :
                   (uint) MY_MIN(cost.distinct, (double) MAX_WARMUP_MISSES))
  {
    // Count execution caches even if no outer row reaches the lookup.
    if (!(tab->join->select_options & SELECT_DESCRIBE))
      status_var_increment(status->join_lookup_cache_usage);
  }

  void set_stats(Join_lookup_cache_stats *output)
  {
    *output= *stats;
    stats= output;
  }

  bool replaying() const { return state == State::REPLAYING; }

  int read(JOIN_TAB *tab)
  {
    TABLE *table= tab->table;
    if (state != State::DISABLED && !layout.covers(table))
      disable();
    const uchar *key= tab->ref.key_buff;
    if (state != State::DISABLED)
    {
      if (state == State::RECORDING)
      {
        store.discard();
        stats->mem_used= store.memory();
      }
      state= State::IDLE;
      pending_rows= 0;
      pending= nullptr;
      tail= nullptr;
      index= store.bucket(key);
      if (Jlc_store::Entry *entry= store.find(index, key))
      {
        stats->hit++;
        status_var_increment(status->join_lookup_cache_hit);
        if (frozen)
          window_hits++;
        state= State::REPLAYING;
        cursor= entry->first;
        return replay(table, HA_ERR_KEY_NOT_FOUND);
      }
      account_miss(tab);
    }

    int rc= table->file->ha_index_read_map(table->record[0], key,
                  make_prev_keypart_map(tab->ref.key_parts), HA_READ_KEY_EXACT);
    DBUG_EXECUTE_IF("jlc_first_error", rc= HA_ERR_LOCK_WAIT_TIMEOUT;);
    if (state == State::DISABLED)
      return rc;
    if (rc && rc != HA_ERR_KEY_NOT_FOUND && rc != HA_ERR_END_OF_FILE)
    {
      disable();
      return rc;
    }
    if (frozen)
      return rc;

    DBUG_EXECUTE_IF("jlc_fail_after_publish",
                    if (published) { stop_inserting(); return rc; });
    pending= store.start(key);
    if (!pending)
    {
      stop_inserting();
      return rc;
    }
    stats->mem_used= store.memory();
    state= State::RECORDING;
    tail= &pending->first;
    if (!rc)
      append(table);
    // A miss with no matches and a unique lookup are already complete.
    if (state == State::RECORDING && (rc || tab->type == JT_EQ_REF))
      finish();
    return rc;
  }

  int next(JOIN_TAB *tab)
  {
    TABLE *table= tab->table;
    DBUG_ASSERT(state == State::DISABLED || layout.covers(table));
    if (replaying())
      return replay(table, HA_ERR_END_OF_FILE);
    int rc= table->file->ha_index_next_same(table->record[0],
                                            tab->ref.key_buff,
                                            tab->ref.key_length);
    DBUG_EXECUTE_IF("jlc_next_error",
                    if (state == State::RECORDING) rc= HA_ERR_LOCK_WAIT_TIMEOUT;);
    DBUG_EXECUTE_IF("jlc_frozen_next_error",
                    if (frozen) rc= HA_ERR_LOCK_WAIT_TIMEOUT;);
    // A frozen cache still delegates misses to the handler. Release its
    // blocks on error just as we would for an interrupted recording.
    if (rc && rc != HA_ERR_END_OF_FILE && state != State::DISABLED)
      disable();
    else if (state == State::RECORDING)
    {
      if (!rc)
        append(table);
      else
        finish();
    }
    return rc;
  }
};

namespace {

// The EXISTS-to-IN rewrite retains its origin on the new IN predicate.
// Check ancestors too: a nested unit can be stopped by the same EXISTS.
const char *query_block_rejection(JOIN *join)
{
  for (SELECT_LEX *sl= join->select_lex; sl; sl= sl->outer_select())
  {
    if (!sl->master_unit())
      break;
    if (sl->master_unit()->has_exists_origin())
      return "EXISTS subquery";
  }
  if (!join->select_lex->sj_nests.is_empty())
    return "semi join query block";
  for (uint i= join->const_tables; i < join->exec_join_tab_cnt(); ++i)
  {
    JOIN_TAB *tab= join->join_tab + i;
    if (tab->sj_strategy != SJ_OPT_NONE || tab->bush_children ||
        tab->is_inner_table_of_semijoin())
      return "semi join query block";
  }
  return nullptr;
}

struct Candidate : public Sql_alloc
{
  JOIN_TAB *tab;
  hint_state hint;
  const char *reason;
  const char *estimate_error= nullptr;
  double probes= 0;
  double distinct= 0;
  Lookup_cost cost;
  Row_layout layout;
  bool chosen= false;

  bool forced() const { return hint == hint_state::ENABLED; }

  // Reuse and its input statistics do not depend on the proposed share.
  const char *evaluate(size_t bytes, Lookup_cost *trial) const
  {
    *trial= Lookup_cost();
    trial->probes= probes;
    trial->distinct= distinct;
    bytes-= bytes % ALIGN_SIZE(1);
    trial->bytes= bytes;
    trial->row_bytes= layout.bytes;
    trial->buckets= Jlc_store::buckets_for(tab, bytes, trial->distinct,
                                          layout.bytes);
    if (!bytes)
      return "no aligned share available";
    if (!Jlc_store(tab, bytes, trial->buckets, layout.bytes).can_start(bytes))
      return "working set exceeds capacity";
    const char *error= estimate_error ? estimate_error : cost_lookup(tab, trial);
    return forced() ? nullptr : error;
  }

  bool precedes(const Candidate *other) const
  {
    return forced() != other->forced() ? forced() : cost.net > other->cost.net;
  }
};

void trace_candidate(THD *thd, const Candidate &candidate)
{
  JOIN_TAB *tab= candidate.tab;
  const Lookup_cost &cost= candidate.cost;
  Json_writer_object wrapper(thd);
  Json_writer_object trace(thd, "join_lookup_cache");
  trace.add_table_name(tab);
  trace.add("chosen", candidate.chosen);
  trace.add("cause", candidate.reason ? candidate.reason : candidate.forced() ?
            "chosen by JOIN_LOOKUP_CACHE hint" : "chosen by cost");
  trace.add("budget_bytes", (ulonglong) cost.bytes);
  trace.add("row_bytes", (ulonglong) cost.row_bytes);
  trace.add("buckets", (ulonglong) cost.buckets);
  trace.add("estimated_hit_ratio", cost.ratio);
  trace.add("effective_probes", cost.probes);
  trace.add("distinct_keys", cost.distinct);
  trace.add("capacity", cost.capacity);
  trace.add("estimated_hits", cost.hits);
  trace.add("avoided_read_cost", cost.saved);
  trace.add("lookup_cost", cost.lookup);
  trace.add("insert_cost", cost.insert);
  trace.add("replay_cost", cost.replay);
  trace.add("setup_cost", cost.setup);
  trace.add("estimated_net_savings", cost.net);
}

} // namespace

bool setup_join_lookup_caches(JOIN *join)
{
  THD *thd= join->thd;
  const bool enabled= optimizer_flag(thd, OPTIMIZER_SWITCH_JOIN_LOOKUP_CACHE);
  auto &account= thd->join_lookup_budget;
  const size_t limit= thd->variables.max_join_lookup_cache_size;
  for (uint i= join->const_tables; i < join->exec_join_tab_cnt(); ++i)
    join->join_tab[i].free_join_lookup_cache();

  // Snapshot the denominators before attaching any of this JOIN's stores.
  const uint active= account.users;
  const uint peak= account.peak_users;
  auto share_for= [&](uint stores) -> size_t {
    const size_t local= limit / stores;
    if (!active)
      return local;
    const size_t share= account.limit / MY_MAX(peak, active + stores);
    return MY_MIN(local, share);
  };
  Candidate *ordered[MAX_TABLES];
  Candidate *by_table[MAX_TABLES];
  uint count= 0, eligible= 0;
  const char *block_reason= nullptr;
  for (uint i= join->const_tables; i < join->exec_join_tab_cnt(); ++i)
  {
    JOIN_TAB *tab= join->join_tab + i;
    const hint_state hint= tab->tab_list ?
      hint_table_state(thd, tab->tab_list, JOIN_LOOKUP_CACHE_HINT_ENUM) :
      hint_state::NOT_PRESENT;
    if (!enabled && hint == hint_state::NOT_PRESENT)
      continue;
    if (!count)
      block_reason= query_block_rejection(join);
    Candidate *c= new (thd->mem_root) Candidate;
    if (!c)
      return true;
    by_table[count++]= c;
    c->tab= tab;
    c->hint= hint;
    JOIN_TAB *first= join->join_tab + join->const_tables;
    c->reason= reject_reason(tab, first, hint, block_reason);
    if (c->reason)
      continue;
    c->layout.plan(tab->table);
    c->estimate_error= estimate_reuse(tab, first, &c->cost);
    c->probes= c->cost.probes;
    c->distinct= c->cost.distinct;
    c->reason= c->evaluate(share_for(1), &c->cost);
    if (c->reason)
      continue;

    // Stable priority: explicit requests, then estimated savings.
    uint pos= eligible++;
    while (pos && c->precedes(ordered[pos-1]))
    {
      ordered[pos]= ordered[pos-1];
      --pos;
    }
    ordered[pos]= c;
  }
  if (!count)
    return false;

  // Keep the best viable set. If two candidates each need more than
  // half the budget, keep the first rather than losing both.
  uint selected= 0;
  for (uint i= 0; i < eligible; ++i)
  {
    Candidate *next= ordered[i];
    const size_t share= share_for(selected + 1);
    Lookup_cost next_cost;
    bool fits= !next->evaluate(share, &next_cost);
    if (fits && active &&
        !Jlc_store::fit_share(&account, account.limit /
                              MY_MAX(peak, active + selected + 1)))
      fits= false;
    next->cost= next_cost;
    for (uint j= 0; fits && j < selected; ++j)
    {
      Lookup_cost trial;
      if (ordered[j]->evaluate(share, &trial))
      {
        fits= false;
        break;
      }
    }
    if (fits)
    {
      next->chosen= true;
      ordered[selected++]= next;
    }
    else
      next->reason= "shared budget insufficient";
  }

  Json_writer_object wrapper(thd);
  Json_writer_array array(thd, "join_lookup_caches");
  for (uint i= 0; i < count; ++i)
  {
    Candidate *c= by_table[i];
    JOIN_TAB *tab= c->tab;
    if (c->chosen)
    {
      c->evaluate(share_for(selected), &c->cost);
      tab->join_lookup_cache_estimated_hit_ratio= c->cost.ratio;
      tab->join_lookup_cache_estimated_net_savings= c->cost.net;
      if (c->layout.bind(tab->table, thd->mem_root))
        return true;
      tab->join_lookup_cache= new (thd->mem_root)
        Join_lookup_cache(tab, c->cost, c->layout, c->forced());
      if (!tab->join_lookup_cache)
        return true;
    }
    if (unlikely(thd->trace_started()))
      trace_candidate(thd, *c);
  }
  return false;
}

void JOIN_TAB::free_join_lookup_cache()
{
  delete join_lookup_cache;
  join_lookup_cache= nullptr;
}

void set_join_lookup_cache_stats(Join_lookup_cache *cache,
                                 Join_lookup_cache_stats *stats)
{
  DBUG_ASSERT(cache);
  cache->set_stats(stats);
}

int jlc_index_read(JOIN_TAB *tab)
{
  return tab->join_lookup_cache->read(tab);
}

int jlc_index_next_same(JOIN_TAB *tab)
{
  return tab->join_lookup_cache->next(tab);
}

bool jlc_replaying(const Join_lookup_cache *cache)
{
  return cache->replaying();
}
