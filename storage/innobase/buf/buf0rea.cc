/*****************************************************************************

Copyright (c) 1995, 2017, Oracle and/or its affiliates. All Rights Reserved.
Copyright (c) 2015, 2023, MariaDB Corporation.

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation; version 2 of the License.

This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with
this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1335 USA

*****************************************************************************/

/**************************************************//**
@file buf/buf0rea.cc
The database buffer read

Created 11/5/1995 Heikki Tuuri
*******************************************************/

#include "univ.i"
#include <mysql/service_thd_wait.h>

#include "buf0rea.h"
#include "fil0fil.h"
#include "mtr0mtr.h"
#include "buf0buf.h"
#include "buf0flu.h"
#include "buf0lru.h"
#include "buf0buddy.h"
#include "buf0dblwr.h"
#include "page0zip.h"
#include "log0recv.h"
#include "trx0sys.h"
#include "os0file.h"
#include "srv0start.h"
#include "srv0srv.h"
#include "log.h"

TRANSACTIONAL_TARGET
bool buf_pool_t::page_hash_contains(const page_id_t page_id, hash_chain &chain)
	noexcept
{
  transactional_shared_lock_guard<page_hash_latch> g
    {page_hash.lock_get(chain)};
  return page_hash.get(page_id, chain);
}

