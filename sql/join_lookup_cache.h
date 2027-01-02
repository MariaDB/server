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

#ifndef JOIN_LOOKUP_CACHE_INCLUDED
#define JOIN_LOOKUP_CACHE_INCLUDED

struct st_join_table;
typedef struct st_join_table JOIN_TAB;
struct Join_lookup_cache_stats;

class Join_lookup_cache;

class JOIN;

// Choose inner lookups together after finalizing access paths and sorts.
// A hint can override the cost check but not safety or the shared limit.
// Returns true if executor setup fails.
bool setup_join_lookup_caches(JOIN *join);

// These return raw handler codes. The caller has already materialized the
// key and (for eq_ref) checked the native last-key cache.
int jlc_index_read(JOIN_TAB *tab);
int jlc_index_next_same(JOIN_TAB *tab);

// A replayed row does not own the handler's current physical row.
bool jlc_replaying(const Join_lookup_cache *cache);

// Connects a cache instance to ANALYZE output counters owned by EXPLAIN data.
void set_join_lookup_cache_stats(Join_lookup_cache *cache,
                                 Join_lookup_cache_stats *stats);

#endif /* JOIN_LOOKUP_CACHE_INCLUDED */
