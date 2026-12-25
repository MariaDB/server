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
The locks ahead of waiting locks in their lock queues.

Created July 16, 2007 Vasil Dimov
*******************************************************/

#define LOCK_MODULE_IMPLEMENTATION

#include "dict0mem.h"
#include "lock0iter.h"
#include "lock0lock.h"
#include "lock0priv.h"
#include <algorithm>

bool lock_queues_ahead::walk_page(const lock_t *wait_lock)
{
  const page_id_t id{wait_lock->un_member.rec_lock.page_id};
  const hash_cell_t &cell=
    *lock_sys.hash_get(wait_lock->type_mode).cell_get(id.fold());

  /* Find the records that the locks on the page wait for. A waiting
  record lock has exactly one bit set. */
  std::vector<ulint> waiting;
  for (const lock_t *lock= lock_sys_t::get_first(cell, id); lock;
       lock= lock_rec_get_next_on_page_const(lock))
    if (lock->is_waiting())
      waiting.push_back(lock_rec_find_set_bit(lock));
  std::vector<ulint> heap_nos{waiting};
  std::sort(heap_nos.begin(), heap_nos.end());
  heap_nos.erase(std::unique(heap_nos.begin(), heap_nos.end()),
                 heap_nos.end());

  const size_t first= queues.size();
  queues.resize(first + heap_nos.size());
  mem+= heap_nos.size() * sizeof *queues.data();

  /* Append each lock to the queues of those records whose bits it has */
  auto w= waiting.cbegin();
  for (const lock_t *lock= lock_sys_t::get_first(cell, id); lock;
       lock= lock_rec_get_next_on_page_const(lock))
  {
    size_t i= 0, n= heap_nos.size();
    if (lock->is_waiting())
    {
      /* The record is known; do not test the bits of the others */
      i= size_t(std::lower_bound(heap_nos.cbegin(), heap_nos.cend(), *w++) -
                heap_nos.cbegin());
      n= i + 1;
    }
    for (; i < n; i++)
    {
      if (!lock_rec_get_nth_bit(lock, heap_nos[i]))
        continue;
      std::vector<const lock_t*> &queue= queues[first + i];
      mem+= sizeof *queue.data();
      if (lock->is_waiting())
      {
        /* a node of waits: its value and the link to the next node */
        mem+= sizeof(decltype(waits)::value_type) + sizeof(void*);
        waits.emplace(lock, std::make_pair(first + i, queue.size()));
      }
      if (mem > max_mem)
        return false;
      queue.push_back(lock);
    }
  }
  return true;
}

bool lock_queues_ahead::get(const lock_t *wait_lock,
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
    if (!walk_page(wait_lock))
      return false;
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