/** Initialize a page for read to the buffer buf_pool. If the page is
(1) already in buf_pool, or
(2) if the tablespace has been or is being deleted,
then this function does nothing.
Sets the io_fix flag to BUF_IO_READ and sets a non-recursive exclusive lock
on the buffer frame. The io-handler must take care that the flag is cleared
and the lock released later.
@param page_id    page identifier
@param zip_size   ROW_FORMAT=COMPRESSED page size, or 0,
                  bitwise-ORed with 1 in recovery
@param chain      buf_pool.page_hash cell for page_id
@param block      preallocated buffer block (set to nullptr if consumed)
@param fix        whether to buffer-fix the block if the page already exists
@return pointer to the block
@retval nullptr in case of an error
@retval pointer to block | 1 if the page already exists in buf_pool
(buffer-fixed if fix holds, else nullptr | 1) */
static buf_page_t *buf_page_init_for_read(const page_id_t page_id,
                                          ulint zip_size,
                                          buf_pool_t::hash_chain &chain,
                                          buf_block_t *&block,
                                          bool fix) noexcept
{
  buf_page_t *bpage= !zip_size || (zip_size & 1) ? &block->page : nullptr;
  constexpr uint32_t READ_BUF_FIX{buf_page_t::READ_FIX + 1};
  page_hash_latch &hash_lock= buf_pool.page_hash.lock_get(chain);
  hash_lock.lock();
  buf_page_t *hash_page= buf_pool.page_hash.get(page_id, chain);
  if (hash_page)
  {
  page_exists:
    /* The page is already in the buffer pool. Only buffer-fix it for
    a caller that will access it. buf_page_create_low() may observe
    any buffer-fix on a page that is being allocated again. */
#if defined UNIV_DEBUG || defined ENABLED_DEBUG_SYNC
    uint32_t state;
#endif
    if (fix)
    {
#if defined UNIV_DEBUG || defined ENABLED_DEBUG_SYNC
      state=
#endif
        hash_page->fix();
      ut_ad(state >= buf_page_t::FREED);
    }
    else
    {
#ifdef ENABLED_DEBUG_SYNC
      state= hash_page->state();
#endif
      hash_page= nullptr;
    }
    hash_lock.unlock();
#ifdef ENABLED_DEBUG_SYNC
    if (buf_page_t::is_freed(state))
      DEBUG_SYNC_C("buf_page_init_for_read_freed");
#endif
    return reinterpret_cast<buf_page_t*>(uintptr_t(hash_page) | 1);
  }

  zip_size&= ~1;
  const uint16_t ssize= page_zip_des_t::calc_ssize(zip_size);

  if (UNIV_UNLIKELY(mysql_mutex_trylock(&buf_pool.mutex)))
  {
    hash_lock.unlock();
    mysql_mutex_lock(&buf_pool.mutex);
    hash_page= buf_pool.page_hash.get(page_id, chain);
    hash_lock.lock();
    if (UNIV_LIKELY_NULL(hash_page))
    {
    unlock_and_fix:
      mysql_mutex_unlock(&buf_pool.mutex);
      goto page_exists;
    }
  }

  if (UNIV_LIKELY(bpage != nullptr))
  {
    block= nullptr;
    reinterpret_cast<buf_block_t*>(bpage)->
      initialise(page_id, ssize, READ_BUF_FIX);
    /* x_unlock() will be invoked
    in buf_page_t::read_complete() by the io-handler thread. */
    bpage->lock.x_lock(true);
    /* Insert into the hash table of file pages */
    buf_pool.page_hash.append(chain, bpage);
    hash_lock.unlock();

    /* The block must be put to the LRU list, to the old blocks */
    buf_LRU_add_block(bpage, true/* to old blocks */);

    if (UNIV_UNLIKELY(zip_size))
    {
      /* buf_pool.mutex may be released and reacquired by
      buf_buddy_alloc(). We must defer this operation until after the
      block descriptor has been added to buf_pool.LRU and
      buf_pool.page_hash. */
      bpage->zip.data= static_cast<page_zip_t*>(buf_buddy_alloc(zip_size));

      /* To maintain the invariant
      block->in_unzip_LRU_list == block->page.belongs_to_unzip_LRU()
      we have to add this block to unzip_LRU
      after block->page.zip.data is set. */
      ut_ad(bpage->belongs_to_unzip_LRU());
      buf_unzip_LRU_add_block(reinterpret_cast<buf_block_t*>(bpage), TRUE);
    }
  }
  else
  {
    hash_lock.unlock();
    ut_ad(ut_is_2pow(zip_size));

    /* The ROW_FORMAT=COMPRESSED page must be allocated before the
    block descriptor bpage in order to avoid the invocation of
    buf_buddy_relocate_block() on uninitialized data. */
    bool lru= false;
    void *data= buf_buddy_alloc(zip_size, &lru);

    /* If buf_buddy_alloc() allocated storage from the LRU list,
    it released and reacquired buf_pool.mutex.  Thus, we must
    check the page_hash again, as it may have been modified. */
    if (UNIV_UNLIKELY(lru))
    {
      hash_page= buf_pool.page_hash.get(page_id, chain);
      if (UNIV_LIKELY_NULL(hash_page))
      {
        /* The block was added by some other thread. */
        buf_buddy_free(data, zip_size);
        hash_lock.lock();
        goto unlock_and_fix;
      }
    }

    bpage= static_cast<buf_page_t*>(ut_zalloc_nokey(sizeof *bpage));

    /* Because bpage is a compressed-only block descriptor, it cannot be
    passed to buf_pool.page_guess(), and therefore there is no risk of a
    a false match. Therefore, we can safely initialize bpage before
    acquiring hash_lock. */
    bpage->lock.init();
    bpage->init(READ_BUF_FIX, page_id, ssize);
    bpage->zip.data= static_cast<page_zip_t*>(data);
    bpage->lock.x_lock(true);

    hash_lock.lock();
    buf_pool.page_hash.append(chain, bpage);
    hash_lock.unlock();

    /* The block must be put to the LRU list, to the old blocks.
    The zip size is already set into the page zip */
    buf_LRU_add_block(bpage, true/* to old blocks */);
  }

  buf_pool.stat.n_pages_read++;
  ut_ad(!bpage || bpage->in_file());
  mysql_mutex_unlock(&buf_pool.mutex);
  return bpage;
}

inline ulonglong mariadb_measure() noexcept
{
#if (MY_TIMER_ROUTINE_CYCLES)
  return my_timer_cycles();
#else
  return my_timer_microseconds();
#endif
}

