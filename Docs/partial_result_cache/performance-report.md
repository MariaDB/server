# Local Release measurements

Local engineering measurements on macOS arm64, not official benchmark
results. Compare each version with itself first. The older full-record
implementation used 13.1.0 (be34d2c5283); the projected implementation
used 13.1.2 plus the changes on top of 5888739fde9. The cross-version
comparison is not a single-change experiment. The timing tables predate
the follow-up changes to shared quotas and variable-length spans. They
are not measurements of the final revision. The short-value experiment
below was measured separately on the final implementation.

## Repeated keys

One warm-up and nine measured rounds, alternating order across versions
and modes. The query cache and join buffering were off, no cache hints.
For each case only the join_lookup_cache switch changed between modes.
The SQL and result were identical across all four variants. Timings are
median milliseconds from server timestamps, including local round trips.
Bytes are allocated cache blocks reported by a separate ANALYZE, not RSS.

| Case | Old off | Old on | New off | New on | Old / new bytes |
|---|---:|---:|---:|---:|---:|
| Wide, 128 KiB | 40.175 | 23.640 | 40.692 | 4.181 | 90112 / 16384 |
| Wide, 256 KiB | 40.329 | 6.668 | 40.452 | 4.165 | 180224 / 16384 |
| Item, customer, purchases | 184.521 | 22.894 | 187.030 | 23.049 | 24576 / 24576 |
| Five tables | 335.012 | 157.366 | 334.900 | 159.043 | 32768 / 32768 |
| Interleaved eq_ref | 11.347 | 3.799 | 11.214 | 3.874 | 8192 / 8192 |
| Unique driver | 4.238 | 4.225 | 4.226 | 4.242 | 0 / 0 |
| Ordered driver | 3.254 | 3.247 | 3.281 | 3.270 | 0 / 0 |
| Two lookups, 2 KiB | 1082.610 | 581.879 | 1085.939 | 581.069 | 2048 / 2048 |

The wide case uses the shape of main.join_lookup_cache_projection with
40,000 driver rows and 32 interleaved keys. Two MyISAM dimensions each
have nine unused BINARY(250) columns. With a 128 KiB limit, full images
fit for one dimension only. Projection allows both caches, each with
39,968 hits and 32 misses. Even at 256 KiB the full images cost extra
copies. Do not expect that improvement when all columns are read.

The InnoDB purchase chain has 40,000 buyers' tickets, 32 recurring
customers, 1,000 customer rows and 16 purchases per customer. The
five-table extension prices each item and looks up the buyer again.
Three nodes hit, not all four. Narrow cases do not demonstrate a speedup
over the old cache. The unique and ordered controls select no cache.

## Storage regression checks

In main.join_lookup_cache_varlen, 32 interleaved keys carry short
VARBINARY(4096) values. With an 8 KiB budget, the fixed-width estimate
rejected the cache. Using column statistics and actual value lengths
produced 992 hits and 32 misses for 1,024 probes. Both modes returned
19,680. This is evidence of reuse, not a timing measurement.

For a separate timing run on the final Release build, use the first
MyISAM case of main.join_lookup_cache_varlen with seq_1_to_40000 in
the driver instead of seq_1_to_1024. Keep the data, persistent column
statistics and 8192-byte limit fixed. Set query_cache_type=OFF and
join_cache_level=0. Alternate only the switch, with no cache hint.
One warm-up and nine timed executions per mode returned 768750 in
every run. Median server timestamp deltas were 29.170 ms off and
2.972 ms on. A separate ANALYZE showed 39968 hits, 32 misses and
8192 block bytes. This synthetic workload favors reuse of short values;
it does not measure the incremental gain over another cache backend.

An asymmetric UNION in main.join_lookup_cache_budget uses 32 and eight
keys. At 2 KiB the earlier policy admitted both stores, froze one and
recorded 729 hits. Preserving the first working set admits one store
and records 480 hits without freezing. At 4 KiB both fit, with 984 hits.
Protecting an earlier plan does not always maximize total hits.

## SF1

All 22 TPC-H queries and 99 local MariaDB TPC-DS variants returned the
same rows in the same order with JLC off and on, including a rerun after
the quota and variable-length changes. There were no selected
TPC-H lookups. TPC-DS selected 17 nodes across ten queries, of which
16 nodes had hits. In separate ANALYZE runs these nodes recorded
1,321,140 hits and 13,015 misses in total. No stores froze. Q72 had
no hits and bypassed after 200 misses. Cardinality estimates
alone do not describe clustered input, and hit counts are not speedups.
Q40 selected no cache at either 128 KiB or 128 MiB on this dataset.

Separate client-side timings (milliseconds, one warm-up, median of
seven alternating runs, query cache off, default join buffering):

| Query | Off | On | Hits / misses |
|---|---:|---:|---:|
| Q34 | 459.166 | 393.005 | 238004 / 1823 |
| Q72 | 742.839 | 745.774 | 0 / 200 |
| Q76 | 175.534 | 158.736 | 55058 / 1823 |

Q72 is an example of an unproductive selection. The native eq_ref
cache already serves adjacent probes. JLC released its blocks after
200 misses. This is a runtime fallback, not a planning improvement. The difference in elapsed time is too small to interpret.

## Reproduce the wide case

Run in an empty schema with the sequence engine enabled. Alternate
off and on without rebuilding statistics. Collect ANALYZE FORMAT=JSON
separately from timing the SELECT. Repeat with 262144 bytes.

```sql
CREATE TABLE driver(id INT PRIMARY KEY, k INT NOT NULL, KEY(k)) ENGINE=MyISAM;
INSERT INTO driver SELECT seq,seq%32 FROM seq_1_to_40000;
CREATE TABLE a1(k INT PRIMARY KEY, v INT,
  p1 BINARY(250),p2 BINARY(250),p3 BINARY(250),
  p4 BINARY(250),p5 BINARY(250),p6 BINARY(250),
  p7 BINARY(250),p8 BINARY(250),p9 BINARY(250)) ENGINE=MyISAM;
INSERT INTO a1 SELECT seq-1,seq,'a','b','c','d','e','f','g','h','i'
  FROM seq_1_to_100;
CREATE TABLE a2 LIKE a1;
INSERT INTO a2 SELECT * FROM a1;
ANALYZE TABLE driver,a1,a2 PERSISTENT FOR ALL;
SET join_cache_level=0,query_cache_type=OFF,max_join_lookup_cache_size=131072;
SET optimizer_switch='join_lookup_cache=off,mrr=off';
SELECT SUM(a1.v+a2.v+d.id) FROM driver d IGNORE INDEX(k)
  STRAIGHT_JOIN a1 ON a1.k=d.k STRAIGHT_JOIN a2 ON a2.k=d.k;
SET optimizer_switch='join_lookup_cache=on';
SELECT SUM(a1.v+a2.v+d.id) FROM driver d IGNORE INDEX(k)
  STRAIGHT_JOIN a1 ON a1.k=d.k STRAIGHT_JOIN a2 ON a2.k=d.k;
```
