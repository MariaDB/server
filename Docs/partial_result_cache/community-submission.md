# Interface and implementation choices

Join Lookup Cache is the name used for nested-loop lookup reuse. The
early development names partial_result_cache, rds_* and PRC_JOIN are
not aliases. No existing subquery_cache setting, hint or stored table
format changes.

* optimizer_switch=join_lookup_cache enables automatic selection. It
  defaults to off. Keeping policy separate from the budget allows an
  isolated hint experiment and comparing plans at a fixed memory limit.
* max_join_lookup_cache_size limits live storage, not each table. Its
  default is 131072 bytes. Zero forbids even an explicit request.
* JOIN_LOOKUP_CACHE and NO_JOIN_LOOKUP_CACHE address tables. A request
  can override cost, not an unsafe reader or a zero budget.
* Join_lookup_cache_usage counts cache instances created for execution,
  not EXPLAIN, probes or memory blocks. Hit, miss, rows cached, rows
  replayed, full and bypass have separate session and global counters.

## Why not a generic hash or MEMORY table?

The executor needs atomic publication of each complete sequence, including
empty results, and replay in handler order. The bucket array and row
blocks must share a hard byte limit. A growing mysys HASH would need an
allocator and capacity policy covering its array as well as the payload.
A MEMORY index alone does not guarantee insertion order for equal keys.
A MEMORY implementation would also need a sequence representation, a
budget for index and data blocks together, and a path that never spills.
These are design constraints, not a comparison of lookup speed.

The block implementation projects record spans, packs ordinary selected
VARCHAR values in eligible layouts and publishes only complete sequences.
It does not reclaim live cursors, evict individual keys or share an
allocation pool with Rowid Filter. A future MEMORY implementation would
need to preserve the same ordering, publication and accounting rules.