void buf_page_t::read_wait(trx_t *trx) noexcept
{
  ulonglong start= 0, *stats= nullptr;
  if (trx)
  {
    tpool::tpool_wait_begin();
    thd_wait_begin(trx->mysql_thd, THD_WAIT_DISKIO);
    if (ha_handler_stats *active= trx->active_handler_stats)
    {
      active->pages_read_count++;
      stats= &active->pages_read_time;
      start= mariadb_measure();
    }
  }
  lock.s_lock_nospin();
  ut_d(const uint32_t latched_state{state()});
  ut_ad(latched_state > FREED);
  ut_ad(latched_state < READ_FIX || latched_state > WRITE_FIX);
  if (trx)
  {
    tpool::tpool_wait_end();
    thd_wait_end(trx->mysql_thd);
    if (stats)
      *stats+= mariadb_measure() - start;
  }
}

/** Low-level function which reads a page asynchronously from a file to the
buffer buf_pool if it is not already there, in which case does nothing.
Sets the io_fix flag and sets an exclusive lock on the buffer frame. The
flag is cleared and the x-lock released by an i/o-handler thread.

@param[in] page_id	page id
@param[in] zip_size	0 or ROW_FORMAT=COMPRESSED page size
			bitwise-ORed with 1 to allocate an uncompressed frame
@param[out] err		nullptr for asynchronous; error code for synchronous:
			DB_SUCCESS if the page was successfully read,
			DB_SUCCESS_LOCKED_REC if the exists in the pool,
			DB_PAGE_CORRUPTED on page checksum mismatch,
			DB_DECRYPTION_FAILED if page post encryption checksum
			matches but after decryption normal page checksum
			does not match
@param[in,out] chain	buf_pool.page_hash cell for page_id
@param[in,out] space	tablespace
@param[in,out] block	preallocated buffer block
@param[in] thd		current_thd if sync
@return buffer-fixed block (*err may be set to DB_SUCCESS_LOCKED_REC)
@retval -1 if err==nullptr and an asynchronous read was submitted
@retval -2 if err==nullptr and the page exists in the buffer pool
@retval nullptr if the page was not successfully read (*err will be set) */
static
buf_page_t*
buf_read_page_low(
	const page_id_t		page_id,
	ulint			zip_size,
	dberr_t*		err,
	buf_pool_t::hash_chain&	chain,
	fil_space_t*		space,
	buf_block_t*&		block,
	THD*			thd = nullptr) noexcept
{
  if (buf_dblwr.is_inside(page_id))
  {
  fail:
    space->release();
    if (err)
      *err= DB_PAGE_CORRUPTED;
    return nullptr;
  }

  buf_page_t *bpage= buf_page_init_for_read(page_id, zip_size, chain, block,
                                            err != nullptr);
  if (UNIV_UNLIKELY(!bpage))
    goto fail;
  const bool exist(uintptr_t(bpage) & 1);
  bpage= reinterpret_cast<buf_page_t*>(uintptr_t(bpage) & ~uintptr_t{1});
  trx_t *const trx= thd ? thd_to_trx(thd) : nullptr;
  if (exist)
  {
    if (!err)
    {
      ut_ad(!bpage);
      bpage= reinterpret_cast<buf_page_t*>(-2);
    }
    else
    {
      uint32_t state{bpage->state()};
      ut_d(page_id_t id{bpage->id()});
      ut_ad(state > buf_page_t::FREED);
      if (state < buf_page_t::UNFIXED)
      {
      corrupted:
        ut_ad(id == page_id || id == page_id_t{~0ULL});
        bpage->unfix();
        bpage= nullptr;
        *err= DB_PAGE_CORRUPTED;
      }
      else if (!bpage->is_read_fixed(state))
        *err= DB_SUCCESS_LOCKED_REC;
      else
      {
        bpage->read_wait(trx);
        state= bpage->state();
        ut_d(id= bpage->id());
        bpage->lock.s_unlock();
        if (state < buf_page_t::UNFIXED)
          goto corrupted;
      }
    }

    space->release();
    return bpage;
  }

  ut_ad(bpage->in_file());

  void* dst= zip_size > 1 ? bpage->zip.data : bpage->frame;
  const size_t len= zip_size & ~1 ? zip_size & ~1 : srv_page_size;

  if (err != nullptr)
  {
    thd_wait_begin(thd, THD_WAIT_DISKIO);
    ha_handler_stats *const stats= trx ? trx->active_handler_stats : nullptr;
    const ulonglong start= stats ? mariadb_measure() : 0;
    auto fio= space->io(IORequest(IORequest::READ_SYNC),
                        os_offset_t{page_id.page_no()} * len, len, dst, bpage);
    *err= fio.err;
    thd_wait_end(thd);
    if (stats)
    {
      stats->pages_read_count++;
      if (start)
        stats->pages_read_time+= mariadb_measure() - start;
    }
    if (UNIV_LIKELY(*err == DB_SUCCESS))
    {
      *err= bpage->read_complete(*fio.node, recv_sys.recovery_on);
      if (*err)
        bpage= nullptr;
      space->release();
      return bpage;
    }
  }
  else if (UNIV_LIKELY(DB_SUCCESS ==
                       space->io(IORequest(IORequest::READ_ASYNC),
                                 os_offset_t{page_id.page_no()} * len, len,
                                 dst, bpage).err))
    return reinterpret_cast<buf_page_t*>(-1);

  recv_sys.free_corrupted_page(page_id, *space->chain.start);
  buf_pool.corrupted_evict(bpage, buf_page_t::READ_FIX + 1);
  return nullptr;
}

