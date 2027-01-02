# Storage and execution

The implementation is in sql/join_lookup_cache.cc. JOIN_TAB owns an
execution object on the statement MEM_ROOT; cleanup releases its blocks
and clears the pointer. EXPLAIN attaches counters owned by the plan.
Ordinary EXPLAIN does not count as executing a cache.

## Row images

For eligible records of at least 64 bytes, form up to eight contiguous
byte spans from TABLE::read_set plus the full null map. The latter also
holds partial BIT bytes. Use pack_length_in_rec() for the field portion.
Store ordinary VARCHAR and VARBINARY values with their one- or two-byte
length prefix and actual bytes. A NULL value needs only its null bit;
an empty string still has a prefix. Restore the null map before decoding
any variable spans. Plan with the rounded-up mean byte length from
column statistics when available, otherwise use the declared width.
Never use the estimate to allocate a row. Old trailing maps, records
under 64 bytes and overly fragmented layouts use a full record.
Unless all fields were requested, snapshot the read set
even for a full copy: an engine can skip unrequested fields. A widened
read set disables reuse before a new probe.
The same layout describes the estimate, copying and replay. An inaccurate
mean may cause a freeze, not a truncated image.

## Memory

The data budget covers allocated blocks, including bucket pointers, keys,
rows, links, headers, alignment and unused tails. It is not an RSS cap:
statement plan objects and read-set descriptors use the statement arena.
Blocks are also charged to the thread for max_session_mem_used. A query
killed by that limit must not keep growing the cache.
Each selected store in a JOIN has a planned equal share; a shared THD
ledger bounds concurrent storage across nested blocks. Divide the limit
by the peak number of simultaneous stores since the ledger was empty,
rounding down to allocation alignment. This prevents later UNION arms
from expanding as earlier arms finish. Bypass releases its blocks and
removes the store from the live count. The last release resets the peak.

Before admitting a new query block, check every active store against the
smaller limit. Check allocated bytes, room for the existing bucket array
and a key, and (for automatic choices) capacity for the original estimate.
Keep the existing store if admitting another would invalidate it. Do not
move a cursor or revoke a published batch. The limit is a ceiling, not
a reservation for every possible future query block. Trace shows the
share at selection time; ANALYZE reports actual block bytes per node.

A miss checkpoints the allocator. A nonunique sequence stays private
until EOF. An empty result or unique match is complete immediately.
On interruption the next lookup discards the private sequence. When
space runs out after publication, discard the incomplete key and freeze
insertion; completed batches remain readable. Empty-store exhaustion,
allocation failure and handler errors disable reuse. No LRU or disk
spill is involved.

A frozen cache checks each 200-miss window independently. A growing
cache checks cumulative reuse every 200 misses. Cost-selected caches
allow up to one estimated distinct set (capped at 4096 misses) before
the first applicable check. A zero-hit eq_ref cache already seeing at
least 64 outer scans per miss does not extend warm-up: most scans are
not reaching this reader. Explicit hints retain the 200-miss check.
A ratio below 20% releases storage and stops cache operations.

## Diagnostics

EXPLAIN shows selected lookups. Optimizer trace reports reasons, candidate
budgets, row_bytes, distinct estimates, capacity and the components of net
savings. ANALYZE FORMAT=JSON adds per-node hits, misses, rows cached and
replayed, full, bypass and current block bytes. These bytes are not a peak.
Session and global Join_lookup_cache_usage count execution caches created
even when no outer row reaches a lookup. The remaining counters are hit,
miss, rows_cached, rows_replayed, full and bypass.
