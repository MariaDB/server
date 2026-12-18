/*****************************************************************************

Copyright (c) 2007, 2014, Oracle and/or its affiliates. All Rights Reserved.
Copyright (c) 2020, 2021, MariaDB Corporation.

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation; version 2 of the License.

This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with
this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1335 USA

*****************************************************************************/

/**************************************************//**
@file lock/lock0iter.cc
Lock queue iterator. Can iterate over table and record
lock queues.

Created July 16, 2007 Vasil Dimov
*******************************************************/

#define LOCK_MODULE_IMPLEMENTATION

#include "dict0mem.h"
#include "lock0iter.h"
#include "lock0lock.h"
#include "lock0priv.h"

bool lock_queues_ahead::walk_page(const lock_t *wait_lock, size_t max_mem)
{
  const page_id_t id{wait_lock->un_member.rec_lock.page_id};
  const hash_cell_t &cell=
    *lock_sys.hash_get(wait_lock->type_mode).cell_get(id.fold());

  /* Find the records that the locks on the page wait for. A waiting
  record lock has exactly one bit set. */
  queue_of.clear();
  for (const lock_t *lock= lock_sys_t::get_first(cell, id); lock;
       lock= lock_rec_get_next_on_page_const(lock))
  {
    if (!lock->is_waiting())
      continue;
    const ulint heap_no= lock_rec_find_set_bit(lock);
    if (heap_no == ULINT_UNDEFINED)
      continue;
    if (heap_no >= queue_of.size())
      queue_of.resize(heap_no + 1);
    if (!queue_of[heap_no])
    {
      if (mem + sizeof *queues.data() > max_mem)
        return false;
      mem+= sizeof *queues.data();
      queues.emplace_back();
      queue_of[heap_no]= queues.size();
    }
  }

  /* Append each lock to the queues of those records whose bits it has */
  for (const lock_t *lock= lock_sys_t::get_first(cell, id); lock;
       lock= lock_rec_get_next_on_page_const(lock))
  {
    const byte *bits= reinterpret_cast<const byte*>(&lock[1]);
    const ulint n_bits= std::min<ulint>(lock_rec_get_n_bits(lock),
                                        queue_of.size());
    for (ulint heap_no= 0; heap_no < n_bits; heap_no++)
    {
      if (!bits[heap_no / 8])
      {
        heap_no|= 7;
        continue;
      }
      if (!queue_of[heap_no] || !lock_rec_get_nth_bit(lock, heap_no))
        continue;
      std::vector<const lock_t*> &queue= queues[queue_of[heap_no] - 1];
      size_t need= sizeof *queue.data();
      if (lock->is_waiting())
        /* a node of waits: its value and the link to the next node */
        need+= sizeof(decltype(waits)::value_type) + sizeof(void*);
      if (mem + need > max_mem)
        return false;
      mem+= need;
      if (lock->is_waiting())
        waits.emplace(lock, std::make_pair(queue_of[heap_no] - 1,
                                           queue.size()));
      queue.push_back(lock);
    }
  }
  return true;
}

bool lock_queues_ahead::get(const lock_t *wait_lock, size_t max_mem,
                            const lock_t *const *&begin,
                            const lock_t *const *&end)
{
  lock_sys.assert_locked(*wait_lock);
  ut_ad(wait_lock->is_waiting());

  if (wait_lock->is_table())
  {
    table_queue.clear();
    for (const lock_t *lock=
           UT_LIST_GET_FIRST(wait_lock->un_member.tab_lock.table->locks);
         lock != wait_lock; lock= UT_LIST_GET_NEXT(un_member.tab_lock.locks,
                                                  lock))
      table_queue.push_back(lock);
    begin= table_queue.data();
    end= begin + table_queue.size();
    return true;
  }

  auto w= waits.find(wait_lock);
  if (w == waits.end())
  {
    if (!walk_page(wait_lock, max_mem))
    {
      clear();
      begin= end= nullptr;
      return false;
    }
    w= waits.find(wait_lock);
    ut_ad(w != waits.end());
    if (w == waits.end())
    {
      begin= end= nullptr;
      return true;
    }
  }
  begin= queues[w->second.first].data();
  end= begin + w->second.second;
  return true;
}

void lock_queues_ahead::clear()
{
  queues.clear();
  waits.clear();
  mem= 0;
}