/** Acquire a buffer block. */
static buf_block_t *buf_read_acquire()
{
  return buf_LRU_get_free_block(have_no_mutex_soft);
}

/** Free a buffer block if needed.
@param block  block to be freed */
static void buf_read_release(buf_block_t *block) noexcept
{
  if (block)
  {
    mysql_mutex_lock(&buf_pool.mutex);
    buf_LRU_block_free_non_file_page(block);
    mysql_mutex_unlock(&buf_pool.mutex);
  }
}

ATTRIBUTE_NOINLINE
/** Free a buffer block if needed, and update the read-ahead count.
These are done in one critical section of buf_pool.mutex, because
that is a known contention point.
@param block  block to be freed
@param count  number of blocks that were read ahead
@return count*/
static size_t buf_read_release_count(buf_block_t *block, size_t count) noexcept
{
  if (block || count)
  {
    mysql_mutex_lock(&buf_pool.mutex);
    if (block)
      buf_LRU_block_free_non_file_page(block);
    if (count)
    {
      /* Read ahead is considered one I/O operation for the purpose of
      LRU policy decision. */
      buf_LRU_stat_inc_io();
      buf_pool.stat.n_ra_pages_read+= count;
    }
    mysql_mutex_unlock(&buf_pool.mutex);
  }

  if (count)
    if (THD *thd= current_thd)
      if (trx_t *trx= thd_to_trx(thd))
        if (ha_handler_stats *stats= trx->active_handler_stats)
          stats->pages_prefetched+= count;
  return count;
}

/** Apply a random read-ahead of pages.
@param space    tablespace
@param low      first page to attempt to read
@param high     last page to attempt to read */
void buf_read_ahead_random(fil_space_t *space, page_id_t low,
                           page_id_t high) noexcept
{
  const size_t space_zip_size{space->zip_size()};
  size_t count{0};

  for (page_id_t i= low; i < high; ++i)
  {
    if (space->is_stopping())
      break;
    buf_pool_t::hash_chain &chain= buf_pool.page_hash.cell_get(i.fold());
    if (buf_pool.page_hash_contains(i, chain))
      continue;

    size_t zip_size{space_zip_size};
    buf_block_t *block= nullptr;
    if (UNIV_LIKELY(!zip_size) || recv_recovery_is_on())
    {
      if (zip_size)
        zip_size|= 1;
      if (UNIV_UNLIKELY(!(block= buf_read_acquire())))
        /* No free block */
        break;
    }

    space->reacquire();
    if (reinterpret_cast<buf_page_t*>(-1) ==
        buf_read_page_low(i, zip_size, nullptr, chain, space, block))
    {
      ut_ad(!block);
      count++;
    }
    else
      buf_read_release(block);
  }

  if (count)
  {
    DBUG_PRINT("ib_buf", ("random read-ahead %zu pages from %s: %u",
               count, space->chain.start->name, low.page_no()));
    buf_read_release_count(nullptr, count);
  }
}

