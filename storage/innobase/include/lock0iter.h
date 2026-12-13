/*****************************************************************************

Copyright (c) 2007, 2014, Oracle and/or its affiliates. All Rights Reserved.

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
@file include/lock0iter.h
Lock queue iterator function prototypes.

Created July 16, 2007 Vasil Dimov
*******************************************************/

#ifndef lock0iter_h
#define lock0iter_h

#include "lock0types.h"
#include <unordered_map>
#include <vector>

/** The locks ahead of waiting locks in their lock queues.
The queue of a record consists of the locks in the lock list of its page
that have the bit of the record set. The lock list of a page is walked
once, the first time that the queue of a waiting lock on the page is
requested, and the queues of all records that locks on the page wait
for are taken from that walk. */
class lock_queues_ahead
{
public:
  /** Get the locks ahead of a waiting lock in its queue.
  @param wait_lock  a waiting table lock or record lock
  @param max_mem    the most memory, in bytes, that the queues of all
                    walked pages may take
  @param begin      the first lock in the queue
  @param end        the end of the locks ahead of wait_lock
  The locks between begin and end are valid until the next call.
  @return whether the queues fit in max_mem; if not, the walked pages
  are forgotten */
  bool get(const lock_t *wait_lock, size_t max_mem,
           const lock_t *const *&begin, const lock_t *const *&end);
  /** Forget the walked pages. Must be called before the next get()
  whenever lock_sys.latch has been released in between. */
  void clear();
private:
  /** Walk the lock list of the page of a waiting record lock.
  @param wait_lock  a waiting record lock
  @param max_mem    the most memory, in bytes, that the queues of all
                    walked pages may take
  @return whether the queues fit in max_mem */
  bool walk_page(const lock_t *wait_lock, size_t max_mem);

  /** the memory taken by queues and waits, counted by their entries,
  in bytes */
  size_t mem= 0;

  /** the queue of each record that a lock on a walked page waits for */
  std::vector<std::vector<const lock_t*>> queues;
  /** waiting record locks on the walked pages: the index of the queue
  in queues, and the position of the lock in the queue */
  std::unordered_map<const lock_t*, std::pair<size_t, size_t>> waits;
  /** in walk_page(): for each heap_no, 1 + the index of its queue in
  queues, or 0 if no lock on the page waits for the record */
  std::vector<size_t> queue_of;
  /** the locks ahead of a waiting table lock */
  std::vector<const lock_t*> table_queue;
};

#endif /* lock0iter_h */
