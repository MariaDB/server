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
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335
   USA */


/**
  @file

  What the parallel query gate writes to the optimizer trace: why a query was
  refused the workers, and which table was chosen for, or declined, a
  parallel scan. The decisions themselves are in sql_parallel_planner.cc.
*/


#include "mariadb.h"
#include "sql_priv.h"
#include "sql_select.h"
#include "opt_trace.h"
#include "sql_parallel_workers.h"


/**
  @brief
  decline to parallel scan join because...
*/

bool pwt_decline(JOIN *join, bool trace, const char *why)
{
  DBUG_PRINT("info", ("parallel scan declined: %s", why));
  if (trace && unlikely(join->thd->trace_started()) &&
      join->thd->variables.parallel_worker_threads > 0)
  {
    Json_writer_object trace_pscan(join->thd);
    trace_pscan.add("parallel_scan_declined_because", why);
  }
  return false;
}


/**
  @brief
  decline to parallel scan a table because...
*/

bool pwt_decline_tab(JOIN *join, bool trace, JOIN_TAB *tab, const char *why)
{
  char buf[256];
  my_snprintf(buf, sizeof(buf), "%s %s",
              tab->table ? tab->table->alias.c_ptr() : "?", why);
  return pwt_decline(join, trace, buf);
}


/**
  @brief
    Record that the plan's driving table was chosen for a parallel scan.
*/

void pwt_trace_chosen(JOIN *join, JOIN_TAB *first)
{
  if (likely(!join->thd->trace_started()))
    return;
  Json_writer_object trace_pscan(join->thd);
  trace_pscan.add("chosen_for_parallel_scan", first->table->alias.c_ptr());
  /*
    What the workers will divide: the whole clustered index, or the key
    intervals of the range scan. The two are partitioned the same way, but
    which one it is decides whether the chunk boundaries are bounded by the
    range, so say so rather than leaving it to be inferred from the access
    method shown elsewhere in the trace.
  */
  trace_pscan.add("range_scan", first->select && first->select->quick != NULL);
}


/**
  @brief
    Record that the plan runs serially.

  @param first  the driving table, or NULL for a plan whose tables are all
                constant.
*/

void pwt_trace_declined(JOIN *join, JOIN_TAB *first)
{
  if (likely(!join->thd->trace_started()) ||
      join->thd->variables.parallel_worker_threads == 0)
    return;
  Json_writer_object trace_pscan(join->thd);
  trace_pscan.add("parallel_scan_declined",
                  first ? first->table->alias.c_ptr() : "");
  /*
    Which check objected is not decided here: each one says so itself, through
    pwt_decline(), at the point it fires. This only names the table the
    question was asked about, and covers the one case that reaches here having
    asked nothing -- a plan whose tables are all constant.
  */
  if (!first)
    trace_pscan.add("parallel_scan_declined_because",
                    "there is no table to divide");
}
