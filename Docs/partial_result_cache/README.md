# Join Lookup Cache (MDEV-40133)

A statement can look up the same inner key many times. For example, an
item may be purchased repeatedly by a small number of customers. Looking
up each customer and all of that customer's other purchases can involve
many repeated reads. The Join Lookup Cache (JLC) memoizes the complete
inner row sequence for a ref or eq_ref key within the execution.

```sql
SET optimizer_switch='join_lookup_cache=on';
SET max_join_lookup_cache_size=131072;
ANALYZE FORMAT=JSON
SELECT SUM(p.amount)
FROM buyers b STRAIGHT_JOIN purchases p ON p.customer=b.customer;
SHOW SESSION STATUS LIKE 'Join_lookup_cache%';
```

The switch defaults to off. The default shared storage limit is 128 KiB.
Zero disables even explicit JOIN_LOOKUP_CACHE hints. The cache is
independent of subquery_cache and does not change join order or replace
join buffering. It cannot be shared between statements or sessions.

- [Selection and exclusions](high-level-design.md)
- [Storage, accounting and lifetime](low-level-design.md)
- [Tests](test-report.md) and [performance](performance-report.md)
- [Local benchmark](benchmarks/README.md)
- [Compatibility](community-submission.md) and [branch history](commit-series.md)
