# Join Lookup Cache workload

Use a Release server with lineitem and partsupp loaded and indexed by part
key. This derived self-join is not a standard benchmark query. Keep the
data, statistics and server settings fixed. The harness disables the SQL
query cache and join buffering for both modes. Only join_lookup_cache
changes. No positive cache hint is used; verify actual selection in the plan.

```bash
Docs/partial_result_cache/benchmarks/run_ptrc_benchmark.sh \
  --mysql build_release/client/mariadb --socket /tmp/jlc.sock \
  --database tpch_sf1 --runs 9 --warmup 1
```

The query is in `sql/nlj_case4.sql`. Specify `--user` to override the
client user. Use a new directory for `--out` or omit it to create a
temporary directory. Each mode has an EXPLAIN FORMAT=JSON plan
and a separate ANALYZE FORMAT=JSON run with session counters. Each measured
round uses a new connection, records a server timestamp before and after
the statement, and compares its output byte-for-byte with the first run.
Times include the local client round trip. A result difference stops the
run. The script does not change global settings or flush global counters.
