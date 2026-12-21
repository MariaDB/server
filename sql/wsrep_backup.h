/* Copyright (c) 2026, MariaDB plc

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA */

#ifndef WSREP_BACKUP_H
#define WSREP_BACKUP_H

/*
  Galera: backup locks, FLUSH TABLES WITH READ LOCK and the provider pause
  ========================================================================

  A holder is a session that runs FLUSH TABLES WITH READ LOCK (FTWRL) or
  BACKUP STAGE. On a Galera node, two mechanisms hold writes for a
  holder:

  - Backup locks (MDL_key::BACKUP), as without Galera.
  - The provider pause. It holds the write sets that the provider orders.

  Section 2 tells which mechanism holds each write. Sections 5 and 6 give
  the rules that prevent deadlocks between the two mechanisms.

    1. Backup locks
    2. Writes, and what holds them
    3. Provider pause and desync
    4. When a holder pauses
    5. BF threads and backup locks
    6. Order of lock, pause, resume and release


  1. Backup locks
  ---------------

  A holder has one backup lock ticket. It upgrades the ticket stage by
  stage:

  - BACKUP STAGE: START, FLUSH, WAIT_FLUSH, WAIT_DDL, WAIT_COMMIT.
    BACKUP STAGE BLOCK_DDL takes WAIT_FLUSH, then WAIT_DDL.
  - FTWRL: FTWRL1, then FTWRL2.

  The lock names below are MDL_BACKUP_<name>.

  Excerpt of the matrices of MDL_lock::MDL_backup_lock in mdl.cc: can a
  write lock be granted while a holder lock is active?

     Request  | Type of active backup lock  |
      type    | S0  S1  S2  S3  S4  F1  F2  |
    ----------+-----------------------------+
    D         |  +   -   -   -   -   -   -  |
    TD        |  +   +   +   +   +   -   -  |
    SD        |  +   +   +   +   -   -   -  |
    DDL       |  +   +   +   -   -   -   -  |
    ALTER_COP |  +   +   +   +   +   -   -  |
    COMMIT    |  +   +   +   +   -   +   -  |

  S0 START, S1 FLUSH, S2 WAIT_FLUSH, S3 WAIT_DDL, S4 WAIT_COMMIT,
  F1 FTWRL1, F2 FTWRL2, D DML, TD TRANS_DML, SD SYS_DML.
  "+": the request can be granted. "-": the request waits.

  The matrix for pending locks has the same cells for these rows. So a
  pending holder lock blocks a new write, as a granted one does. BF
  threads skip this check (section 5).

  Write locks:

    +------------+--------------------------------------------------------+
    | Write lock | Taken by                                               |
    +------------+--------------------------------------------------------+
    | DML        | A write to a user table without online backup, for     |
    |            | example MyISAM                                         |
    +------------+--------------------------------------------------------+
    | TRANS_DML  | A write to a user table with online backup: InnoDB,    |
    |            | Aria with TRANSACTIONAL=1 and PAGE_CHECKSUM=1          |
    +------------+--------------------------------------------------------+
    | SYS_DML    | A write to a system table, for example a privilege     |
    |            | table                                                  |
    +------------+--------------------------------------------------------+
    | DDL        | DDL                                                    |
    +------------+--------------------------------------------------------+
    | ALTER_COPY | ALTER TABLE while it copies rows. It downgrades DDL to |
    |            | ALTER_COPY.                                            |
    +------------+--------------------------------------------------------+
    | COMMIT     | A commit that the provider does not order (section 2)  |
    +------------+--------------------------------------------------------+

  A write takes DML, TRANS_DML or SYS_DML when it opens the table
  (open_table()). It keeps the lock until the statement ends. An
  autocommit statement commits before it ends, so it keeps the lock
  during the commit.


  2. Writes, and what holds them
  ------------------------------

  The provider orders a commit when the transaction has a write set, or
  when an applier commits a write set (wsrep_run_commit_hook()). Such a
  commit does not take MDL_BACKUP_COMMIT. Only the provider pause holds
  it. All other commits take MDL_BACKUP_COMMIT in ha_commit_trans(),
  except the one case below the table.

    +-------------------------------+-------------------+--------------------+
    | Write                         | Table open or DDL | Commit             |
    +-------------------------------+-------------------+--------------------+
    | Local transaction with a      | backup lock       | provider pause     |
    | write set, for example InnoDB |                   |                    |
    +-------------------------------+-------------------+--------------------+
    | Local write without a write   | backup lock       | MDL_BACKUP_COMMIT  |
    | set, for example Aria         |                   |                    |
    | TRANSACTIONAL=1 that is not   |                   |                    |
    | replicated                    |                   |                    |
    +-------------------------------+-------------------+--------------------+
    | Local or applied TOI: DDL,    | backup lock, with | MDL_BACKUP_COMMIT, |
    | GRANT, REPLICATE_MYISAM,      | the BF rules (*)  | with the BF rules  |
    | REPLICATE_ARIA                |                   |                    |
    +-------------------------------+-------------------+--------------------+
    | Applied write set             | backup lock, with | provider pause     |
    |                               | the BF rules      |                    |
    +-------------------------------+-------------------+--------------------+
    | Write in a session with       | backup lock       | MDL_BACKUP_COMMIT  |
    | wsrep_on=OFF                  |                   |                    |
    +-------------------------------+-------------------+--------------------+

  The BF rules are in section 5.

  (*) A local DDL or GRANT begins TOI, then takes its backup lock. A
  local REPLICATE_MYISAM or REPLICATE_ARIA write takes its DML lock, then
  begins TOI. The BF rules apply only to the locks that a write takes
  after it begins TOI.

  A write to an engine that does not register in the transaction, for
  example MyISAM, takes MDL_BACKUP_COMMIT only with log_bin=ON. Then the
  binary log registers for its rows. With log_bin=OFF,
  wsrep_check_if_binlog_row() keeps its rows out of the emulated binary
  log. ha_commit_trans() then returns before the commit lock, and the DML
  lock is the only backup lock of the write.

  A holder that does not pause does not hold provider-ordered commits.
  Local and applied InnoDB commits then continue at all stages.

  Why a provider-ordered commit does not take MDL_BACKUP_COMMIT:
  ha_commit_trans() takes the commit lock before the commit replicates.
  If a local commit took the lock, it would keep the lock while it waits
  in the provider order. This deadlocks with FTWRL:

    1. FTWRL takes FTWRL1.
    2. An applier waits for FTWRL1 (TRANS_DML).
    3. A local commit takes COMMIT. FTWRL1 does not block it. The commit
       is after the applier in the provider order. It waits for the
       applier.
    4. FTWRL requests FTWRL2. FTWRL2 waits for the local commit.
    5. FTWRL pauses only after it gets FTWRL2. So none of the three can
       continue.

  An applier commits in the provider order. If it waited for COMMIT, the
  write sets after it would wait too (section 3).

  Test: galera_ftwrl_ordered_commit.


  3. Provider pause and desync
  ----------------------------

  Pause (wsrep::server_state::pause()):

  - The provider takes a seqno for the pause. The write sets before it
    apply and commit before pause() returns.
  - The write sets after it, local and received, wait in the provider
    until the resume. This includes the certification of a local commit
    and the begin of a local TOI.
  - The node still receives write sets. Its receive queue grows.
  - Only one pause can be active. Another pause() waits for the resume.

  Desync (desync_and_pause(), resume_and_resync()):

  - desync_and_pause() desyncs, then pauses. If the desync fails, the
    node pauses without a desync.
  - A desynced node does not send flow control, unless
    gcs.sync_donor=YES. The cluster continues while the node is paused.
  - A paused node that is not desynced sends flow control when its
    receive queue is full. The cluster then stops until the resume.
  - resume_and_resync() resyncs only if the pause desynced the node.
    After the resync, the node applies its queue and becomes SYNCED.

  A local TOI on a paused node:

  - If the pause desynced the node, wsrep_TOI_begin() fails at once with
    ER_UNKNOWN_COM_ERROR (MDEV-22051).
  - Else the TOI waits in the provider until the resume.

  A BF thread that waits for a backup lock has the effect of a pause: the
  write sets after it in the provider order cannot commit before it.


  4. When a holder pauses
  -----------------------

  Below, wsrep_on=ON means the session variable with a provider loaded
  (WSREP_NNULL()). The node states are those of Wsrep_server_state.

  FTWRL can pause after it takes FTWRL2 (wsrep_ftwrl_pause()):

    +------------+-----------+------------------------+
    | Node state | wsrep_on  | FTWRL                  |
    +------------+-----------+------------------------+
    | SYNCED     | ON        | desyncs and pauses     |
    +------------+-----------+------------------------+
    | DONOR      | ON or OFF | pauses, no desync      |
    +------------+-----------+------------------------+
    | other      | ON        | pauses, no desync      |
    +------------+-----------+------------------------+
    | not DONOR  | OFF       | does not pause         |
    +------------+-----------+------------------------+

  BACKUP STAGE can pause at two points (wsrep_backup_stage_pause()). When
  it pauses, it desyncs.

    +-------------------------+------------------------------------------+
    | Point                   | Pauses, unless one of these is true      |
    +-------------------------+------------------------------------------+
    | BLOCK_DDL: after        | - wsrep_on=OFF                           |
    | WAIT_FLUSH, before      | - node state DONOR, and                  |
    | WAIT_DDL                |   wsrep_sst_method=mariabackup           |
    |                         | - wsrep_mode has BF_ABORT_MARIABACKUP    |
    +-------------------------+------------------------------------------+
    | BLOCK_COMMIT: after     | - wsrep_on=OFF                           |
    | WAIT_COMMIT             | - node state DONOR, and                  |
    |                         |   wsrep_sst_method=mariabackup           |
    |                         | - the holder paused at BLOCK_DDL         |
    +-------------------------+------------------------------------------+

  So by default, BACKUP STAGE pauses at BLOCK_DDL (MDEV-23080). With
  BF_ABORT_MARIABACKUP, it pauses at BLOCK_COMMIT (MDEV-26391,
  MDEV-33211). On a donor with wsrep_sst_method=mariabackup, it does not
  pause (MDEV-33211). This applies to all sessions, not only to the SST.

  If the pause fails, BACKUP STAGE fails with ER_BACKUP_STAGE_FAILED.
  FTWRL continues without the pause. BLOCK_COMMIT also fails after its
  pause if the backup misses a BF write (section 5).

  UNLOCK TABLES, BACKUP STAGE END and a disconnect (THD::cleanup()) call
  wsrep_backup_resume(). BLOCK_DDL also calls it if WAIT_DDL fails after
  the pause (test: galera_backup_block_ddl_timeout). If the holder
  paused, it resumes. If the pause desynced the node, it also resyncs.


  5. BF threads and backup locks
  ------------------------------

  TOI and applier threads are BF threads. When a BF thread requests a
  backup lock:

  1. It does not wait behind pending requests
     (MDL_lock::can_grant_lock()). Reason: a pending holder lock can wait
     for a local commit. The local commit can wait for the BF thread in
     the provider order. Cost: a pending FTWRL waits while the DML locks
     of parallel appliers overlap. BACKUP STAGE does not conflict with
     InnoDB DML.
  2. A holder that paused does not block it (wsrep_handle_mdl_conflict(),
     THD::wsrep_backup_paused). Reason: the pause waits for the BF thread.
  3. Else it waits until the holder releases the lock.

  With BF_ABORT_MARIABACKUP, in case 3 wsrep_handle_locked() also calls
  wsrep_abort_thd() for a BACKUP STAGE holder. This aborts only an active
  wsrep transaction. A holder that waits between two BACKUP STAGE
  statements has none. So the holder continues and the BF thread waits.

  A BF thread in case 3 holds the write sets after it (section 3). So
  these holders can hold write sets, without a pause:

  - FTWRL, before it pauses, or when it does not pause.
  - BACKUP STAGE FLUSH.
  - BACKUP STAGE BLOCK_DDL, before it pauses, or with
    BF_ABORT_MARIABACKUP.
  - BACKUP STAGE that does not pause.

  If the node is not desynced, flow control can then stop the cluster.

  With BF_ABORT_MARIABACKUP, BLOCK_DDL does not pause. A BF DDL or
  non-transactional write that the holder blocks (DDL or DML lock)
  waits. When BLOCK_COMMIT pauses, the write gets the lock and commits.
  mariabackup copied the .frm and non-transactional files before, so
  the backup does not contain the write. wsrep_handle_mdl_conflict()
  sets THD::wsrep_backup_conflict for each such request. BLOCK_COMMIT
  checks it after its pause, because the pause can let more such writes
  through. If it is set, BLOCK_COMMIT resumes and fails. backup_start()
  clears it. Test: galera_backup_block_commit_bf_conflict.


  6. Order of lock, pause, resume and release
  -------------------------------------------

  Lock, then pause. The holder takes its backup lock, then calls
  wsrep_backup_stage_pause() or wsrep_ftwrl_pause(). If the holder
  pauses (section 4), these set THD::wsrep_backup_paused and grant the
  lock to the BF threads that wait for it
  (MDL_ticket::reschedule_waiters()). Then they pause. The pause waits
  for these BF threads.

  Why not pause first: during a pause, a local write can keep a backup
  lock while it waits in the provider. For example, an autocommit InnoDB
  statement keeps TRANS_DML while its commit waits for certification. A
  REPLICATE_MYISAM write keeps DML while it begins TOI. If the holder
  paused first, its lock request would wait for such a write. The write
  would wait for the resume.

  BLOCK_DDL pauses before it takes WAIT_DDL. A TOI DDL begins TOI before
  it takes its DDL lock, so it does not keep the DDL lock while it waits
  in the provider. CREATE TABLE ... SELECT is not TOI. It keeps its DDL
  lock while its commit waits for certification. If it takes the DDL
  lock before WAIT_DDL and commits after the pause, BLOCK_DDL waits until
  lock_wait_timeout or a kill. Then BLOCK_DDL fails and resumes, and the
  CTAS commits. Test: galera_backup_block_ddl_ctas.

  Resume, then release. UNLOCK TABLES and BACKUP STAGE END call
  wsrep_backup_resume() before they release the backup lock. Reason: a
  local REPLICATE_MYISAM or REPLICATE_ARIA write that waits for the lock
  begins TOI when it gets the lock. If the pause desynced the node, the
  TOI fails (section 3). Test: galera_backup_unlock_resume.

  The holder state stays set until the release: the FTWRL state for
  UNLOCK TABLES, THD::current_backup_stage for BACKUP STAGE END. So a BF
  thread that requests a conflicting lock after the resume waits for the
  release (section 5, case 3). If the state were cleared first,
  wsrep_handle_mdl_conflict() would send KILL_QUERY_HARD to the holder.
  Test: galera_backup_end_applier_wait.
*/

