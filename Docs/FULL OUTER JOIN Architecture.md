# FULL OUTER JOIN in MariaDB Server {#full-outer-join-in-mariadb-server}

[FULL OUTER JOIN in MariaDB Server](#full-outer-join-in-mariadb-server)

[Introduction \- do not skip this](#introduction---do-not-skip-this)

[Notes on terminology](#notes-on-terminology)

[Where the code lives](#where-the-code-lives)

[1\.  Why FULL JOIN is hard in MariaDB](#1.-why-full-join-is-hard-in-mariadb)

[1.1  How the nested loop runs a join](#1.1-how-the-nested-loop-runs-a-join)

[1.2  FULL JOIN symmetry breaks current machinery](#1.2-full-join-symmetry-breaks-current-machinery)

[2\.  Two strategies](#2.-two-strategies)

[3\.  What changes at each point in the pipeline](#3.-what-changes-at-each-point-in-the-pipeline)

[4\.  Parser](#4.-parser)

[4.1  JOIN\_TYPE\_\* flags](#4.1-join_type_*-flags)

[4.2  Name resolution](#4.2-name-resolution)

[4.3  The COALESCE for a NATURAL or USING FULL JOIN](#4.3-the-coalesce-for-a-natural-or-using-full-join)

[4.4  Derived tables and views](#4.4-derived-tables-and-views)

[5\.  Join simplification](#5.-join-simplification)

[5.1  What simplify\_joins does](#5.1-what-simplify_joins-does)

[5.2  The optimizer\_switch flags](#5.2-the-optimizer_switch-flags)

[5.3  Decisions and bookkeeping](#5.3-decisions-and-bookkeeping)

[5.4  The test combinations](#5.4-the-test-combinations)

[6\.  How a FULL JOIN changes join simplification](#6.-how-a-full-join-changes-join-simplification)

[6.1  Null rejection and where it applies](#6.1-null-rejection-and-where-it-applies)

[6.2  How simplify\_joins reaches the two tables](#6.2-how-simplify_joins-reaches-the-two-tables)

[6.3  A FULL JOIN nest's own condition](#6.3-a-full-join-nest's-own-condition)

[6.4  Where the collected condition goes](#6.4-where-the-collected-condition-goes)

[6.5  Sargable conditions](#6.5-sargable-conditions)

[7\.  Nest flattening](#7.-nest-flattening)

[8\.  The execution model](#8.-the-execution-model)

[8.1  The two passes](#8.1-the-two-passes)

[8.2  The descriptor and the duplicate rowid filter](#8.2-the-descriptor-and-the-duplicate-rowid-filter)

[8.3  When the second pass executes](#8.3-when-the-second-pass-executes)

[8.4  Conditions in the second pass](#8.4-conditions-in-the-second-pass)

[8.5  Recording every match](#8.5-recording-every-match)

[8.6  Left side predicates become inner side predicates](#8.6-left-side-predicates-become-inner-side-predicates)

[8.7  Chained FULL JOINs](#8.7-chained-full-joins)

[8.8  Sorting for ORDER BY](#8.8-sorting-for-order-by)

[9\.  Join order](#9.-join-order)

[9.1  Contiguity](#9.1-contiguity)

[9.2  Groups](#9.2-groups)

[9.3  Optimizer hints](#9.3-optimizer-hints)

[10\.  JOIN\_TAB runs](#10.-join_tab-runs)

[10.1  bush\_children and semi-join invariants](#10.1-bush_children-and-semi-join-invariants)

[10.2  Naming the kind](#10.2-naming-the-kind)

[10.3  Walking nested runs](#10.3-walking-nested-runs)

[10.4  Two nested FULL JOIN runs](#10.4-two-nested-full-join-runs)

[10.5  Three levels in one subquery](#10.5-three-levels-in-one-subquery)

[11\.  Materializing a FULL JOIN nest](#11.-materializing-a-full-join-nest)

[11.1  The problem an enclosing condition poses](#11.1-the-problem-an-enclosing-condition-poses)

[11.2  Recording the runs](#11.2-recording-the-runs)

[11.3  Carving the JOIN\_TAB array](#11.3-carving-the-join_tab-array)

[11.4  Building and filling the temporary table for a FULL JOIN nest](#11.4-building-and-filling-the-temporary-table-for-a-full-join-nest)

[11.5  Reading the row back](#11.5-reading-the-row-back)

[11.6  The isolation rules](#11.6-the-isolation-rules)

[11.7  Conditions at the boundary](#11.7-conditions-at-the-boundary)

[11.8  EXPLAIN](#11.8-explain)

[12\.  Edges and limits](#12.-edges-and-limits)

[13\.  Future optimization opportunities](#13.-future-optimization-opportunities)

## Introduction \- do not skip this {#introduction---do-not-skip-this}

This document describes how MariaDB implements FULL JOIN and what the implementation changes at each stage of query processing.  It names functions, structures and flags where that helps a reader find the code on the `full-outer-join-pre` branch.

The design follows from one property of the executor.  A nested loop reads the inner side of a join once for each outer row to find that row's matches, yet nothing produces the inner rows that no outer row matched (section 1).  Join simplification rewrites a FULL JOIN into a LEFT, RIGHT or INNER JOIN when it can (sections 2, 5 and 6).  Otherwise the executor runs the FULL JOIN as a LEFT JOIN and then scans the right side a second time for the rows that matched nothing (section 8).  The second scan is correct only if the first one recorded every match and no other optimization eliminated the FULL JOIN's tables, made them const tables, or separated them in the join order.  Sections 7, 8 and 9 describe the restrictions that guarantee this, and section 13 lists the ones that may be wider than correctness requires.  When the left or the right table of a FULL JOIN is a nest of several tables, the executor has no single base table to scan a second time or to null complement, so it computes the nest into a temporary table first (section 11).  That in turn requires JOIN\_TAB runs that can nest (section 10).  The rewrite and the two passes both reuse the LEFT JOIN machinery, so many sections first summarize the part of it they build on.

## Notes on terminology {#notes-on-terminology}

A join combines two tables, its *left table* and its *right table*.  Either one can be a base table or a nest of tables, i.e., a nested join.  This document says *table* for either one, and *base table* or *nest* where the difference matters.  A *FULL JOIN nest* is a nest that is the left or the right table of a FULL JOIN.

When the WHERE clause, or the ON expression of an enclosing LEFT JOIN, rejects NULLs in one table of a FULL JOIN, the FULL JOIN returns the rows of a LEFT or a RIGHT JOIN.  When it rejects NULLs in both tables, the FULL JOIN returns the rows of an INNER JOIN.  Join simplification rewrites the FULL JOIN to that join type (sections 2 and 6.1), except in one case of section 6.4.  Everywhere else in this document, *FULL JOIN* means a join that is still a FULL JOIN after join simplification.

A *null complemented row* is a row of a join's result in which a row of one table has no match in the other table, so every column of the other table is NULL.  For `t1` holding 1 and 2 and `t2` holding 1 and 3, `t1 FULL JOIN t2 ON t1.a = t2.a` has the null complemented rows `(2, NULL)` and `(NULL, 3)`.  The NULLs come from the join, and neither table needs to store a NULL.  To *null complement* a table is to produce such a row with that table's columns NULL.

The *left side* and the *right side* of a FULL JOIN are its left and right tables after join simplification.  They are in written order unless `keep_full_join` swapped them so that the right side is a base table (section 5.3).  The unmatched rows from the right side are scanned in the null complement pass.  The JOIN\_TAB that reads the right side is the *rescan tab*.

A *span* is a stretch of consecutive positions in a join order.  A *run* is a span of the chosen join order whose tables get a JOIN\_TAB array of their own, and one entry of the enclosing array, the *placeholder*, takes the place of all of them.  A materialized semi-join gets a run, and so does a FULL JOIN nest of two or more tables (sections 10 and 11).  The code also calls a run a *bush*, after the `bush_children` and `bush_root_tab` members that link a placeholder with its run.

The *descriptor* of a FULL JOIN is the `Full_join_info` object the optimizer keeps for it (section 8.2).

*Plan* means the join order the optimizer chose together with the access method it chose for each table.

## Where the code lives {#where-the-code-lives}

Most of the FULL JOIN code is in new files.  `sql_select.cc` and other existing files call into them at each stage section 3 lists.

| File | Contents |
| :---- | :---- |
| `sql/sql_yacc.yy` | The FULL JOIN productions, with ON, USING and NATURAL (section 4) |
| `sql/opt_full_join.cc`, `sql/opt_full_join.h` | The FULL JOIN functions the rest of the server calls.  They cover the COALESCE of a NATURAL or USING FULL JOIN (section 4.3), the rewrite decision and the conditions it collects (sections 5 and 6), the duplicate filter and the second pass (sections 8.2 through 8.5), lifting and holding back left side predicates (section 8.6), the contiguity groups (section 9), and recording the runs of FULL JOIN nests and materializing them (section 11) |
| `sql/opt_full_join_info.h` | `Full_join_info`, the descriptor of one FULL JOIN (section 8.2) |
| `sql/opt_join_runs.h`, `sql/opt_join_runs.cc` | `Join_run`, `Join_run_layout` and `Join_run_stack`, which lay out the JOIN\_TAB array in runs (section 11.3), and `Join_tab_walk`, the walk condition attachment uses to respect run boundaries (section 11.6) |
| `sql/sql_select.cc` | The calls into the files above, `classify_outer_join` and `nest_can_be_flattened` (section 5.3), and `compare_fields_by_table_order`, which compares tables in different runs (section 10.3) |
| `sql/sql_select.h` | `Join_tab_range_type`, `JOIN_TAB_RANGE`, `Full_join_mat_info`, the FULL JOIN members of `JOIN_TAB` and `JOIN`, and the inline walks over nested runs (section 10.3) |
| `sql/table.h` | The `JOIN_TYPE_*` flags, `foj_partner`, and the `NESTED_JOIN` members for a FULL JOIN nest's own condition and its materialization |
| `sql/sql_base.cc` | Name resolution and column grants for NATURAL FULL JOIN (section 4.3) |
| `sql/opt_subselect.cc` | Filling a materialized FULL JOIN nest on first access, beside the same step for a materialized semi-join (section 11.4) |

Three kinds of object represent a FULL JOIN, each during a different part of query processing.  Parsing marks the two `TABLE_LIST` entries `JOIN_TYPE_FULL` and links them through `foj_partner`, and the marks stay unless join simplification rewrites the join (section 4.1).  The `Full_join_info` descriptor exists from the end of join simplification and is created again each time the statement is optimized (section 8.2).  A run of kind `JOIN_TAB_RANGE_FULL_JOIN`, with the `Full_join_mat_info` that fills it, exists for each FULL JOIN nest of two or more tables once the join order is chosen (sections 10 and 11).

---

## 1\.  Why FULL JOIN is hard in MariaDB {#1.-why-full-join-is-hard-in-mariadb}

### 1.1  How the nested loop runs a join {#1.1-how-the-nested-loop-runs-a-join}

MariaDB executes a join with a nested loop over its tables in join order.  For each row of the first table the executor reads rows of the second, and so on to the last table.  Each combination of rows that passes the conditions attached to its tables goes to the result.  Every join type the server supports has to run as that loop.

An INNER JOIN runs as that loop directly, and a LEFT JOIN adds one step.  The executor loops over the outer table and, for each of its rows, searches the inner table.  When no inner row satisfies the ON expression for an outer row, the executor emits that outer row once with the inner table's columns set to NULL, that is, it null complements the inner table.  RIGHT JOIN never reaches the executor, because the parser calls `convert_right_join`, which swaps its tables and turns it into a LEFT JOIN.

The loop decides whether to null complement the inner table once for each outer row.  For one outer row, `sub_select` scans the inner table and passes each row it reads to `evaluate_join_record`.  When the scan ends with no match, `sub_select` calls `evaluate_null_complemented_join_record`.  Nothing looks at the inner table's rows on their own, so the executor has no record of which inner rows no outer row matched.

### 1.2  FULL JOIN symmetry breaks current machinery {#1.2-full-join-symmetry-breaks-current-machinery}

A FULL JOIN is symmetric in its tables.  `L FULL JOIN R ON c` produces three groups of rows.

- Every pair from `L × R` that satisfies `c`.  
- Every row of `L` for which no row of `R` satisfies `c`, with `R` null complemented.  
- Every row of `R` for which no row of `L` satisfies `c`, with `L` null complemented.

The first two groups are what a LEFT JOIN of `L` over `R` produces.  The rows of the third group come from inner rows that no outer row matched, and the nested loop emits an inner row only together with an outer row that matched it (section 1.1).

Join simplification rewrites a FULL JOIN to a LEFT, RIGHT or INNER JOIN when it can (section 2).  Otherwise the executor runs it as a LEFT JOIN followed by a second pass that produces the third group.

---

## 2\.  Two strategies {#2.-two-strategies}

**Strategy one, rewrite the FULL JOIN.**  If the WHERE clause rejects NULLs in one table, it removes every row in which that table is null complemented.  One of the two unmatched groups of section 1.2 then never reaches the result, and the FULL JOIN can become a LEFT or a RIGHT JOIN.  `classify_full_join` makes that decision, and `rewrite_full_to_left` and `rewrite_full_to_right` rewrite the join.  The predicate that allowed the rewrite stays in the WHERE clause, since it still decides which rows reach the result.  `SHOW WARNINGS` after `EXPLAIN EXTENDED` prints the first of these queries as the second.

```sql
SELECT * FROM t1 FULL JOIN t2 ON t1.a = t2.a WHERE t1.a IS NOT NULL;
SELECT * FROM t1 LEFT JOIN t2 ON t1.a = t2.a WHERE t1.a IS NOT NULL;
```

When the WHERE clause rejects NULLs in both tables, join simplification converts the FULL JOIN to an INNER JOIN, as it already converted a LEFT JOIN whose inner table the WHERE clause rejects NULLs for.  That conversion is now in `classify_outer_join` and `mark_join_as_inner` (section 5.3).  The query then gets the same plan and cost as the query written with INNER JOIN.

Join simplification rewrites whenever it can, because a rewritten join needs no second pass and keeps the optimizations a FULL JOIN turns off.  The rewritten query of strategy one, for example, reads `t2` through a join buffer.

**Strategy two, execute the FULL JOIN.**  The executor runs it as a LEFT JOIN of the left side over the right side, and `remember_rowids` records the rowid of each right side row that matched.  When that pass finishes, `run_fj_null_complement_pass` scans the right side again and emits each row whose rowid it did not record, with the left side null complemented.  This document calls that scan the second pass, and the code calls it the null complement pass.

A LEFT JOIN already produces the first two groups of section 1.2, so the first pass is the existing LEFT JOIN with the changes of sections 8.5 and 8.6.  Only the third group needs a new pass, and that pass has to tell a right side row that matched from one that did not.  The executor identifies a row across the two passes by its rowid, and the record of matches reuses the temporary table in which semi-join weedout keeps rowids (section 8.2).

---

## 3\.  What changes at each point in the pipeline {#3.-what-changes-at-each-point-in-the-pipeline}

The table lists what the FULL JOIN work adds at each stage of query processing.

| Stage | What it gained | Section |
| :---- | :---- | :---- |
| Parser | The FULL JOIN productions with ON, USING and NATURAL, each with an optional OUTER; the `JOIN_TYPE_FULL` mark on both tables; `foj_partner`, which points each table at the other; `LEX::full_join_count`, which lets the optimizer skip the FULL JOIN work when no FULL JOIN is left | 4.1 |
| Name resolution | A FULL JOIN nest's first and last table found as for a LEFT JOIN, although its right table carries `JOIN_TYPE_RIGHT`; the COALESCE substitution for NATURAL or USING FULL JOIN common columns; column grants checked through that substitution | 4.2, 4.3 |
| Join simplification | The rewrite decision; the restrictions on null rejection; collection of a FULL JOIN nest's own join condition; refusal to flatten a nest that contains a FULL JOIN; four new optimizer switches | 5, 6, 7 |
| Table elimination | Elimination never removes a FULL JOIN table; descent into an unflattened nest | 7 |
| Statistics and const detection | Four const folding sites skip a FULL JOIN table; an impossible ON expression does not empty the join | 6.5, 12 |
| Join order search | All FULL JOIN tables of the query occupy one span of the join order, and so does each FULL JOIN nest; no ref access into the left side keyed on a table outside it | 9, 8.6 |
| Plan to JOIN\_TAB conversion | A FULL JOIN nest gets a run of JOIN\_TABs of its own, which may contain further runs; one layout orders the runs of FULL JOIN nests and of materialized semi-joins together | 10, 11.2, 11.3 |
| Condition attachment | Left side WHERE predicates, and the conditions attachment derives for a left side table, lifted and deferred; an equality over the left side kept under a ref access; a materialized nest's own condition and its WHERE predicates attached at the nest's placeholder | 8.6, 11.7 |
| ORDER BY | No sort of the first table alone in place of sorting the result | 8.8 |
| Join buffering | No join buffer for a table in or below a FULL JOIN | 12 |
| Execution | The descriptor of each FULL JOIN with its duplicate filter, the null complement pass, the row evaluation path for a null complemented row, and materialization of a FULL JOIN nest | 8, 11.4, 11.5 |
| EXPLAIN | A materialized nest prints as `<derived>`, and the tables of every run report under the select id of the run's query block | 11.8 |

---

## 4\.  Parser {#4.-parser}

The parser adds the two tables of a FULL JOIN to the join list as the LEFT JOIN productions do, marks them with new `JOIN_TYPE_*` flags, and points each at the other through `foj_partner` (section 4.1).  Sections 4.2 to 4.4 cover the steps before optimization that read those marks.

- Name resolution has to tell a FULL JOIN from a converted RIGHT JOIN when it looks for a nest's first and last table, because both mark a table `JOIN_TYPE_RIGHT` (section 4.2).  
- A FULL JOIN with USING or NATURAL needs a COALESCE for each common column, because either table's column can be NULL in a result row (section 4.3).  
- Merging has to keep a derived table or a view that is the left or the right table of a FULL JOIN as a table of its own (section 4.4).

### 4.1  JOIN\_TYPE\_\* flags {#4.1-join_type_*-flags}

All three FULL JOIN productions in `sql_yacc.yy`, for ON, USING and NATURAL, mark both tables and point each at the other.

```
left table    outer_join  |= JOIN_TYPE_FULL | JOIN_TYPE_LEFT
              foj_partner  = right table

right table   outer_join  |= JOIN_TYPE_FULL | JOIN_TYPE_RIGHT
              foj_partner  = left table
```

`JOIN_TYPE_FULL` is a new bit alongside `JOIN_TYPE_LEFT` and `JOIN_TYPE_RIGHT`.  The NATURAL production also sets another new bit, `JOIN_TYPE_NATURAL`, on both tables.  Its only reader is `assert_full_join_on_expr_is_cond`, a debug assertion that the ON expression of a FULL JOIN's right table is a condition, which skips a NATURAL FULL JOIN.

`simplify_joins` reaches a FULL JOIN from both of its tables, `collect_full_joins` from its right table, and `full_join_left_side_allows` and `is_in_full_join_left_side` from a base table of its left side, so both tables carry the marks.  `simplify_joins` reaches the right table first and tries the rewrite there (section 6.2).  When the FULL JOIN stays, it then reaches the left table, recognizes it by `JOIN_TYPE_FULL | JOIN_TYPE_LEFT`, and does not try the rewrite again.  `collect_full_joins` finds each FULL JOIN by its right table, marked `JOIN_TYPE_FULL | JOIN_TYPE_RIGHT`, and takes the left table from that table's `foj_partner`, which is the table the second pass null complements.  `full_join_left_side_allows` and `is_in_full_join_left_side` (section 8.6) start from a base table and walk out through `embedding` until they find a table marked `JOIN_TYPE_FULL | JOIN_TYPE_LEFT`.

The ON production attaches the ON expression to the right table only, as a LEFT JOIN attaches it to its inner table.  For USING and NATURAL, name resolution builds the equality, and `mark_common_columns` attaches it to the right table as well.  `make_join_select` then gives the right table its condition in the shape a LEFT JOIN's inner table gets (section 8.4).  Code that starts from the left table reaches the ON expression through `foj_partner`, as `get_sargable_cond` does (section 6.5).

`LEX::full_join_count` counts the FULL JOINs of the statement, and the FULL JOINs of each view it reads are added to it.  A rewrite to a LEFT or a RIGHT JOIN decrements it.  When it is zero, `compute_full_join_nest_tables` builds no descriptor and the other functions that test it return at once, so the count has to stay above zero while any FULL JOIN survives.

`t1 JOIN t2 FULL JOIN t3 ON t2.a = t3.a` means `(t1 JOIN t2) FULL JOIN t3`.  The parser first builds `t1 JOIN (t2 FULL JOIN t3)`, and `add_cross_joined_table` then puts a new nest holding `t1` and `t2` in the place of `t2`.  It moves the marks and `foj_partner` of `t2` to the nest and points `foj_partner` of `t3` at the nest, so the FULL JOIN's left table is the nest.  To find the table to replace, the function takes the first entry of the join list if it is marked `JOIN_TYPE_RIGHT`, as a converted RIGHT JOIN's table is, and the second entry otherwise.  The right table of a FULL JOIN is the first entry and is marked `JOIN_TYPE_RIGHT` too, so the function also takes the second entry when the first is marked `JOIN_TYPE_FULL`.

### 4.2  Name resolution {#4.2-name-resolution}

`first_leaf_for_name_resolution` and `last_leaf_for_name_resolution` find the first and the last table of a nest in written order.  Name resolution for an ON expression searches the tables from the first table of the join's left operand to the last table of its right operand.  A join list holds its tables in reverse of written order, except that converting a RIGHT JOIN swaps its two tables back into written order and marks the first one `JOIN_TYPE_RIGHT`.  The two functions read that mark to tell which end of the list holds the first table.  The right table of a FULL JOIN is also first in its list and also marked `JOIN_TYPE_RIGHT`, so both functions test `JOIN_TYPE_FULL` too and read a FULL JOIN's list as reversed, as `add_cross_joined_table` does (section 4.1).  Without that test, `last_leaf_for_name_resolution` returns `t1` for the nest in `t3 JOIN (t1 FULL JOIN t2 ON t1.a = t2.a) ON t3.a = t2.a`, and the outer ON expression cannot name `t2`.

### 4.3  The COALESCE for a NATURAL or USING FULL JOIN {#4.3-the-coalesce-for-a-natural-or-using-full-join}

A NATURAL JOIN or a join with USING produces one output column for each column name it joins on, and in a FULL JOIN neither table's column can supply that output column alone.  Take these two tables.

```
t1 (a, b)    (1, 10), (2, 20)
t2 (a, c)    (2, 200), (3, 300)
```

`SELECT * FROM t1 NATURAL FULL JOIN t2` and `SELECT * FROM t1 FULL JOIN t2 USING (a)` both return the columns `a`, `b` and `c`.  Selecting `t1.a` and `t2.a` beside the merged `a` shows that each table's column is NULL in the row the other table produced alone.

```
t1.a   t2.a   a      b      c
1      NULL   1      10     NULL     left only row
2      2      2      20     200      matched row
NULL   3      3      NULL   300      right only row
```

A LEFT JOIN takes the merged column from its left table, and a RIGHT JOIN from its right table.  Here, taking it from `t1` would put NULL in the right only row, and taking it from `t2` would put NULL in the left only row.

The SQL standard defines the merged column as `COALESCE(left, right)`, and `SHOW WARNINGS` after `EXPLAIN EXTENDED` prints it as `coalesce(t1.a,t2.a) AS a`.  `mark_common_columns` pairs each common column with its namesake in the other table by pointing the `is_common` of each at the other.  `store_natural_using_join_columns` then calls `coalesce_natural_full_join`, which builds an `Item_func_coalesce` for each pair and records it as `natural_full_join_field` on the left table's `Natural_join_column`.  The join's `join_columns`, where name resolution finds the merged column, holds the left table's `Natural_join_column` for each common column and not the right table's.

```
after mark_common_columns            after store_natural_using_join_columns

t1.a   is_common ──► t2.a            join_columns of the join
t1.b   is_common = NULL                t1.a   natural_full_join_field = COALESCE(t1.a, t2.a)
t2.a   is_common ──► t1.a              t1.b
t2.c   is_common = NULL                t2.c
```

`is_common` was a boolean before FULL JOIN support.  `store_natural_using_join_columns` walks the left table's columns and reaches the partner of each common column through `is_common`, so the two columns of a pair have the same name whatever the column order of the right table.

`SELECT b FROM t1 NATURAL FULL JOIN t2 WHERE a = 3` returns the right only row, with `b` NULL, although `t1.a` is 3 in no row.  `find_field_in_natural_join` returns the `COALESCE` for an unqualified reference to a common column, so the reference gets the merged value in the SELECT list, WHERE, GROUP BY, ORDER BY and an enclosing ON expression.  A HAVING reference reaches the same `COALESCE` through the SELECT list or the GROUP BY list.

A NATURAL or USING join whose operand is a NATURAL or USING FULL JOIN builds on that join's `COALESCE`.  A third table `t3 (a, d)` has the rows `(3, 3000)` and `(4, 4000)`, and `SELECT * FROM (t1 NATURAL FULL JOIN t2) NATURAL FULL JOIN t3` returns four rows.

```
a      b      c      d
1      10     NULL   NULL
2      20     200    NULL
3      NULL   300    3000
4      NULL   NULL   4000
```

The third row pairs the right only row of the inner join, where `t1.a` is NULL and `t2.a` is 3, with the `t3` row whose `a` is 3.  The equality synthesized for the outer join therefore compares `t3.a` with the inner join's `COALESCE`, and `SHOW WARNINGS` prints it as `on(t3.a = coalesce(t1.a,t2.a))`.  `(t1 NATURAL FULL JOIN t2) FULL JOIN t3 ON t1.a = t3.a` instead gives five rows, with the `t2` row and the `t3` row for 3 in separate rows.  When a column of the equality comes from a NATURAL or USING FULL JOIN, `natural_join_eq_operand` returns that join's `COALESCE` in place of the column, whatever the kind of the outer join.  `coalesce_items` builds the outer FULL JOIN's merged column from the inner `COALESCE` and `t3.a` as one flat `COALESCE`, so the select list has `coalesce(t1.a,t2.a,t3.a)` and not `coalesce(coalesce(t1.a,t2.a),t3.a)`.  It leaves the inner `COALESCE` unchanged and builds a new one, because the equality built earlier refers to the inner one.

A `COALESCE` reads a column of each table it merges, and reading the merged column requires SELECT on every one of those columns.  For a user with SELECT on `t1.a`, `t1.b` and `t2.c` only, `SELECT a FROM t1 NATURAL FULL JOIN t2` fails with `SELECT command denied ... for column 'a' in table 't2'`.  The reference resolves to the join, a nest with no table of its own, so `find_field_in_table_ref` calls `check_coalesce_column_grants`, which walks the `COALESCE` and checks each column it reads through that column's own table reference.  For a view operand that reference is the view, and the user needs SELECT on the view's column.

`SELECT *` gets the same check in `insert_fields`, which adds the `COALESCE` of each common column to the SELECT list already resolved.  Its check of the join's columns as a whole, `check_grant_all_columns`, reads the common column as the left table's column, so for this join it checks `t1.a`, `t1.b` and `t2.c`.  `check_star_coalesce_grants` then checks every column the `COALESCE` reads, and `SELECT * FROM t1 NATURAL FULL JOIN t2` fails for the same user with the same error.  `natural_full_join_grants.test` covers both statements.

The equality the server synthesizes for a NATURAL or USING join reads the join column of both tables, and its grants are checked as before FULL JOIN support.  For the user above, a prepared `SELECT b FROM t1 NATURAL FULL JOIN t2` fails on every `EXECUTE` with `SELECT command denied ... for column 'a' in table 't2'`, as it does in PostgreSQL.  The same statement run directly returns `b`, as a NATURAL LEFT JOIN does in 11.4, and PostgreSQL denies it.

### 4.4  Derived tables and views {#4.4-derived-tables-and-views}

The server materializes a derived table or a view that is the left or the right table of a FULL JOIN, and one JOIN_TAB reads it as it reads a base table.  `TABLE_LIST::init_derived` refuses the merge when `foj_partner` is set.  EXPLAIN shows the difference for `SELECT * FROM (SELECT a FROM t1) dt FULL JOIN t2 ON dt.a = t2.a`.

```
FULL JOIN                           the same query with LEFT JOIN
id   select_type   table            id   select_type   table
1    PRIMARY       <derived2>       1    SIMPLE        t1
1    PRIMARY       t2               1    SIMPLE        t2
2    DERIVED       t1
```

A derived table inside a nest that is the left or the right table of a FULL JOIN is merged.  For a right only row, the second pass null complements the left table with `mark_table_list_as_null_row`, which walks into the tables of a merged derived table too.  Take `t1 (a)` with the rows 1 and 2, `t2 (a)` with 1, 2 and 3, and `t3 (a)` with 1 and 3.  This query returns four rows, the last of them a right only row.

```sql
SELECT dt.a, t2.a, t3.a
FROM (t2 LEFT JOIN (SELECT a FROM t1) dt ON dt.a = t2.a) FULL JOIN t3 ON dt.a = t3.a;
```

```
dt.a   t2.a   t3.a
1      1      1
2      2      NULL
NULL   3      NULL
NULL   NULL   3
```

A base table's join list entry has a table pointer and no nested join, and a nest's entry has a nested join and no table pointer.  The entry of a merged derived table or view has both, its own TABLE and a nested join that holds the tables merged into it.  For the right only row, `mark_table_list_as_null_row` walks the left table's entries in this order.

```
entry             table pointer      nested join
left table        none               yes
├─ dt             dt's own TABLE     yes
│  └─ t1          t1                 none
└─ t2             t2                 none
```

`SHOW WARNINGS` prints the select list as `t1.a AS a,t2.a AS a,t3.a AS a`, so the query reads `dt.a` from the record buffer of `t1`.  `mark_table_list_as_null_row` marks the entry's own table as a null row and then descends into its nested join, so that `t1` is marked too and `dt.a` reads as NULL in the right only row.

`dt`'s entry stays in the join list because `dt` is the inner table of the LEFT JOIN, and `nest_can_be_flattened` refuses to flatten a nest that has an ON expression.  When an inner join joins `dt` instead, as in `((SELECT a FROM t1) dt JOIN t2 ON dt.a = t2.a) FULL JOIN t3 ON dt.a = t3.a`, `dt` has no ON expression, flattening puts `t1` in the place of `dt`, and the walk visits the left table, `t2` and `t1`.

A column reference into a merged derived table that contains a FULL JOIN and is on the inner side of an outer join reads NULL when the table of its own column is a null row.  With the same tables, this query returns `(1, 1, 1)` and `(3, NULL, 3)`.

```sql
SELECT t3.a, dt.a1, dt.a2
FROM t3 LEFT JOIN (SELECT t1.a AS a1, t2.a AS a2
                   FROM t1 FULL JOIN t2 ON t1.a = t2.a) dt
     ON t3.a = COALESCE(dt.a1, dt.a2);
```

`null_ref_table` in `Item_direct_view_ref` names the table whose `null_row` makes the reference evaluate to NULL.  For a derived table on the inner side of an outer join, `set_null_ref_table` takes it from `get_real_join_table`, which returns the first table of the derived table, `t1`, for every column.  When the derived table contains a FULL JOIN, `set_null_ref_table` takes the table of the reference's underlying field instead, `t1` for `dt.a1` and `t2` for `dt.a2`.  In the right only row `(NULL, 3)` of the FULL JOIN, `t1` has `null_row` set and `t2` does not, so `dt.a1` reads NULL and `dt.a2` reads 3.

`save_leaf_tables` records each table's nullability for later executions of a prepared statement, which restore `TABLE::maybe_null` from that record.  It records a base table marked `JOIN_TYPE_FULL` as nullable, because the left table of a FULL JOIN that join simplification kept does not have `maybe_null` set yet when the record is taken.  Take `t1 (a INT NOT NULL)` with the rows 1 and 2 and `t2 (a INT NOT NULL)` with 2 and 3.  When `save_leaf_tables` runs for this statement, `t2` has `maybe_null` set and `t1` does not, and both executions return the right only row `(NULL, 3)`.

```sql
PREPARE s FROM 'SELECT t1.a, t2.a FROM t1 FULL JOIN t2 ON t1.a = t2.a
                WHERE t1.a IS NULL';
```

---

## 5\.  Join simplification {#5.-join-simplification}

`simplify_joins` decides whether a FULL JOIN becomes another join type, and it also records join metadata the rest of the optimizer needs, so the optimizer runs it on every query block.  Four optimizer\_switch flags turn off three of its transformations, each alone or all together (section 5.2).  The flags exist for testing, for debugging, and as workarounds in production.  Every setting of them should return the same rows, but some combinations do not (section 5.4).  These combinations are not treated as bugs, because users are not meant to change the flags unless necessary, and a later change will hide the flags.

### 5.1  What `simplify_joins` does {#5.1-what-simplify_joins-does}

One call to `simplify_joins` does five things.  The first three read the enclosing condition of a join, i.e., the WHERE clause or the ON expression of a nest around the join (section 6).

1. It rewrites a FULL JOIN as a LEFT or a RIGHT JOIN when the enclosing condition rejects NULLs for one of its tables.  
2. It converts an outer join to an inner join when the enclosing condition rejects NULLs for one of its inner tables.  
3. It moves the ON expression of each inner join, including one that item 2 converted, into the enclosing condition.  
4. It flattens join nests by replacing a nest without an ON expression with its children, which lets the optimizer interleave those children with their siblings.  
5. It computes the attributes the rest of the optimizer reads, `NESTED_JOIN::used_tables` and `not_null_tables`, `TABLE_LIST::dep_tables` and `on_expr_dep_tables`, and the semi-join nest list.

Items 1, 2 and 4 are optimizations, and the switches of section 5.2 turn them off.  Items 3 and 5 run under every setting of the switches.  The optimizer evaluates an ON expression only on the inner table of an outer join, so an inner join's ON expression takes effect only after item 3 moves it.

### 5.2  The optimizer\_switch flags {#5.2-the-optimizer_switch-flags}

All four flags are on by default.

| Flag | What turning it off does |
| :---- | :---- |
| `full_join_rewrite` | Keeps every FULL JOIN, so each runs in two passes (section 8) |
| `outer_join_to_inner` | Keeps every outer join, so the inner tables of each follow its outer tables in the join order |
| `flatten_join_nests` | Keeps every nest, so the tables of each stay together in the join order |
| `simplify_joins` | Turns off the three transformations above |

### 5.3  Decisions and bookkeeping {#5.3-decisions-and-bookkeeping}

Three functions make the decisions the flags control.  Each returns its decision, and its caller carries it out.

- `classify_full_join` decides what a FULL JOIN becomes.  It reads only table maps and the flags, and it returns `FULL_JOIN_TO_RIGHT` or `FULL_JOIN_TO_LEFT` for a rewrite and `FULL_JOIN_SURVIVES` for none.  
    
- `classify_outer_join` decides whether an entry is an outer join to convert.  It returns `JOIN_ALREADY_INNER`, `JOIN_TO_INNER` or `JOIN_STAYS_OUTER`.  
    
- `nest_can_be_flattened` decides whether a nest's children can replace it (section 7).

`simplify_joins` does the bookkeeping.  An entry that is an inner join, whether written as one or converted, gets the dependencies of the nearest enclosing nest whose first member is an outer join, loses its outer join marks, and has its ON expression moved into the enclosing condition.  `register_semijoin_nest` puts each semi-join nest on the semi-join nest list under every setting of the flags.

`keep_full_join` does the bookkeeping for a FULL JOIN that `classify_full_join` keeps.  When the left table is a base table and the right table is a nest that contains a FULL JOIN, it swaps the two tables, so that the `FULL | RIGHT` bits mark the base table, which becomes the rescan tab with the duplicate rowid filter.  A FULL JOIN is symmetric in its tables, so the swap returns the same rows.  Otherwise, when the enclosing condition rejects NULLs for the right table, `keep_full_join` clears `not_null_tables`, so that `classify_outer_join` keeps the FULL JOIN an outer join.

### 5.4  The test combinations {#5.4-the-test-combinations}

`full_join.test` runs once for each point of three crossed axes, thirty runs in all.

- The flag axis has five settings, all four flags at their defaults and each flag turned off in turn, `simplify_joins` included.  
- The engine axis covers InnoDB, MyISAM and Aria.  
- The index axis either leaves the tables as written or adds an index that allows duplicates on each column of each base table, skipping a column that already leads an index.

The base run, MyISAM with no added indexes and the default flags, has the result file.  Each of the other 29 runs records its expected output as a diff against that file, in an `.rdiff` file.

The engine and index axes change which access paths `best_access_path` can choose from, and the flag axis changes the rewrites, so a diff should hold only plan lines, the rewritten query that `SHOW WARNINGS` prints after `EXPLAIN EXTENDED`, and row order.

---

## 6\.  How a FULL JOIN changes join simplification {#6.-how-a-full-join-changes-join-simplification}

`simplify_joins` processes one join list and recurses for each nest in it.  A descent receives the enclosing condition, `conds`, and uses it twice.  The tables `conds` rejects NULLs for decide which outer joins in the nest become inner joins, and `simplify_joins` ANDs the ON expression of each inner join in the nest into `conds`, which the descent returns.  At the top level `conds` is the WHERE clause.  A FULL JOIN changes both uses.

The examples use these tables.

```
t1 (a)       1, 2
t2 (a)       1, 2, 3
t3 (a, b)    (1, 1), (3, 3)
```

### 6.1  Null rejection and where it applies {#6.1-null-rejection-and-where-it-applies}

The WHERE clause keeps a row only when its condition is TRUE.  A condition rejects NULLs for a table when the WHERE clause removes every row in which all the columns of that table are NULL.  In `t2 LEFT JOIN t3 ON t2.a = t3.a WHERE t3.b > 0`, `t3.b > 0` is NULL on `(2, NULL, NULL)`, the only row in which the LEFT JOIN null complements `t3`, so the WHERE clause removes it.  The LEFT JOIN then returns the rows of an inner join, and `simplify_joins` converts it, which `SHOW WARNINGS` after `EXPLAIN EXTENDED` prints as `from t2 join t3 where t2.a = t3.a and t3.b > 0`.

`Item::not_null_tables` computes the tables a condition rejects NULLs for from the condition's structure.  For a function it is the union of the arguments' tables, and for IFNULL and COALESCE it is empty.  `IFNULL(t3.b, 0) > 0` is FALSE on `(2, NULL, NULL)`, so the WHERE clause removes that row as well and the query returns the same two rows, but its `not_null_tables` is empty and the LEFT JOIN stays.

Rejecting NULLs for one table of a FULL JOIN removes only the rows in which the join null complements that table.  In `t2 FULL JOIN t3 ON t2.a = t3.a WHERE t3.b > 0` the WHERE clause removes the left only rows, in which the join null complements `t3`, so the join returns the rows of `t3 LEFT JOIN t2`.  `classify_full_join` decides that rewrite (section 2), and `SHOW WARNINGS` prints `from t3 left join t2 on(t2.a = t3.a) where t3.b > 0`.  When the WHERE clause rejects NULLs for both tables, the join becomes an inner join.  When `classify_full_join` keeps the FULL JOIN although the WHERE clause rejects NULLs for `t3` (section 6.4), `keep_full_join` clears `not_null_tables`, so that `classify_outer_join` keeps the FULL JOIN an outer join (section 5.3).

The ON expression of a LEFT JOIN rejects NULLs in the same way for the base tables of its inner table.

```sql
SELECT * FROM t1 LEFT JOIN (t2 LEFT JOIN t3 ON t2.a = t3.a) ON t1.a = t3.b;
```

A nest row in which the inner LEFT JOIN null complements `t3` has `t3.b` NULL and fails `t1.a = t3.b`, so the enclosing LEFT JOIN returns the same rows with the inner LEFT JOIN converted to an inner join.  `simplify_joins` passes the ON expression as `conds` to the descent into the nest, and that descent converts the inner LEFT JOIN.  `SHOW WARNINGS` prints `t1 left join (t2 join t3) on(t3.b = t1.a and t2.a = t3.a)`.

A FULL JOIN returns a row of either table that fails its ON expression, with the other table null complemented.  With the enclosing LEFT JOIN written as a FULL JOIN, the same query returns four rows.

```sql
SELECT t1.a, t2.a, t3.b
FROM t1 FULL JOIN (t2 LEFT JOIN t3 ON t2.a = t3.a) ON t1.a = t3.b;
```

```
t1.a   t2.a   t3.b
1      1      1
2      NULL   NULL
NULL   2      NULL     from the nest row (2, NULL), which fails the ON expression
NULL   3      3
```

The third row needs the nest row `(2, NULL)`, which only the inner LEFT JOIN produces, so the inner LEFT JOIN stays, and `SHOW WARNINGS` prints it unchanged.

`usable_not_null_tables` returns the tables for which a descent may use the null rejection of its `conds`.  It returns the empty set when the condition is a FULL JOIN's ON expression or NULL, and the condition's `not_null_tables` otherwise.  The `fj_operand` parameter passed down through `simplify_joins` and `simplify_nested_join` tells it which case applies.  When the descent's `conds` is a FULL JOIN's ON expression, `fj_operand` is the nest the expression is attached to, and otherwise it is NULL.  The descent also records the nest's own condition on that nest (section 6.3).

A FULL JOIN that `classify_full_join` rewrites to a LEFT or a RIGHT JOIN has an ON expression that rejects NULLs for its inner table.  `simplify_joins` descends into both tables before `classify_full_join` decides (section 6.2), so the descent into the table that becomes the inner table receives a FULL JOIN's ON expression and keeps the outer joins inside that table.  With `WHERE t1.a IS NOT NULL` added, the query above becomes `t1 left join (t2 left join t3 on(t3.a = t2.a)) on(t3.b = t1.a)` with the inner LEFT JOIN kept, while the query written with LEFT JOIN converts it.  Both forms return the same rows.  The inner LEFT JOIN limits the join orders the optimizer may consider, since the inner table of an outer join has to come after its outer tables.

### 6.2  How simplify\_joins reaches the two tables {#6.2-how-simplify_joins-reaches-the-two-tables}

`simplify_joins` reaches a FULL JOIN's right table first (section 4.1), and on that iteration it descends into both tables.  `classify_full_join` then decides whether the FULL JOIN becomes a LEFT or a RIGHT JOIN or stays a FULL JOIN.  Take this query, with a fourth table `t4 (b)`.

```sql
SELECT t1.a
FROM (t1 JOIN t2 ON t1.a = t2.a) FULL JOIN (t3 JOIN t4 ON t3.b = t4.b) ON t1.a = t3.a
WHERE t1.a > 0 OR t3.a > 0;
```

For this query `simplify_joins` makes the descents in this order, with the `conds` each one receives.

```
right table (t3 JOIN t4)
  descent 1                          conds  t1.a = t3.a, the FULL JOIN's ON expression
                                     fj_operand  the right table
  descent 2                          conds  t1.a > 0 OR t3.a > 0, the WHERE clause
rewrite_full_outer_joins
  simplify_full_join_left_operand
    left table (t1 JOIN t2)
      descent                        conds  NULL
                                     fj_left_operand  true
  classify_full_join                 keeps the FULL JOIN
left table                           skipped by the main loop
```

The right table gets two descents, as every nest with an ON expression does.  The first receives the nest's ON expression as `conds`, and the second receives the `conds` of the list the nest is in, here the WHERE clause.  An outer join inside the nest becomes an inner join when either condition rejects NULLs for its inner table.  For a FULL JOIN's right table the first condition is the FULL JOIN's ON expression (section 4.1), for which `usable_not_null_tables` returns the empty set (section 6.1), so the conversions inside the right table come from the second descent.

The NULL `conds` changes both uses of `conds` described at the start of section 6.  `hoist_on_expr_to_conds` makes the first ON expression it moves into a NULL `conds` the whole condition and ANDs later ones to it, so the descent returns the AND of the ON expressions of the inner joins inside the left table, for the query above `t1.a = t2.a`.  This is the left table's own condition (section 6.3), and `rewrite_full_outer_joins` puts it where the outcome of `classify_full_join` requires (section 6.4).  `fj_left_operand` marks each descent whose `conds` becomes the left table's own condition.

For null rejection, `usable_not_null_tables` returns the empty set for a NULL `conds` (section 6.1), so the outer joins inside the left table stay outer joins in that descent.  Whether the WHERE clause converts them later depends on the outcome of `classify_full_join`.  A rewrite to a LEFT JOIN clears `JOIN_TYPE_FULL` from the left table, and the main loop then descends into it with the WHERE clause like any other nest.  In this query `t3.b > 0` makes the FULL JOIN a LEFT JOIN and then converts `t2 LEFT JOIN t3`.

```sql
SELECT * FROM (t2 LEFT JOIN t3 ON t2.a = t3.a) FULL JOIN t1 ON t1.a = t2.a
WHERE t3.b > 0;
-- t2 join t3 left join t1 on(t1.a = t3.a) where t2.a = t3.a and t3.b > 0
```

When the WHERE clause rejects NULLs for both tables, `classify_full_join` chooses the rewrite to a RIGHT JOIN.  The rewrite makes the left table the inner table of a LEFT JOIN and swaps the two tables in the join list, and `classify_outer_join` then converts that LEFT JOIN to an inner join in the same iteration.  The loop moves on to the next entry, so the descent with the NULL `conds` is the last one into the left table, and `t2 LEFT JOIN t3` stays a LEFT JOIN although `t3.b > 0` rejects NULLs for `t3`.

```sql
SELECT * FROM (t2 LEFT JOIN t3 ON t2.a = t3.a) FULL JOIN t1 ON t1.a = t2.a
WHERE t3.b > 0 AND t1.a > 0;
-- t1 join t2 left join t3 on(t3.a = t1.a)
--   where t2.a = t1.a and t3.b > 0 and t1.a > 0
```

The same query written with RIGHT JOIN in place of FULL JOIN gives `t1 join t2 join t3`, because the main loop descends into the nest with the WHERE clause.

When the FULL JOIN stays, the main loop skips its left table (section 4.1).  The branch that skips it adds the base tables of the left table to the enclosing nest's `used_tables`, as the iteration of every other entry does, and to the right table's `dep_tables`, so the right table follows the left table in every join order.  The two passes over a FULL JOIN need that order (section 8.1).  The first pass records which rows of the right table matched while the right table is the inner table of the loop, and the second pass reads that record once the first pass has finished.

An ON expression that names the left table, such as `ON t1.a = t3.a`, gives the right table the same dependency, since `simplify_joins` adds the tables an ON expression names to the `dep_tables` of the entry it is attached to.  A constant ON expression, or one over the right table alone, such as `t2 FULL JOIN t3 ON t3.b > 0`, gets the dependency from the skip branch.  A LEFT JOIN, including a rewritten FULL JOIN, gets it from a rule at the end of each iteration, which makes `prev_table`, the entry after `table` in written order, depend on `table` when every table the ON expression of `prev_table` names belongs to `prev_table`.  The skip branch ends its iteration before that rule, so it adds the dependency itself.

### 6.3  A FULL JOIN nest's own condition {#6.3-a-full-join-nest's-own-condition}

`simplify_joins` moves the ON expression of each inner join out of its nest and into the descent's `conds` (section 5.1).  For a FULL JOIN nest, the WHERE clause and the FULL JOIN's ON expression each give a result other than the original query's, so the nest keeps a copy of those ON expressions as a condition of its own.  This query returns three rows.

```sql
SELECT t1.a, t2.a, t3.a
FROM (t1 JOIN t2 ON t1.a = t2.a) FULL JOIN t3 ON t1.a = t3.a;
```

```
t1.a   t2.a   t3.a
1      1      1
2      2      NULL
NULL   NULL   3
```

In the WHERE clause, `t1.a = t2.a` removes the third row, and in the FULL JOIN's ON expression it leaves the nest the cross product of `t1` and `t2`.

`record_full_join_nest_cond` saves the inner join ON expressions of a FULL JOIN nest in `NESTED_JOIN::fj_inner_cond`, ANDing each one it receives to those already saved.  It saves a copy of the AND structure, as `prep_on_expr` does for an ON expression, since a right table's ON expressions also become part of the FULL JOIN's ON expression, where equality propagation moves conjuncts into multiple equalities and leaves the AND node they came from empty.  `simplify_joins` runs once per statement, on its first optimization, so the recording happens once, and `restore_full_join_nest_cond` gives each execution its own copy of it.  `clear_full_join_nest_conds` empties `fj_inner_cond` on every nest of the join list right before `simplify_joins` runs, and the recording then builds up across the descents of that pass.

The conditions of the two tables are recorded at different moments.  For the query of section 6.2 the join list after `simplify_joins` is this.

```
entry            outer_join    on_expr                        fj_inner_cond
right table      FULL|RIGHT    t1.a = t3.a AND t3.b = t4.b    t3.b = t4.b
├─ t4
└─ t3
left table       FULL|LEFT     NULL                           t1.a = t2.a
├─ t2
└─ t1
```

The right table's first descent receives the FULL JOIN's ON expression with `fj_operand` set to the right table (section 6.2).  It moves `t3.b = t4.b` into that ON expression and records it on the right table as it moves it.  The left table's descent returns `t1.a = t2.a` (section 6.2), and `rewrite_full_outer_joins` records it on the left table once `classify_full_join` keeps the FULL JOIN.  During the left table's descent `fj_left_operand` is set and `simplify_joins` skips the recording, and `fj_operand` there names the nest whose ON expression encloses the whole FULL JOIN, if there is one.

`SELECT_LEX::update_used_tables` clears the read sets of the tables of a merged view or derived table and refreshes every condition of the query block, which marks each column a condition reads in its table's read set again.  After the move, `fj_inner_cond` holds the left table's inner join ON expressions, so `update_used_tables` refreshes `fj_inner_cond` along with the ON expressions.

### 6.4  Where the collected condition goes {#6.4-where-the-collected-condition-goes}

Where the collected condition goes depends on which table `classify_full_join` puts on the inner side.

- **Rewritten to LEFT.**  The left table becomes the outer side, and every result row carries a row of it, so its own condition removes the same rows in the enclosing condition as inside the nest.  `merge_full_join_operand_conds` merges it into the enclosing condition.  With `WHERE t2.a IS NOT NULL`, the query of section 6.3 becomes `t1 join t2 left join t3 on(t3.a = t1.a) where t2.a = t1.a and t1.a is not null`.  
    
- **Rewritten to RIGHT.**  The right table's condition merges in the same way, and `t3 FULL JOIN (t1 JOIN t2 ON t1.a = t2.a) ON t3.a = t1.a WHERE t2.a IS NOT NULL` becomes the same query.  The left table becomes the inner side, where its own condition in the WHERE clause rejects NULLs for it (section 6.1), so `classify_full_join` chooses this rewrite when the left table's descent returned NULL.  With `WHERE t3.b IS NOT NULL` the query of section 6.3 stays a FULL JOIN and returns `(1, 1, 1)` and `(NULL, NULL, 3)`.  
    
- **Kept as a FULL JOIN.**  The condition stays with the nest, where `record_full_join_nest_cond` records it.  A FULL JOIN nest of two or more tables is computed into a temporary table before the FULL JOIN reads it, and it needs its own condition at that point (section 11.7).

### 6.5  Sargable conditions {#6.5-sargable-conditions}

`get_sargable_cond` picks the condition that range analysis, partition pruning, selectivity estimation and range rowid filter construction use for a table, the WHERE clause for a table of an inner join and the ON expression for the inner side of an outer join.  For a base table that is the right table of a FULL JOIN it is the FULL JOIN's ON expression.  Range analysis on the right table then limits the first pass to the rows that can match, and the second pass reads every row of the right table with a sequential scan (section 8.3).  The left table's access reads every row, since every row of it reaches the result, and partition pruning keeps every partition of both tables.  Take two tables `t5` and `t6`, each with the rows `(1, 1)` through `(1000, 1000)` in columns `(a, b)` and an index on `b`.

```sql
SELECT ... FROM t5 FULL JOIN t6 ON t5.a = t6.a AND t6.b < 5;
SELECT ... FROM t5 FULL JOIN t6 ON t5.a = t6.a WHERE t6.b < 5 OR t6.b IS NULL;
```

EXPLAIN shows a range access over `b` for `t6` in the first query, estimated at 4 rows, and the query returns all 1996 rows.  The WHERE clause of the second query is TRUE on every left only row, where `t6.b` is NULL, and a `t5` row becomes a left only row when every `t6` row the first pass reads fails the ON expression for it.  `get_sargable_cond` gives `t6` the ON expression, so the first pass of the second query reads every row of `t6`, which EXPLAIN shows as a full scan, and the query returns 4 rows.

A base table inside a FULL JOIN nest gets the nest's own condition, `fj_inner_cond` from section 6.3.  The nest is computed into a temporary table before the FULL JOIN reads it (section 11.7), and its own condition decides which rows it has.  The FULL JOIN's ON expression decides which rows of the nest match a row of the other table, and the WHERE clause decides which rows reach the result.  In the query of section 6.2 `get_sargable_cond` returns `t1.a = t2.a` for `t1` and `t2` and `t3.b = t4.b` for `t3` and `t4`.

`make_join_statistics` turns a table with an impossible range into a const table.  An impossible range over a FULL JOIN's ON expression means that the ON expression is false for every pair of rows, and every row of both tables reaches the result as a null complemented row.  For a base table that is the left or right table of a FULL JOIN, `make_join_statistics` clears `TABLE::reginfo.impossible_range` right after `get_quick_record_count` reports it, and restores the table's row count from `stat_records`.  In `t1 FULL JOIN t2 ON t1.a = t2.a AND t2.b > 5 AND t2.b < 3`, with 10 rows in each table and an index on `t2.b`, EXPLAIN shows a full scan of `t2` estimated at 10 rows, and the query returns 20 rows, each a null complemented row.

---

## 7\.  Nest flattening {#7.-nest-flattening}

The second pass needs the tables of each FULL JOIN on one span of the join order (section 9).  `full_join_nest_tables` puts the tables of all the FULL JOINs of a query on one span.  A nest puts its own tables on one span, because the join order search places all tables of a nest one after another.  `nest_can_be_flattened` keeps every nest that contains a FULL JOIN, and so gives each FULL JOIN a span of its own.  It also keeps a nest that is the left or the right table of a FULL JOIN.

When a nest that contains a FULL JOIN is the one entry of its join list, `nest_can_be_flattened` flattens it, and its children make up the whole list.  In `t0 JOIN (t1 FULL JOIN t2 ON t1.a = t2.a) ON t0.a = COALESCE(t1.a, t2.a)` the query's join list holds one nest, around `t0` and `(t1 FULL JOIN t2)`.  That nest is flattened, and the nest around `t1` and `t2` stays.

`eliminate_tables_for_list` descends into each nest that contains a FULL JOIN and into the left table of a FULL JOIN when it is a nest, and applies table elimination to the outer joins inside them.  The descent receives a NULL ON expression, which keeps the nest itself in the join list.  In `(t1 LEFT JOIN t3 ON t3.pk = t1.a) FULL JOIN t2 ON t1.a = t2.a`, with `pk` the primary key of `t3`, table elimination removes `t3`.

The right table of a FULL JOIN stays, because each of its unmatched rows adds a row to the result, and the outer joins inside it stay as well.  In `t2 FULL JOIN (t1 LEFT JOIN t3 ON t3.pk = t1.a) ON t1.a = t2.a` the query reads `t3`.

---

## 8\.  The execution model {#8.-the-execution-model}

A FULL JOIN executes in two passes, `sub_select` running the first and `run_fj_null_complement_pass` the second.

### 8.1  The two passes {#8.1-the-two-passes}

The first pass runs the FULL JOIN as a LEFT JOIN of its left side over its right side.  It produces the matched rows and a null complemented row for each unmatched left side row, and it records the rowid of every right side row that matches.  When it finishes, the second pass scans the right side and emits a null complemented row for each row whose rowid is missing from the record.  For `t1` holding 1 and 2 and `t2` holding 1 and 3, the first pass of `t1 FULL JOIN t2 ON t1.a = t2.a` returns `(1, 1)` and `(2, NULL)` and records the `t2` row 1, and the second pass returns `(NULL, 3)`.

The record is complete when two conditions hold.

1. The first pass reads every row of the left side, as the `sub_select` loop over the leftmost tab does (section 8.3).  
2. For each left side row, the scan of the right side reaches each matching row, where `evaluate_join_record` records the match.

A left side row removed before the scan of the right side, or a scan of the right side that stops before a match, breaks one of them.  The second pass then emits a null complemented row for a right side row that has a match.  Sections 8.5 and 8.6 cover the ways that can happen.

### 8.2  The descriptor and the duplicate rowid filter {#8.2-the-descriptor-and-the-duplicate-rowid-filter}

`full_join_duplicate_filter` marks the right side rows that matched in the first pass, so that the second pass can find the right side rows to null complement.  `remember_rowids` marks the current row of the rescan tab when it matches.  In the second pass `check_rowids` reports whether the current row is marked, and the second pass emits a null complemented row for each row that is unmarked.

A mark is the row's rowid, stored in an `SJ_TMP_TABLE`, the temporary table of semi-join weedout.  `SJ_TMP_TABLE::sj_weedout_check_row` inserts a rowid and reports whether the table already held it.  When the right side is a nest, the rescan tab reads the nest's temporary table (section 11), and the filter marks rows of that table.

The optimizer creates a descriptor, a `Full_join_info`, for each FULL JOIN and lists it in `JOIN::full_joins`.  The filter is one of its members.  `compute_full_join_nest_tables` builds the list after `simplify_joins`, with one descriptor for each entry of the join tree marked `JOIN_TYPE_FULL | JOIN_TYPE_RIGHT`, i.e., for each right side.  The members fall into two groups by lifetime.  The diagram shows the descriptor for this query, whose left and right sides are both nests.

```sql
SELECT t1.a, t4.a, t2.a, t5.a
FROM (t1 JOIN t4 ON t1.a = t4.a) FULL JOIN (t2 JOIN t5 ON t2.a = t5.a)
     ON t1.a = t2.a
WHERE (t4.b > 0 OR t4.b IS NULL) AND (t5.b < 500 OR t5.b IS NULL);
```

```
                          JOIN::full_joins
                                  │
                                  ▼
  ┌─────────────────────── Full_join_info ───────────────────────┐
  │ set each time the statement is optimized                     │
  │   left        nest (t1 JOIN t4)       left_map()  = {t1, t4} │
  │   right       nest (t2 JOIN t5)       right_map() = {t2, t5} │
  │   left_cond   t4.b > 0 or t4.b is null                       │
  │   nest_where  t5.b < 500 or t5.b is null                     │
  │                                                              │
  │ set at each execution by alloc_full_join_duplicate_filters   │
  │   rescan_tab  join_tab[1]                                    │
  │   dups        full_join_duplicate_filter (weedout table)     │
  │   next_pass   NULL                                           │
  └──────────────────────────────────────────────────────────────┘
          ▲                                      ▲
          │ fj_passes                            │ full_join
  ┌───────┴─────────────────────┐   ┌────────────┴────────────────┐
  │ join_tab[0]                 │   │ join_tab[1]                 │
  │ placeholder of the run      │   │ placeholder of the run      │
  │ for (t1 JOIN t4)            │   │ for (t2 JOIN t5)            │
  │ its scan ends with the pass │   │ the rescan tab              │
  └─────────────────────────────┘   └─────────────────────────────┘
```

`left`, `right` and `left_cond` are set before the join order search, and the JOIN\_TABs of the chosen join order come later, which is why the descriptor is kept apart from the JOIN\_TABs.  `lift_full_join_left_where` takes the left side conjuncts out of the WHERE clause before the search (section 8.6).  The entry that checks them depends on the join order and can be the placeholder of a run that `get_best_combination` builds after the search, so they stay in `left_cond` until `make_join_select` attaches them.  `make_join_select` fills `nest_where` before it distributes the WHERE clause over the JOIN\_TABs, and attaches it to the placeholder of the right side's run afterwards (section 11.7).  `right_tab` walks the JOIN\_TABs each time it is called and returns the entry that completes the right side, since that entry depends on the join order.

The second group lasts one execution.  `do_select` calls `alloc_full_join_duplicate_filters` before it runs the join and `free_full_join_duplicate_filters` after it.  `alloc_full_join_duplicate_filters` walks the JOIN\_TABs, descending into every run, and for each JOIN\_TAB whose `tab_list` is a right side it creates the filter and sets `rescan_tab` and `dups`.  It points the rescan tab's `JOIN_TAB::full_join` back at the descriptor, which is how `evaluate_join_record` finds the filter while reading the right side.  It also appends the descriptor, through `next_pass`, to the `JOIN_TAB::fj_passes` chain of the tab whose scan ends with the second pass (section 8.3).  `free_full_join_duplicate_filters` frees each filter and clears `full_join` on its rescan tab.

### 8.3  When the second pass executes {#8.3-when-the-second-pass-executes}

The second pass runs at the end of the scan of the leftmost tab of the left side, where `sub_select` calls `run_fj_null_complement_passes`.  At that point the first pass has read every left side row for the current rows of the tables before the FULL JOIN in the join order, so the record is complete (section 8.1).  The null complemented rows the second pass emits join with those current rows and continue to the tables after the right side, as the rows of the first pass do.  For the query of section 7 with the join order `t0, t1, t2`, the second pass runs once for each row of `t0`.

`JOIN_TAB::fj_passes` on that tab starts a chain of descriptors linked through `Full_join_info::next_pass`, and `run_fj_null_complement_passes` runs the second pass of each in turn (section 8.7).  `alloc_full_join_duplicate_filters` appends each descriptor to the chain of the tab that `Full_join_info::find_left_most_tab` returns, which depends on what the left side is.

- A left side that is a base table is its own leftmost tab.  
- A left side that is a nest of two or more tables after table elimination gets a run of its own (section 11), and the leftmost tab is the run's placeholder, which the nest records as `materialized_full_join_tab`.  Scanning the placeholder reads the nest's temporary table, so the second pass runs once the whole left side has been read, as it does for a base table.  
- A left side nest that table elimination leaves with one table, such as `(t1 LEFT JOIN t3 ON t3.pk = t1.a)` of section 7, is read through the JOIN\_TAB of that table.  `find_left_most_tab` walks back from the rescan tab and stops at the first entry that `table_on_full_join_left_side` reports outside the left side.  Contiguity (section 9) places the left side's JOIN\_TABs right before the rescan tab, so the walk returns the left side's first JOIN\_TAB.

`reset_fj_duplicate_filters` empties the filters of a tab's `fj_passes` chain at the start of each scan of that tab, so each scan builds the record for the current rows of the tables before the FULL JOIN.

During the second pass the rescan tab has `JOIN_TAB::writing_null_complements` set, and `evaluate_join_record` sends each row the rescan tab reads to `evaluate_fj_null_complement_row` (section 8.4).

The second pass reads every row of the right side, since an unmarked row can be any row of it.  `run_fj_null_complement_pass` replaces the chosen access with a sequential scan through `join_init_read_record`, clears the rescan tab's `select` and `on_precond`, disables its pushed rowid filter, and restores all of them after the pass.

### 8.4  Conditions in the second pass {#8.4-conditions-in-the-second-pass}

`make_join_select` attaches to the inner table of an outer join the AND of two parts, each wrapped in a guard, the WHERE conjuncts that can be checked at that table and the table's ON expression.

```
trigcond(found,          WHERE part)
AND
trigcond(not_null_compl, ON part)
```

Each `trigcond` is an `Item_func_trig_cond` over a flag of the first inner tab of an outer join scope, and it evaluates to TRUE while its flag is zero.  `not_null_compl` is zero while the executor builds a null complemented row, which turns the ON part off.  `found` is zero until the current outer row has a match, which keeps the WHERE part off until the row is known to reach the result.

`evaluate_fj_null_complement_row` sets both flags itself for each unmarked row of the second pass.  It evaluates the condition with `found` at one and `not_null_compl` at zero, and restores both afterwards.  The row is a null complemented row of the FULL JOIN, so the WHERE part decides whether it reaches the result, and the ON part stays off, as it does for the null complemented row of a LEFT JOIN.

Before it evaluates the row, `evaluate_fj_null_complement_row` null complements the left side through `mark_table_list_as_null_row`, and `unmark_table_list_as_null_row` restores it once the row has passed through the JOIN\_TABs after the rescan tab.  The walk descends through nests and through merged derived tables, since the query reads the fields of a merged derived table's underlying tables (section 4.4).

A row the second pass emits is also a match for each enclosing outer join whose inner tables end at the rescan tab, so `evaluate_fj_null_complement_row` walks `first_upper` and sets `found` on each such scope, as `evaluate_join_record` does for a match in the first pass.  `sub_select` tests `found` at the end of the scan of the scope's first inner tab, after the second pass has run, and null complements the scope when it is zero.  In `t4 LEFT JOIN (t1 FULL JOIN t2 ON t1.a = t2.a) ON t4.a = COALESCE(t1.a, t2.a)`, with `t4` holding 1, 3 and 4, `t1` holding 1 and 2 and `t2` holding 2 and 3, the second pass row `(NULL, 3)` matches the `t4` row 3, and `found` of the LEFT JOIN is one when the scan of `t1` ends.  The result holds `(3, NULL, 3)`, and the `t4` row 4 alone gets `(4, NULL, NULL)`.

### 8.5  Recording every match {#8.5-recording-every-match}

The first pass records every right side row whose match condition is true, whatever the WHERE clause decides for the row.  The guard on the WHERE part (section 8.4) gives two cases.

Before the current left side row has a match, `found` is zero, the condition of the right side tab tests the match alone, and `evaluate_join_record` records the rowid through `remember_full_join_right_rowid` when the condition is true.

After the first match, `found` is one and the WHERE part applies.  A further right side row that matches the same left side row can fail the WHERE part, and the record has to hold it as well.  `evaluate_join_record` calls `record_full_join_right_match` for such a row before it evaluates the condition.  That function evaluates the condition with `found` set to zero, records the rowid when it is true, and sets `found` back to one.

In `t1 FULL JOIN t2 ON t1.a = t2.a WHERE t1.a IS NULL OR t2.b = 10`, with `t1` holding 1 and `t2` holding `(1, 10)` and `(1, 20)`, the first case records `(1, 10)` and the second records `(1, 20)`, which the WHERE part then rejects.  `t1.a IS NULL` makes the WHERE part true for a null complemented row of `t2`, so the record decides whether `(NULL, 1, 20)` appears.  The second pass finds both rows marked, and the result is `(1, 1, 10)`.

The match the condition tests is the part of the ON expression that the access method leaves, since a ref or range access applies the rest when it reads the row.

### 8.6  Left side predicates become inner side predicates {#8.6-left-side-predicates-become-inner-side-predicates}

The second pass null complements the left side, as the first pass null complements the right side, so a WHERE conjunct over the left side is a condition on an inner table.  It gets the deferral that the `found` guard gives the right side's WHERE part (section 8.4), and the first pass reads every left side row, as the first condition of section 8.1 requires.  In `t1 FULL JOIN t2 ON t1.a = t2.a WHERE t1.b IS NULL`, with `t1` holding `(1, NULL)` and `(2, 5)` and `t2` holding 1, 2 and 9, the first pass reads `(2, 5)` and records the match of the `t2` row 2, and the deferred conjunct then removes `(2, 5, 2)`.  The result is `(1, NULL, 1)` and `(NULL, NULL, 9)`.  Four mechanisms provide the deferral.

- `lift_full_join_left_where` runs before access selection and moves the WHERE conjuncts that read a FULL JOIN's left side into the descriptor's `left_cond` (section 8.2).  Ref and range analysis runs on the WHERE clause that remains, so the first pass reads the left side in full.  A conjunct that also reads the right side stays in the WHERE clause, where the right side's `found` guard defers it.  When a conjunct reads a table on the left side of several FULL JOINs, the descriptor with the largest left side holds it, so every FULL JOIN records its matches before the conjunct can reject a row.  In `(t1 FULL JOIN t2 ON t1.a = t2.a) FULL JOIN t3 ON t1.a = t3.a WHERE t1.b IS NULL` the descriptor whose right side is `t3` holds `t1.b IS NULL`.

  A multiple equality over the left side is the exception.  It stays in the WHERE clause, because the top level AND and `cond_equal.current_level` share its list node, and the equality substitution that runs once the join order is set unlinks that node.  It can build a ref or range access on the left side.  `test_if_ref` keeps it in the condition, although a ref access guarantees it for every row the access reads.  It rejects NULLs for the left side, so a right side row whose match that access skips comes back from the second pass as a null complemented row that the same equality rejects, once `hold_full_join_left_cond` has deferred it.  In `t1 FULL JOIN t2 ON t1.a = t2.a GROUP BY t1.a, t2.a HAVING t1.a = 5`, with `t1` holding 1 and 5 and `t2` holding 1, 5 and 9, `t1.a = 5` moves from the HAVING clause into the WHERE clause after the FULL JOIN is kept.  The first pass reads `t1` through a ref access on `a`, the second pass builds `(NULL, 1)` and `(NULL, 9)`, and `t1.a = 5` rejects both.  The result is `(5, 5)`.  
    
- `restore_full_join_left_conds` runs once the join order is set.  It returns a held conjunct to the WHERE clause when the conjunct reads a table placed after the right side.  `tab_for_full_join_left_cond` finds the last such table, and condition attachment gives the conjunct to it, after the match is recorded and once every table the conjunct reads has a row.  In `SELECT STRAIGHT_JOIN * FROM (t1 FULL JOIN t2 ON t1.a = t2.a) JOIN t3 ON IFNULL(t1.b, 0) = t3.b` the lift holds `IFNULL(t1.b, 0) = t3.b`, and with the join order `t1, t2, t3` the conjunct goes back to the WHERE clause and is checked at `t3`.  With `t3` first in the join order, the conjunct stays held and `t2` checks it.  
    
- `make_join_select` passes `hold_full_join_left_cond` each condition it is about to attach to a table.  `hold_full_join_left_cond` moves into `left_cond` a condition whose tables include a FULL JOIN's left side and all come before its right side in the join order.  Attachment derives such a condition from a disjunction, taking for each table the part of each disjunct that the table alone can decide.  The multiple equality that the lift leaves in place also reaches `hold_full_join_left_cond`, as an equality such as `t1.a = 5`.  In `t1 FULL JOIN t2 ON t1.a = t2.a WHERE (t1.a = 1 AND t2.b IS NULL) OR (t1.a IS NULL AND t2.b = 400)`, with `t1` holding 1 and 2 and `t2` holding `(1, NULL)`, `(2, 400)` and `(3, 400)`, the lift leaves the disjunction in the WHERE clause, since it reads both sides.  Attachment derives `t1.a = 1 OR t1.a IS NULL` for `t1`, and `hold_full_join_left_cond` moves it into `left_cond`.  The first pass reads the `t1` row 2 and records its match with `(2, 400)`, and the result is `(1, 1, NULL)` and `(NULL, 3, 400)`.  
    
- `attach_full_join_left_conds` ANDs `left_cond` into the condition of the entry `Full_join_info::right_tab` returns.  `add_found_match_trig_cond` wraps it in the `found` guards that wrap the WHERE part (section 8.4), so the conditions apply once the match has been recorded.

The ON expression of an enclosing outer join can give a left side table a key value from outside the left side.  `full_join_left_side_allows` accepts a key part for a left side table when its value reads tables of that left side alone, and both `best_access_path` and `JOIN_TAB::keyuse_is_valid_for_access_in_chosen_plan` consult it.  The second check keeps a key chosen for its other parts from taking the excluded part when the ref is built.  In `t0 LEFT JOIN (t1 FULL JOIN t2 ON t1.a = t2.a) ON t1.b <=> t0.b`, with an index on `t1.b` and the join order `t0, t1, t2`, the first pass reads `t1` in full, while the same query with `t1 LEFT JOIN t2` reads `t1` through a ref access on `t0.b`.  The null safe equality accepts NULLs, so the FULL JOIN stays (section 6.1).  Tables of the same left side are joined among themselves before the FULL JOIN pairs the two sides, so an access keyed from one of them decides how one left side table is read from another, and the first pass reads every row of the left side.

The ON expression of an enclosing outer join applies to the left side as well.  Condition attachment in `make_join_select` gives each conjunct of that ON expression to the first of the enclosing join's inner tables at which every table the conjunct reads has a row, and for a conjunct over the FULL JOIN's left side that table is on the left side.  `fj_deferral_target` moves the conjunct to the right side of the last FULL JOIN that follows that table among the enclosing join's inner tables.  The right side is the first inner table of the FULL JOIN's scope, so `make_join_select` wraps the conjunct in the FULL JOIN's `found` guard (section 8.4), and the conjunct applies to the complete FULL JOIN row once the match has been recorded.  Choosing the last FULL JOIN lets every FULL JOIN of a chain record its matches first.  The search starts after the table attachment chose, so a FULL JOIN's own ON expression stays on its right side.  In `t0 LEFT JOIN (t1 FULL JOIN t2 ON t1.a = t2.a) ON t1.b <=> t0.b`, with the join order `t0, t1, t2`, attachment chooses `t1` for `t1.b <=> t0.b`, and `fj_deferral_target` moves it to `t2`.  With `t0` holding 5 and NULL, `t1` holding `(1, 5)` and `(2, 6)` and `t2` holding 1, 2 and 9, the first pass reads the `t1` row `(2, 6)` for the `t0` row 5 and records the match of the `t2` row 2.  The result is `(5, 1, 5, 1)` and `(NULL, NULL, NULL, 9)`.

`make_join_select` attaches the constant conjuncts of every ON expression before the conjuncts that read other tables.  It extracts them with `make_cond_for_table` over `const_table_map` and gives each to the first inner table of its outer join, guarded by that table's `not_null_compl` flag.  It calls `fj_deferral_target` for them as well and, when a conjunct moves, adds the `found` guards with `add_found_match_trig_cond` itself.  In `t3 JOIN t0 LEFT JOIN (t1 FULL JOIN t2 ON t1.a = t2.a) ON t1.b <=> t0.b AND t3.c = 8`, with `t3` a const table holding `(1, 7)`, `t3.c = 8` evaluates to FALSE, and `fj_deferral_target` moves it from `t1` to `t2`.

### 8.7  Chained FULL JOINs {#8.7-chained-full-joins}

In `(t1 FULL JOIN t2 ON t1.a = t2.a) FULL JOIN t3 ON t2.a = t3.a`, the enclosing FULL JOIN joins `t3` to the result of the inner one.  With `t1` holding 1 and 2, `t2` holding 2 and 3 and `t3` holding 3 and 4, that result includes the null complemented row `(NULL, 3)`, and the `t3` row 3 matches it.

The left side of the enclosing FULL JOIN is a nest of two tables, so it is computed into a temporary table before the enclosing FULL JOIN reads it (section 11).  Both passes of the inner FULL JOIN run while the table is filled.  Its second pass runs at the end of the scan of `t1`, and its rows go into the temporary table with the others.  The enclosing FULL JOIN reads the temporary table, so its first pass sees every row of the inner result.  Its second pass runs at the end of the scan of the nest's placeholder, the entry that reads the temporary table.

For the data above, the inner second pass writes `(NULL, 3)` into the temporary table.  The enclosing first pass matches it with the `t3` row 3, and the enclosing second pass emits `(NULL, NULL, 4)` alone.  The result is `(1, NULL, NULL)`, `(2, 2, NULL)`, `(NULL, 3, 3)` and `(NULL, NULL, 4)`.

The two passes run from different tabs, the inner one from `t1` and the enclosing one from the placeholder, so the `fj_passes` chain of each of these tabs holds one descriptor.

### 8.8  Sorting for ORDER BY {#8.8-sorting-for-order-by}

`simple_order` lets the optimizer sort the first table before the join reads the other tables, which then emit rows in the order of the first table.  The second pass emits its rows once the scan of the left side ends, so a sort of the first table orders the rows of the first pass alone.  `JOIN::optimize_stage2` clears `simple_order` when the query has an ORDER BY and `JOIN::full_joins` holds a descriptor.  `test_if_need_tmp_table` then asks for a temporary table, which receives the rows of both passes, and the sort runs over that table.  In `t1 FULL JOIN t2 ON t1.a = t2.a ORDER BY t1.a`, with `t1` holding 3 and 1, `t2` holding 2 and 3 and an index on `t2.a`, EXPLAIN shows `Using temporary; Using filesort` for `t1`, while the same query with `t1 LEFT JOIN t2` shows `Using filesort` alone.  The result is `(NULL, 2)`, `(1, NULL)` and `(3, 3)`.

---

## 9\.  Join order {#9.-join-order}

The second pass runs at the end of the scan of the leftmost tab of the left side (section 8.3), so the FULL JOIN's tables have to be next to each other in the join order.  Materializing a FULL JOIN nest (section 11) requires the same of the nest's own tables.

### 9.1  Contiguity {#9.1-contiguity}

The second pass emits its rows at the end of the scan of the leftmost tab and joins them with the current rows of the tables before that tab (section 8.3).  The tables of a FULL JOIN occupy one span of the join order, so every JOIN\_TAB between the leftmost tab and the rescan tab belongs to the left side, which the second pass null complements.  `find_left_most_tab` relies on the same span (section 8.3).

`full_join_nest_tables` is the bitmap of every table of every FULL JOIN in the join tree of one SELECT, including the FULL JOINs of merged derived tables and of subqueries run as semijoins.  Once the join order prefix contains one of its tables, `restrict_to_unplaced_fj_tables` allows next the tables of the bitmap that the prefix lacks.  `get_allowed_nj_tables` applies nests before the bitmap.  While the prefix holds part of a nest, it returns that nest's direct children, and it consults the bitmap once every nest the prefix has entered is complete.  In `(t1 FULL JOIN t2 ON t1.a = t2.a) JOIN t0 ON t0.a = COALESCE(t1.a, t2.a) JOIN (t3 FULL JOIN t4 ON t3.a = t4.a) ON COALESCE(t3.a, t4.a) = t0.a`, a nest holds the first FULL JOIN and `t0`, so `t0` follows `t2`, and the join order is `t1, t2, t0, t3, t4`.

### 9.2  Groups {#9.2-groups}

Materialization (section 11) needs each FULL JOIN nest on a span of its own, which becomes its run, so each FULL JOIN nest is a group as well.  `get_allowed_nj_tables` keeps a partly placed nest together before it consults the groups.  The search leaves a nest once the nest is complete, so the nest check enforces the span of the nest's group as well.  In `(t1 JOIN t2 ON t1.b = t2.b) FULL JOIN t3 ON t1.a = t3.a`, once `t1` is placed, `get_allowed_nj_tables` returns the nest's children `{t1, t2}`, and `t2` follows `t1`.

`JOIN::full_join_groups` holds these table sets.  `full_join_nest_tables` is one set, and each FULL JOIN nest is another.  The sets come from the join tree, and each FULL JOIN nest's tables are also in `full_join_nest_tables`, so any two sets are either disjoint or one contains the other.

`restrict_to_unplaced_fj_tables` receives the join order prefix, the tables in positions [`const_tables`, ..., `idx`), and returns the tables that may take position `idx`.  A group restricts that choice when the prefix holds at least one of its tables and lacks at least one.  The function intersects the missing tables of every such group with the unplaced tables and with the pool that `get_allowed_nj_tables` passes in, and returns the result.  It returns 0 when each group is either complete or disjoint from the prefix, and `get_allowed_nj_tables` then returns the pool.  In the query of the first paragraph, with `t1` and `t2` placed, the group `{t1, t2}` is complete and the group `{t1, t2, t3}` lacks `t3`, so the function returns `{t3}`.

### 9.3  Optimizer hints {#9.3-optimizer-hints}

A `JOIN_ORDER`, `JOIN_PREFIX` or `JOIN_SUFFIX` hint makes some tables follow others.  When the hint makes a table outside `full_join_nest_tables` follow one of its tables and precede another, `Opt_hints_qb::set_join_hint_deps` ignores the hint and raises `ER_WARN_CONFLICTING_HINT`.  In `t0, t1 FULL JOIN t2 ON t1.a = t2.a, t3 FULL JOIN t4 ON t3.a = t4.a WHERE t0.a = COALESCE(t1.a, t2.a) AND t0.a = COALESCE(t3.a, t4.a)`, `JOIN_ORDER(t1, t2, t0, t3, t4)` puts `t0` after `t2` and before `t3`, and the server ignores it.  `JOIN_ORDER(t3, t4, t1, t2, t0)` puts `t0` after all four, and the join order follows it.

---

## 10\.  JOIN\_TAB runs {#10.-join_tab-runs}

Materializing a FULL JOIN nest needs one entry of the JOIN\_TAB array to stand for several JOIN\_TABs.  The array could already do that for one case, the materialized semi-join, which `is_sjm_nest` recognizes.  Reusing that mechanism meant letting runs nest, since a FULL JOIN nest can contain another FULL JOIN and can itself be inside a semi-join.

### 10.1  bush\_children and semi-join invariants {#10.1-bush_children-and-semi-join-invariants}

The JOIN\_TAB array is the query's join order, one JOIN\_TAB per table, with one long standing exception.  The executor computed a materialized semi-join into a temporary table, read that table through one JOIN\_TAB, and kept the JOIN\_TABs of the semi-join's own tables in a separate array.  The reading JOIN\_TAB pointed at a `JOIN_TAB_RANGE` describing that array, the JOIN\_TABs in it pointed back through `bush_root_tab`, and `last_leaf_in_bush` marked its last entry.

That design answered two questions with one test.  A JOIN\_TAB stood for a run of other JOIN\_TABs when its `bush_children` pointer was set, and `is_sjm_nest` returned that same test, because a materialized semi-join was the only kind of run.

### 10.2  Naming the kind {#10.2-naming-the-kind}

The two questions now have separate tests, so FULL JOIN nests can use the same mechanism.  `has_bush_children` asks whether a JOIN\_TAB stands for a run, and `is_sjm_nest` and `is_full_join_nest` ask which kind.  Code that reaches the semi-join nest through a run asks `is_sjm_nest` or asserts it, as `setup_sj_materialization_part1` does.  Code that moves through runs of either kind asks `has_bush_children`, as `enter_bushes` does when it descends to the first JOIN\_TAB that reads a table.

`JOIN_TAB::bush_children` is now a `JOIN_TAB_RANGE` held inside the JOIN\_TAB.  It used to be a pointer to a range allocated separately.  Zeroing a JOIN\_TAB leaves its kind at `JOIN_TAB_RANGE_UNUSED`, so a JOIN\_TAB that reads one table keeps the zeroed range.  The range has five members.

```
start, end   the run's own JOIN_TAB array, [start, ..., end)
kind         what kind of run it is
               JOIN_TAB_RANGE_UNUSED      the JOIN_TAB reads one table (NULL before)
               JOIN_TAB_RANGE_TOP_LEVEL   the top level join order, in a range
                                          the JOIN allocates for itself
               JOIN_TAB_RANGE_SJM         inner tables of a materialized semi-join
               JOIN_TAB_RANGE_FULL_JOIN   tables of a materialized FULL JOIN nest
nest         the FULL JOIN nest the run computes
mat          the Full_join_mat_info holding the nest's temporary table and the
             copies of its columns back into the nest's tables
```

A FULL JOIN run sets `nest` and `mat`, and a semi-join run leaves both NULL.  A semi-join run reaches its nest through the `emb_sj_nest` of its tables and its materialization through that nest's `sj_mat_info`, as it did before.

### 10.3  Walking nested runs {#10.3-walking-nested-runs}

The walks over the join order were written for runs one level deep, because every JOIN\_TAB in a semi-join run read a table.  Three changes let them follow runs that nest.

- Entering a run descended one level.  `enter_bushes` now descends until it reaches a JOIN\_TAB that reads a table, and the depth first and linear walks call it.
- Leaving a run in `next_linear_tab` went up to the run's JOIN\_TAB and stepped along the top level array.  That JOIN\_TAB can now be inside an enclosing run, and can be its last.  `leave_ended_bushes` leaves every run that ends at the same JOIN\_TAB, and `bush_end` bounds the step by the run the walk lands in.
- At the end of a run, the breadth first walk continued from the JOIN\_TAB after the run's own JOIN\_TAB and took it to be in the top level array.  `next_breadth_first_tab` now bounds its scan with `bush_start` and `bush_end` and climbs through `bush_root_tab` one array at a time.  It returns NULL when the scan of the top level array ends.

Three other functions follow runs that nest.

`compare_fields_by_table_order` orders two fields by the position of their tables in the join order.  The difference of two JOIN\_TAB pointers orders them within one array.  The function used to climb one level, to the JOIN\_TAB of a semi-join run.  It now brings both tables to the same depth with `bush_depth`, which counts the runs that hold a JOIN\_TAB, and then climbs through `bush_root_tab` until both are in one array.

`save_or_restore_used_tabs` walks back from a JOIN\_TAB that reads through a join buffer toward the start of its run, which `bush_start` gives.  It saves or restores the `TABLE::status` of each JOIN\_TAB it passes.  For a JOIN\_TAB that stands for a run, it does the same for every JOIN\_TAB of the run, at any depth.

`alloc_full_join_duplicate_filters` calls itself on the array of each run, so a FULL JOIN inside a run gets its own duplicate filter.

### 10.4  Two nested FULL JOIN runs {#10.4-two-nested-full-join-runs}

This query puts one FULL JOIN inside the left side of another, which gives two FULL JOIN runs, one inside the other.

```sql
SELECT t1.a, t4.a, t5.a, t2.a
FROM ((t1 JOIN t4 ON t1.a = t4.a) FULL JOIN t5 ON t1.a = t5.a)
     FULL JOIN t2 ON t1.a = t2.a;
```

The outer FULL JOIN has the left side N1, `((t1 JOIN t4) FULL JOIN t5)`, and the right side `t2`.  The inner one has the left side N2, `(t1 JOIN t4)`, and the right side `t5`.  Both left sides are nests of two or more tables, so each gets a run.  With the join order `t1, t4, t5, t2`, the two runs cover these positions.

```
join order    pos 0    pos 1    pos 2    pos 3
              t1       t4       t5       t2
run of N2     ├─────────────┤
run of N1     ├──────────────────────┤
```

The runs become these JOIN\_TAB arrays.

```
JOIN::join_tab                     top_join_tab_count = 2
├─ [0] placeholder of N1           kind FULL_JOIN   fj_passes = outer FULL JOIN
│  ├─ [0] placeholder of N2        kind FULL_JOIN   fj_passes = inner FULL JOIN
│  │  ├─ [0] t1
│  │  └─ [1] t4                    last_leaf_in_bush
│  └─ [1] t5                       last_leaf_in_bush   full_join = inner FULL JOIN
└─ [1] t2                          full_join = outer FULL JOIN

JOIN::full_joins
  [0] outer FULL JOIN   left N1 {t1, t4, t5}   right t2   rescan_tab t2
  [1] inner FULL JOIN   left N2 {t1, t4}       right t5   rescan_tab t5
```

Each run is a JOIN\_TAB array of its own.  In the enclosing array the run's placeholder is one entry, in place of the run's tables, and its `bush_children` gives the bounds of the run's array.  Every entry of a run points back at the placeholder through `bush_root_tab`, and the last entry has `last_leaf_in_bush` set, which `is_last_in_bush` and `leave_ended_bushes` test.

The top level array has two entries for four tables, since N1 takes one entry for its three positions.  Inside N1, N2 takes one entry for two.  The executor reads a placeholder as it reads a table, by scanning the temporary table the run filled, and it fills that table on first access by running the join over the run's own array (section 11.4).  Scanning N1's placeholder therefore fills N1, and filling N1 scans N2's placeholder, which fills N2 first.

N1's placeholder is the leftmost tab of the outer FULL JOIN's left side, and N2's placeholder is the leftmost tab of the inner one's, so their `fj_passes` hold the outer and the inner descriptor (section 8.3).  The inner second pass runs at the end of the scan of N2's placeholder, while N1 is being filled, so its rows go into N1's temporary table.  The outer second pass runs at the end of the scan of N1's placeholder, once N1 is complete.

### 10.5  Three levels in one subquery {#10.5-three-levels-in-one-subquery}

Putting the query of section 10.4 inside an IN subquery adds a semi-join run around the two FULL JOIN runs.

```sql
SELECT t3.a FROM t3
WHERE t3.a IN (SELECT COALESCE(t2.a, t5.a)
               FROM ((t1 JOIN t4 ON t1.a = t4.a) FULL JOIN t5 ON t1.a = t5.a)
                    FULL JOIN t2 ON t1.a = t2.a);
```

The optimizer converts the IN to a semi-join and materializes it.  With the join order `t3, t1, t4, t5, t2`, three runs begin at position 1.

```
join order       pos 0    pos 1    pos 2    pos 3    pos 4
                 t3       t1       t4       t5       t2
run of N2                 ├─────────────┤
run of N1                 ├──────────────────────┤
semi-join run             ├───────────────────────────────┤
```

```
JOIN::join_tab                        top_join_tab_count = 2
├─ [0] t3
└─ [1] placeholder of the semi-join   kind SJM
   ├─ [0] placeholder of N1           kind FULL_JOIN   fj_passes = outer FULL JOIN
   │  ├─ [0] placeholder of N2        kind FULL_JOIN   fj_passes = inner FULL JOIN
   │  │  ├─ [0] t1
   │  │  └─ [1] t4                    last_leaf_in_bush
   │  └─ [1] t5                       last_leaf_in_bush   full_join = inner FULL JOIN
   └─ [1] t2                          last_leaf_in_bush   full_join = outer FULL JOIN
```

The runs open outermost first, because a run's placeholder is an entry of the enclosing run's array, and that array has to exist before the placeholder goes into it.  The semi-join run opens first, covering four positions, then N1 covering three, then N2 covering two.  All three begin at position 1, so the layout orders them by the number of positions covered, most first.  When a semi-join run and a FULL JOIN run begin at the same position and cover as many positions, the semi-join run opens first and the FULL JOIN run goes inside it.  Two FULL JOIN runs covering the same positions open in the order of the join tree, outer nest first.

Filling and the passes follow the order of section 10.4, inside the semi-join's materialization.  The inner nest finishes filling, the inner pass runs, the outer nest finishes filling, and then the outer pass runs.

A semi-join run lies outside every FULL JOIN run, which is why a tie goes to the semi-join.  A semi-join nest built from an IN in the WHERE clause goes into the top level join list of its query block.  For an IN in an ON expression, `convert_join_subqueries_to_semijoins` walks out through `embedding` from the entry that holds the ON expression, and keeps the IN as a subquery predicate when an entry on the way has `outer_join` set.  Both tables of a FULL JOIN have `JOIN_TYPE_FULL` set, so an IN in the FULL JOIN's own ON expression, or in an ON expression inside either of its tables, stays a subquery predicate.  For `(t1 JOIN t4 ON t1.a = t4.a AND t4.a IN (SELECT t3.a FROM t3)) FULL JOIN t5 ON t1.a = t5.a`, EXPLAIN shows the subquery as select id 2 with select type `MATERIALIZED`, and the join order of select id 1 holds `t1`, `t4` and `t5`.

---

## 11\.  Materializing a FULL JOIN nest {#11.-materializing-a-full-join-nest}

A nest of two or more tables on either side of a FULL JOIN is materialized (section 11.2).  The nest's rows go into a temporary table, which `setup_full_join_materialization` creates, and one JOIN\_TAB reads that table in the enclosing join.  That JOIN\_TAB is the placeholder of a run of the nest's own tables, and `is_full_join_nest` recognizes it.

### 11.1  The problem an enclosing condition poses {#11.1-the-problem-an-enclosing-condition-poses}

In `t3 FULL JOIN (t1 JOIN t2 ON t1.a = t2.a) ON t3.a = t1.a`, the nest is the right side.  An unmatched row of `t3` comes out with every table of the nest null complemented, and the ON expression `t3.a = t1.a` is evaluated against complete rows of the nest.

The second pass rescans one JOIN\_TAB, the rescan tab, and the duplicate filter keeps the rowid of that JOIN\_TAB's current row (section 8.2).  The rows of a nest come from several JOIN\_TABs, and a row of the nest has a rowid in each of its tables.

Materialization gives the nest what a base table has, one JOIN\_TAB that produces one complete row at a time, and one rowid for that row in the temporary table.  `setup_full_join_materialization` points that JOIN\_TAB's `tab_list` at the nest, which carries the FULL JOIN's marks.

A nest that holds an outer join produces that join's null complemented rows while the nest is computed.  A LEFT JOIN, and the first pass of a FULL JOIN, produce them through `evaluate_null_complemented_join_record`.  A FULL JOIN's second pass produces them through `evaluate_fj_null_complement_row`, at the end of the scan of its leftmost tab (section 10.4).  The enclosing join reads all of them as rows of the temporary table and evaluates its ON expression against them.

Two alternatives were considered and rejected.  The first carved the nest's JOIN\_TABs out of the finished JOIN\_TAB array and put a placeholder in their place.  Everything indexed by position in that array, such as `best_positions`, `map2table`, the `table` array and `top_join_tab_count`, then needed fixing by hand, and `get_best_combination` already builds those as it lays out the runs.  The second turned the nest into a derived table, a query block of its own materialized like any other, which meant changing every reference in an ON expression from the nest's tables to the derived table's columns.  A run keeps the nest's tables, so conditions go on naming them as the query wrote them, and `read_record_func_for_full_join_nest` copies each row back into those tables (section 11.5).

A hash join like PostgreSQL's is a third option.  It needs a different execution model and, as in PostgreSQL, works only with equijoin conditions.  It could be added beside the current implementation, with the ON condition deciding which one a query uses, if performance testing shows that the current one is too slow for some queries.

### 11.2  Recording the runs {#11.2-recording-the-runs}

A run covers a span of positions in the join order, so the runs are recorded once the join order search is over.  `Join_run_layout::init`, called from `get_best_combination`, records every run of the chosen order in one list.  It takes the FULL JOIN runs from `record_full_join_runs` and adds a run for every materialized semi-join.  Both kinds go into one list because a semi-join run can contain a FULL JOIN run (section 10.5), and the JOIN\_TAB arrays are built by opening every run before the runs inside it.

`record_full_join_runs` walks the join tree, and for each FULL JOIN operand nest `record_full_join_nest_span` finds the positions the nest's tables occupy in the chosen order.  The walk visits a nest before the tree below it, so the FULL JOIN runs reach the layout outermost first.  Before it records a nest, the walk clears the nest's `materialized_full_join` mark and `materialized_full_join_tab`, which `Join_run_stack::open` sets when it opens the nest's run, so both describe the current optimization of the statement.

`record_full_join_nest_span` skips two kinds of nest.

- A nest with fewer than two tables left after table elimination.  A run holding one table is that table, and the join reads the table in place.  
- A nest whose tables are split across the join order.  The contiguity rule of section 9 keeps a nest's tables together, and a debug build asserts that the span is unbroken.  A release build joins the nest's tables one at a time.

Each `Join_run` records its kind, the position of its first table, how many positions it covers, and either the FULL JOIN nest or the semi-join's `SJ_MATERIALIZATION_INFO`.  `Join_run_layout::add` inserts each run at its place in the opening order of section 10.5, by first position, then by the number of positions covered, most first, then a semi-join run before a FULL JOIN run.  Runs that tie on all three keep the order they were added in, which for FULL JOIN runs is the order of the join tree.

`init` also counts the entries of the top level array, one for each table outside every run and one for each outermost run.  `top_level_entries` returns that count, and `get_best_combination` makes it `JOIN::top_join_tab_count` before it builds the array.

### 11.3  Carving the JOIN\_TAB array {#11.3-carving-the-join_tab-array}

`get_best_combination` builds the JOIN\_TAB arrays from the chosen positions and the layout.  It allocates the top level array with `top_level_entries` entries, plus `aggr_tables` entries for the temporary tables of the aggregation, and keeps a `Join_run_stack` of the runs it has opened and has yet to finish.

At each position `get_best_combination` opens, in layout order, every run that begins there, with `Join_run_stack::open`.  Opening a run turns the current entry into the run's placeholder, allocates the run's own array with one entry per position the run covers, and makes the first entry of that array current, so the tables that follow and any run opened among them go into it.  The placeholder's `bush_root_tab` points at the placeholder of the enclosing run, and is NULL for an outermost run.  A FULL JOIN run also marks its nest `materialized_full_join` and records the placeholder on the nest as `materialized_full_join_tab`.  When the nest is a left side, `find_left_most_tab` returns that placeholder as the leftmost tab (section 8.3).

A run's array can have more entries than the run uses, since a run inside it takes one entry for two positions or more.  N1 in section 10.5 gets an array of three entries and uses two.

At the end of each position `Join_run_stack::finish_ended` closes every run that ends there, innermost first.  It sets `last_leaf_in_bush` on the current entry, narrows the run's `end` to the entries used, and makes the placeholder the current entry.  When the enclosing run ends at the same position, the placeholder then becomes the last entry of that run in turn.  In section 10.5, the end of position 2 closes N2, the end of position 3 closes N1, and the end of position 4 closes the semi-join run.

### 11.4  Building and filling the temporary table for a FULL JOIN nest {#11.4-building-and-filling-the-temporary-table-for-a-full-join-nest}

`Full_join_mat_info` is the FULL JOIN counterpart of `SJ_MATERIALIZATION_INFO`.  It holds the temporary table and its `TMP_TABLE_PARAM`, the list of the nest columns the table stores, the `Copy_field` array that copies a row back into those columns, and a flag saying whether the nest has been computed in this execution.  The placeholder reaches it as `bush_children.mat`.

`make_outerjoin_info` calls `setup_full_join_materialization` for each FULL JOIN placeholder, in the same loop that calls `setup_sj_materialization_part1` for each semi-join placeholder.  Both run there, before the rest of `make_outerjoin_info`, because what follows reads `tab->table` and its `pos_in_table_list` for every entry, and a placeholder has no table until its temporary table exists.  The temporary table is named `full-join`.

The temporary table gets every column of the nest's tables that the optimizer marked as read, a superset of the columns referenced outside the nest, which `collect_full_join_nest_cols` gathers.  The collection descends into nested runs, so the temporary table stores values rather than references to tables.  When no column of the nest is read, `setup_full_join_materialization` gives the table one constant column, as `create_dummy_tmp_table` does.

A materialized semi-join removes duplicate rows and drops a row with a NULL.  Neither is right for a FULL JOIN nest, so the `create_tmp_table` call in `setup_full_join_materialization` asks for neither.

- Duplicate rows stay.  `end_full_join_materialize` writes every row it receives.  The enclosing join is an ordinary join over the nest's result, and a duplicate row of the nest matches as many times as it occurs.  
- A row with a NULL stays, since `end_full_join_materialize` does not test for one.  A nest containing an outer join produces null complemented rows that are part of the result, and the run exists to produce them inside the nest (section 11.1).

The nest is computed on first access, once per execution.  `join_tab_execution_startup` runs the join over the nest's tables with `sub_select` and then calls it again with end of records, which flushes any strategy that buffers rows.  `setup_full_join_materialization_scan` installs `end_full_join_materialize` on the last entry of the run, so the nest's rows go to the temporary table and not on to the enclosing join.  At the start of each execution `clear_sj_tmp_tables` clears the flag saying the nest has been computed, next to the same reset for materialized semi-joins.  The temporary tables go on `JOIN::sj_tmp_tables`, where the executor frees them with the others.

### 11.5  Reading the row back {#11.5-reading-the-row-back}

The enclosing join always scans the temporary table, which has no key, with the `join_init_read_record` that `setup_full_join_materialization_scan` installs.  Each column goes back into the field of the nest table it came from, through the `Copy_field` array the same function builds, so a condition outside the nest can keep naming that table as the query wrote it.

A copy loses two states, and `read_record_func_for_full_join_nest` restores both.

**A NULL arriving at a column declared NOT NULL.**  Such a field has no null bit.  It can read as NULL only through `TABLE::null_row`, which says the whole row was null complemented.  A copy would store a zero and raise a truncation warning.  `Copy_field::set_restoring_null_row` installs a copy function that sets `null_row` on the destination's table instead.

**Whether the table has a current row.**  The enclosing join never reads the nest's tables, so their `TABLE::status` is whatever the last read inside the nest left there.  Code that consults it can treat the row as absent, and `Item_equal::val_bool` then skips the field and reports the equality as true.  `read_record_func_for_full_join_nest` therefore sets the status of each table it copied into to zero or to `STATUS_NULL_ROW` according to `null_row`, the pairing that `mark_as_null_row` and `unmark_as_null_row` maintain.

When an enclosing outer join null complements the nest's placeholder, `evaluate_null_complemented_join_record` calls `mark_table_list_as_null_row` for it, so the nest's own tables are marked as null rows along with the temporary table.

### 11.6  The isolation rules {#11.6-the-isolation-rules}

While the nest is computed no table outside it has a current row, since `join_tab_execution_startup` runs the nest's join alone.  Four rules follow.

- **No condition on a table inside the nest may name a table outside it.**  `make_join_select` walks the plan with a `Join_tab_walk`.  On entering a table's outermost FULL JOIN run, it sets aside the map of tables read so far with `Join_tab_walk::set_aside` and starts again from the const tables.  At the run's placeholder `tables_set_aside` returns the saved map, the placeholder gets the conditions that read tables both inside and outside the run, and the two maps are merged.  A materialized semi-join run is handled the same way.  The walk keeps the saved maps on a stack because a FULL JOIN run inside a semi-join run saves a second map while the semi-join's map is still saved, as in section 10.5.  With a single slot the FULL JOIN run's map would overwrite the semi-join's, and the conditions due at the semi-join's placeholder would be lost.  
- **No ref access from inside the nest may reference a table outside it.**  `are_tables_local` enforces this.  
- **An equality class that spans the boundary splits at it.**  `Item_equal::get_first` picks a substitute for a field inside such a nest only from a constant or from a field of the same nest, since anything else has no current row.  `embedding_materialized_nest` finds which materialized nest, if any, a field is in.  
- **An outer join scope from outside the nest stops at it.**  `make_outerjoin_info` does not walk out of a materialized FULL JOIN nest.  The enclosing join reads no table while the nest is computed, and it null complements the nest at the placeholder.  The nest's tables are also in their own JOIN\_TAB array, and several walks step from `first_inner` or `last_inner` by pointer arithmetic, which works only within one array.

Because runs nest, the first three rules have to choose which run is the boundary, and they do not all choose the same one.  Each walks `bush_root_tab` out from the table.

`make_join_select` and `embedding_materialized_nest` use the table's outermost run, because the enclosing join computes that run as one unit.

`are_tables_local` uses the innermost run.  It bounds a ref access built for one table, and of the runs around that table the innermost is computed first.

### 11.7  Conditions at the boundary {#11.7-conditions-at-the-boundary}

A materialized FULL JOIN nest leaves three kinds of condition for `make_join_select` and the FULL JOIN attachment after it to place.

**The nest's own join condition.**  `simplify_joins` moved the inner join ON expressions into the enclosing FULL JOIN's ON expression, which the join checks only once it has positioned the whole nest.  The nest is computed before that, and without its own condition it would produce the cross product of its tables.  The condition saved in `fj_inner_cond` is restored for each execution (section 6.3), and `attach_full_join_nest_conds` attaches it to the last entry of the run, the first point inside the run at which every table of the nest has a current row.

**WHERE predicates over the nest alone.**  Condition attachment gives each conjunct of the WHERE clause to the last entry, in join order, that reads a table the conjunct references.  Every table such a predicate references is inside the nest, so the predicate would go inside the nest and filter the rows the temporary table receives.  A nest row it drops is a row the FULL JOIN cannot match, so a left table row that would have matched it comes out null complemented, and a WHERE clause that accepts NULLs passes that row on.  `lift_full_join_nest_where` moves such predicates from the WHERE clause into the descriptor's `nest_where`, and `attach_full_join_nest_where` puts them on the nest's placeholder under the found match guard.  The placeholder is the first place the predicate sees the row the query returns, and the guard keeps a rejection there from turning a right side row that did match into a right only row.

**The enclosing ON expression.**  It contributes no access path for the nest, since `get_sargable_cond` gives range analysis `fj_inner_cond` for the nest's tables (section 6.5).  `make_join_select` attaches it to the nest's placeholder under the `not_null_compl` guard, so it runs once the null complementing has happened.

### 11.8  EXPLAIN {#11.8-explain}

EXPLAIN prints a materialized FULL JOIN nest as `<derived>`, with no number.  The number in `<derivedN>` or `<subqueryN>` is the id of the select that produced the table, and the nest has no select of its own, so `JOIN_TAB::save_explain_data` leaves the number out.  The nest's tables report under the select id of the query block the nest is in.

```
MariaDB [fjdoc]> EXPLAIN SELECT * FROM (t1 JOIN t2 ON t1.a=t2.a)
    ->                   FULL JOIN t3 ON t1.a=t3.a;
+------+--------------+-----------+------+------+-------------+
| id   | select_type  | table     | type | rows | Extra       |
+------+--------------+-----------+------+------+-------------+
|    1 | SIMPLE       | <derived> | ALL  | 0    |             |
|    1 | SIMPLE       | t3        | ALL  | 3    | Using where |
|    1 | MATERIALIZED | t1        | ALL  | 3    |             |
|    1 | MATERIALIZED | t2        | ALL  | 3    |             |
+------+--------------+-----------+------+------+-------------+
```

`get_table_name_for_trace` names it the same way in the optimizer trace, since the temporary table does not exist yet when the trace records the chosen join order.

The EXPLAIN walk keeps one collector per depth of nesting.  It reaches a run's tables before the run's placeholder, so it can reach a depth before anything at the depths above it, and `make_explain_run_parents` creates the collectors of the enclosing runs before the table reports.  A run takes its select id from the enclosing run or query block.  The query of section 10.5 shows all three levels, with every nest table under the semi-join's select id.

```
+------+--------------+-------------+--------+---------------+--------------+---------+------+------+-------------+
| id   | select_type  | table       | type   | possible_keys | key          | key_len | ref  | rows | Extra       |
+------+--------------+-------------+--------+---------------+--------------+---------+------+------+-------------+
|    1 | PRIMARY      | t3          | ALL    | NULL          | NULL         | NULL    | NULL | 3    |             |
|    1 | PRIMARY      | <subquery2> | eq_ref | distinct_key  | distinct_key | 4       | func | 1    | Using where |
|    2 | MATERIALIZED | <derived>   | ALL    | NULL          | NULL         | NULL    | NULL | 0    |             |
|    2 | MATERIALIZED | t2          | ALL    | NULL          | NULL         | NULL    | NULL | 3    | Using where |
|    2 | MATERIALIZED | <derived>   | ALL    | NULL          | NULL         | NULL    | NULL | 0    |             |
|    2 | MATERIALIZED | t5          | ALL    | NULL          | NULL         | NULL    | NULL | 3    | Using where |
|    2 | MATERIALIZED | t1          | ALL    | NULL          | NULL         | NULL    | NULL | 3    |             |
|    2 | MATERIALIZED | t4          | ALL    | NULL          | NULL         | NULL    | NULL | 3    |             |
+------+--------------+-------------+--------+---------------+--------------+---------+------+------+-------------+
```

The rows come out one array at a time, each array before the arrays of the runs inside it.  The semi-join's array gives N1's `<derived>` and `t2`, N1's array gives N2's `<derived>` and `t5`, and N2's array gives `t1` and `t4`.

---

## 12\.  Edges and limits {#12.-edges-and-limits}

**Nothing models the cost of the second pass.**  `best_access_path` costs a FULL JOIN table as the LEFT JOIN pass reads it and adds nothing for the extra scan of the right side, so a plan with several FULL JOINs can be costed too low.  This affects plan choice and not correctness.

**Const table folding excludes FULL JOIN tables at four of the six sites that fold consts.**  A table the server could have read once stays an ordinary table instead.  The four sites that test `JOIN_TYPE_FULL` and decline fold an empty inner table of an outer join, a table with at most one row, a table with a null rejecting equijoin key, and a dependent table whose dependencies are all const.  A fifth site folds a table whose WHERE or ON expression is impossible, and it never sees a FULL JOIN table, because the impossible range state is cleared first (section 6.5).  The sixth site folds a table whose whole unique or primary key is bound to constants, and it does not exclude a FULL JOIN table.  `t2 FULL JOIN t1 ON t1.a = t2.b AND t1.a = 2`, with a primary key on `t1.a`, plans `t1` as `const` and still returns every row of `t1` from the second pass, since the pass replaces the plan's access with a full scan.

**No join buffering.**  Tables in or below a FULL JOIN get no join buffer, because the second pass needs a full scan of the right side.  `check_join_cache_usage` asks `is_in_full_join_scope` and refuses the cache.

**The `LEFT JOIN ... UNION ... RIGHT JOIN` oracle gives extra rows for chained FULL JOINs.**  Section 8.7 explains why.  For those cases the recorded result, checked against PostgreSQL, is the oracle.

---

## 13\.  Future optimization opportunities {#13.-future-optimization-opportunities}

**Give the second pass a cost.**  `best_access_path` has no term for the extra scan of the right side.  A FULL JOIN therefore costs the same as the LEFT JOIN, and a query with several of them can report a cost well below its real cost.  A term would go where the pass runs, which by section 8.3 is the end of the scan of the leftmost table of the left side.

**Narrow the join buffering ban.**  `is_in_full_join_scope` refuses a join cache to a FULL JOIN table and to every table nested below one at any depth.  `a1 FULL JOIN a2 ON a1.x = a2.x, big, b1 FULL JOIN b2 ON b1.y = b2.y` gives a buffer to `big` alone, where the same query written with LEFT JOINs buffers four tables.

**Make contiguity a property of each FULL JOIN rather than of the whole query.**  `full_join_nest_tables` is one bitmap of every table of every FULL JOIN in the query, and section 9 makes it one contiguity group.  Two FULL JOINs that share no table and no condition are therefore kept adjacent although they need not be.  The server refuses the hint `JOIN_ORDER(a1,a2,big,b1,b2)` on the query above as conflicting and honors the same hint on a similar LEFT JOIN.

**Resolve the const folding asymmetry.**  Four of the folding sites in `make_join_statistics` exclude a FULL JOIN table and the unique key site does not (section 12).  Either folding is compatible with the second pass, and four sites give up a table read for nothing, or it is not, and the unique key site should exclude FULL JOIN tables as well.

**Find the unmatched rows without scanning for them.**  `run_fj_null_complement_pass` scans the whole right side and drops the pushed rowid filter, whatever access the first pass used.  A selective first pass is therefore still followed by a full scan of the right side.  Listing the rows that never matched without that scan would remove the cost.

**Eliminate tables inside a right table nest.**  `eliminate_tables_for_list` tests `JOIN_TYPE_FULL` before it descends into a nest with an ON expression, so the outer joins inside a FULL JOIN's right table stay.  `t2 FULL JOIN (t1 LEFT JOIN t3 ON t3.pk = t1.a) ON t1.a = t2.a` reads `t3`, and the same query with its tables swapped eliminates it.
