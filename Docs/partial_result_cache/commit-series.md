# Integration base

This revision builds on MariaDB/server branch bb-13.1-MDEV-40133-ptrc,
including the following updates to the initial implementation:

- 9bd48b4ce3f links the implementation into the embedded server.
- 5888739fde9 selects the cache after index condition pushdown and adds a
  regression for a predicate depending on a non-key outer value.
- 2b5190666fe updates expected results for that implementation. The new
  expectations use JLC names and omit trace output when disabled.

Both build lists use join_lookup_cache.cc. The ICP regression is part of
main.join_lookup_cache_safety. The earlier partial_result_cache files are
replaced, not built in parallel. The optimizer context records the switch
and memory limit so that replay uses the same selection inputs.

## Review order

1. Reader integration, selection, diagnostics and the ref, eq_ref and
   safety regressions. The public names and corresponding result changes
   move together so the server and embedded build use the same interface.
2. Context capture and replay of the effective isolation and budget.
3. Execution, fallback, status, projection and error-path tests.
4. Cross-block admission, share accounting and asymmetric UNION tests.
5. Actual-length storage for selected variable columns and revised tests
   that use full-length payloads to reach the same block boundaries.
6. Repeated-key workload and measurement script.
7. Design notes, compatibility, validation and measurement limits.
