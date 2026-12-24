#ifndef OPT_SUBQUERY_COND_COST_INCLUDED
#define OPT_SUBQUERY_COND_COST_INCLUDED
/*
   Copyright (c) 2026, MariaDB

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335  USA */

/*
  Collect the conjuncts of WHERE and ON conditions that contain subqueries
  executed for the rows of a join into JOIN::subquery_where_cond_costs and
  JOIN::subquery_on_cond_costs.

  @return true on out-of-memory
*/

bool collect_subquery_cond_costs(JOIN *join, table_map join_tables);


/*
  Cost of the subqueries in the conjuncts that are evaluated for the rows
  of a table in a join prefix (see JOIN::subquery_where_cond_costs and
  JOIN::subquery_on_cond_costs).

  A subquery is assumed to be evaluated after the other parts of the
  condition, that is, for the rows that pass them.
*/

class Subquery_cond_penalty
{
  /* Conjuncts in the table's attached condition */
  double attached_cost;

  /*
    Part of 'attached_cost' that goes into the scan filter with a join buffer
  */
  double scan_filter_cost;

  /*
    Cost of the ON conjuncts included in 'attached_cost' that are
    evaluated again when a row combination of the outer tables finds its
    first match in the inner tables.

    Example:
    t1 LEFT JOIN (t2, t3) ON ...
    For each row of t1, the executor reads t2 and t3 looking for matches.
    Without a join buffer, when the first matching (t2, t3) row for the current
    t1 row passes the conditions at t3, two things happen:
    - first_unmatched->found flips to true;
    - evaluate_join_record() re-evaluates the conditions of every inner table
      from t2 to t3. That's needed because the conditions guarded by the
      'found' flag are now active.

    'rechecked_cost' holds the ON conjuncts attached to this table
     that take part in that recheck.
  */
  double rechecked_cost;

  /*
    Part of 'rechecked_cost' of the outer joins where this table is the
    last inner table. With a join buffer on this table, these conjuncts are
    checked again on every match, not only on the first: for every buffered
    record that matches a row of this table, JOIN_CACHE::check_match()
    re-evaluates the conditions of all the inner tables (t2 to t3 in the
    example above)
  */
  double last_inner_rechecked_cost;

  /*
    Part of 'attached_cost' from the ON conjuncts that refer only to the
    outer tables of their outer join, when this table is the first inner
    table of that join. Such a conjunct goes to the precondition of the
    first inner table (JOIN_TAB::on_precond), which is evaluated once per
    row combination of the prefix before the table is read: if it is
    false, the inner tables are skipped and the row is NULL-complemented.
    The conjunct is also added to the attached condition of this table, so
    it is evaluated again for its rows ('attached_cost') and on the first
    match ('rechecked_cost').

    Example: t1 LEFT JOIN (t2, t3) ON t2.a = t1.a AND
                                     (SELECT ... WHERE x = t1.b) = 1
    The second conjunct refers only to t1. It is evaluated once per row of
    t1 before t2 is read, then for every row of t2, and again on the
    first match.
  */
  double precond_cost;

  /*
    Whether the table is an inner table of an outer join: then its scan
    filter is made from the ON condition only, and the conjuncts in it are
    checked again for each row combination
  */
  bool is_inner_of_outer_join;

  /* Row combinations of the prefix before this table */
  double prefix_rows;

  /* Rows that pass the conditions on the table and constants */
  double filtered_rows;

  /* Fraction of the rows of the table that pass these conditions */
  double filtered_selectivity;

public:
  /* @return false if no subquery is evaluated for the rows of the table */
  bool init(JOIN *join, JOIN_TAB *s, table_map remaining_tables,
            double prefix_rows_arg, uint use_cond_selectivity);

  /*
    @param use_join_buffer  Whether the access method uses a join buffer
    @param refills          Number of join buffer refills
    @param fanout           Rows of the table that pass the cheap conditions
                            per row combination of the prefix
  */
  double cost(bool use_join_buffer, double refills, double fanout) const;

  /*
    @return Rows that pass the conditions on the table and constants, out of
            'rows' read by an access method that uses none of them
  */
  double filtered(double rows) const { return rows * filtered_selectivity; }
};

#endif /* OPT_SUBQUERY_COND_COST_INCLUDED */
