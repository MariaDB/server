# Choosing an inner lookup

JLC makes its decision after join buffer selection, index condition
pushdown, ordering and rowid filter setup. This is a local decision for
an existing reader, not another candidate join order.

A ref key may map to several rows, one row, or no rows. A cache hit
replays the same sequence to the ordinary nested-loop evaluator. It does
not cache the result of predicates on outer fields. For eq_ref, the
existing last-key check runs first: adjacent equal keys need no JLC
probe.

## Automatic selection

For a direct driving field (possibly after constant key parts), estimate
distinct keys from prefix statistics, including NULL for null-safe
comparisons when relevant. Reject unique drivers, incompatible collations,
unknown estimates, and insufficient reuse. Discount identical eq_ref
keys. Recognize adjacent integer probes grouped by the final index
reader, constant-prefix ref, sorted range, clustered primary scan or
first-table filesort. A sort after the join does not group input probes.

Capacity includes alignment, row and key headers, hash buckets, full
blocks and short tails. Estimate savings from avoided index seeks and
steps, minus hash probes, insertion, projected row copies and setup. A
candidate needs a fitting working set, at least 20% estimated reuse and
positive net savings. Prefer explicit hints and then larger savings,
rechecking previously selected tables as their shares decrease. For
stores in earlier query blocks, preserve the chosen bucket count and
recheck capacity at the smaller share. Reject a new store if an earlier
automatic working set would no longer fit. A hint may waive its own
working-set check but cannot displace another store's live blocks.
This is admission in planning order, not a global search over blocks.
The optimizer does not extrapolate arbitrary multi-hop cardinalities.

## Safety

An explicit JOIN_LOOKUP_CACHE(table) may bypass economic checks, but
not safety checks. NO_JOIN_LOOKUP_CACHE(table) vetoes selection. The
first nonconstant table, buffered joins (including BKA and BKAH), inner
sides of outer joins, semi-join blocks, EXISTS and its descendants,
pushed conditions, handler-position consumers, virtual columns, BLOB
rows, unstable access, DML and locking or unsupported isolation modes
remain on their normal paths. A handler declaring HA_CACHE_TBL_NOCACHE,
such as FederatedX, is excluded even with a hint. This is a veto, not a
general guarantee of remote consistency. A static rowid filter may
coexist with JLC. Optimizer context records the effective isolation
level, including a one-shot transaction setting, and the byte limit.

An index condition can depend on more than the lookup tuple. Even if
the first lookup succeeded, caching that filtered sequence under the
key alone could give the wrong answer for a later outer row. Likewise,
replaying a row buffer does not restore a handler's physical position.
For these reasons a hint never overrides these exclusions.
