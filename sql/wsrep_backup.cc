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

#include "mariadb.h"
#include "sql_class.h"
#include "wsrep_backup.h"
#include "debug_sync.h"
#include "wsrep_mysqld.h"
#include "wsrep_server_state.h"
#include "wsrep_sst.h"

/**
  Mark the holder, wake the BF threads that wait for its backup lock, and
  pause the provider. The pause waits for these BF threads: see
  wsrep_handle_mdl_conflict().

  @param thd     backup lock holder
  @param ticket  its backup lock
  @param desync  desync the node before the pause

  @return pause seqno, undefined on failure
*/
static wsrep::seqno wsrep_backup_pause(THD *thd, MDL_ticket *ticket,
                                       bool desync)
{
  Wsrep_server_state &server_state= Wsrep_server_state::instance();
  thd->wsrep_backup_paused= true;
  ticket->reschedule_waiters();
  wsrep::seqno seqno= desync ? server_state.desync_and_pause()
                             : server_state.pause();
  if (seqno.is_undefined())
    thd->wsrep_backup_paused= false;
  return seqno;
}


bool wsrep_backup_stage_pause(THD *thd, MDL_ticket *ticket,
                              backup_stages stage)
{
  DBUG_ASSERT(stage == BACKUP_WAIT_FOR_FLUSH || stage == BACKUP_LOCK_COMMIT);
  DBUG_ASSERT(stage != BACKUP_WAIT_FOR_FLUSH || !thd->wsrep_backup_paused);

  if (!WSREP_NNULL(thd) || thd->wsrep_backup_paused)
    return false;

  const bool sst_donor=
    Wsrep_server_state::instance().state() == Wsrep_server_state::s_donor &&
    !strcmp(wsrep_sst_method, "mariabackup");

  if (stage == BACKUP_WAIT_FOR_FLUSH)
  {
    const bool bf_mode= wsrep_check_mode(WSREP_MODE_BF_MARIABACKUP);
    if (bf_mode || sst_donor)
    {
      WSREP_INFO("Server not desynched from group at BLOCK_DDL because %s "
                 "is used.",
                 bf_mode ? "WSREP_MODE_BF_MARIABACKUP" : wsrep_sst_method);
      return false;
    }
    if (wsrep_backup_pause(thd, ticket, true).is_undefined())
      return true;
    WSREP_INFO("Server desynched from group during BACKUP STAGE BLOCK_DDL.");
    DEBUG_SYNC(thd, "wsrep_backup_stage_after_desync_and_pause");
    return false;
  }

  if (sst_donor)
    return false;
  if (wsrep_backup_pause(thd, ticket, true).is_undefined())
    return true;
  WSREP_INFO("Server desynched from group during BACKUP STAGE BLOCK_COMMIT.");
  DEBUG_SYNC(thd, "wsrep_backup_stage_commit_after_desync_and_pause");
  /* BLOCK_DDL did not pause: see wsrep_backup.h, section 5 */
  if (thd->wsrep_backup_conflict)
  {
    WSREP_WARN("BACKUP STAGE BLOCK_COMMIT failed: a replicated DDL or "
               "non-transactional write waited for the backup lock. The "
               "backup does not contain it.");
    wsrep_backup_resume(thd);
    return true;
  }
  return false;
}


bool wsrep_ftwrl_pause(THD *thd, MDL_ticket *ticket)
{
  const auto state= Wsrep_server_state::instance().state();
  if (state != Wsrep_server_state::s_donor && !WSREP_NNULL(thd))
    return false;

  wsrep::seqno seqno=
    wsrep_backup_pause(thd, ticket, state == Wsrep_server_state::s_synced);
  WSREP_INFO("Server paused at: %lld", seqno.get());
  if (seqno.get() >= 0)
    wsrep_locked_seqno= seqno.get();
  DEBUG_SYNC(thd, "wsrep_global_read_lock_block_commit_after_pause");
  return seqno.is_undefined();
}


void wsrep_backup_resume(THD *thd)
{
  if (!thd->wsrep_backup_paused)
    return;

  THD_STAGE_INFO(thd, stage_waiting_flow);
  WSREP_DEBUG("wsrep_backup_resume: waiting for flow control for %s",
              wsrep_thd_query(thd));
  Wsrep_server_state::instance().resume_and_resync();
  wsrep_locked_seqno= WSREP_SEQNO_UNDEFINED;
  thd->wsrep_backup_paused= false;
}