/** Read ahead a page if it is not yet in the buffer pool.
@param space    tablespace
@param page     page to read ahead */
void buf_read_ahead_one(fil_space_t *space, uint32_t page) noexcept
{
  if (srv_startup_is_before_trx_rollback_phase)
    return;
  buf_read_ahead_pages(space, st_::span<const uint32_t>(&page, 1));
}

buf_block_t *buf_read_page(const page_id_t page_id, dberr_t *err,
                           buf_pool_t::hash_chain &chain, bool unzip) noexcept
{
  fil_space_t *space= fil_space_t::get(page_id.space());
  dberr_t local_err;
  if (!err)
    err= &local_err;
  if (UNIV_UNLIKELY(!space))
  {
    sql_print_information("InnoDB: trying to read page "
                          "[page id: space=" UINT32PF
                          ", page number=" UINT32PF "]"
                          " in nonexisting or being-dropped tablespace",
                          page_id.space(), page_id.page_no());
    *err= DB_TABLESPACE_DELETED;
    return nullptr;
  }

  /* Our caller should already have ensured that the page does not
  exist in buf_pool.page_hash. */
  buf_block_t *block= nullptr;
  unsigned zip_size= space->zip_size();

  if (UNIV_LIKELY(!zip_size))
  {
  allocate_block:
    mysql_mutex_lock(&buf_pool.mutex);
    block= buf_LRU_get_free_block(have_mutex);
    mysql_mutex_unlock(&buf_pool.mutex);
  }
  else if (unzip)
  {
    zip_size|= 1;
    goto allocate_block;
  }

  buf_page_t *b= buf_read_page_low(page_id, zip_size, err, chain, space,
                                   block, current_thd);
  buf_read_release(block);
  return reinterpret_cast<buf_block_t*>(b);
}

void buf_read_page_background(const page_id_t page_id, fil_space_t *space,
                              trx_t *trx) noexcept
{
  ut_ad(!recv_recovery_is_on());
  buf_pool_t::hash_chain &chain= buf_pool.page_hash.cell_get(page_id.fold());
  if (buf_pool.page_hash_contains(page_id, chain))
  skip:
    space->release();
  else
  {
    buf_block_t *b= nullptr;
    ulint zip_size{space->zip_size()};
    if (UNIV_LIKELY(!zip_size) && UNIV_UNLIKELY(!(b= buf_read_acquire())))
      goto skip;
    buf_read_page_low(page_id, zip_size, nullptr, chain, space, b, nullptr);
    if (b || trx)
    {
      mysql_mutex_lock(&buf_pool.mutex);
      if (b)
        buf_LRU_block_free_non_file_page(b);
      if (UNIV_LIKELY(trx != nullptr))
      {
        buf_LRU_stat_inc_io();
        buf_pool.stat.n_ra_pages_read++;
      }
      mysql_mutex_unlock(&buf_pool.mutex);
    }
    if (!trx);
    else if (ha_handler_stats *stats= trx->active_handler_stats)
      stats->pages_prefetched++;
    /* buf_load() invokes this with trx=nullptr. In that case, we will
    not update any statistics; these deliberate page reads are not
    part of a normal workload and therefore should not affect the
    unzip_LRU heuristics. */
  }
}