#ifdef WITH_WSREP

#include "backup.h"                             // backup_stages

class THD;
class MDL_ticket;

/**
  Pause the provider for BACKUP STAGE, if this point pauses (section 4).
  BLOCK_DDL: call it after WAIT_FLUSH, before WAIT_DDL. BLOCK_COMMIT:
  call it after WAIT_COMMIT.

  @param thd     backup lock holder
  @param ticket  its backup lock
  @param stage   BACKUP_WAIT_FOR_FLUSH (BLOCK_DDL) or BACKUP_LOCK_COMMIT

  @retval false  success, or this point does not pause
  @retval true   the pause failed
*/
bool wsrep_backup_stage_pause(THD *thd, MDL_ticket *ticket,
                              backup_stages stage);

/**
  Pause the provider for FTWRL, if the holder pauses (section 4). Call it
  after MDL_BACKUP_FTWRL2 is taken.

  @param thd     FTWRL holder
  @param ticket  its backup lock

  @retval false  success, or the holder does not pause
  @retval true   the pause failed
*/
bool wsrep_ftwrl_pause(THD *thd, MDL_ticket *ticket);

/**
  Resume the provider, and resync if the pause desynced the node. Call it
  before the backup lock is released. It does nothing if the holder did
  not pause.

  @param thd  backup lock holder
*/
void wsrep_backup_resume(THD *thd);

#endif /* WITH_WSREP */
#endif /* WSREP_BACKUP_H */
