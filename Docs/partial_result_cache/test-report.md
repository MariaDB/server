# Join Lookup Cache verification

Local macOS arm64 builds based on MariaDB/server 2b5190666fe. Counts
below include repeats and overlap with suite runs. They are not counts
of distinct test cases. No Windows or 32-bit execution was performed.

## Focused gates

- Release: 30 tests twice, 60 passes. Includes optimizer context replay,
  defaults, help text, trace, sys_vars and sysschema integration.
- Embedded Release: 10 tests twice, 20 passes. Standalone optimizer
  trace assertions are not part of this gate.
- Prepared protocol: 40 Release passes, 42 sanitizer passes. Cursor
  protocol: 20 Release passes. The optimizer context script requires
  the regular protocol and skipped twice in each prepared run and once
  in the cursor run. For single-execution status
  checks, mysqltest's implicit second SELECT is disabled, not the
  prepared protocol. The status test explicitly executes the same
  prepared handle twice and checks that both start cold.
- Debug with ASan and UBSan: 28 tests twice, 56 passes. Includes
  allocation and handler fault injection. UBSan had an existing
  pointer-overflow suppression for my_stack.c, not JLC code.
- On both standalone builds, 195 regular and 285 wide-row differential
  comparisons per build passed on MyISAM, Aria and InnoDB. The wide
  matrix extends the regular query shapes. Compare ordered rows where
  order is specified and multisets otherwise. Modes include automatic,
  forced, zero and small or unaligned limits.

## Reproduction

Run from the build's mysql-test directory. Include the debug-only test
in a Debug build. Use a different vardir for concurrent runners.

```sh
./mtr --parallel=3 --repeat=2 --do-test=join_lookup_cache --suite=main,sys_vars
./mtr --embedded-server main.join_lookup_cache_join main.join_lookup_cache_safety
./mtr --force --suite=main,innodb,sys_vars,sysschema
```

| main.join_lookup_cache_ suffix | Assertions |
|---|---|
| join, eq_ref, strings | Reader semantics, NULL and negative results, consecutive reuse, cyclic keys |
| safety, subqueries | ICP, two DuplicateWeedout regressions, EXISTS transformations, Rowid Filter and exclusions |
| projection | Multi-cache wide records, BIT, NULL, disjoint spans, later join keys, prepared execution |
| varlen | Short values, stale averages, prefix sizes, long values and NULLs |
| budget, late, capacity, split | Asymmetric working sets, aligned shares, complete batches and block boundaries |
| order, clustered | Ordered probes, filesort, clustered scan and shuffled controls |
| status, trace | Creation vs probes, session/global totals, selected and rejected plans |
| freeze, debug | Full and partial batches, window reset, injected errors and cleanup |
| memory, context, isolation | Session memory limit, optimizer replay, isolation and two-connection locking reads |

The federated.join_lookup_cache case checks both the old and X engines:
a positive hint cannot override the handler's cache veto.

## Suite results

The final combined Release run on case-sensitive APFS completed all
3,099 scheduled entries: 2,715 passed, 376 skipped and eight disabled.
No test failed. Passes by suite: main 1,333, innodb 549, sys_vars 742
and sysschema 91. The federated suite separately passed 45 tests with
three skips. The skipped scenarios passed on targeted runs with the
debug build and the big-test option.

An extra sanitizer run covered the 12 tests whose results changed in
2b5190666fe. The log contains 21 passes and two failures; the second
main.opt_trace_security result was missing. Both isolated repeats of
that test passed. In this extra gate main.opt_trace failed twice on the
partition EXPLAIN at line 1369. Both runs on an unmodified 2b5190666fe
build produced the same UBSan diagnostic at opt_range.cc:10354. This is
an outstanding baseline failure, not counted as a sanitizer pass.

## Earlier runs

Release main and innodb: 1,873 passed, 346 skipped, five disabled,
two failed. sys_vars and sysschema: 831 passed, 32 skipped, two failed.
Three failures (sp-security, path_basic and secure_file_priv_basic)
also occurred on the unmodified development branch. start_slave_until
passed on isolated retry; its initial failure remains unexplained.
All four passed twice on a case-sensitive APFS test volume using the
physical temporary directory path. No test expectations were changed
to accommodate the host filesystem.

See [performance measurements](performance-report.md) for SF1 query
comparisons and examples where the cache was not useful.