/** Read ahead a number of pages.
@tparam compressed  whether the tablespace is ROW_FORMAT=COMPRESSED
@param space        tablespace
@param pages        pages to read ahead
@return number of read requests posted */
template<bool compressed>
static size_t buf_read_ahead_pages_low(fil_space_t *space,
                                       st_::span<const uint32_t> pages)
  noexcept
{
  const size_t zip_size{compressed ? space->zip_size() : 0};
  ut_ad(!compressed == !space->zip_size());
  page_id_t id{space->id, 0};
  size_t count{0};
  /* A ROW_FORMAT=COMPRESSED page is allocated from the buddy system
  without a buffer block. Otherwise, keep one spare block that was
  allocated before the loop, and allocate another one only after the
  spare was consumed by a posted read. This avoids acquiring and
  releasing buf_pool.mutex for every page. */
  buf_block_t *block= nullptr;
  if (!compressed && !(block= buf_read_acquire()))
    return 0;

  for (const uint32_t page : pages)
  {
    if (space->last_page_number() < page)
      break;
    id.set_page_no(page);
    buf_pool_t::hash_chain &chain= buf_pool.page_hash.cell_get(id.fold());
    {
      /* Skip a page that is already in the buffer pool */
      page_hash_latch &hash_lock= buf_pool.page_hash.lock_get(chain);
      hash_lock.lock_shared();
      const bool exist= buf_pool.page_hash.get(id, chain) != nullptr;
      hash_lock.unlock_shared();
      if (exist)
        continue;
    }
    if (!space->acquire())
      break;

    /* buf_read_page_low() will release the tablespace reference.
    It returns -1 if a read request was posted. Any other value
    terminates the loop: nullptr on an error, or -2 if the page was
    concurrently added to the buffer pool by someone else (we then
    assume that the rest of the batch is being read by that thread
    as well, and the unused block is kept for release below). */
    if (reinterpret_cast<buf_page_t*>(-1) !=
        buf_read_page_low(id, zip_size, nullptr, chain, space, block))
      break;
    ut_ad(!block);
    count++;
    if (!compressed && !(block= buf_read_acquire()))
      break;
  }

  return buf_read_release_count(block, count);
}

/** Read ahead a number of pages. Never waits for a free block,
and reads at most buf_pool_t::READ_AHEAD_PAGES pages.
@param space    tablespace
@param pages    pages to read ahead */
void buf_read_ahead_pages(fil_space_t *space,
                          st_::span<const uint32_t> pages) noexcept
{
  ut_ad(!recv_recovery_is_on());
  if (space->id >= SRV_TMP_SPACE_ID)
    return;
  if (pages.size() > buf_pool_t::READ_AHEAD_PAGES)
    pages= st_::span<const uint32_t>(pages.data(),
                                     buf_pool_t::READ_AHEAD_PAGES);
  if (space->zip_size())
    buf_read_ahead_pages_low<true>(space, pages);
  else
    buf_read_ahead_pages_low<false>(space, pages);
}

/** Schedule a page for recovery.
@param space    tablespace
@param page_id  page identifier
@param recs     log records
@param init_lsn page initialization, or 0 if the page needs to be read */
void buf_read_recover(fil_space_t *space, const page_id_t page_id,
                      page_recv_t &recs, lsn_t init_lsn) noexcept
{
  ut_ad(space->id == page_id.space());
  space->reacquire();
  const ulint zip_size= space->zip_size() | 1;
  buf_pool_t::hash_chain &chain= buf_pool.page_hash.cell_get(page_id.fold());
  buf_block_t *block= buf_LRU_get_free_block(have_no_mutex);

  if (init_lsn)
  {
    buf_page_t *bpage= buf_page_init_for_read(page_id, zip_size, chain, block,
                                              false);
    if (UNIV_UNLIKELY(!bpage))
      goto fail;
    if (!(uintptr_t(bpage) & 1))
      os_fake_read(IORequest{bpage, (buf_tmp_buffer_t*) &recs,
                             UT_LIST_GET_FIRST(space->chain),
                             IORequest::READ_ASYNC}, init_lsn);
  }
  else if (!buf_read_page_low(page_id, zip_size, nullptr, chain, space, block,
                              nullptr))
  fail:
    sql_print_error("InnoDB: Recovery failed to read page %" PRIu32 " from %s",
                    page_id.page_no(), space->chain.start->name);

  buf_read_release(block);
}
