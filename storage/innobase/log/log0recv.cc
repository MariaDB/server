/*****************************************************************************

Copyright (c) 1997, 2017, Oracle and/or its affiliates. All Rights Reserved.
Copyright (c) 2013, 2027, MariaDB plc.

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
@file log/log0recv.cc
Recovery

Created 9/20/1997 Heikki Tuuri
*******************************************************/

#include "univ.i"

#include <cstdlib>
#include <map>
#include <unordered_set>
#include <string>
#include <my_service_manager.h>

#include "log0recv.h"

#ifdef HAVE_MY_AES_H
#include <my_aes.h>
#endif

#include "log0crypt.h"
#include "mem0mem.h"
#include "buf0buf.h"
#include "buf0dblwr.h"
#include "buf0flu.h"
#include "buf0checksum.h"
#include "buf0lru.h"
#include "buf0rea.h"
#include "mtr0mtr.h"
#include "mtr0log.h"
#include "page0page.h"
#include "page0cur.h"
#include "trx0undo.h"
#include "trx0undo.h"
#include "trx0rec.h"
#include "fil0fil.h"
#include "srv0srv.h"
#include "srv0start.h"
#include "fil0pagecompress.h"
#include "innodb_binlog.h"
#include "log.h"

/** The recovery system */
recv_sys_t	recv_sys;
/** 0 or the first LSN that would conflict with innodb_log_recovery_target */
static lsn_t recv_sys_rpo_exceeded;
/** TRUE when recv_init_crash_recovery() has been called. */
bool	recv_needed_recovery;
#ifdef UNIV_DEBUG
/** TRUE if writing to the redo log (mtr_commit) is forbidden.
Protected by log_sys.latch. */
bool	recv_no_log_write = false;
#endif /* UNIV_DEBUG */

/** Error from mlog_decode_len() */
constexpr uint32_t MLOG_DECODE_ERROR= ~0U;

/** Decode the length of a variable-length encoded integer.
@param first  first byte of the encoded integer
@return the length, in bytes */
static uint8_t mlog_decode_varint_length(uint8_t first) noexcept
{
#if __cpp_lib_bitops >= 201907L /* C++20 #include <bit> */
  return 1 + std::countl_one(first);
#elif defined __GNUC__ && !defined __s390__ && !defined __m68k__ && !defined __riscv && !defined __sparc__
  /* Make use of the MIPS/POWER/ARM clz instruction or equivalent,
  such as the x86 BitScanReverse (bsr) or lzcnt (rep bsr).
  On s390x, 68k, RISC-V or SPARC, this would translate into a call
  to a library function. We prefer a simple loop in that case. */
  return first == 0xff ? first : uint8_t(__builtin_clz(uint8_t(~first)) - 23);
#else
  int len{1};
  for (int f{first}; f & 0x80; len++, f*= 2);
  return uint8_t(len);
#endif
}

/** Decode a variable-encoded integer
@param log   log record snippet
@return the decoded integer
@retval MLOG_DECODE_ERROR on error */
ATTRIBUTE_NOINLINE static uint32_t mlog_decode_varint(const byte *log) noexcept
{
  uint32_t i{*log};
  if (i < MIN_2BYTE)
    return i;
  if (i < 0xc0)
    return MIN_2BYTE + ((i & ~0xc0) << 8 | log[1]);
  if (i < 0xe0)
    return MIN_3BYTE + ((i & ~0xe0) << 16 | uint32_t{log[1]} << 8 | log[2]);
  if (i < 0xf0)
    return MIN_4BYTE + ((i & ~0xf0) << 24 | uint32_t{log[1]} << 16 |
                        uint32_t{log[2]} << 8 | log[3]);
  if (i == 0xf0)
  {
    i= mach_read_from_4(log + 1);
    if (i <= ~MIN_5BYTE)
      return MIN_5BYTE + i;
  }
  return MLOG_DECODE_ERROR;
}

/** Decode the length of a record.
@param buf   log record (will be advanced after the length)
@param size  total size of the record
@return the log record payload after the encoded length */
ATTRIBUTE_NOINLINE
const byte *mtr_t::parse_length(const byte *l, uint32_t *size) noexcept
{
  uint32_t s(*l++ & 0xf);
  if (!s)
  {
    s= mlog_decode_varint_length(*l);
    const uint32_t addlen{mlog_decode_varint(l)};
    ut_ad(addlen != MLOG_DECODE_ERROR);
    l+= s;
    s= addlen + 15 - s;
  }
  *size= s;
  return l;
}

ATTRIBUTE_COLD
recv_sys_t::parse_mtr_result recv_sys_t::set_corrupt_log() noexcept
{
  mysql_mutex_assert_owner(&mutex);
  found_corrupt_log= true;
  return GOT_EOF;
}

/** Flag the log corrupted during recovery. */
ATTRIBUTE_COLD static void log_set_corrupt() noexcept
{
  mysql_mutex_lock(&recv_sys.mutex);
  recv_sys.set_corrupt_log();
  mysql_mutex_unlock(&recv_sys.mutex);
}

/** Stored physical log record */
struct log_phys_t : public log_rec_t
{
  /** start LSN of the mini-transaction (not necessarily of this record) */
  const lsn_t start_lsn;
private:
  /** @return the start of length and data */
  const byte *start() const
  {
    return my_assume_aligned<sizeof(size_t)>
      (reinterpret_cast<const byte*>(&start_lsn + 1));
  }
  /** @return the start of length and data */
  byte *start()
  { return const_cast<byte*>(const_cast<const log_phys_t*>(this)->start()); }
  /** @return the length of the following record */
  uint16_t len() const { uint16_t i; memcpy(&i, start(), 2); return i; }

  /** @return start of the log records */
  byte *begin() { return start() + 2; }
  /** @return end of the log records */
  byte *end() { byte *e= begin() + len(); ut_ad(!*e); return e; }
public:
  /** @return start of the log records */
  const byte *begin() const { return const_cast<log_phys_t*>(this)->begin(); }
  /** @return end of the log records */
  const byte *end() const { return const_cast<log_phys_t*>(this)->end(); }

  /** Determine the allocated size of the object.
  @param len  length of recs, excluding terminating NUL byte
  @return the total allocation size */
  static inline size_t alloc_size(size_t len);

  /** Constructor.
  @param start_lsn start LSN of the mini-transaction
  @param lsn  mtr_t::commit_lsn() of the mini-transaction
  @param recs the first log record for the page in the mini-transaction
  @param size length of recs, in bytes, excluding terminating NUL byte */
  log_phys_t(lsn_t start_lsn, lsn_t lsn, const byte *recs, size_t size) :
    log_rec_t(lsn), start_lsn(start_lsn)
  {
    ut_ad(start_lsn);
    ut_ad(start_lsn < lsn);
    const uint16_t len= static_cast<uint16_t>(size);
    ut_ad(len == size);
    memcpy(start(), &len, 2);
    reinterpret_cast<byte*>(memcpy(begin(), recs, size))[size]= 0;
  }

  /** Append a record to the log.
  @param recs  log to append
  @param size  size of the log, in bytes */
  void append(const byte *recs, size_t size)
  {
    ut_ad(start_lsn < lsn);
    uint16_t l= len();
    reinterpret_cast<byte*>(memcpy(end(), recs, size))[size]= 0;
    l= static_cast<uint16_t>(l + size);
    memcpy(start(), &l, 2);
  }

  /** Apply an UNDO_APPEND record.
  @see mtr_t::undo_append()
  @param block   undo log page
  @param data    undo log record
  @param len     length of the undo log record
  @return whether the operation failed (inconcistency was noticed) */
  static bool undo_append(const buf_block_t &block, const byte *data,
                          size_t len)
  {
    ut_ad(len > 2);
    byte *free_p= my_assume_aligned<2>
      (TRX_UNDO_PAGE_HDR + TRX_UNDO_PAGE_FREE + block.page.frame);
    const uint16_t free= mach_read_from_2(free_p);
    if (UNIV_UNLIKELY(free < TRX_UNDO_PAGE_HDR + TRX_UNDO_PAGE_HDR_SIZE ||
                      free + len + 6 >= srv_page_size - FIL_PAGE_DATA_END))
    {
      ib::error() << "Not applying UNDO_APPEND due to corruption on "
                  << block.page.id();
      return true;
    }

    byte *p= block.page.frame + free;
    mach_write_to_2(free_p, free + 4 + len);
    memcpy(p, free_p, 2);
    p+= 2;
    memcpy(p, data, len);
    p+= len;
    mach_write_to_2(p, free);
    return false;
  }

  /** Check an OPT_PAGE_CHECKSUM record.
  @see mtr_t::page_checksum()
  @param block   buffer page
  @param l       pointer to checksum
  @return whether an unrecoverable mismatch was found */
  static bool page_checksum(const buf_block_t &block, const byte *l)
  {
    size_t size;
    const byte *page= block.page.zip.data;
    if (UNIV_LIKELY_NULL(page))
      size= (UNIV_ZIP_SIZE_MIN >> 1) << block.page.zip.ssize();
    else
    {
      page= block.page.frame;
      size= srv_page_size;
    }
    if (UNIV_LIKELY(my_crc32c(my_crc32c(my_crc32c(0, page + FIL_PAGE_OFFSET,
                                                  FIL_PAGE_LSN -
                                                  FIL_PAGE_OFFSET),
                                        page + FIL_PAGE_TYPE, 2),
                              page + FIL_PAGE_SPACE_ID,
                              size - (FIL_PAGE_SPACE_ID + 8)) ==
                    mach_read_from_4(l)))
      return false;

    ib::error() << "OPT_PAGE_CHECKSUM mismatch on " << block.page.id();
    return !srv_force_recovery;
  }

  /** The status of apply() */
  enum apply_status {
    /** The page was not affected */
    APPLIED_NO= 0,
    /** The page was modified */
    APPLIED_YES,
    /** The page was modified, affecting the encryption parameters */
    APPLIED_TO_ENCRYPTION,
    /** The page was modified, affecting the tablespace header */
    APPLIED_TO_FSP_HEADER,
    /** The page was found to be corrupted */
    APPLIED_CORRUPTED,
  };

  /** Apply log to a page frame.
  @param[in,out] block         buffer block
  @param[in,out] last_offset   last byte offset, for same_page records
  @return whether any log was applied to the page */
  apply_status apply(const buf_block_t &block, uint16_t &last_offset) const
  {
    const byte * const recs= begin();
    byte *const frame= block.page.zip.data
      ? block.page.zip.data : block.page.frame;
    const size_t size= block.physical_size();
    apply_status applied= APPLIED_NO;

    for (const byte *l= recs;;)
    {
      const byte b= *l;
      if (!b)
        return applied;
      ut_ad((b & 0x70) != RESERVED);
      uint32_t rlen;
      l= mtr_t::parse_length(l, &rlen);
      if (!(b & 0x80))
      {
        /* Skip the page identifier. It has already been validated. */
        uint32_t idlen= mlog_decode_varint_length(*l);
        ut_ad(idlen <= 5);
        ut_ad(idlen < rlen);
        ut_ad(mlog_decode_varint(l) == block.page.id().space());
        l+= idlen;
        rlen-= idlen;
        idlen= mlog_decode_varint_length(*l);
        ut_ad(idlen <= 5);
        ut_ad(idlen <= rlen);
        ut_ad(mlog_decode_varint(l) == block.page.id().page_no());
        l+= idlen;
        rlen-= idlen;
        last_offset= 0;
      }

      switch (b & 0x70) {
      case FREE_PAGE:
        ut_ad(last_offset == 0);
        goto next_not_same_page;
      case INIT_PAGE:
        if (UNIV_LIKELY(rlen == 0))
        {
          memset_aligned<UNIV_ZIP_SIZE_MIN>(frame, 0, size);
          mach_write_to_4(frame + FIL_PAGE_OFFSET, block.page.id().page_no());
          memset_aligned<8>(FIL_PAGE_PREV + frame, 0xff, 8);
          mach_write_to_4(frame + FIL_PAGE_SPACE_ID, block.page.id().space());
          last_offset= FIL_PAGE_TYPE;
        next_after_applying:
          if (applied == APPLIED_NO)
            applied= APPLIED_YES;
        }
        else
        {
        record_corrupted:
          if (!srv_force_recovery)
          {
            log_set_corrupt();
            return applied;
          }
        next_not_same_page:
          last_offset= 1; /* the next record must not be same_page  */
        }
        l+= rlen;
        continue;
      case OPTION:
        ut_ad(rlen == 5);
        ut_ad(*l == OPT_PAGE_CHECKSUM);
        if (page_checksum(block, l + 1))
        {
page_corrupted:
          sql_print_error("InnoDB: Set innodb_force_recovery=1"
                          " to ignore corruption.");
          return APPLIED_CORRUPTED;
        }
        goto next_after_applying;
      }

      ut_ad(mach_read_from_4(frame + FIL_PAGE_OFFSET) ==
            block.page.id().page_no());
      ut_ad(mach_read_from_4(frame + FIL_PAGE_SPACE_ID) ==
            block.page.id().space());
      ut_ad(last_offset <= 1 || last_offset > 8);
      ut_ad(last_offset <= size);

      switch (b & 0x70) {
      case EXTENDED:
        if (UNIV_UNLIKELY(block.page.id().page_no() < 3 ||
                          block.page.zip.ssize()))
          goto record_corrupted;
        static_assert(INIT_ROW_FORMAT_REDUNDANT == 0, "compatibility");
        static_assert(INIT_ROW_FORMAT_DYNAMIC == 1, "compatibility");
        if (UNIV_UNLIKELY(!rlen))
          goto record_corrupted;
        switch (const byte subtype= *l) {
          uint8_t ll;
          size_t prev_rec, hdr_size;
        default:
          goto record_corrupted;
        case INIT_ROW_FORMAT_REDUNDANT:
        case INIT_ROW_FORMAT_DYNAMIC:
          if (UNIV_UNLIKELY(rlen != 1))
            goto record_corrupted;
          page_create_low(&block, *l != INIT_ROW_FORMAT_REDUNDANT);
          break;
        case UNDO_INIT:
          if (UNIV_UNLIKELY(rlen != 1))
            goto record_corrupted;
          trx_undo_page_init(block);
          break;
        case UNDO_APPEND:
          if (UNIV_UNLIKELY(rlen <= 3))
            goto record_corrupted;
          if (undo_append(block, ++l, --rlen) && !srv_force_recovery)
            goto page_corrupted;
          break;
        case INSERT_HEAP_REDUNDANT:
        case INSERT_REUSE_REDUNDANT:
        case INSERT_HEAP_DYNAMIC:
        case INSERT_REUSE_DYNAMIC:
          if (UNIV_UNLIKELY(rlen < 2))
            goto record_corrupted;
          rlen--;
          ll= mlog_decode_varint_length(*++l);
          if (UNIV_UNLIKELY(ll > 3 || ll >= rlen))
            goto record_corrupted;
          prev_rec= mlog_decode_varint(l);
          ut_ad(prev_rec != MLOG_DECODE_ERROR);
          rlen-= ll;
          l+= ll;
          ll= mlog_decode_varint_length(*l);
          static_assert(INSERT_HEAP_REDUNDANT == 4, "compatibility");
          static_assert(INSERT_REUSE_REDUNDANT == 5, "compatibility");
          static_assert(INSERT_HEAP_DYNAMIC == 6, "compatibility");
          static_assert(INSERT_REUSE_DYNAMIC == 7, "compatibility");
          if (subtype & 2)
          {
            size_t shift= 0;
            if (subtype & 1)
            {
              if (UNIV_UNLIKELY(ll > 3 || ll >= rlen))
                goto record_corrupted;
              shift= mlog_decode_varint(l);
              ut_ad(shift != MLOG_DECODE_ERROR);
              rlen-= ll;
              l+= ll;
              ll= mlog_decode_varint_length(*l);
            }
            if (UNIV_UNLIKELY(ll > 3 || ll >= rlen))
              goto record_corrupted;
            size_t enc_hdr_l= mlog_decode_varint(l);
            ut_ad(enc_hdr_l != MLOG_DECODE_ERROR);
            rlen-= ll;
            l+= ll;
            ll= mlog_decode_varint_length(*l);
            if (UNIV_UNLIKELY(ll > 2 || ll >= rlen))
              goto record_corrupted;
            size_t hdr_c= mlog_decode_varint(l);
            ut_ad(hdr_c != MLOG_DECODE_ERROR);
            rlen-= ll;
            l+= ll;
            ll= mlog_decode_varint_length(*l);
            if (UNIV_UNLIKELY(ll > 3 || ll > rlen))
              goto record_corrupted;
            size_t data_c= mlog_decode_varint(l);
            ut_ad(data_c != MLOG_DECODE_ERROR);
            rlen-= ll;
            l+= ll;
            if (page_apply_insert_dynamic(block, subtype & 1, prev_rec,
                                          shift, enc_hdr_l, hdr_c, data_c,
                                          l, rlen) && !srv_force_recovery)
              goto page_corrupted;
          }
          else
          {
            if (UNIV_UNLIKELY(ll > 2 || ll >= rlen))
              goto record_corrupted;
            size_t header= mlog_decode_varint(l);
            ut_ad(header != MLOG_DECODE_ERROR);
            rlen-= ll;
            l+= ll;
            ll= mlog_decode_varint_length(*l);
            if (UNIV_UNLIKELY(ll > 2 || ll >= rlen))
              goto record_corrupted;
            size_t hdr_c= mlog_decode_varint(l);
            ut_ad(hdr_c != MLOG_DECODE_ERROR);
            rlen-= ll;
            l+= ll;
            ll= mlog_decode_varint_length(*l);
            if (UNIV_UNLIKELY(ll > 2 || ll > rlen))
              goto record_corrupted;
            size_t data_c= mlog_decode_varint(l);
            rlen-= ll;
            l+= ll;
            if (page_apply_insert_redundant(block, subtype & 1, prev_rec,
                                            header, hdr_c, data_c,
                                            l, rlen) && !srv_force_recovery)
              goto page_corrupted;
          }
          break;
        case DELETE_ROW_FORMAT_REDUNDANT:
          if (UNIV_UNLIKELY(rlen < 2 || rlen > 4))
            goto record_corrupted;
          rlen--;
          ll= mlog_decode_varint_length(*++l);
          if (UNIV_UNLIKELY(ll != rlen))
            goto record_corrupted;
          if (page_apply_delete_redundant(block, mlog_decode_varint(l)) &&
              !srv_force_recovery)
            goto page_corrupted;
          break;
        case DELETE_ROW_FORMAT_DYNAMIC:
          if (UNIV_UNLIKELY(rlen < 2))
            goto record_corrupted;
          rlen--;
          ll= mlog_decode_varint_length(*++l);
          if (UNIV_UNLIKELY(ll > 3 || ll >= rlen))
            goto record_corrupted;
          prev_rec= mlog_decode_varint(l);
          ut_ad(prev_rec != MLOG_DECODE_ERROR);
          rlen-= ll;
          l+= ll;
          ll= mlog_decode_varint_length(*l);
          if (UNIV_UNLIKELY(ll > 2 || ll >= rlen))
            goto record_corrupted;
          hdr_size= mlog_decode_varint(l);
          ut_ad(hdr_size != MLOG_DECODE_ERROR);
          rlen-= ll;
          l+= ll;
          ll= mlog_decode_varint_length(*l);
          if (UNIV_UNLIKELY(ll > 3 || ll != rlen))
            goto record_corrupted;
          if (page_apply_delete_dynamic(block, prev_rec, hdr_size,
                                        mlog_decode_varint(l)) &&
              !srv_force_recovery)
            goto page_corrupted;
          break;
        }
        last_offset= FIL_PAGE_TYPE;
        goto next_after_applying;
      case WRITE:
      case MEMSET:
      case MEMMOVE:
        if (UNIV_UNLIKELY(last_offset == 1))
          goto record_corrupted;
        const uint32_t olen= mlog_decode_varint_length(*l);
        if (UNIV_UNLIKELY(olen >= rlen) || UNIV_UNLIKELY(olen > 3))
          goto record_corrupted;
        const uint32_t offset= mlog_decode_varint(l);
        ut_ad(offset != MLOG_DECODE_ERROR);
        static_assert(FIL_PAGE_OFFSET == 4, "compatibility");
        if (UNIV_UNLIKELY(offset >= size))
          goto record_corrupted;
        if (UNIV_UNLIKELY(offset + last_offset < 8 ||
                          offset + last_offset >= size))
          goto record_corrupted;
        last_offset= static_cast<uint16_t>(last_offset + offset);
        l+= olen;
        rlen-= olen;
        uint32_t llen= rlen;
        if ((b & 0x70) == WRITE)
        {
          if (UNIV_UNLIKELY(rlen + last_offset > size))
            goto record_corrupted;
          memcpy(frame + last_offset, l, llen);
          if (UNIV_LIKELY(block.page.id().page_no()));
          else if (llen == 11 + MY_AES_BLOCK_SIZE &&
                   last_offset == FSP_HEADER_OFFSET + MAGIC_SZ +
                   fsp_header_get_encryption_offset(block.zip_size()))
            applied= APPLIED_TO_ENCRYPTION;
          else if (last_offset < FSP_HEADER_OFFSET + FSP_FREE + FLST_LEN + 4 &&
                   last_offset + llen >= FSP_HEADER_OFFSET + FSP_SIZE)
            applied= APPLIED_TO_FSP_HEADER;
        next_after_applying_write:
          ut_ad(llen + last_offset <= size);
          last_offset= static_cast<uint16_t>(last_offset + llen);
          goto next_after_applying;
        }
        llen= mlog_decode_varint_length(*l);
        if (UNIV_UNLIKELY(llen > rlen || llen > 3))
          goto record_corrupted;
        const uint32_t len= mlog_decode_varint(l);
        ut_ad(len != MLOG_DECODE_ERROR);
        if (UNIV_UNLIKELY(len + last_offset > size))
          goto record_corrupted;
        l+= llen;
        rlen-= llen;
        llen= len;
        if ((b & 0x70) == MEMSET)
        {
          ut_ad(rlen <= llen);
          if (UNIV_UNLIKELY(rlen != 1))
          {
            size_t s;
            for (s= 0; s < llen; s+= rlen)
              memcpy(frame + last_offset + s, l, rlen);
            memcpy(frame + last_offset + s, l, llen - s);
          }
          else
            memset(frame + last_offset, *l, llen);
          goto next_after_applying_write;
        }
        const size_t slen= mlog_decode_varint_length(*l);
        if (UNIV_UNLIKELY(slen != rlen || slen > 3))
          goto record_corrupted;
        uint32_t s= mlog_decode_varint(l);
        ut_ad(slen != MLOG_DECODE_ERROR);
        if (s & 1)
          s= last_offset - (s >> 1) - 1;
        else
          s= last_offset + (s >> 1) + 1;
        if (UNIV_LIKELY(s >= 8 && s + llen <= size))
        {
          memmove(frame + last_offset, frame + s, llen);
          goto next_after_applying_write;
        }
      }
      goto record_corrupted;
    }
  }
};


inline size_t log_phys_t::alloc_size(size_t len)
{
  return len + (1 + 2 + sizeof(log_phys_t));
}


/** Tablespace item during recovery */
struct file_name_t {
	/** Tablespace file name (FILE_MODIFY) */
	std::string	name;
	/** Tablespace object (NULL if not valid or not found) */
	fil_space_t*	space = nullptr;
	/** Tablespace status. */
	enum fil_status {
		/** Normal tablespace */
		NORMAL,
		/** Deleted tablespace */
		DELETED,
		/** Missing tablespace */
		MISSING
	};

	/** Status of the tablespace */
	fil_status	status = NORMAL;

	/** Log sequence number of a FILE_CREATE record, or 0 */
	lsn_t		create_lsn = 0;

	/** Last FSP_SIZE or FSP_SPACE_FLAGS change, or 0 */
	lsn_t		page0_lsn = 0;

	/** FSP_SIZE of tablespace */
	uint32_t	size = 0;

	/** Freed pages of tablespace */
	range_set	freed_ranges;

	/** Dummy flags before they have been read from the .ibd file */
	static constexpr uint32_t initial_flags = FSP_FLAGS_FCRC32_MASK_MARKER;
	/** FSP_SPACE_FLAGS of tablespace */
	uint32_t	flags = initial_flags;

	/** Constructor */
	file_name_t(std::string name_) : name(std::move(name_)) {}

  /** Add the freed pages */
  void add_freed_page(uint32_t page_no) { freed_ranges.add_value(page_no); }

  /** Remove the freed pages */
  void remove_freed_page(uint32_t page_no)
  {
    if (freed_ranges.empty()) return;
    freed_ranges.remove_value(page_no);
  }
};

/** Map of dirty tablespaces during recovery */
typedef std::map<
	uint32_t,
	file_name_t,
	std::less<uint32_t>,
	ut_allocator<std::pair<const uint32_t, file_name_t> > >	recv_spaces_t;

static recv_spaces_t	recv_spaces;

/** Order file_name_t objects by name */
struct file_name_less
{
  bool operator()(const file_name_t *a, const file_name_t *b) const noexcept
  { return a->name < b->name; }
};

/** The recv_spaces entries of the files that FILE_DELETE records
refer to, and that the server was killed before deleting.
A FILE_CREATE or FILE_RENAME with the same file name removes
the entry. The file_name_t::name of an entry must not be modified
while the entry is in this set. */
static std::set<const file_name_t*, file_name_less> orphan_files;

/** A parsed FILE_RENAME record */
struct recv_rename
{
  /** tablespace identifier */
  uint32_t id;
  /** the file name before the rename */
  std::string from;
  /** the file name after the rename */
  std::string to;
  /** the only file of the tablespace, whose name is the file name
  that the tablespace uses now; nullptr if the tablespace was not found. */
  fil_node_t *node;
};

/** The parsed FILE_RENAME records, in the order in which they
were written. Renames must be replayed in this order, because
one rename may be freeing a file name that a subsequent
rename is going to use. */
static std::vector<recv_rename> renamed_spaces;

/** Files for which fil_ibd_load() returned FIL_LOAD_DEFER */
static struct
{
  /** Maintains the last opened defer file name along with lsn */
  struct item
  {
    /** File name from the FILE_ record */
    std::string file_name;
    /** whether a FILE_DELETE record was encountered */
    mutable bool deleted;
  };

  using map= std::map<const uint32_t, item, std::less<const uint32_t>,
                      ut_allocator<std::pair<const uint32_t, item> > >;

  /** Map of defer tablespaces */
  map defers;

  /** Add the deferred space only if it is latest one
  @param space  space identifier
  @param f_name file name */
  void add(uint32_t space, const std::string &f_name)
  {
    mysql_mutex_assert_owner(&recv_sys.mutex);
    const char *filename= f_name.c_str();

    if (srv_operation == SRV_OPERATION_RESTORE)
    {
      /* Replace absolute DATA DIRECTORY file paths with
      short names relative to the backup directory. */
      if (const char *name= strrchr(filename, '/'))
      {
        while (--name > filename && *name != '/');
        if (name > filename)
          filename= name + 1;
      }
    }

    char *fil_path= fil_make_filepath(nullptr, {filename, strlen(filename)},
                                      IBD, false);
    const item defer{fil_path, false};
    ut_free(fil_path);

    auto p= defers.emplace(space, defer);
    if (!p.second)
      p.first->second.file_name= defer.file_name;
    /* Add the newly added deferred space and change the file name */
    recv_spaces_t::iterator it{recv_spaces.find(space)};
    if (it != recv_spaces.end())
      it->second.name = defer.file_name;
  }

  void remove(uint32_t space)
  {
    mysql_mutex_assert_owner(&recv_sys.mutex);
    defers.erase(space);
  }

  /** Look up a tablespace that was found corrupted during recovery.
  @param id   tablespace id
  @return tablespace whose creation was deferred
  @retval nullptr if no such tablespace was found */
  item *find(uint32_t id)
  {
    mysql_mutex_assert_owner(&recv_sys.mutex);
    auto it= defers.find(id);
    if (it != defers.end())
      return &it->second;
    return nullptr;
  }

  void clear()
  {
    mysql_mutex_assert_owner(&recv_sys.mutex);
    defers.clear();
  }

  /** Initialize all deferred tablespaces.
  @return whether any deferred initialization failed */
  bool reinit_all()
  {
retry:
    log_sys.latch.wr_unlock();
    fil_space_t *space= fil_system.sys_space;
    buf_block_t *free_block= buf_LRU_get_free_block(have_no_mutex);
    log_sys.latch.wr_lock();
    mysql_mutex_lock(&recv_sys.mutex);

    for (auto d= defers.begin(); d != defers.end(); )
    {
      const uint32_t space_id{d->first};
      recv_sys_t::map::iterator p{recv_sys.pages.lower_bound({space_id,0})};

      if (d->second.deleted)
      {
        /* We found a FILE_DELETE record for the tablespace. */
        recv_sys.pages_it_invalidate(space_id);
        while (p != recv_sys.pages.end() && p->first.space() == space_id)
        {
          ut_ad(!p->second.being_processed);
          recv_sys_t::map::iterator r{p++};
          recv_sys.erase(r);
        }
      }
      else if (p == recv_sys.pages.end() || p->first.space() != space_id)
      {
        /* There were no buffered records. We must create a
        dummy tablespace with the latest known name,
        for dict_drop_index_tree(). */
        recv_spaces_t::iterator it{recv_spaces.find(space_id)};
        if (it != recv_spaces.end() &&
            create(it, d->second.file_name, static_cast<uint32_t>
                   (1U << FSP_FLAGS_FCRC32_POS_MARKER |
                    FSP_FLAGS_FCRC32_PAGE_SSIZE()), nullptr, 0))
          mysql_mutex_unlock(&fil_system.mutex);
      }
      else
        space= recv_sys.recover_deferred(p, d->second.file_name, free_block);
      auto e= d++;
      defers.erase(e);
      if (!space)
        break;
      if (space != fil_system.sys_space)
        space->release();
      if (free_block)
        continue;
      mysql_mutex_unlock(&recv_sys.mutex);
      goto retry;
    }

    clear();
    mysql_mutex_unlock(&recv_sys.mutex);
    if (free_block)
      buf_pool.free_block(free_block);
    return !space;
  }

  /** Create tablespace metadata for a data file that was initially
  found corrupted during recovery.
  @param it         tablespace iterator
  @param name       latest file name
  @param flags      FSP_SPACE_FLAGS
  @param crypt_data encryption metadata
  @param size       tablespace size in pages
  @return tablespace; the caller must release fil_system.mutex
  @retval nullptr   if crypt_data is invalid */
  static fil_space_t *create(const recv_spaces_t::const_iterator &it,
                             const std::string &name, uint32_t flags,
                             fil_space_crypt_t *crypt_data, uint32_t size)
  {
    if (crypt_data && !fil_crypt_check(crypt_data, name.c_str()))
      return nullptr;
    mysql_mutex_lock(&fil_system.mutex);
    fil_space_t *space= fil_space_t::create(it->first, flags, false,
                                            crypt_data);
    ut_ad(space);
    space->add(name.c_str(), OS_FILE_CLOSED, size, false, false);
    space->recv_size= it->second.size;
    space->size_in_header= size;
    return space;
  }

  /** Attempt to recover pages from the doublewrite buffer.
  This is invoked if we found neither a valid first page in the
  data file nor redo log records that would initialize the first
  page. */
  void deferred_dblwr(lsn_t max_lsn)
  {
    for (auto d= defers.begin(); d != defers.end(); )
    {
      if (d->second.deleted)
      {
      next_item:
        d++;
        continue;
      }
      else
      {
        recv_spaces_t::iterator it{recv_spaces.find(d->first)};
        if (UNIV_UNLIKELY(it == recv_spaces.end()))
          ut_ad("inconsistent data structures" == 0);
        else if (it->second.create_lsn)
          /*
            Because a FILE_CREATE record exists, the entire file must
            be recoverable via log records.
          */
          goto next_item;
      }
      const page_id_t page_id{d->first, 0};
      const byte *page= recv_sys.dblwr.find_page(page_id, max_lsn);
      if (!page)
        goto next_item;
      const uint32_t space_id= mach_read_from_4(page + FIL_PAGE_SPACE_ID);
      const uint32_t flags= fsp_header_get_flags(page);
      const uint32_t page_no= mach_read_from_4(page + FIL_PAGE_OFFSET);
      const uint32_t size= fsp_header_get_field(page, FSP_SIZE);

      if (page_no == 0 && space_id == d->first && size >= 4 &&
          fil_space_t::is_valid_flags(flags, space_id) &&
          fil_space_t::logical_size(flags) == srv_page_size)
      {
        recv_spaces_t::iterator it {recv_spaces.find(d->first)};
        ut_ad(it != recv_spaces.end());

        fil_space_t *space= create(
          it, d->second.file_name.c_str(), flags,
          fil_space_read_crypt_data(fil_space_t::zip_size(flags), page),
          size);

        if (!space)
          goto next_item;

        space->free_limit= fsp_header_get_field(page, FSP_FREE_LIMIT);
        space->free_len= flst_get_len(FSP_HEADER_OFFSET + FSP_FREE + page);
        fil_node_t *node= UT_LIST_GET_FIRST(space->chain);
        mysql_mutex_unlock(&fil_system.mutex);
        if (!space->acquire())
        {
free_space:
          fil_space_free(it->first, false);
          goto next_item;
        }
        if (os_file_write(IORequestWrite, node->name, node->handle,
                          page, 0, fil_space_t::physical_size(flags)) !=
            DB_SUCCESS)
        {
          space->release();
          goto free_space;
        }
        space->release();
        it->second.space= space;
        defers.erase(d++);
        continue;
      }
      goto next_item;
    }
  }
}
deferred_spaces;

/** Report an operation to create, delete, or rename a file during backup.
@param[in]	space_id	tablespace identifier
@param[in]	type		redo log type
@param[in]	name		file name (not NUL-terminated)
@param[in]	len		length of name, in bytes
@param[in]	new_name	new file name (NULL if not rename)
@param[in]	new_len		length of new_name, in bytes (0 if NULL) */
void (*log_file_op)(uint32_t space_id, int type,
		    const byte* name, size_t len,
		    const byte* new_name, size_t new_len);

void (*undo_space_trunc)(uint32_t space_id);

void (*first_page_init)(uint32_t space_id);

/** Information about initializing page contents during redo log processing.
FIXME: Rely on recv_sys.pages! */
class mlog_init_t
{
  using map= std::map<const page_id_t, lsn_t,
                      std::less<const page_id_t>,
                      ut_allocator<std::pair<const page_id_t, lsn_t>>>;
  /** Map of page initialization operations.
  FIXME: Merge this to recv_sys.pages! */
  map inits;

  /** Iterator to the last add() or will_avoid_read(), for speeding up
  will_avoid_read(). */
  map::iterator i;
public:
  /** Constructor */
  mlog_init_t() : i(inits.end()) {}

  /** Record that a page will be initialized by the redo log.
  @param page_id     page identifier
  @param lsn         log sequence number
  @return whether the state was changed */
  bool add(const page_id_t page_id, lsn_t lsn)
  {
    mysql_mutex_assert_owner(&recv_sys.mutex);
    std::pair<map::iterator, bool> p=
      inits.emplace(map::value_type{page_id, lsn});
    if (p.second) return true;
    if (p.first->second >= lsn) return false;
    p.first->second= lsn;
    i= p.first;
    return true;
  }

  /** Get the last initialization lsn of a page.
  @param page_id    page identifier
  @return the latest page initialization;
  not valid after releasing recv_sys.mutex. */
  lsn_t last(page_id_t page_id)
  {
    mysql_mutex_assert_owner(&recv_sys.mutex);
    return inits.find(page_id)->second;
  }

  /** Determine if a page will be initialized or freed after a time.
  @param page_id      page identifier
  @param lsn          log sequence number
  @return whether page_id will be freed or initialized after lsn */
  bool will_avoid_read(page_id_t page_id, lsn_t lsn)
  {
    mysql_mutex_assert_owner(&recv_sys.mutex);
    if (i != inits.end() && i->first == page_id)
      return i->second > lsn;
    i= inits.lower_bound(page_id);
    return i != inits.end() && i->first == page_id && i->second > lsn;
  }

  /** Clear the data structure */
  void clear() { inits.clear(); i= inits.end(); }
};

static mlog_init_t mlog_init;

/** Try to recover a tablespace that was not readable earlier
@param p          iterator to the page
@param name       tablespace file name
@param free_block spare buffer block
@return recovered tablespace
@retval nullptr if recovery failed */
fil_space_t *recv_sys_t::recover_deferred(const recv_sys_t::map::iterator &p,
                                          const std::string &name,
                                          buf_block_t *&free_block)
{
  mysql_mutex_assert_owner(&mutex);

  ut_ad(p->first.space());

  recv_spaces_t::iterator it{recv_spaces.find(p->first.space())};
  ut_ad(it != recv_spaces.end());

  if (!p->first.page_no() && p->second.skip_read)
  {
    mtr_t mtr{nullptr};
    ut_ad(!p->second.being_processed);
    p->second.being_processed= 1;
    lsn_t init_lsn= mlog_init.last(p->first);
    mysql_mutex_unlock(&mutex);
    buf_block_t *block= recover_low(p, mtr, free_block, init_lsn);
    mysql_mutex_lock(&mutex);
    p->second.being_processed= -1;
    ut_ad(block == free_block || block == reinterpret_cast<buf_block_t*>(-1));
    free_block= nullptr;
    if (UNIV_UNLIKELY(!block || block == reinterpret_cast<buf_block_t*>(-1)))
      goto fail;
    const byte *page= UNIV_LIKELY_NULL(block->page.zip.data)
      ? block->page.zip.data
      : block->page.frame;
    const uint32_t space_id= mach_read_from_4(page + FIL_PAGE_SPACE_ID);
    const uint32_t flags= fsp_header_get_flags(page);
    const uint32_t page_no= mach_read_from_4(page + FIL_PAGE_OFFSET);
    const uint32_t size= fsp_header_get_field(page, FSP_SIZE);

    if (page_id_t{space_id, page_no} == p->first && size >= 4 &&
        fil_space_t::is_valid_flags(flags, space_id) &&
        fil_space_t::logical_size(flags) == srv_page_size)
    {
      fil_space_t *space= deferred_spaces.create(it, name, flags,
                                                 fil_space_read_crypt_data
                                                 (fil_space_t::zip_size(flags),
                                                  page), size);
      if (!space)
        goto release_and_fail;
      space->free_limit= fsp_header_get_field(page, FSP_FREE_LIMIT);
      space->free_len= flst_get_len(FSP_HEADER_OFFSET + FSP_FREE + page);
      fil_node_t *node= UT_LIST_GET_FIRST(space->chain);
      node->deferred= true;
      mysql_mutex_unlock(&fil_system.mutex);
      if (!space->acquire())
        goto release_and_fail;
      fil_names_dirty(space);
      const bool is_compressed= fil_space_t::is_compressed(flags);
#ifdef _WIN32
      const bool is_sparse= is_compressed;
      if (is_compressed)
        os_file_set_sparse_win32(node->handle);
#else
      const bool is_sparse= is_compressed &&
        DB_SUCCESS == os_file_punch_hole(node->handle, 0, 4096) &&
        !my_test_if_thinly_provisioned(node->handle);
#endif
      /* Mimic fil_node_t::read_page0() in case the file exists and
      has already been extended to a larger size. */
      ut_ad(node->size == size);
      const os_offset_t file_size= os_file_get_size(node->handle);
      if (file_size != os_offset_t(-1))
      {
        const uint32_t n_pages=
          uint32_t(file_size / fil_space_t::physical_size(flags));
        if (n_pages > size)
        {
          mysql_mutex_lock(&fil_system.mutex);
          space->size= node->size= n_pages;
          space->set_committed_size();
          mysql_mutex_unlock(&fil_system.mutex);
          goto size_set;
        }
      }
      if (!os_file_set_size(node->name, node->handle,
                            (size * fil_space_t::physical_size(flags)) &
                            ~4095ULL, is_sparse))
      {
        space->release();
        goto release_and_fail;
      }
    size_set:
      node->deferred= false;
      it->second.space= space;
      block->page.lock.x_unlock();
      p->second.being_processed= -1;
      return space;
    }

  release_and_fail:
    block->page.lock.x_unlock();
  }

fail:
  ib::error() << "Cannot apply log to " << p->first
              << " of corrupted file '" << name << "'";
  return nullptr;
}

/** Process a record that indicates that a tablespace is
being shrunk in size.
@param page_id	first page identifier that is not in the file
@param lsn	log sequence number of the shrink operation */
ATTRIBUTE_COLD void recv_sys_t::trim(const page_id_t page_id, lsn_t lsn)
{
  DBUG_ENTER("recv_sys_t::trim");
  DBUG_LOG("ib_log", "discarding log beyond end of tablespace "
           << page_id << " before LSN " << lsn);
  mysql_mutex_assert_owner(&mutex);
  if (pages_it != pages.end() && pages_it->first.space() == page_id.space())
    pages_it= pages.end();
  for (recv_sys_t::map::iterator p = pages.lower_bound(page_id);
       p != pages.end() && p->first.space() == page_id.space();)
  {
    recv_sys_t::map::iterator r = p++;
    if (r->second.trim(lsn))
    {
      ut_ad(!r->second.being_processed);
      pages.erase(r);
    }
  }
  DBUG_VOID_RETURN;
}

inline dberr_t recv_sys_t::read(os_offset_t total_offset, span<byte> buf)
{
  size_t file_idx= static_cast<size_t>(total_offset / log_sys.file_size);
  os_offset_t offset= total_offset % log_sys.file_size;
  return file_idx
    ? recv_sys.files[file_idx].read(offset, buf)
    : log_sys.log.read(offset, buf);
}

inline size_t recv_sys_t::files_size()
{
  ut_ad(!files.empty());
  return files.size();
}

/** Apply a FILE_DELETE record. */
ATTRIBUTE_COLD static void fil_delete_apply(fil_space_t *space) noexcept
{
  if (log_sys.archive)
  {
    /*
      In recovery with innodb_log_archive=ON there may be a situation like
      the following:

      FILE_RENAME(123, t1.ibd, #sql-ib123.ibd)
      FILE_CREATE(124, #sql-alter-.ibd)
      FILE_RENAME(124, #sql-alter-.ibd, t1.ibd)
      FILE_DELETE(123, #sql-ib123.ibd)

      In such a scenario, we must delete the old file in order to
      avoid a name clash in recv_rename_files().

      In normal crash recovery, at most one file operation can be
      pending, and it will be handled by rollback or purge.
    */
    if (FSP_FLAGS_HAS_DATA_DIR(space->flags))
      RemoteDatafile::delete_link_file(space->name());
    os_file_delete(innodb_data_file_key, space->chain.start->name);
  }
  fil_space_free(space->id, false);
}

/** Apply a FILE_DELETE record to a tablespace that has not been loaded yet. */
ATTRIBUTE_COLD static void fil_delete_apply(uint32_t id, const char *name)
  noexcept
{
  if (log_sys.archive)
  {
    fil_space_t *space{nullptr};
    if (fil_ibd_load(id, name, space) == FIL_LOAD_OK)
    {
      ut_ad(space);
      fil_delete_apply(space);
      return;
    }
    ut_ad(!space);
  }
}

/** Check if the file of a deleted tablespace was left behind
by a server that was killed after FILE_DELETE had been made durable.
This must be called while recovery is active, because only then
can an unflushed first page of a file be recognized as FIL_LOAD_DEFER.
@param fname     FILE_DELETE name
@param id        tablespace identifier
@param deferred  whether the first page of the tablespace was not valid
                 when FILE_CREATE was parsed
@return whether the file is to be deleted */
static bool file_delete_leftover(const file_name_t &fname, uint32_t id,
                                 bool deferred)
{
  if (srv_operation != SRV_OPERATION_NORMAL || srv_force_recovery ||
      srv_read_only_mode)
    return false;

  fil_space_t *space;
  switch (fil_ibd_load(id, fname.name.c_str(), space)) {
  case FIL_LOAD_OK:
    /* The first page carries the tablespace identifier. */
    fil_space_free(id, false);
    return true;
  case FIL_LOAD_DEFER:
    /* Only a FILE_CREATE record proves that the unwritten file was
    created for this tablespace. */
    return deferred;
  default:
    return false;
  }
}

/** Process a FILE_DELETE record. FILE_DELETE records are rare,
and we want FILE_MODIFY records to be processed as efficiently as possible.
@param fname     FILE_DELETE name
@param space_id  the tablespace ID
@return the file name mapping */
ATTRIBUTE_COLD ATTRIBUTE_NOINLINE
static file_name_t &
file_delete_process(file_name_t &fname, uint32_t space_id)
{
  fname.status= file_name_t::DELETED;
  std::pair<recv_spaces_t::iterator,bool> p=
    recv_spaces.emplace(space_id, fname);
  ut_ad(p.first->first == space_id);

  file_name_t &f= p.first->second;
  ut_ad(!f.space || f.space->id == space_id);
  if (!p.second)
    /* This tablespace was previously encountered, possibly with a
    different name.  Because orphan_files points to the recv_spaces
    entry f, we must replace the FILE_DELETE name. */
    f.name= fname.name;
  auto d= deferred_spaces.find(space_id);
  /* deferred_spaces must be a proper subset of recv_spaces. */
  ut_ad(!d || !p.second);
  if (d)
    d->deleted= true;
  if (p.second)
    fil_delete_apply(space_id, fname.name.c_str());
  else if (f.status != file_name_t::DELETED)
  {
    f.status= file_name_t::DELETED;
    if (f.space)
    {
      fil_delete_apply(f.space);
      f.space= nullptr;
    }
  }

  ut_ad(!f.space);
  f.create_lsn= 0;
  if (file_delete_leftover(fname, space_id, d != nullptr))
    orphan_files.emplace(&f);
  return f;
}

/** Delete the orphan_files at the end of recv_sys_t::apply(true). */
static void recv_delete_orphan_files() noexcept
{
  for (const file_name_t *f : orphan_files)
    os_file_delete_if_exists(innodb_data_file_key, f->name.c_str(), nullptr);
  orphan_files.clear();
}

/** Process a file name from a FILE_* record.
@param[in]	name		file name
@param[in]	len		length of the file name
@param[in]	space_id	the tablespace ID
@param[in]	ftype		FILE_CREATE, FILE_MODIFY, FILE_DELETE,
				or FILE_RENAME
@param[in]	if_exists	whether to check if the tablespace exists
@return the file name mapping */
static file_name_t &
fil_name_process(const char *name, ulint len, uint32_t space_id,
                 mfile_type_t ftype, bool if_exists)
{
	ut_ad(srv_operation <= SRV_OPERATION_EXPORT_RESTORED
	      || srv_operation == SRV_OPERATION_RESTORE
	      || srv_operation == SRV_OPERATION_RESTORE_EXPORT);

	file_name_t fname{std::string{name, len}};
	if (UNIV_LIKELY(ftype == FILE_MODIFY)) {
	} else if (UNIV_UNLIKELY(ftype == FILE_DELETE)) {
		return file_delete_process(fname, space_id);
	} else {
		/* A FILE_CREATE or FILE_RENAME may make the file name
		of a FILE_DELETE belong to another tablespace. FILE_MODIFY
		(also for the source of FILE_RENAME) cannot, because the
		name must have been occupied by one of those records. */
		orphan_files.erase(&fname);
	}

	/* We will also emplace fname.space=nullptr into the map, so that
	further checks can ensure that a FILE_MODIFY record was
	scanned before applying any page records for the space_id. */
	std::pair<recv_spaces_t::iterator,bool> p = recv_spaces.emplace(
		space_id, fname);
	ut_ad(p.first->first == space_id);

	file_name_t&	f = p.first->second;
	ut_ad(!f.space || f.space->id == space_id);
	auto d = deferred_spaces.find(space_id);
	/* deferred_spaces must be a proper subset of recv_spaces.
	Both here and in recv_validate_tablespace(), deferred_spaces.add()
	may only be invoked for entries that exist in recv_spaces. */
	ut_ad(!d || !p.second);

	if (d || p.second /* the first FILE_MODIFY or FILE_RENAME */
	    || f.name != fname.name) {
		if (f.name.size() == 0) {
			/* Augment the recv_spaces.emplace_hint() for the
			FILE_MODIFY record that had been added by
			recv_sys_t::parse() */
			f.name = fname.name;
		}

		fil_space_t*	space;

		/* Check if the tablespace file exists and contains
		the space_id. If not, ignore the file after displaying
		a note. Abort if there are multiple files with the
		same space_id. */
		switch (fil_load_status s
			= fil_ibd_load(space_id, fname.name.c_str(), space)) {
		case FIL_LOAD_OK:
			ut_ad(space != NULL);

			deferred_spaces.remove(space_id);
			if (!f.space) {
				if (f.size
				    || f.flags != f.initial_flags) {
					fil_space_set_recv_size_and_flags(
						space->id, f.size, f.flags);
				}

				f.space = space;
				goto same_space;
			} else if (f.space == space) {
same_space:
				f.name = fname.name;
				f.status = file_name_t::NORMAL;
			} else {
				sql_print_error("InnoDB: Tablespace " UINT32PF
						" has been found"
						" in two places:"
						" '%.*s' and '%.*s'."
						" You must delete"
						" one of them.",
						space_id,
						int(f.name.size()),
						f.name.data(),
						int(fname.name.size()),
						fname.name.data());
				recv_sys.set_corrupt_fs();
			}
			break;

		case FIL_LOAD_ID_CHANGED:
		case FIL_LOAD_NOT_FOUND:
			/* No matching tablespace was found; maybe it
			was renamed, and we will find a subsequent
			FILE_* record. */
			ut_ad(space == NULL);

			if (f.create_lsn) {
				if (d && ftype == FILE_RENAME) {
rename:
					d->file_name = fname.name;
					f.name = fname.name;
				}
				break;
			}

			if (ftype == FILE_CREATE) {
				goto deferred_create;
			}

			if (s == FIL_LOAD_ID_CHANGED) {
				break;
			}

			if (srv_force_recovery
			    || srv_operation == SRV_OPERATION_RESTORE) {
				/* Without innodb_force_recovery,
				missing tablespaces will only be
				reported in
				recv_init_crash_recovery_spaces().
				Enable some more diagnostics when
				forcing recovery. */

				sql_print_information(
					"InnoDB: At LSN: " LSN_PF
					": unable to open file %.*s"
					" for tablespace " UINT32PF,
					recv_sys.lsn,
					int(fname.name.size()),
					fname.name.data(), space_id);
			}
			break;

		case FIL_LOAD_DEFER:
			if (d && ftype == FILE_RENAME && f.create_lsn) {
				goto rename;
			}
			if (!if_exists) {
				goto deferred_create;
			}
			break;
		case FIL_LOAD_INVALID:
			ut_ad(space == NULL);
			if (srv_force_recovery == 0) {
				sql_print_error("InnoDB: Recovery cannot access"
						" file %.*s (tablespace "
						UINT32PF ")", int(len), name,
						space_id);
				sql_print_information("InnoDB: You may set "
						      "innodb_force_recovery=1"
						      " to ignore this and"
						      " possibly get a"
						      " corrupted database.");
				recv_sys.set_corrupt_fs();
				break;
			}

			sql_print_warning("InnoDB: Ignoring changes to"
					  " file %.*s (tablespace "
					  UINT32PF ")"
					  " due to innodb_force_recovery",
					  int(len), name, space_id);
		}
	} else if (ftype == FILE_CREATE) {
deferred_create:
		/* fil_ibd_create() writes FILE_MODIFY followed by FILE_CREATE.
		fil_ibd_load() may have found a valid file when processing the
		FILE_MODIFY record. */
		if (!f.space) {
			deferred_spaces.add(space_id, fname.name.c_str());
		}
	}

	return f;
}

void recv_sys_t::close_files()
{
  for (auto &file : files)
    if (file.is_opened())
      file.close();
  files.clear();
  files.shrink_to_fit();
}

/** Clean up after recv_sys_t::create() */
void recv_sys_t::close()
{
  ut_ad(this == &recv_sys);

  if (is_initialised())
  {
    dblwr.pages.clear();
    ut_d(mysql_mutex_lock(&mutex));
    clear();
    deferred_spaces.clear();
    ut_d(mysql_mutex_unlock(&mutex));

    scanned_lsn= 0;
    mysql_mutex_destroy(&mutex);
  }

  recv_spaces.clear();
  orphan_files.clear();
  renamed_spaces.clear();
  mlog_init.clear();
  close_files();
}

/** Initialize the redo log recovery subsystem. */
void recv_sys_t::create()
{
	ut_ad(this == &recv_sys);
	ut_ad(!is_initialised());
	mysql_mutex_init(recv_sys_mutex_key, &mutex, nullptr);

	apply_log_recs = false;

	len = 0;
	offset = 0;
	lsn = 0;
	scanned_lsn = 1;
	found_corrupt_log = false;
	found_corrupt_fs = false;
	file_checkpoint = 0;
	progress_time = time(NULL);
	ut_ad(pages.empty());
	pages_it = pages.end();

	ut_ad(!tmp_buf);

	memset(truncated_undo_spaces, 0, sizeof truncated_undo_spaces);
	truncated_sys_space= {0, 0};
	UT_LIST_INIT(blocks, &buf_block_t::unzip_LRU);
}

/** Clear a fully processed set of stored redo log records. */
void recv_sys_t::clear()
{
  mysql_mutex_assert_owner(&mutex);
  apply_log_recs= false;
  ut_ad(!after_apply || found_corrupt_fs || !UT_LIST_GET_LAST(blocks));
  pages.clear();
  pages_it= pages.end();

  for (buf_block_t *block= UT_LIST_GET_LAST(blocks); block; )
  {
    buf_block_t *prev_block= UT_LIST_GET_PREV(unzip_LRU, block);
    ut_ad(block->page.state() == buf_page_t::MEMORY);
    block->page.hash= nullptr;
    UT_LIST_REMOVE(blocks, block);
    MEM_MAKE_ADDRESSABLE(block->page.frame, srv_page_size);
    buf_block_free(block);
    block= prev_block;
  }
}

void recv_sys_t::tmp_free() noexcept
{
  if (!tmp_buf)
    return;

  /* GCC deletes a plain memset() that is followed by free(). */
  static void *(*const volatile erase)(void*, int, size_t)= memset;
  erase(tmp_buf, 0, tmp_buf_size);
  /* The member function recv_sys_t::free() hides the one from <cstdlib>. */
  std::free(tmp_buf);
  tmp_buf= nullptr;
}

/** Free most recovery data structures. */
void recv_sys_t::debug_free()
{
  ut_ad(this == &recv_sys);
  ut_ad(is_initialised());
  mysql_mutex_lock(&mutex);

  recovery_on= false;
  recv_needed_recovery= false;
  pages.clear();
  pages_it= pages.end();
  log_archive.clear();
  tmp_free();

  mysql_mutex_unlock(&mutex);
}

/** Free a redo log snippet.
@param data buffer allocated in add() */
inline void recv_sys_t::free(const void *data)
{
  ut_ad(!ut_align_offset(data, ALIGNMENT));
  mysql_mutex_assert_owner(&mutex);

  buf_block_t *block= buf_pool.block_from(data);
  ut_ad(block->page.frame == page_align(data));
  ut_ad(block->page.state() == buf_page_t::MEMORY);
  ut_ad(uint16_t(block->page.free_offset - 1) < srv_page_size);
  ut_ad(block->page.used_records);
  if (!--block->page.used_records)
  {
    block->page.hash= nullptr;
    UT_LIST_REMOVE(blocks, block);
    MEM_MAKE_ADDRESSABLE(block->page.frame, srv_page_size);
    buf_block_free(block);
  }
}


/** @return whether a log_t::FORMAT_10_5 log block checksum matches */
static bool recv_check_log_block(const byte *buf)
{
  return mach_read_from_4(my_assume_aligned<4>(508 + buf)) ==
    my_crc32c(0, buf, 508);
}

/** Calculate the checksum for a log block using the pre-10.2.2 algorithm. */
inline uint32_t log_block_calc_checksum_format_0(const byte *b)
{
  uint32_t sum= 1;
  const byte *const end= &b[512 - 4];

  for (uint32_t sh= 0; b < end; )
  {
    sum&= 0x7FFFFFFFUL;
    sum+= uint32_t{*b} << sh++;
    sum+= *b++;
    if (sh > 24)
      sh= 0;
  }

  return sum;
}

/** Determine if a redo log from before MariaDB 10.2.2 is clean.
@return error code
@retval DB_SUCCESS      if the redo log is clean
@retval DB_CORRUPTION   if the redo log is corrupted
@retval DB_ERROR        if the redo log is not empty */
ATTRIBUTE_COLD static dberr_t recv_log_recover_pre_10_2()
{
  uint64_t max_no= 0;

  ut_ad(log_sys.format == 0);

  /** Offset of the first checkpoint checksum */
  constexpr uint CHECKSUM_1= 288;
  /** Offset of the second checkpoint checksum */
  constexpr uint CHECKSUM_2= CHECKSUM_1 + 4;
  /** the checkpoint LSN field */
  constexpr uint CHECKPOINT_LSN= 8;
  /** Most significant bits of the checkpoint offset */
  constexpr uint OFFS_HI= CHECKSUM_2 + 12;
  /** Least significant bits of the checkpoint offset */
  constexpr uint OFFS_LO= 16;

  lsn_t source_offset= 0;
  const lsn_t log_size{(log_sys.file_size - 2048) * recv_sys.files_size()};
  for (size_t field= 512; field < 2048; field+= 1024)
  {
    const byte *buf= log_sys.buf + field;

    if (static_cast<uint32_t>(ut_fold_binary(buf, CHECKSUM_1)) !=
        mach_read_from_4(buf + CHECKSUM_1) ||
        static_cast<uint32_t>(ut_fold_binary(buf + CHECKPOINT_LSN,
                                             CHECKSUM_2 - CHECKPOINT_LSN)) !=
        mach_read_from_4(buf + CHECKSUM_2))
    {
      DBUG_PRINT("ib_log", ("invalid pre-10.2.2 checkpoint %zu", field));
      continue;
    }

    if (!log_crypt_101_read_checkpoint(buf))
    {
      sql_print_error("InnoDB: Decrypting checkpoint failed");
      continue;
    }

    const uint64_t checkpoint_no= mach_read_from_8(buf);

    DBUG_PRINT("ib_log", ("checkpoint " UINT64PF " at " LSN_PF " found",
                          checkpoint_no,
                          mach_read_from_8(buf + CHECKPOINT_LSN)));

    if (checkpoint_no < max_no)
      continue;

    const lsn_t o= lsn_t{mach_read_from_4(buf + OFFS_HI)} << 32 |
      mach_read_from_4(buf + OFFS_LO);
    if (o >= 0x80c && (o & ~511) + 512 < log_size)
    {
      max_no= checkpoint_no;
      log_sys.last_checkpoint_lsn= mach_read_from_8(buf + CHECKPOINT_LSN);
      source_offset= o;
    }
  }

  const char *uag= srv_operation == SRV_OPERATION_NORMAL
    ? "InnoDB: Upgrade after a crash is not supported."
    : "mariadb-backup --prepare is not possible.";

  if (!log_sys.last_checkpoint_lsn)
  {
    sql_print_error("%s"
                    " This redo log was created before MariaDB 10.2.2,"
                    " and we did not find a valid checkpoint."
                    " Please follow the instructions at"
                    " https://mariadb.com/docs/server/server-management/install-and-upgrade-mariadb/upgrading", uag);
    return DB_ERROR;
  }

  static const char pre_10_2[]=
    " This redo log was created before MariaDB 10.2.2";

  byte *buf= const_cast<byte*>(field_ref_zero);

  if (source_offset < (log_sys.is_mmap() ? log_sys.file_size : 4096))
    memcpy_aligned<512>(buf, &log_sys.buf[source_offset & ~511], 512);
  else
    if (dberr_t err= recv_sys.read(source_offset & ~511, {buf, 512}))
      return err;

  if (log_block_calc_checksum_format_0(buf) !=
      mach_read_from_4(my_assume_aligned<4>(buf + 508)) &&
      !log_crypt_101_read_block(buf, log_sys.last_checkpoint_lsn))
  {
    sql_print_error("%s%s, and it appears corrupted.", uag, pre_10_2);
    return DB_CORRUPTION;
  }

  if (mach_read_from_2(buf + 4) == (source_offset & 511))
    return DB_SUCCESS;

  if (buf[20 + 32 * 9] == 2)
    sql_print_error("InnoDB: Cannot decrypt log for upgrading."
                    " The encrypted log was created before MariaDB 10.2.2.");
  else
    sql_print_error("%s%s. You must start up and shut down"
                    " MariaDB 10.1 or MySQL 5.6 or earlier"
                    " on the data directory.",
                    uag, pre_10_2);

  return DB_ERROR;
}

/** Determine if a redo log from MariaDB 10.2.2, 10.3, 10.4, or 10.5 is clean.
@param lsn_offset  checkpoint LSN offset
@return	error code
@retval	DB_SUCCESS	if the redo log is clean
@retval	DB_CORRUPTION	if the redo log is corrupted
@retval	DB_ERROR	if the redo log is not empty */
static dberr_t recv_log_recover_10_5(lsn_t lsn_offset)
{
  byte *buf= const_cast<byte*>(field_ref_zero);

  if (lsn_offset < (log_sys.is_mmap() ? log_sys.file_size : 4096))
    memcpy_aligned<512>(buf, &log_sys.buf[lsn_offset & ~511], 512);
  else
  {
    if (dberr_t err= recv_sys.read(lsn_offset & ~lsn_t{4095}, {buf, 4096}))
      return err;
    buf+= lsn_offset & 0xe00;
  }

  if (!recv_check_log_block(buf))
  {
    sql_print_error("InnoDB: Invalid log header checksum");
    return DB_CORRUPTION;
  }

  if (log_sys.is_encrypted() &&
      !log_decrypt(buf, log_sys.last_checkpoint_lsn & ~511, 512))
    return DB_ERROR;

  /* On a clean shutdown, the redo log will be logically empty
  after the checkpoint lsn. */

  if (mach_read_from_2(my_assume_aligned<2>(buf + 4)) != (lsn_offset & 511))
    return DB_ERROR;

  return DB_SUCCESS;
}

/** @return if the specified innodb_log_recovery_target is being violated */
static bool recv_sys_invalid_rpo(lsn_t lsn) noexcept
{
  if (!recv_sys.rpo || recv_sys.rpo >= lsn)
    return false;
  sql_print_error("InnoDB: cannot fulfil innodb_log_recovery_target=%"
                  PRIu64 "<%" PRIu64, recv_sys.rpo, lsn);
  log_sys.set_recovered_lsn(lsn);
  return true;
}

inline void log_t::stash_archive_file() noexcept
{
  ut_ad(log.is_opened());
  ut_ad(archive);
  ut_ad(is_mmap() == !checkpoint_buf);
  if (resize_log.is_opened())
  {
    ut_ad(!is_mmap() == !resize_buf);
    if (resize_buf)
      my_munmap(resize_buf, size_t(resize_target));
    resize_log.close();
  }
  if (is_mmap())
  {
    resize_buf= buf;
    buf= nullptr;
  }
  std::swap(log, resize_log);
  resize_target= file_size;
  writer= nullptr;
}

/** @return whether the log file header is all zero */
ATTRIBUTE_COLD static bool log_file_is_zero() noexcept
{
  ut_ad(log_sys.latch_have_wr());
  ut_ad(log_sys.archive);
  ut_ad(log_sys.is_mmap() == !log_sys.checkpoint_buf);

  size_t size= log_sys.write_size;
  if (const byte *buf= log_sys.checkpoint_buf)
  {
    if (memcmp_aligned<512>(buf, field_ref_zero, size))
      return false;
  }
  else
    return !memcmp_aligned<512>(log_sys.buf, field_ref_zero,
                                UNIV_PAGE_SIZE_MAX);

  size= UNIV_PAGE_SIZE_MAX - size;
  return log_sys.log.read(0, {log_sys.buf, size}) == DB_SUCCESS &&
    !memcmp_aligned<512>(log_sys.buf, field_ref_zero, size);
}

dberr_t recv_sys_t::find_checkpoint()
{
  byte *buf;
  lsn_t first_lsn= 0;
  bool read_only{srv_read_only_mode || srv_operation >= SRV_OPERATION_BACKUP};
  os_offset_t size= 0;

  ut_ad(pages.empty());
  ut_ad(log_archive.empty());
  pages_it= pages.end();

  if (files.empty())
  {
    file_checkpoint= 0;
    int archive= log_sys.archive;
  retry:
    std::string path{log_sys.get_circular_path()};
    bool success;
    os_file_t file{os_file_create_func(path.c_str(), archive < 0
                                       ? OS_FILE_OPEN : OS_FILE_OPEN_SILENT,
                                       OS_LOG_FILE, read_only, &success)};
    if (file != OS_FILE_CLOSED)
    {
      if (archive > 0)
      {
        sql_print_error("InnoDB: innodb_log_archive=ON but %s exists",
                        path.c_str());
        return DB_ERROR;
      }
    }
    else if (archive < 0 || srv_operation != SRV_OPERATION_NORMAL)
      return DB_ERROR;
    else
    {
      path.reserve(strlen(srv_log_group_home_dir) +
                   sizeof "/ib_0000000000000000.log");
      if (!tmp_buf)
      {
        tmp_buf= static_cast<byte*>(malloc(tmp_buf_size));
        if (!tmp_buf)
          return DB_OUT_OF_MEMORY;
      }
#ifdef _WIN32
      WIN32_FIND_DATAA entry;
      path.assign(srv_log_group_home_dir);
      switch (path.back()) {
      case '\\': case '/':
        break;
      default:
        path.push_back('/');
      }
      path.append("ib_????????????????.log");
      HANDLE d= FindFirstFileA(path.c_str(), &entry);
      if (d != INVALID_HANDLE_VALUE)
        goto readdir;
#else
      DIR *d= opendir(srv_log_group_home_dir);
      if (d)
        goto readdir;
#endif
    no_archive_found:
      if (archive)
      {
        sql_print_error("InnoDB: innodb_log_archive files not found in '%s'",
                        srv_log_group_home_dir);
        return DB_ERROR;
      }
      archive= -1;
      goto retry;

    readdir:
#ifdef _WIN32
      do
      {
        if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
          continue;
        lsn_t lsn;
        int n{0};
        const char *fn{entry.cFileName};
        if (1 != sscanf(fn, LOG_ARCHIVE_NAME "%n", &lsn, &n) || fn[n] ||
            lsn < log_t::FIRST_LSN)
          continue;
        LARGE_INTEGER filesize;
        filesize.LowPart= entry.nFileSizeLow;
        filesize.HighPart= entry.nFileSizeHigh;
        if ((filesize.LowPart & 4095) ||
            lsn_t(filesize.QuadPart) < log_t::FILE_SIZE_MIN)
        {
          sql_print_warning("InnoDB: ignoring %s", fn);
          continue;
        }
        size= filesize.QuadPart;
        log_archive.emplace
          (lsn, archive_log{lsn - log_t::START_OFFSET + size,
                            log_t::log_access(entry.dwFileAttributes &
                                              FILE_ATTRIBUTE_READONLY)});
      }
      while (FindNextFile(d, &entry));
      FindClose(d);
#else
      while (dirent *e= readdir(d))
      {
        lsn_t lsn;
        int n{0};
        const char *fn{e->d_name};
        if (1 != sscanf(fn, LOG_ARCHIVE_NAME "%n", &lsn, &n) || fn[n] ||
            lsn < log_t::FIRST_LSN)
          continue;
        path.assign(srv_log_group_home_dir);
        path.push_back('/');
        struct stat st;
        if (stat(log_sys.append_archive_name(path, lsn).c_str(), &st) ||
            (st.st_size & 4095) ||
            lsn_t(st.st_size) < log_t::FILE_SIZE_MIN)
        {
          sql_print_warning("InnoDB: ignoring %s", path.c_str());
          continue;
        }
        size= st.st_size;
        log_archive.emplace
          (lsn, archive_log{lsn - log_t::START_OFFSET + size,
                            log_t::log_access(!(st.st_mode & 0200))});
      }
      closedir(d);
#endif

      const archive_map::const_iterator end= log_archive.cend();
      archive_map::const_iterator found_recovery_start= end;
      archive_map::iterator i= log_archive.begin(), start= i;
      if (i == end)
        goto no_archive_found;
      log_sys.format= srv_encrypt_log
        ? log_t::FORMAT_ENC_11 : log_t::FORMAT_10_8;
      log_sys.archive= true;
      for (;;)
      {
        const archive_map::iterator prev= i++;
        const lsn_t last{prev->second.end};
        if (recovery_start >= prev->first && recovery_start < last)
          found_recovery_start= prev;
        if (i == end)
          break;
        if (last != i->first)
        {
          log_archive.erase(log_archive.begin(), start= i);
          found_recovery_start= end;
        }
      }

      if (recovery_start && found_recovery_start == end)
      {
        sql_print_error("InnoDB: No matching file found for"
                        " innodb_log_recovery_start=" LSN_PF, recovery_start);
        return DB_ERROR;
      }

      i= log_archive.end();
      byte last_checkpoint_buf[log_t::WRITE_SIZE_MAX];
      for (uint16_t last_checkpoint_no= log_sys.next_checkpoint_no= UINT16_MAX;
           i != start; )
      {
        --i;
        if (uint16_t(~last_checkpoint_no) &&
            recovery_start && i != found_recovery_start)
        {
          log_sys.unstash_archive_file();
          continue;
        }
        path.assign(srv_log_group_home_dir);
        switch (path.back()) {
#ifdef _WIN32
        case '\\':
#endif
        case '/':
          break;
        default:
          path.push_back('/');
        }
        read_only= bool(i->second.access);
        ut_ad(log_t::log_access(read_only) == i->second.access);
        read_only|= !!uint16_t(~last_checkpoint_no);
        const bool open_read_only{read_only || rpo || srv_read_only_mode};
        file=
          os_file_create_func(log_sys.append_archive_name(path, i->first).
                              c_str(), OS_FILE_OPEN, OS_LOG_FILE,
                              open_read_only, &success);
        if (file == OS_FILE_CLOSED)
          return DB_ERROR;

        if (UNIV_UNLIKELY(log_sys.buf_size > i->second.end - i->first))
          log_sys.buf_size= unsigned(i->second.end - i->first);

        if (!log_sys.attach(file, i->second.end - i->first +
                            log_t::START_OFFSET, log_t::READ_ONLY))
        {
          os_file_close(file);
          return DB_ERROR;
        }
        const dberr_t err=
          find_checkpoint_archived(i->first, !read_only && i != start);
        if (!uint16_t(~last_checkpoint_no))
        {
          /* Determine the end of checkpoints in the last log file. */
          if (err == DB_SUCCESS)
          {
            last_checkpoint_no= log_sys.next_checkpoint_no;
            ut_ad(last_checkpoint_no > uint16_t(4 * log_sys.is_encrypted()));
            ut_ad(last_checkpoint_no <= uint16_t{log_t::START_OFFSET});
            if (!recovery_start || i == found_recovery_start)
              return DB_SUCCESS;
            log_sys.next_checkpoint_no= UINT16_MAX;
            if (const byte *checkpoint_buf= log_sys.checkpoint_buf)
            {
              /* Clear any garbage that may have been left behind by a
              crash during log_t::write_checkpoint() or log_t::set_archive().
              See also log_t::clear_mmap() and log_t::attach(). */
              const size_t bs{log_sys.write_size};
              memcpy(last_checkpoint_buf, checkpoint_buf, bs);
              const size_t tail= (last_checkpoint_no * 8) & (bs - 1);
              memset(last_checkpoint_buf + tail, 0, bs - tail);
            }
            goto next;
          }

          const byte *buf= log_sys.checkpoint_buf;
          if (!buf)
            buf= log_sys.buf;
          switch (my_betoh32(*reinterpret_cast<const uint32_t*>(buf))) {
          case log_t::FORMAT_10_8:
          case log_t::FORMAT_ENC_11:
            if (recv_check_log_block(buf))
            {
              was_archive= true;
#ifdef HAVE_PMEM
              if (log_sys.is_mmap_writeable())
              {
                log_sys.log.close();
                log_sys.archive= false;
                mtr_t::finisher_update();
              }
              else
#endif
                log_sys.archive= false;
              file= OS_FILE_CLOSED;
              goto circular_log_recovery;
            }
            /* fall through */
            goto found_bad_header;
          default:
            if (log_file_is_zero())
              /* There is no checkpoint in this file. There may be
              some log records, or this is a zero-filled preallocated
              file. We will know at log_t::set_recovered_lsn(). */;
            else
            found_bad_header:
              last_checkpoint_no= uint16_t(4 * log_sys.is_encrypted());
          }
        }
        else if (err == DB_SUCCESS)
        {
          ut_ad(!recovery_start || i == found_recovery_start);
          /* Restore the checkpoint number of the last log file. */
          log_sys.next_checkpoint_no= last_checkpoint_no;
          ut_ad(log_sys.is_mmap() == !log_sys.checkpoint_buf);
          if (byte *checkpoint_buf= log_sys.checkpoint_buf)
            memcpy(checkpoint_buf, last_checkpoint_buf, log_sys.write_size);
          return DB_SUCCESS;
        }

        if ((recovery_start ? i == found_recovery_start : read_only) ||
            i == start)
          return err;
      next:
        log_sys.stash_archive_file();
      }
    }

    ut_ad(!log_sys.archive);
    size= os_file_get_size(file);
    if (!size)
    {
      if (srv_operation != SRV_OPERATION_NORMAL)
        goto too_small;
    }
    else
    {
      if (size < log_t::START_OFFSET + SIZE_OF_FILE_CHECKPOINT)
      {
      too_small:
        sql_print_error("InnoDB: File %s is too small", path.c_str());
      err_exit:
        os_file_close(file);
        return DB_ERROR;
      }
      else if (!log_sys.attach(file, size, log_t::log_access(read_only)))
        goto err_exit;
      else
        file= OS_FILE_CLOSED;
    }

  circular_log_recovery:
    ut_ad(!log_sys.archive);
    ut_ad(!log_sys.is_mmap_writeable() || !log_sys.is_opened());
    files.emplace_back(file);

    for (int i= 1; i < 101; i++)
    {
      path= log_sys.get_circular_path(i);
      file= os_file_create_func(path.c_str(),
                                OS_FILE_OPEN_SILENT,
                                OS_LOG_FILE, true, &success);
      if (file == OS_FILE_CLOSED)
        break;
      const os_offset_t sz{os_file_get_size(file)};
      if (size != sz)
      {
        sql_print_error("InnoDB: Log file %.*s is of different size " UINT64PF
                        " bytes than other log files " UINT64PF " bytes!",
                        int(path.size()), path.data(), sz, size);
        first_lsn= LSN_MAX;
      }
      // file (in recv_sys.files) closed later by recv_sys_t::close_files().
      // @infer-ignore PULSE_RESOURCE_LEAK.
      files.emplace_back(file);
    }

    if (!size)
    {
      if (first_lsn == LSN_MAX)
        return DB_CORRUPTION;
      lsn= log_sys.last_checkpoint_lsn;
      log_sys.format= log_t::FORMAT_3_23;
      goto upgrade;
    }
  }
  else
    ut_ad(srv_operation == SRV_OPERATION_BACKUP);

  ut_ad(!log_sys.last_checkpoint_lsn);
  ut_ad(!log_sys.archive);
  ut_ad(!file_checkpoint);
  lsn= 0;
  buf= my_assume_aligned<4096>(log_sys.buf);
  if (!log_sys.is_mmap())
    if (dberr_t err= log_sys.log.read(0, {buf, log_sys.START_OFFSET}))
      return err;
  /* Check the header page checksum. There was no
  checksum in the first redo log format (version 0). */
  log_sys.format= mach_read_from_4(buf + LOG_HEADER_FORMAT);
  if (log_sys.format == log_t::FORMAT_3_23)
  {
    if (first_lsn == LSN_MAX)
      return DB_CORRUPTION;
    if (dberr_t err= recv_log_recover_pre_10_2())
      return err;
  upgrade:
    memset_aligned<4096>(const_cast<byte*>(field_ref_zero), 0, 4096);
    /* Mark the redo log for upgrading. */
    lsn= file_checkpoint= log_sys.last_checkpoint_lsn;
    log_sys.set_recovered_lsn(lsn);
    if (rpo && rpo != lsn)
    {
      sql_print_error("InnoDB: cannot fulfil innodb_log_recovery_target=%"
                      PRIu64 "!=%" PRIu64, rpo, lsn);
      return DB_CORRUPTION;
    }
    if (UNIV_LIKELY(lsn != 0))
      scanned_lsn= lsn;
    log_sys.next_checkpoint_no= 0;
    return DB_SUCCESS;
  }

  if (!recv_check_log_block(buf))
  {
    sql_print_error("InnoDB: Invalid log header checksum");
    return DB_CORRUPTION;
  }

  first_lsn= mach_read_from_8(buf + LOG_HEADER_START_LSN);
  log_sys.set_first_lsn(first_lsn);
  char creator[LOG_HEADER_CREATOR_END - LOG_HEADER_CREATOR + 1];
  memcpy(creator, buf + LOG_HEADER_CREATOR, sizeof creator);
  /* Ensure that the string is NUL-terminated. */
  creator[LOG_HEADER_CREATOR_END - LOG_HEADER_CREATOR]= 0;

  lsn_t lsn_offset= 0;

  switch (log_sys.format) {
  default:
    sql_print_error("InnoDB: Unsupported redo log format."
                    " The redo log was created with %s.", creator);
    return DB_ERROR;
  case log_t::FORMAT_ENC_11:
  case log_t::FORMAT_10_8:
    if (files.size() != 1)
    {
      sql_print_error("InnoDB: Expecting only ib_logfile0");
      return DB_CORRUPTION;
    }

    if (*reinterpret_cast<const uint32_t*>(buf + LOG_HEADER_FORMAT + 4) ||
        first_lsn < log_t::FIRST_LSN)
    {
      sql_print_error("InnoDB: Invalid ib_logfile0 header block;"
                      " the log was created with %s.", creator);
      return DB_CORRUPTION;
    }

    if (!mach_read_from_4(buf + LOG_HEADER_CREATOR_END) &&
        log_sys.format == log_t::FORMAT_10_8);
    else if (!log_crypt_read_header(buf + LOG_HEADER_CREATOR_END, false))
    {
      sql_print_error("InnoDB: Reading log encryption info failed;"
                      " the log was created with %s.", creator);
      return DB_ERROR;
    }
    else if (log_sys.format == log_t::FORMAT_10_8)
      log_sys.format= log_t::FORMAT_ENC_10_8;

    for (size_t field= log_t::CHECKPOINT_1; field <= log_t::CHECKPOINT_2;
         field+= log_t::CHECKPOINT_2 - log_t::CHECKPOINT_1)
    {
      buf= log_sys.buf + field;
      const lsn_t checkpoint_lsn{mach_read_from_8(buf)};
      const lsn_t end_lsn{mach_read_from_8(buf + 8)};
      if (checkpoint_lsn < first_lsn || end_lsn < checkpoint_lsn ||
          memcmp(buf + 16, field_ref_zero, 60 - 16) ||
          my_crc32c(0, buf, 60) != mach_read_from_4(buf + 60))
      {
        DBUG_PRINT("ib_log", ("invalid checkpoint at %zu", field));
        continue;
      }

      if (checkpoint_lsn >= log_sys.last_checkpoint_lsn)
        log_sys.set_recovered_checkpoint(checkpoint_lsn, lsn= end_lsn,
                                         field == log_t::CHECKPOINT_1);
    }
    if (!log_sys.last_checkpoint_lsn)
      goto got_no_checkpoint;
    else if (!log_sys.archived_lsn)
      log_sys.archived_lsn= lsn;
    if (recv_sys_invalid_rpo(lsn))
      return DB_READ_ONLY;
    if (!memcmp(creator, "Backup ", 7) && !rpo && !high_level_read_only)
      srv_start_after_restore= true;

    if (!tmp_buf)
    {
      tmp_buf= static_cast<byte*>(malloc(tmp_buf_size));
      if (!tmp_buf)
        return DB_OUT_OF_MEMORY;
    }
    return DB_SUCCESS;
  case log_t::FORMAT_10_5:
  case log_t::FORMAT_10_5 | log_t::FORMAT_ENCRYPTED:
    if (files.size() != 1)
    {
      sql_print_error("InnoDB: Expecting only ib_logfile0");
      return DB_CORRUPTION;
    }
    /* fall through */
  case log_t::FORMAT_10_2:
  case log_t::FORMAT_10_2 | log_t::FORMAT_ENCRYPTED:
  case log_t::FORMAT_10_3:
  case log_t::FORMAT_10_3 | log_t::FORMAT_ENCRYPTED:
  case log_t::FORMAT_10_4:
  case log_t::FORMAT_10_4 | log_t::FORMAT_ENCRYPTED:
    uint64_t max_no= 0;
    const lsn_t log_size{(log_sys.file_size - 2048) * files.size()};
    for (size_t field= 512; field < 2048; field += 1024)
    {
      const byte *b = buf + field;

      if (!recv_check_log_block(b))
      {
        DBUG_PRINT("ib_log", ("invalid checkpoint checksum at %zu", field));
        continue;
      }

      if (log_sys.is_encrypted() && !log_crypt_read_checkpoint_buf(b))
      {
        sql_print_error("InnoDB: Reading checkpoint encryption info failed.");
        continue;
      }

      const uint64_t checkpoint_no= mach_read_from_8(b);
      const lsn_t checkpoint_lsn= mach_read_from_8(b + 8);
      DBUG_PRINT("ib_log", ("checkpoint " UINT64PF " at " LSN_PF " found",
                            checkpoint_no, checkpoint_lsn));
      const lsn_t o{mach_read_from_8(b + 16)};
      if (checkpoint_no >= max_no && o >= 0x80c && (o & ~511) + 512 < log_size)
      {
        max_no= checkpoint_no;
        log_sys.last_checkpoint_lsn= checkpoint_lsn;
        log_sys.next_checkpoint_no= field == 512;
        lsn_offset= mach_read_from_8(b + 16);
      }
    }
  }

  if (!log_sys.last_checkpoint_lsn)
  {
  got_no_checkpoint:
    sql_print_error("InnoDB: No valid checkpoint was found;"
                    " the log was created with %s.", creator);
    return DB_ERROR;
  }

  if (first_lsn == LSN_MAX)
    return DB_CORRUPTION;

  if (dberr_t err= recv_log_recover_10_5(lsn_offset))
  {
    const char *msg1, *msg2, *msg3;
    msg1= srv_operation == SRV_OPERATION_NORMAL
      ? "InnoDB: Upgrade after a crash is not supported."
      : "mariadb-backup --prepare is not possible.";

    if (err == DB_ERROR)
    {
      msg2= srv_operation == SRV_OPERATION_NORMAL
        ? ". You must start up and shut down MariaDB "
        : ". You must use mariadb-backup ";
      msg3= (log_sys.format & ~log_t::FORMAT_ENCRYPTED) == log_t::FORMAT_10_5
        ? "10.7 or earlier." : "10.4 or earlier.";
    }
    else
      msg2= ", and it appears corrupted.", msg3= "";

    sql_print_error("%s The redo log was created with %s%s%s",
                    msg1, creator, msg2, msg3);
    return err;
  }

  goto upgrade;
}

/** Trim old log records for a page.
@param start_lsn oldest log sequence number to preserve
@return whether all the log for the page was trimmed */
inline bool page_recv_t::trim(lsn_t start_lsn)
{
  while (log.head)
  {
    if (log.head->lsn > start_lsn) return false;
    last_offset= 1; /* the next record must not be same_page */
    log_rec_t *next= log.head->next;
    recv_sys.free(log.head);
    log.head= next;
  }
  log.tail= nullptr;
  return true;
}


void page_recv_t::recs_t::rewind(lsn_t start_lsn)
{
  mysql_mutex_assert_owner(&recv_sys.mutex);
  log_phys_t *trim= static_cast<log_phys_t*>(head);
  ut_ad(trim);
  while (log_phys_t *next= static_cast<log_phys_t*>(trim->next))
  {
    ut_ad(trim->start_lsn < start_lsn);
    if (next->start_lsn == start_lsn)
      break;
    trim= next;
  }
  tail= trim;
  log_rec_t *l= tail->next;
  tail->next= nullptr;
  while (l)
  {
    log_rec_t *next= l->next;
    recv_sys.free(l);
    l= next;
  }
}


void page_recv_t::recs_t::clear()
{
  mysql_mutex_assert_owner(&recv_sys.mutex);
  for (const log_rec_t *l= head; l; )
  {
    const log_rec_t *next= l->next;
    recv_sys.free(l);
    l= next;
  }
  head= tail= nullptr;
}

/** Ignore any earlier redo log records for this page. */
inline void page_recv_t::will_not_read()
{
  ut_ad(!being_processed);
  skip_read= true;
  log.clear();
}

void recv_sys_t::erase(map::iterator p)
{
  ut_ad(p->second.being_processed <= 0);
  p->second.log.clear();
  pages.erase(p);
}

/** Free log for processed pages. */
void recv_sys_t::garbage_collect()
{
  mysql_mutex_assert_owner(&mutex);

  if (pages_it != pages.end() && pages_it->second.being_processed < 0)
    pages_it= pages.end();

  for (map::iterator p= pages.begin(); p != pages.end(); )
  {
    if (p->second.being_processed < 0)
    {
      map::iterator r= p++;
      erase(r);
    }
    else
      p++;
  }
}

/** Allocate a block from the buffer pool for recv_sys.pages */
ATTRIBUTE_COLD buf_block_t *recv_sys_t::add_block()
{
  for (bool freed= false;;)
  {
    const auto rs= UT_LIST_GET_LEN(blocks) * 2;
    mysql_mutex_lock(&buf_pool.mutex);
    const auto bs=
      UT_LIST_GET_LEN(buf_pool.free) + UT_LIST_GET_LEN(buf_pool.LRU);
    if (UNIV_LIKELY(bs > BUF_LRU_MIN_LEN || rs < bs))
    {
      buf_block_t *block= buf_LRU_get_free_block(have_mutex);
      mysql_mutex_unlock(&buf_pool.mutex);
      return block;
    }
    /* out of memory: redo log occupies more than 1/3 of buf_pool
    and there are fewer than BUF_LRU_MIN_LEN pages left */
    mysql_mutex_unlock(&buf_pool.mutex);
    if (freed)
      return nullptr;
    freed= true;
    garbage_collect();
  }
}

/** Wait for buffer pool to become available. */
ATTRIBUTE_COLD void recv_sys_t::wait_for_pool(size_t pages)
{
  mysql_mutex_unlock(&mutex);
  os_aio_wait_until_no_pending_reads(false);
  os_aio_wait_until_no_pending_writes(false);
  mysql_mutex_lock(&mutex);
  garbage_collect();
  mysql_mutex_lock(&buf_pool.mutex);
  const size_t available= UT_LIST_GET_LEN(buf_pool.free);
  mysql_mutex_unlock(&buf_pool.mutex);
  if (available < pages)
    buf_flush_sync_batch(lsn, false);
}

/** Register a redo log snippet for a page.
@param it       page iterator
@param l        redo log snippet
@param len      length of l, in bytes
@return whether we ran out of memory */
ATTRIBUTE_NOINLINE
bool recv_sys_t::add(map::iterator it, const byte *l, size_t len)
{
  mysql_mutex_assert_owner(&mutex);
  page_recv_t &recs= it->second;
  buf_block_t *block;

  switch (*l & 0x70) {
  case FREE_PAGE: case INIT_PAGE:
    recs.will_not_read();
    mlog_init.add(it->first, start_lsn); /* FIXME: remove this! */
    /* fall through */
  default:
    log_phys_t *tail= static_cast<log_phys_t*>(recs.log.last());
    if (!tail)
      break;
    if (tail->start_lsn != start_lsn)
      break;
    ut_ad(tail->lsn == lsn);
    block= UT_LIST_GET_LAST(blocks);
    ut_ad(block);
    const size_t used= uint16_t(block->page.free_offset - 1) + 1;
    ut_ad(used >= ALIGNMENT);
    const byte *end= const_cast<const log_phys_t*>(tail)->end();
    if (!((reinterpret_cast<size_t>(end + len) ^
           reinterpret_cast<size_t>(end)) & ~(ALIGNMENT - 1)))
    {
      /* Use already allocated 'padding' bytes */
append:
      MEM_MAKE_ADDRESSABLE(end + 1, len);
      /* Append to the preceding record for the page */
      tail->append(l, len);
      return false;
    }
    if (end <= &block->page.frame[used - ALIGNMENT] ||
        &block->page.frame[used] >= end)
      break; /* Not the last allocated record in the page */
    const size_t new_used= static_cast<size_t>
      (end - block->page.frame + len + 1);
    ut_ad(new_used > used);
    if (new_used > srv_page_size)
      break;
    block->page.free_offset=
      ut_calc_align<uint16_t>(static_cast<uint16_t>(new_used), ALIGNMENT);
    goto append;
  }

  const size_t size{log_phys_t::alloc_size(len)};
  ut_ad(size <= srv_page_size);
  void *buf;
  block= UT_LIST_GET_FIRST(blocks);
  if (UNIV_UNLIKELY(!block))
  {
  create_block:
    block= add_block();
    if (UNIV_UNLIKELY(!block))
      return true;
    block->page.used_records= 1;
    block->page.free_offset=
      ut_calc_align<uint16_t>(static_cast<uint16_t>(size), ALIGNMENT);
    static_assert(ut_is_2pow(ALIGNMENT), "ALIGNMENT must be a power of 2");
    UT_LIST_ADD_FIRST(blocks, block);
    MEM_MAKE_ADDRESSABLE(block->page.frame, size);
    MEM_NOACCESS(block->page.frame + size, srv_page_size - size);
    buf= block->page.frame;
  }
  else
  {
    size_t free_offset= block->page.free_offset;
    ut_ad(!ut_2pow_remainder(free_offset, ALIGNMENT));
    if (UNIV_UNLIKELY(!free_offset))
    {
      ut_ad(srv_page_size == 65536);
      goto create_block;
    }
    ut_ad(free_offset <= srv_page_size);
    free_offset+= size;

    if (free_offset > srv_page_size)
      goto create_block;

    block->page.used_records++;
    block->page.free_offset=
      ut_calc_align<uint16_t>(static_cast<uint16_t>(free_offset), ALIGNMENT);
    MEM_MAKE_ADDRESSABLE(block->page.frame + free_offset - size, size);
    buf= block->page.frame + free_offset - size;
  }

  recs.log.append(new (my_assume_aligned<ALIGNMENT>(buf))
                  log_phys_t{start_lsn, lsn, l, len});
  return false;
}

/** Store/remove the freed pages in fil_name_t of recv_spaces.
@param[in]	page_id		freed or init page_id
@param[in]	freed		TRUE if page is freed */
static ATTRIBUTE_NOINLINE
void store_freed_or_init_rec(page_id_t page_id, bool freed) noexcept
{
  uint32_t space_id= page_id.space();
  uint32_t page_no= page_id.page_no();
  if (space_id == TRX_SYS_SPACE || srv_is_undo_tablespace(space_id))
  {
    if (!srv_immediate_scrub_data_uncompressed)
      return;
    fil_space_t *space= fil_space_get(space_id);
    if (freed)
      space->free_page<true>(page_no);
    else
      space->free_page<false>(page_no);
    return;
  }

  recv_spaces_t::iterator i= recv_spaces.lower_bound(space_id);
  if (i != recv_spaces.end() && i->first == space_id)
  {
    if (freed)
      i->second.add_freed_page(page_no);
    else
      i->second.remove_freed_page(page_no);
  }
}

/** Wrapper for log_sys.buf[] between recv_sys.offset and recv_sys.len */
struct recv_buf
{
  const byte *ptr;

  constexpr recv_buf(const byte *ptr) : ptr(ptr) {}

  constexpr bool operator==(const recv_buf other) const
  { return ptr == other.ptr; }

  static const byte *end() noexcept { return &log_sys.buf[recv_sys.len]; }

  size_t get_offset() const noexcept
  {
    size_t offset= size_t(ptr - log_sys.buf);
    ut_ad(offset < recv_sys.len);
    return offset;
  }

  static constexpr bool is_split(const recv_buf&) noexcept { return false; }

  bool is_eof(size_t len= 0) const noexcept { return ptr + len >= end(); }
  byte operator*() const noexcept { return *ptr; }
  recv_buf operator+(size_t len) const noexcept
  { recv_buf r{*this}; return r+= len; }
  recv_buf &operator++() noexcept { return *this+= 1; }
  recv_buf &operator+=(size_t len) noexcept { ptr+= len; return *this; }

  size_t operator-(const recv_buf start) const noexcept
  {
    ut_ad(ptr >= start.ptr);
    return size_t(ptr - start.ptr);
  }

  uint32_t decode_varint() const noexcept { return mlog_decode_varint(ptr); }

  uint32_t crc32c(uint32_t crc, const recv_buf &start) const noexcept
  {
    return my_crc32c(crc, start.ptr, ptr - start.ptr);
  }

  void *memcpy(void *buf, size_t size) const noexcept
  { return ::memcpy(buf, ptr, size); }
};

/** Ring buffer wrapper for log_sys.buf[]; recv_sys.len == log_sys.file_size */
struct recv_ring : public recv_buf
{
  constexpr recv_ring(const byte *ptr) : recv_buf(ptr) {}

  size_t get_offset() const noexcept
  {
    size_t offset= size_t(ptr - log_sys.buf);
    if (offset == log_sys.file_size)
    {
      ut_ad(log_sys.is_mmap());
      offset= log_sys.START_OFFSET;
    }
    else
      ut_ad(offset < log_sys.file_size);
    return offset;
  }

  bool is_split(const recv_ring &end) const noexcept { return end.ptr < ptr; }
  constexpr static bool is_eof() { return false; }
  constexpr static bool is_eof(size_t) { return false; }

  byte operator*() const noexcept
  {
    ut_ad(ptr >= &log_sys.buf[log_sys.START_OFFSET]);
    ut_ad(ptr < end());
    return *ptr;
  }
  recv_ring operator+(size_t len) const noexcept
  { recv_ring r{*this}; return r+= len; }
  recv_ring &operator++() noexcept { return *this+= 1; }
  recv_ring &operator+=(size_t len) noexcept
  {
    ut_ad(ptr < end());
    ut_ad(ptr >= &log_sys.buf[log_sys.START_OFFSET]);
    ut_ad(len < recv_sys.MTR_SIZE_MAX * 2);
    ptr+= len;
    if (ptr >= end())
    {
      ptr-= recv_sys.len - log_sys.START_OFFSET;
      ut_ad(ptr >= &log_sys.buf[log_sys.START_OFFSET]);
      ut_ad(ptr < end());
    }
    return *this;
  }
  size_t operator-(const recv_ring &start) const noexcept
  {
    auto s= ptr - start.ptr;
    return s >= 0
      ? size_t(s)
      : size_t(s + recv_sys.len - log_sys.START_OFFSET);
  }

  uint32_t decode_varint() const noexcept
  {
    recv_ring log{*this};
    uint32_t i{*log};
    if (i < MIN_2BYTE)
      return i;
    uint32_t j{*++log};
    if (i < 0xc0)
      return MIN_2BYTE + ((i & ~0xc0) << 8 | j);
    j<<= 8;
    j|= *++log;
    if (i < 0xe0)
      return MIN_3BYTE + ((i & ~0xe0) << 16 | j);
    j<<= 8;
    j|= *++log;
    if (i < 0xf0)
      return MIN_4BYTE + ((i & ~0xf0) << 24 | j);
    if (i == 0xf0)
    {
      j<<= 8;
      j|= *++log;
      if (j <= ~MIN_5BYTE)
        return MIN_5BYTE + j;
    }
    return MLOG_DECODE_ERROR;
  }

  uint32_t crc32c(uint32_t crc, const recv_ring &start) const noexcept
  {
    return ptr >= start.ptr
      ? my_crc32c(crc, start.ptr, ptr - start.ptr)
      : my_crc32c(my_crc32c(crc, start.ptr, end() - start.ptr),
                  &log_sys.buf[log_sys.START_OFFSET],
                  ptr - &log_sys.buf[log_sys.START_OFFSET]);
  }

  void *memcpy(void *buf, size_t size) const noexcept
  {
    size_t wrap_size(end() - ptr);
    ut_ad(wrap_size < size);
    ::memcpy(buf, ptr, wrap_size);
    ::memcpy(static_cast<char*>(buf) + wrap_size,
             &log_sys.buf[log_sys.START_OFFSET], size - wrap_size);
    return buf;
  }
};

/** Buffer wrapper for memory-mapped log_sys.archive,
with the capability to warp from log_sys.buf to log_sys.resize_buf */
struct recv_warp : public recv_buf
{
  constexpr recv_warp(const byte *ptr) : recv_buf(ptr) {}

  size_t get_offset() const noexcept
  {
    size_t offset= size_t(ptr - log_sys.buf);
    if (offset < recv_sys.len)
      return offset;
    offset= size_t(ptr - &log_sys.resize_buf[log_sys.START_OFFSET]);
    ut_ad(offset < log_sys.resize_target);
    return recv_sys.len + offset;
  }

  bool is_split(const recv_warp &end) const noexcept
  {
    const size_t len{recv_sys.len};
    const byte *buf{log_sys.buf};
    int db= (size_t(end.ptr - buf) < len) - (size_t(ptr - buf) < len);
    ut_ad(db <= 0);
    return db != 0;
  }

  constexpr static bool is_eof() { return false; }
  constexpr static bool is_eof(size_t) { return false; }

  byte operator*() const noexcept
  {
    ut_ad((ptr >= &log_sys.buf[log_sys.START_OFFSET] && ptr < end()) ||
          (ptr >= &log_sys.resize_buf[log_sys.START_OFFSET] &&
           ptr < &log_sys.resize_buf[log_sys.resize_target]));
    return *ptr;
  }
  recv_warp operator+(size_t len) const noexcept
  { recv_warp r{*this}; return r+= len; }
  recv_warp &operator++() noexcept { return *this+= 1; }
  recv_warp &operator+=(size_t len) noexcept
  {
    ut_ad(len < recv_sys.MTR_SIZE_MAX * 2);
    const byte *const e{end()};
    const bool first{ptr < e && ptr >= log_sys.buf};
    ut_ad(!first || ptr >= &log_sys.buf[log_sys.START_OFFSET]);
    ptr+= len;
    if (first)
    {
      if (ptr < e)
        return *this;
      ptr= &log_sys.resize_buf[log_sys.START_OFFSET + (ptr - e)];
    }
    ut_ad(ptr >= &log_sys.resize_buf[log_sys.START_OFFSET]);
    ut_ad(ptr < &log_sys.resize_buf[log_sys.resize_target]);
    return *this;
  }
  size_t operator-(const recv_warp &start) const noexcept
  {
    return start.is_split(*this)
      ? size_t((ptr - &log_sys.resize_buf[log_sys.START_OFFSET]) +
               (end() - start.ptr))
      : size_t(ptr - start.ptr);
  }

  uint32_t decode_varint() const noexcept
  {
    recv_warp log{*this};
    uint32_t i{*log};
    if (i < MIN_2BYTE)
      return i;
    uint32_t j{*++log};
    if (i < 0xc0)
      return MIN_2BYTE + ((i & ~0xc0) << 8 | j);
    j<<= 8;
    j|= *++log;
    if (i < 0xe0)
      return MIN_3BYTE + ((i & ~0xe0) << 16 | j);
    j<<= 8;
    j|= *++log;
    if (i < 0xf0)
      return MIN_4BYTE + ((i & ~0xf0) << 24 | j);
    if (i == 0xf0)
    {
      j<<= 8;
      j|= *++log;
      if (j <= ~MIN_5BYTE)
        return MIN_5BYTE + j;
    }
    return MLOG_DECODE_ERROR;
  }

  uint32_t crc32c(uint32_t crc, const recv_warp &start) const noexcept
  {
    return start.is_split(*this)
      ? my_crc32c(my_crc32c(crc, start.ptr, end() - start.ptr),
                  &log_sys.resize_buf[log_sys.START_OFFSET],
                  ptr - &log_sys.resize_buf[log_sys.START_OFFSET])
      : my_crc32c(crc, start.ptr, ptr - start.ptr);
  }

  void *memcpy(void *buf, size_t size) const noexcept
  {
    if (is_split(*this + size))
    {
      size_t wrap_size(end() - ptr);
      ut_ad(wrap_size < size);
      ::memcpy(buf, ptr, wrap_size);
      ::memcpy(static_cast<char*>(buf) + wrap_size,
               &log_sys.resize_buf[log_sys.START_OFFSET], size - wrap_size);
      return buf;
    }
    else
      return ::memcpy(buf, ptr, size);
  }
};

ATTRIBUTE_COLD
void recv_sys_t::rewind(const byte *begin, const byte *end) noexcept
{
  ut_ad(srv_operation == SRV_OPERATION_NORMAL ||
        srv_operation == SRV_OPERATION_RESTORE);
  mysql_mutex_assert_owner(&mutex);

  if (start_lsn > log_sys.get_flushed_lsn(std::memory_order_relaxed))
    log_sys.set_recovered_lsn(start_lsn);
  lsn= start_lsn;

  uint32_t rlen;
  for (const byte *l= begin; l != end; l+= rlen)
  {
    const byte b{*l};
    ut_ad(b > 1);
    ut_ad(UNIV_LIKELY((b & 0x70) != RESERVED) || srv_force_recovery);

    l= mtr_t::parse_length(l, &rlen);
    if (b & 0x80)
      continue;

    uint32_t idlen= mlog_decode_varint_length(*l);
    if (UNIV_UNLIKELY(idlen > 5 || idlen >= rlen))
      continue;
    const uint32_t space_id= mlog_decode_varint(l);
    if (UNIV_UNLIKELY(space_id == MLOG_DECODE_ERROR))
      continue;
    l+= idlen;
    rlen-= idlen;
    idlen= mlog_decode_varint_length(*l);
    if (UNIV_UNLIKELY(idlen > 5 || idlen > rlen))
      continue;
    const uint32_t page_no= mlog_decode_varint(l);
    if (UNIV_UNLIKELY(page_no == MLOG_DECODE_ERROR))
      continue;
    const page_id_t id{space_id, page_no};
    if (pages_it == pages.end() || pages_it->first != id)
    {
      pages_it= pages.find(id);
      if (pages_it == pages.end())
        continue;
    }

    ut_ad(!pages_it->second.being_processed);
    const log_phys_t *head=
      static_cast<log_phys_t*>(*pages_it->second.log.begin());
    if (!head || head->start_lsn == lsn)
    {
      erase(pages_it);
      pages_it= pages.end();
    }
    else
      pages_it->second.log.rewind(lsn);
  }

  pages_it= pages.end();
}

/** Parse a mini-transaction and validate the CRC-32C.
@param l     the start of the mini-transaction
@param nonce size of the encryption nonce (0=unencrypted, 8=encrypted)
@retval OK             if valid (l will be positioned after the records)
@retval GOT_EOF        if the log is corrupted (end of the circular file)
@retval PREMATURE_EOF  if we ran out of buffer */
template<typename source>
static ATTRIBUTE_NOINLINE
recv_sys_t::parse_mtr_result log_parse_start(source &l, unsigned nonce)
  noexcept
{
  ut_ad(nonce == 0 || nonce == 8);

  /* Check that the entire mini-transaction is included within the buffer */
  if (l.is_eof(0))
    return recv_sys_t::PREMATURE_EOF;

  if (*l <= 1) /* We should never write an empty mini-transaction. */
    return recv_sys_t::GOT_EOF;

  const source begin{l};
  for (uint32_t total_len= 0, rlen; !l.is_eof(); l+= rlen, total_len+= rlen)
  {
    if (total_len >= recv_sys_t::MTR_SIZE_MAX)
      return recv_sys_t::GOT_EOF;
    if (*l <= 1)
      goto eom_found;
    rlen= *l & 0xf;
    ++l;
    if (!rlen)
    {
      if (l.is_eof(0))
        break;
      rlen= mlog_decode_varint_length(*l);
      if (l.is_eof(rlen))
        break;
      const uint32_t addlen= l.decode_varint();
      if (UNIV_UNLIKELY(addlen >= recv_sys_t::MTR_SIZE_MAX))
        return recv_sys_t::GOT_EOF;
      rlen= addlen + 15;
    }
  }

  /* Not the entire mini-transaction was present. */
  return recv_sys_t::PREMATURE_EOF;

 eom_found:
  const lsn_t end_lsn{(l - begin) + recv_sys.lsn};

  /* The sequence bit only matters for detecting log file wrap-around,
  which is only possible in the innodb_log_archive=OFF format. */
  if (!log_sys.archive && *l != log_sys.get_sequence_bit(end_lsn))
    return recv_sys_t::GOT_EOF;

  if (l.is_eof(5 + nonce))
   return recv_sys_t::PREMATURE_EOF;

  const source crc{l + (nonce + 1)};
  uint32_t crc32c= l.crc32c(0, begin), stored_crc32c;

  if (nonce)
    crc32c= crc.crc32c(crc32c, l + 1);

  ut_ad(!crc.is_eof(3));
  if (!crc.is_split(crc + 3))
    stored_crc32c= mach_read_from_4(crc.ptr);
  else
  {
    byte b[4];
    stored_crc32c= mach_read_from_4(static_cast<byte*>(crc.memcpy(b, 4)));
  }

  if (UNIV_UNLIKELY(crc32c != stored_crc32c))
    return recv_sys_t::GOT_EOF;

  if (!recv_sys.rpo)
    return recv_sys_t::OK;

  const lsn_t end{end_lsn + 5 + nonce};

  if (recv_sys.rpo >= end)
    return recv_sys_t::OK;

  recv_sys_rpo_exceeded= end;
  return recv_sys_t::GOT_EOF;
}

/** Parse and register one log_t::FORMAT_10_8 mini-transaction.
@tparam source    type of log data source
@tparam storing   whether to store the records
@tparam format    log record format (log_sys.format)
@param  l         log data source
@param  if_exists if store: whether to check if the tablespace exists */
template<typename source,recv_sys_t::store storing,uint32_t format>
inline __attribute__((always_inline))
recv_sys_t::parse_mtr_result recv_sys_t::parse(source l, bool if_exists)
  noexcept
{
  ut_ad(storing == BACKUP || log_sys.latch_have_wr());
  ut_ad(storing == BACKUP || !undo_space_trunc);
  ut_ad(storing == BACKUP || !log_file_op);
  ut_ad(storing == YES ? file_checkpoint : !if_exists);
  ut_ad((storing == BACKUP) ==
        (srv_operation == SRV_OPERATION_BACKUP ||
         srv_operation == SRV_OPERATION_BACKUP_NO_DEFER));
  mysql_mutex_assert_owner(&mutex);
  ut_ad(log_sys.last_checkpoint_lsn || log_sys.archive);
  ut_ad(log_sys.is_recoverable());
  ut_ad(log_sys.format == format);

  const source begin{l};
  if (parse_mtr_result r=
      log_parse_start<source>(l, format == log_t::FORMAT_10_8 ? 0 : 8))
    return r;

  if (storing == BACKUP)
    DBUG_EXECUTE_IF("log_intermittent_checksum_mismatch",
                    {
                      static int c;
                      if (!c++)
                      {
                        sql_print_information("Invalid log block checksum");
                        return GOT_EOF;
                      }
                    });

  const size_t s{l - begin};
  ut_ad(s + 9 <= tmp_buf_size);
  constexpr size_t tail_size{format == log_t::FORMAT_10_8 ? 1 + 4 : 1 + 8 + 4};
  const bool is_split{begin.is_split(l + (tail_size - 5))};
  l+= tail_size;
  start_offset= begin.ptr - log_sys.buf;
  offset= l.get_offset();

  const byte *ptr;

  if (format == log_t::FORMAT_ENC_11 || is_split)
  {
    byte *tmp= tmp_buf;
    ptr= tmp;
    if (format == log_t::FORMAT_ENC_11 && !is_split)
      memcpy(tmp, begin.ptr, s + 9);
    else
      begin.memcpy(tmp, s + 9);
    if (format == log_t::FORMAT_ENC_11)
      log_decrypt_mtr(tmp, ptr + s);
  }
  else
    ptr= begin.ptr;

  constexpr bool ENC_10_8{format == log_t::FORMAT_ENC_10_8};
  return parse_tail<ENC_10_8,storing>(ptr, if_exists, s + tail_size);
}

ATTRIBUTE_NOINLINE
void recv_sys_t::parse_init(const page_id_t id) noexcept
{
  /* recv_scan_log() may have stored some log for this page before
  entering the skip_the_rest: loop. Such records must be discarded,
  because reading an INIT_PAGE or FREE_PAGE record implies that the
  page can be recovered based on log records, without reading it from
  a data file. */
  mlog_init.add(id, start_lsn);

  if (pages_it == pages.end() || pages_it->first != id)
  {
    pages_it= pages.find(id);
    if (pages_it == pages.end())
      return;
  }
  map::iterator r= pages_it++;
  ut_ad(!r->second.being_processed);
  erase(r);
}

ATTRIBUTE_NOINLINE
void recv_sys_t::parse_page0(const page_id_t id, const byte *b,
                             bool size, bool flags) noexcept
{
  ut_ad(id.page_no() == 0);

  if (!size && !flags)
    return;

  const uint32_t space_id{id.space()},
    s{size ? mach_read_from_4(FSP_HEADER_OFFSET + FSP_SIZE + b) : 0},
    f{flags ? mach_read_from_4(FSP_HEADER_OFFSET + FSP_SPACE_FLAGS + b)
      : file_name_t::initial_flags};
  recv_spaces_t::iterator it= recv_spaces.find(space_id);
  if (it != recv_spaces.end())
  {
    if (it->second.page0_lsn > lsn)
      return;
    it->second.page0_lsn= lsn;

    if (!it->second.space)
    {
      if (size)
        it->second.size= s;
      if (flags)
        it->second.flags= f;
    }
  }
  fil_space_set_recv_size_and_flags(space_id, s, f);
}

ATTRIBUTE_COLD
ATTRIBUTE_NOINLINE
bool recv_sys_t::parse_store_binlog(uint32_t space_id, const byte *l,
                                    uint32_t rlen, uint32_t page_no,
                                    lsn_t start_lsn, lsn_t lsn)
{
  const size_t olen= mlog_decode_varint_length(*l);
  if (UNIV_UNLIKELY(olen >= rlen) || UNIV_UNLIKELY(olen > 3))
    return true;
  const uint32_t offset= mlog_decode_varint(l);
  ut_ad(offset != MLOG_DECODE_ERROR);
  if (UNIV_UNLIKELY(offset + rlen - olen >= 65535))
    return true;
  if (binlog_recover_write_data(space_id & 1, page_no, uint16_t(offset),
                                start_lsn, lsn, l + olen, rlen - olen))
    return true;
  return false;
}

ATTRIBUTE_NOINLINE
bool recv_sys_t::parse_store_if_exists(uint32_t space_id) const noexcept
{
  if (fil_space_t *space= fil_space_t::get(space_id))
  {
    const auto size= space->get_size();
    space->release();
    if (!size)
      return false;
  }
  else if (const auto d= deferred_spaces.find(space_id))
  {
    if (d->deleted)
      return false;
  }
  else
    return false;

  return true;
}

ATTRIBUTE_NOINLINE
bool recv_sys_t::parse_store(const page_id_t id, const byte *l, size_t size)
  noexcept
{
  if (mlog_init.will_avoid_read(id, start_lsn))
    return false;
  if (pages_it == pages.end() || pages_it->first != id)
    pages_it= pages.emplace(id, page_recv_t{}).first;
  return add(pages_it, l, size);
}

/** Decrypt an old log record snippet. */
ATTRIBUTE_COLD ATTRIBUTE_NOINLINE
static const byte *log_decrypt_legacy(byte *iv, const byte *recs,
                                      const byte *l, uint rlen,
                                      byte *decrypt_buf) noexcept
{
  ut_ad(rlen);
  ut_ad(log_sys.format == log_t::FORMAT_ENC_10_8);
  const size_t s(l - recs);
  ut_ad(s);
  ut_ad(s < srv_page_size);

  return log_decrypt_buf(iv, s + static_cast<byte*>
                         (memcpy(decrypt_buf, recs, s)), l, rlen);
}

ATTRIBUTE_COLD ATTRIBUTE_NOINLINE
recv_sys_t::parse_mtr_result recv_sys_t::parse_oom() noexcept
{
  offset= start_offset;
  sql_print_information("InnoDB: Multi-batch recovery needed at LSN " LSN_PF,
                        start_lsn);
  return GOT_OOM;
}

/** Report that recv_sys_t::parse_tail() encountered an unknown log record.
@retval OK       if innodb_force_recovery is set
@retval GOT_EOF  otherwise */
ATTRIBUTE_COLD ATTRIBUTE_NOINLINE
static recv_sys_t::parse_mtr_result log_unknown() noexcept
{
  if (srv_force_recovery)
  {
    sql_print_warning("InnoDB: Ignoring unknown log record at LSN " LSN_PF,
                      recv_sys.lsn);
    return recv_sys_t::OK;
  }

  sql_print_error("InnoDB: Unknown log record at LSN " LSN_PF, recv_sys.lsn);
  return recv_sys.set_corrupt_log();
}

/** Report that recv_sys_t::parse_tail() encountered a corrupted page_id.
@retval OK       if innodb_force_recovery is set
@retval GOT_EOF  otherwise */
ATTRIBUTE_COLD ATTRIBUTE_NOINLINE
static recv_sys_t::parse_mtr_result log_page_id_corrupted() noexcept
{
  if (srv_force_recovery)
  {
    sql_print_warning("InnoDB: Ignoring corrupted page identifier at LSN "
                      LSN_PF, recv_sys.lsn);
    return recv_sys_t::OK;
  }
  sql_print_error("InnoDB: Corrupted page identifier at " LSN_PF
                  "; set innodb_force_recovery=1 to ignore the record.",
                  recv_sys.lsn);
  return recv_sys.set_corrupt_log();
}

/** Report that recv_sys_t::parse_tail() encountered a malformed log record.
@retval OK       if innodb_force_recovery is set
@retval GOT_EOF  otherwise */
ATTRIBUTE_COLD ATTRIBUTE_NOINLINE
static recv_sys_t::parse_mtr_result log_record_corrupted() noexcept
{
  if (srv_force_recovery)
  {
    sql_print_warning("InnoDB: Ignoring malformed log record at LSN "
                      LSN_PF, recv_sys.lsn);
    return recv_sys_t::OK;
  }
  sql_print_error("InnoDB: Malformed log record at LSN " LSN_PF
                  "; set innodb_force_recovery=1 to ignore.", recv_sys.lsn);
  return recv_sys.set_corrupt_log();
}

/** Parse a file-level log record.
@param id        tablespace identifier
@param if_exists whether to check if the tablespace exists
@param b         first byte of log record
@param l         log record payload
@param rlen      length of the payload
@retval OK       if innodb_force_recovery is set
@retval GOT_EOF  otherwise */
ATTRIBUTE_COLD ATTRIBUTE_NOINLINE
static recv_sys_t::parse_mtr_result
log_parse_file(const page_id_t id, bool if_exists,
               const byte b, const byte *l, uint32_t rlen)
{
  if (recv_sys.scanned_lsn > recv_sys.lsn)
    /*
      We must already have parsed this record, in the skip_the_rest:
      loop in recv_scan_log() before starting multi-batch recovery.
    */
    return recv_sys_t::OK;
  if (UNIV_LIKELY(rlen));
  else if (!id.raw() && b == FILE_CHECKPOINT + 2)
    /* FILE_CHECKPOINT followed by any number of NUL bytes could be
    used for padding the log. */
    return recv_sys_t::OK;
  else
  file_rec_error:
    return log_record_corrupted();

  if (UNIV_UNLIKELY(id.page_no()))
    goto file_rec_error;

  const uint32_t space_id{id.space()};

  switch (b & 0xf0) {
  default:
    goto file_rec_error;
  case FILE_CHECKPOINT:
    if (UNIV_UNLIKELY(space_id || l[rlen] > 1))
      /* FILE_CHECKPOINT must be the last record of a mini-transaction. */
      goto file_rec_error;
    if (UNIV_UNLIKELY(rlen != 8))
    {
      if (rlen > UNIV_PAGE_SIZE_MAX || memcmp(l, field_ref_zero, rlen))
        goto file_rec_error;
      break;
    }
    if (const lsn_t c= mach_read_from_8(l))
    {
      if (UNIV_UNLIKELY(srv_print_verbose_log == 2))
        fprintf(stderr, "FILE_CHECKPOINT(" LSN_PF ") %s at " LSN_PF "\n",
                c, c != log_sys.last_checkpoint_lsn
                ? "ignored" : recv_sys.file_checkpoint ? "reread" : "read",
                recv_sys.lsn);

      /* There can be multiple FILE_CHECKPOINT for the same LSN. */
      if (!recv_sys.file_checkpoint)
      {
        ut_ad(log_sys.last_checkpoint_lsn || log_sys.archive);
        if (!log_sys.last_checkpoint_lsn)
          log_sys.last_checkpoint_lsn= c;
        recv_sys.file_checkpoint= recv_sys.lsn;
        return recv_sys_t::GOT_EOF;
      }
    }
    break;
  case FILE_DELETE: case FILE_MODIFY: case FILE_RENAME: case FILE_CREATE:
    if (!space_id)
      goto file_rec_error;
    /* There is no terminating NUL character. Names must end in .ibd.
    For FILE_RENAME, there is a NUL between the two file names. */

    const byte *fn2= static_cast<const byte*>(memchr(l, 0, rlen));

    if (UNIV_UNLIKELY((fn2 == nullptr) == ((b & 0xf0) == FILE_RENAME)))
      goto file_rec_error;

    const byte * const fnend= fn2 ? fn2 : l + rlen;
    const byte * const fn2end= fn2 ? l + rlen : nullptr;

    if (fn2)
    {
      fn2++;
      if (memchr(fn2, 0, fn2end - fn2))
        goto file_rec_error;
      if (fn2end - fn2 < 4 || memcmp(fn2end - 4, DOT_IBD, 4))
        goto file_rec_error;
    }

    if (space_id == TRX_SYS_SPACE || srv_is_undo_tablespace(space_id))
      goto file_rec_error;
    if (fnend - l < 4 ||
        (memcmp(fnend - 4, DOT_IBD, 4) && memcmp(fnend - 4, DOT_IBB, 4)))
      goto file_rec_error;

    if (UNIV_UNLIKELY(!recv_needed_recovery && srv_read_only_mode))
      break;

    if (srv_operation == SRV_OPERATION_BACKUP ||
        srv_operation == SRV_OPERATION_BACKUP_NO_DEFER)
    {
      if (log_file_op)
        log_file_op(space_id, b & 0xf0, l, fnend - l, fn2,
                    fn2 ? fn2end - fn2 : 0);
      break;
    }

    if (!log_sys.last_checkpoint_lsn)
    {
      /* We are currently validating checkpoints in
      recv_log_t::find_checkpoint_archived(). We must not open and
      validate data files until we actually start recovery from a
      checkpoint, because there could be lots of FILE_MODIFY and
      FILE_CHECKPOINT log records to be parsed. */
      ut_ad(!recv_sys.file_checkpoint);
      ut_ad(log_sys.archive);
      return recv_sys_t::OK;
    }

    file_name_t &fname=
      fil_name_process(reinterpret_cast<const char*>(l), fnend - l, space_id,
                       fn2 ? FILE_MODIFY : mfile_type_t(b & 0xf0), if_exists);

    if (fn2)
    {
      fil_name_process(reinterpret_cast<const char*>(fn2), fn2end - fn2,
                       space_id, mfile_type_t(b & 0xf0), if_exists);
      if (recv_sys.file_checkpoint)
        /* Retain every record, in log order. Maintain the file names
        in which order the file names were freed and occupied */
        renamed_spaces.push_back({space_id,
                                  std::string{reinterpret_cast<const char*>(l),
                                              size_t(fnend - l)},
                                  std::string{reinterpret_cast<const char*>(fn2),
                                              size_t(fn2end - fn2)},
                                  nullptr});
    }
    else if ((b & 0xf0) == FILE_CREATE)
      fname.create_lsn= recv_sys.start_lsn;

    if (recv_sys.is_corrupt_fs())
      return recv_sys_t::GOT_EOF;
  }

  return recv_sys_t::OK;
}

/** Register a page-level record.
@param space_id  tablespace
@param page_no   page number
@retval OK            if no problem
@retval PREMATURE_EOF if the log is corrupted but the error is ignored
@retval GOT_EOF       if the log is corrupted */
ATTRIBUTE_NOINLINE
static recv_sys_t::parse_mtr_result
log_page_modify(uint32_t space_id, uint32_t page_no) noexcept
{
  ut_ad(space_id);
  if (space_id >= SRV_SPACE_ID_UPPER_BOUND || srv_is_undo_tablespace(space_id))
    return recv_sys_t::OK;
  recv_spaces_t::iterator i= recv_spaces.lower_bound(space_id);
  const lsn_t lsn{recv_sys.lsn};
  if (i != recv_spaces.end() && i->first == space_id);
  else if (lsn < recv_sys.file_checkpoint)
    /* We have not seen all records between the checkpoint and
    FILE_CHECKPOINT. There should be a FILE_DELETE or FILE_MODIFY
    for this tablespace later, to be handled in fil_name_process(). */
    recv_spaces.emplace_hint(i, space_id, file_name_t{""});
  else if (!srv_read_only_mode)
  {
    if (!srv_force_recovery)
    {
      sql_print_error("InnoDB: Missing FILE_DELETE or FILE_MODIFY for "
                      "[page id: space=" UINT32PF ", page number=" UINT32PF
                      "] at " LSN_PF
                      "; set innodb_force_recovery=1 to ignore the record.",
                      space_id, page_no, lsn);
      return recv_sys.set_corrupt_log();
    }

    sql_print_warning("InnoDB: Ignoring record for "
                      "[page id: space=" UINT32PF ", page number=" UINT32PF
                      "] at " LSN_PF,
                      space_id, page_no, lsn);
    return recv_sys_t::PREMATURE_EOF;
  }
  return recv_sys_t::OK;
}

/** Parse and register one mini-transaction.
@tparam ENC_10_8  whether this is in log_t::FORMAT_ENC_10_8
@tparam storing   whether to store the records
@param  begin     start of the mini-transaction
@param  if_exists if storing==YES: whether to check if the tablespace exists
@param  size      size of the mini-transaction */
template<bool ENC_10_8,recv_sys_t::store storing>
ATTRIBUTE_NOINLINE
recv_sys_t::parse_mtr_result
recv_sys_t::parse_tail(const byte *begin, bool if_exists, size_t size) noexcept
{
  byte *const iv= ENC_10_8
    ? static_cast<byte*>(memcpy(alloca(MY_AES_BLOCK_SIZE),
                                begin + size - (8 + 4), 8))
    : nullptr;
  start_lsn= lsn;
restart:
  lsn+= size;
  ut_d(const byte *const el{begin + size});

  ut_d(std::set<page_id_t> freed);
#if 0 && defined UNIV_DEBUG /* MDEV-21727 FIXME: enable this */
  /* Pages that have been modified in this mini-transaction.
  If a mini-transaction writes INIT_PAGE for a page, it should not have
  written any log records for the page. Unfortunately, this does not
  hold for ROW_FORMAT=COMPRESSED pages, because page_zip_compress()
  can be invoked in a pessimistic operation, even after log has
  been written for other pages. */
  ut_d(std::set<page_id_t> modified);
#endif

  uint32_t space_id= 0, page_no= 0;
  /* The end offset the last write (always 0 in storing==BACKUP).
  The value 1 means that no "same page" record is allowed. */
  uint last_offset= 0;
  bool got_page_op= false;

  const byte *l{begin};
  for (uint32_t rlen;; l+= rlen)
  {
    const byte b{*l};
    const byte *recs{l};

    byte *const decrypt_buf= ENC_10_8
      ? static_cast<byte*>(alloca(srv_page_size)) : nullptr;

    if (b <= 1)
      break;

    if (UNIV_UNLIKELY((b & 0x70) == RESERVED))
      if (parse_mtr_result r= log_unknown())
        return r;

    l= mtr_t::parse_length(l, &rlen);
    bool is_binlog= false;
    uint32_t idlen;
    if ((b & 0x80) && got_page_op)
    {
      if (storing == BACKUP)
        continue;
      /* This record is for the same page as the previous one. */
      if (UNIV_UNLIKELY((b & 0x70) <= INIT_PAGE))
      {
        /* FREE_PAGE,INIT_PAGE cannot be with same_page flag */
      record_corrupted:
        if (parse_mtr_result r= log_record_corrupted())
          return r;
        /* the next record must not be same_page */
        last_offset= 1;
        continue;
      }
      DBUG_PRINT("ib_log",
                 ("scan " LSN_PF ": rec %x len %zu page %u:%u",
                  lsn, b, l - recs + rlen, space_id, page_no));
      goto same_page;
    }
    if (storing != BACKUP) last_offset= 0;
    idlen= mlog_decode_varint_length(*l);
    if (UNIV_UNLIKELY(idlen > 5 || idlen >= rlen))
    {
      if (!*l && b == FILE_CHECKPOINT + 1)
        continue;
    page_id_corrupted:
      if (parse_mtr_result r= log_page_id_corrupted())
        return r;
      continue;
    }
    space_id= mlog_decode_varint(l);
    if (UNIV_UNLIKELY(space_id == MLOG_DECODE_ERROR))
      goto page_id_corrupted;
    static_assert((LOG_BINLOG_ID_0 | 1) == LOG_BINLOG_ID_1, "");
    is_binlog= !ENC_10_8 && (space_id | 1) == LOG_BINLOG_ID_1;
    l+= idlen;
    rlen-= idlen;
    idlen= mlog_decode_varint_length(*l);
    if (UNIV_UNLIKELY(idlen > 5 || idlen > rlen))
      goto page_id_corrupted;
    page_no= mlog_decode_varint(l);
    if (UNIV_UNLIKELY(page_no == MLOG_DECODE_ERROR))
      goto page_id_corrupted;
    l+= idlen;
    rlen-= idlen;
    if (storing != BACKUP && ENC_10_8)
    {
      mach_write_to_4(iv + 8, space_id);
      mach_write_to_4(iv + 12, page_no);
    }
    DBUG_PRINT("ib_log",
               ("scan " LSN_PF ": rec %x len %zu page %u:%u",
                lsn, b, l - recs + rlen, space_id, page_no));
    got_page_op= !(b & 0x80);
    if (got_page_op)
    {
      if (storing == BACKUP)
      {
        if (page_no == 0 && (b & 0xf0) == INIT_PAGE && first_page_init)
          first_page_init(space_id);
        else if (rlen == 1 && undo_space_trunc)
        {
          if (ENC_10_8)
          {
            mach_write_to_4(iv + 8, space_id);
            mach_write_to_4(iv + 12, page_no);
            if (*log_decrypt_legacy(iv, recs, l, 1, decrypt_buf) != TRIM_PAGES)
              continue;
          }
          else if (*l != TRIM_PAGES)
            continue;

          undo_space_trunc(space_id);
        }
        continue;
      }
      if (storing == YES && UNIV_LIKELY(space_id != TRX_SYS_SPACE))
        if (parse_mtr_result r= log_page_modify(space_id, page_no))
        {
          if (UNIV_UNLIKELY(r == PREMATURE_EOF))
            continue;
          return r;
        }
    same_page:
      if (!rlen);
      else if (!is_binlog && UNIV_UNLIKELY(size_t(l - recs) + rlen > srv_page_size))
        goto record_corrupted;
      const page_id_t id{space_id, page_no};
      ut_d(if ((b & 0x70) == INIT_PAGE || (b & 0x70) == OPTION)
             freed.erase(id));
      ut_ad(freed.find(id) == freed.end());
      const byte *cl{ENC_10_8 ? l : nullptr};
      switch (b & 0x70) {
      case FREE_PAGE:
        ut_ad(freed.emplace(id).second);
        /* the next record must not be same_page */
        if (storing != BACKUP) last_offset= 1;
        goto free_or_init_page;
      case INIT_PAGE:
        if (storing != BACKUP) last_offset= FIL_PAGE_TYPE;
      free_or_init_page:
        if (UNIV_UNLIKELY(rlen != 0))
          goto record_corrupted;
        store_freed_or_init_rec(id, (b & 0x70) == FREE_PAGE);

        if (storing == NO)
        {
          /* We must update mlog_init for the correct operation of
          multi-batch recovery, for example to avoid occasional
          failures of the test innodb.recovery_memory.

          For storing == YES, add() will invoke mlog_init.add(). */
          parse_init(id);
          continue;
        }
        break;
      case EXTENDED:
        if (storing == NO)
          /* We really only care about WRITE records to page 0, to
          invoke fil_space_set_recv_size_and_flags().  As of now, the
          EXTENDED records refer to index or undo log pages (which
          page 0 never can be), or we have the TRIM_PAGES subtype for
          shrinking a tablespace, to a larger number of pages than 0.
          Either way, we can ignore this record during the preparation
          for multi-batch recovery. */
          continue;
        if (UNIV_UNLIKELY(!rlen))
          goto record_corrupted;
        if (ENC_10_8 && (storing == YES || rlen == 1))
          cl= log_decrypt_legacy(iv, recs, l, rlen, decrypt_buf);

        if (rlen == 1 && *(ENC_10_8 ? cl : l) == TRIM_PAGES)
        {
          if (srv_is_undo_tablespace(space_id))
          {
            if (page_no != SRV_UNDO_TABLESPACE_SIZE_IN_PAGES)
              goto record_corrupted;
            /* The entire undo tablespace will be reinitialized by
            innodb_undo_log_truncate=ON. Discard old log for all
            pages. */
            trim({space_id, 0}, start_lsn);
            truncated_undo_spaces[space_id - srv_undo_space_id_start]=
              { start_lsn, page_no};
          }
          else if (space_id != 0) goto record_corrupted;
          else
          {
            /* Shrink the system tablespace */
            trim({space_id, page_no}, start_lsn);
            truncated_sys_space= {start_lsn, page_no};
          }
          static_assert(UT_ARR_SIZE(truncated_undo_spaces) ==
                        TRX_SYS_MAX_UNDO_SPACES, "compatibility");
          /* the next record must not be same_page */
          if (storing != BACKUP) last_offset= 1;
          continue;
        }
        /* This record applies to an undo log or index page, and it
        may be followed by subsequent WRITE or similar records for the
        same page in the same mini-transaction. */
        if (storing != BACKUP) last_offset= FIL_PAGE_TYPE;
        break;
      case OPTION:
        /* OPTION records can be safely ignored in recovery */
        if (storing == YES &&
            rlen == 5/* OPT_PAGE_CHECKSUM and CRC-32C; see page_checksum() */)
        {
          if (ENC_10_8)
            cl= log_decrypt_legacy(iv, recs, l, rlen, decrypt_buf);
          if (*(ENC_10_8 ? cl : l) == OPT_PAGE_CHECKSUM)
            break;
        }
        /* fall through */
      case RESERVED:
        continue;
      case MEMMOVE:
      case MEMSET:
        if (storing == YES && !ENC_10_8 && is_binlog)
          goto record_corrupted;
        /* fall through */
      case WRITE:
        if (storing == BACKUP)
          continue;
        if (storing == NO && UNIV_LIKELY((page_no | (uint32_t)is_binlog) != 0))
          /* fil_space_set_recv_size_and_flags() is mandatory for storing==NO.
          It is only applicable to page_no == 0. Other than that, we can just
          ignore the payload and only compute the mini-transaction checksum;
          there will be a subsequent call with storing==YES. */
          continue;
        if (UNIV_UNLIKELY(rlen == 0 || last_offset == 1))
          goto record_corrupted;
        if (ENC_10_8)
          cl= log_decrypt_legacy(iv, recs, l, rlen, decrypt_buf);
        if (!is_binlog)
        {
          const uint32_t olen= mlog_decode_varint_length(*(ENC_10_8 ? cl : l));
          if (UNIV_UNLIKELY(olen >= rlen) || UNIV_UNLIKELY(olen > 3))
            goto record_corrupted;
          const uint32_t offset= mlog_decode_varint(ENC_10_8 ? cl : l);
          ut_ad(offset != MLOG_DECODE_ERROR);
          static_assert(FIL_PAGE_OFFSET == 4, "compatibility");
          if (UNIV_UNLIKELY(offset >= srv_page_size))
            goto record_corrupted;
          last_offset+= offset;
          if (UNIV_UNLIKELY(last_offset < 8 || last_offset >= srv_page_size))
            goto record_corrupted;
          (ENC_10_8 ? cl : l)+= olen;
          rlen-= olen;
        }
        if ((b & 0x70) == WRITE)
        {
          if (!ENC_10_8 && is_binlog);
          else if (UNIV_UNLIKELY(rlen + last_offset > srv_page_size))
            goto record_corrupted;
          else if (UNIV_UNLIKELY(!page_no) && file_checkpoint)
          {
            const bool has_size= last_offset <= FSP_HEADER_OFFSET + FSP_SIZE &&
              last_offset + rlen >= FSP_HEADER_OFFSET + FSP_SIZE + 4;
            const bool has_flags= last_offset <=
              FSP_HEADER_OFFSET + FSP_SPACE_FLAGS &&
              last_offset + rlen >= FSP_HEADER_OFFSET + FSP_SPACE_FLAGS + 4;
            ut_ad(storing == NO || space_id == TRX_SYS_SPACE ||
                  !(has_size || has_flags) ||
                  recv_spaces.find(space_id) != recv_spaces.end() ||
                  srv_is_undo_tablespace(space_id));
            parse_page0(id, (ENC_10_8 ? cl : l) - last_offset,
                        has_size, has_flags);
          }
        parsed_ok:
          last_offset+= rlen;
          if (ENC_10_8 && size_t(cl - decrypt_buf) < srv_page_size)
            (l= recs)+= cl - decrypt_buf;
          break;
        }
        uint32_t llen= mlog_decode_varint_length(*(ENC_10_8 ? cl : l));
        if (UNIV_UNLIKELY(llen > rlen || llen > 3))
          goto record_corrupted;
        const uint32_t len= mlog_decode_varint(ENC_10_8 ? cl : l);
        ut_ad(len != MLOG_DECODE_ERROR);
        if (UNIV_UNLIKELY(last_offset + len > srv_page_size) || is_binlog)
          goto record_corrupted;
        (ENC_10_8 ? cl : l)+= llen;
        rlen-= llen;
        llen= len;
        if ((b & 0x70) == MEMSET)
        {
          if (UNIV_UNLIKELY(rlen > llen))
            goto record_corrupted;
          goto parsed_ok;
        }
        const uint32_t slen= mlog_decode_varint_length(*(ENC_10_8 ? cl : l));
        if (UNIV_UNLIKELY(slen != rlen || slen > 3))
          goto record_corrupted;
        uint32_t s= mlog_decode_varint(ENC_10_8 ? cl : l);
        ut_ad(slen != MLOG_DECODE_ERROR);
        if (s & 1)
          s= last_offset - (s >> 1) - 1;
        else
          s= last_offset + (s >> 1) + 1;
        if (UNIV_UNLIKELY(s < 8 || s + llen > srv_page_size))
          goto record_corrupted;
        goto parsed_ok;
      }
#if 0 && defined UNIV_DEBUG
      switch (b & 0x70) {
      case RESERVED:
        ut_ad(0); /* we did "continue" earlier */
        break;
      case OPTION:
      case FREE_PAGE:
        break;
      default:
        ut_ad(modified.emplace(id).second || (b & 0x70) != INIT_PAGE);
      }
#endif
      if (storing != YES);
      else if (!ENC_10_8 && is_binlog)
      {
        if (parse_store_binlog(space_id, l, rlen, page_no, start_lsn, lsn))
          goto record_corrupted;
      }
      else if (if_exists && !parse_store_if_exists(space_id));
      else if (UNIV_UNLIKELY(parse_store(id, ENC_10_8 && l != cl
                                         ? decrypt_buf : recs,
                                         (l + rlen) - recs)))
      {
        rewind(begin, l + rlen);
        if (!if_exists)
          return parse_oom();
        apply(false);
        if (is_corrupt_fs())
          return GOT_EOF;
        goto restart;
      }
    }
    else if (parse_mtr_result r= log_parse_file(page_id_t{space_id, page_no},
                                                if_exists, b, l, rlen))
      return r;
  }
  ut_ad(l + log_sys.is_encrypted() * 8 + 5 == el);

  return OK;
}


template<recv_sys_t::store storing,uint32_t format>
ATTRIBUTE_NOINLINE
recv_sys_t::parse_mtr_result recv_sys_t::parse_mtr(bool if_exists)
{
  recv_buf s{&log_sys.buf[recv_sys.offset]};
  return recv_sys.parse<recv_buf,storing,format>(s, if_exists);
}

inline void log_t::archived_switch_recovery_rewind_checkpoint() noexcept
{
  ut_ad(latch_have_wr());
  ut_ad(archive);
  ut_ad(log.is_opened());
  ut_ad(resize_log.is_opened());
  ut_ad(!uint16_t(~next_checkpoint_no));
  ut_ad(is_mmap() == !!resize_buf);

  if (is_mmap())
    std::swap(buf, resize_buf);

  std::swap(log, resize_log);
  std::swap(file_size, resize_target);

  first_lsn-= capacity();
}

bool log_t::archived_switch_recovery_prepare(lsn_t lsn) noexcept
{
  mysql_mutex_assert_owner(&recv_sys.mutex);
  ut_ad(latch_have_wr());
  ut_ad(archive);
  ut_ad(!resize_in_progress());
  ut_ad(!resize_flush_buf);

  if (resize_log.is_opened())
    return true;

  ut_ad(!resize_buf);

  recv_sys_t::archive_map::const_iterator i{recv_sys.log_archive.find(lsn)};
  if (i == recv_sys.log_archive.cend())
    return false;
  resize_target= i->second.end - lsn + START_OFFSET;
  bool success;
  std::string path_name{get_archive_path(lsn)};
  const char *const fn= path_name.c_str();
#ifdef HAVE_PMEM
  static_assert(int{PMEM} == -1, "");
#endif
  static_assert(int{READ_WRITE} == 0, "");
  static_assert(int{READ_ONLY} == 1, "");
  resize_log.m_file= os_file_create_func(fn, OS_FILE_OPEN, OS_LOG_FILE,
                                         int{i->second.access > 0} ||
                                         recv_sys.rpo, &success);
  ut_ad(success == (resize_log.m_file != OS_FILE_CLOSED));
  if (resize_log.m_file == OS_FILE_CLOSED)
  {
  fail:
    recv_sys.set_corrupt_log();
    return false;
  }

  if (is_mmap())
  {
#ifdef _WIN32
    void *ptr= nullptr;
    HANDLE h=
      CreateFileMappingA(resize_log.m_file, nullptr, PAGE_READONLY,
                         DWORD(resize_target >> 32), DWORD(resize_target),
                         nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
      ptr= MapViewOfFileEx(h, FILE_MAP_READ, 0, 0, resize_target, nullptr);
      CloseHandle(h);
    }
    if (!ptr)
#else
    void *ptr= my_mmap(0, size_t(resize_target), PROT_READ, MAP_SHARED,
                       resize_log.m_file, 0);
    if (ptr == MAP_FAILED)
#endif
    {
      resize_log.close();
      sql_print_error("InnoDB: Unable to map %s (" LSN_PF " bytes)", fn,
                      resize_target);
      goto fail;
    }

    resize_buf= static_cast<byte*>(ptr);
  }

  return true;
}

bool log_t::archived_switch_recovery() noexcept
{
  if (!archived_switch_recovery_prepare(first_lsn + capacity()))
    return false;

  if (uint16_t(~next_checkpoint_no))
  {
    /* We have completed recv_sys_t::find_checkpoint_archived(),
    and archived_switch_recovery_rewind_checkpoint() will not be called. */
    if (is_mmap())
    {
      my_munmap(buf, size_t(file_size));
      buf= nullptr;
    }
    log.close();
  }

  if (is_mmap())
    std::swap(buf, resize_buf);

  std::swap(log, resize_log);

  first_lsn+= capacity();
  std::swap(file_size, resize_target);

  return true;
}

ATTRIBUTE_COLD void log_t::archived_mmap_switch_recovery_complete() noexcept
{
  ut_ad(archived_mmap_switch());
  ut_ad(buf);
  ut_ad(!checkpoint_buf);
  ut_ad(recv_sys.offset > capacity());

  if (uint16_t(~next_checkpoint_no))
  {
    my_munmap(buf, size_t(file_size));
    buf= resize_buf;
    resize_buf= nullptr;
    std::swap(log, resize_log);
    resize_log.close();
  }
  else
  {
    std::swap(buf, resize_buf);
    std::swap(log, resize_log);
  }

  const size_t jump= size_t(capacity());
  recv_sys.offset-= jump;
  first_lsn+= jump;
  std::swap(file_size, resize_target);
  recv_sys.len= size_t(file_size);
}

template<recv_sys_t::store storing,uint32_t format>
recv_sys_t::parse_mtr_result recv_sys_t::parse_mmap(bool if_exists)
{
  recv_sys_t::parse_mtr_result r{parse_mtr<storing,format>(if_exists)};
  if (UNIV_LIKELY(r != PREMATURE_EOF) || !log_sys.is_mmap())
    return r;
  ut_ad(recv_sys.len == log_sys.file_size);
  ut_ad(recv_sys.offset >= log_sys.START_OFFSET);
  ut_ad(recv_sys.offset <= recv_sys.len);
  if (log_sys.archive)
  {
    if (!log_sys.archived_mmap_switch())
    {
      ut_d(auto i= recv_sys.log_archive.find(log_sys.get_first_lsn()));
      ut_ad(i != recv_sys.log_archive.end());
      ut_d(i++);
      ut_ad(i == recv_sys.log_archive.end());
      return GOT_EOF;
    }
    recv_warp s{&log_sys.buf[recv_sys.offset]};
    auto r= recv_sys.parse<recv_warp,storing,format>(s,if_exists);
    if (UNIV_LIKELY(r != GOT_OOM))
      log_sys.archived_mmap_switch_recovery_complete();
    else
      /* rewind() must have closed the next file when invoking
      log_sys.set_recovered_lsn(start_lsn) */
      ut_ad(!log_sys.archived_mmap_switch());
    return r;
  }
  recv_ring s
    {recv_sys.offset == recv_sys.len
     ? &log_sys.buf[log_sys.START_OFFSET]
     : &log_sys.buf[recv_sys.offset]};
  return recv_sys.parse<recv_ring,storing,format>(s,if_exists);
}

/* The log_t::format::ENC_10_8 is needed for a rare case of recovering or
upgrading from an old backup or database with innodb_encrypt_log=ON. */
template ATTRIBUTE_COLD
recv_sys_t::parse_mtr_result recv_sys_t::parse_mtr
<recv_sys_t::store::NO,log_t::FORMAT_ENC_10_8>(bool);
template ATTRIBUTE_COLD
recv_sys_t::parse_mtr_result recv_sys_t::parse_mtr
<recv_sys_t::store::YES,log_t::FORMAT_ENC_10_8>(bool);
template ATTRIBUTE_COLD
recv_sys_t::parse_mtr_result recv_sys_t::parse_mtr
<recv_sys_t::store::BACKUP,log_t::FORMAT_ENC_10_8>(bool);

template ATTRIBUTE_COLD
recv_sys_t::parse_mtr_result recv_sys_t::parse_mmap
<recv_sys_t::store::NO,log_t::FORMAT_ENC_10_8>(bool);
template ATTRIBUTE_COLD
recv_sys_t::parse_mtr_result recv_sys_t::parse_mmap
<recv_sys_t::store::YES,log_t::FORMAT_ENC_10_8>(bool);
template ATTRIBUTE_COLD
recv_sys_t::parse_mtr_result recv_sys_t::parse_mmap
<recv_sys_t::store::BACKUP,log_t::FORMAT_ENC_10_8>(bool);

template ATTRIBUTE_COLD ATTRIBUTE_NOINLINE
recv_sys_t::parse_mtr_result recv_sys_t::parse_tail
<true,recv_sys_t::store::NO>(const byte*,bool,size_t) noexcept;
template ATTRIBUTE_COLD ATTRIBUTE_NOINLINE
recv_sys_t::parse_mtr_result recv_sys_t::parse_tail
<true,recv_sys_t::store::YES>(const byte*,bool,size_t) noexcept;
template ATTRIBUTE_COLD ATTRIBUTE_NOINLINE
recv_sys_t::parse_mtr_result recv_sys_t::parse_tail
<true,recv_sys_t::store::BACKUP>(const byte*,bool,size_t) noexcept;

/** @return the parsing function for mariadb-backup --backup */
recv_sys_t::parser recv_sys_t::get_backup_parser() noexcept
{
  if (log_sys.is_mmap())
    switch (log_sys.format) {
    case log_t::FORMAT_10_8: return parse_mmap<BACKUP,log_t::FORMAT_10_8>;
    case log_t::FORMAT_ENC_11: return parse_mmap<BACKUP,log_t::FORMAT_ENC_11>;
    case log_t::FORMAT_ENC_10_8:
      return parse_mmap<BACKUP,log_t::FORMAT_ENC_10_8>;
    }
  else
    switch (log_sys.format) {
    case log_t::FORMAT_10_8: return parse_mtr<BACKUP,log_t::FORMAT_10_8>;
    case log_t::FORMAT_ENC_11: return parse_mtr<BACKUP,log_t::FORMAT_ENC_11>;
    case log_t::FORMAT_ENC_10_8:
      return parse_mtr<BACKUP,log_t::FORMAT_ENC_10_8>;
    }

  ut_error;
}

/** Apply the hashed log records to the page, if the page lsn is less than the
lsn of a log record.
@param[in,out]	block		buffer pool page
@param[in,out]	mtr		mini-transaction
@param[in,out]	recs		log records to apply
@param[in,out]	space		tablespace, or NULL if not looked up yet
@param[in,out]	init_lsn	page initialization LSN, or 0
@return the recovered page
@retval nullptr on failure */
static buf_block_t *recv_recover_page(buf_block_t *block, mtr_t &mtr,
                                      page_recv_t &recs,
                                      fil_space_t *space, lsn_t init_lsn = 0)
{
	mysql_mutex_assert_not_owner(&recv_sys.mutex);
	ut_ad(recv_sys.apply_log_recs);
	ut_ad(recv_needed_recovery);
	ut_ad(recs.being_processed == 1);
	ut_ad(!space || space->id == block->page.id().space());
	ut_ad(log_sys.is_recoverable());

	if (UNIV_UNLIKELY(srv_print_verbose_log == 2)) {
		ib::info() << "Applying log to page " << block->page.id();
	}

	DBUG_PRINT("ib_log", ("Applying log to page %u:%u",
			      block->page.id().space(),
			      block->page.id().page_no()));

	byte *frame = UNIV_LIKELY_NULL(block->page.zip.data)
		? block->page.zip.data
		: block->page.frame;
	const lsn_t page_lsn = init_lsn
		? 0
		: mach_read_from_8(frame + FIL_PAGE_LSN);
	bool free_page = false;
	lsn_t start_lsn = 0, end_lsn = 0;
	ut_d(lsn_t recv_start_lsn = 0);

	bool skipped_after_init = false;

	for (const log_rec_t* recv : recs.log) {
		const log_phys_t* l = static_cast<const log_phys_t*>(recv);
		ut_ad(l->lsn);
		ut_ad(end_lsn <= l->lsn);
		ut_ad(l->lsn <= recv_sys.lsn);

		ut_ad(l->start_lsn);
		ut_ad(recv_start_lsn <= l->start_lsn);
		ut_d(recv_start_lsn = l->start_lsn);

		if (l->start_lsn < page_lsn) {
			/* This record has already been applied. */
			DBUG_PRINT("ib_log", ("apply skip %u:%u LSN " LSN_PF
					      " < " LSN_PF,
					      block->page.id().space(),
					      block->page.id().page_no(),
					      l->start_lsn, page_lsn));
			skipped_after_init = true;
			end_lsn = l->lsn;
			continue;
		}

		if (l->start_lsn < init_lsn) {
			DBUG_PRINT("ib_log", ("init skip %u:%u LSN " LSN_PF
					      " < " LSN_PF,
					      block->page.id().space(),
					      block->page.id().page_no(),
					      l->start_lsn, init_lsn));
			skipped_after_init = false;
			end_lsn = l->lsn;
			continue;
		}

		/* There is no need to check LSN for just initialized pages. */
		if (skipped_after_init) {
			skipped_after_init = false;
			ut_ad(end_lsn == page_lsn);
			if (end_lsn != page_lsn) {
				sql_print_information(
					"InnoDB: The last skipped log record"
					" LSN " LSN_PF
					" is not equal to page LSN " LSN_PF,
					end_lsn, page_lsn);
			}
		}

		end_lsn = l->lsn;

		if (UNIV_UNLIKELY(srv_print_verbose_log == 2)) {
			ib::info() << "apply " << l->start_lsn
				   << ": " << block->page.id();
		}

		DBUG_PRINT("ib_log", ("apply " LSN_PF ": %u:%u",
				      l->start_lsn,
				      block->page.id().space(),
				      block->page.id().page_no()));

		log_phys_t::apply_status a= l->apply(*block, recs.last_offset);

		switch (a) {
		case log_phys_t::APPLIED_NO:
			ut_ad(!mtr.has_modifications());
			free_page = true;
			start_lsn = 0;
			continue;
		case log_phys_t::APPLIED_YES:
			goto set_start_lsn;
		case log_phys_t::APPLIED_CORRUPTED:
			goto set_corrupted;
		case log_phys_t::APPLIED_TO_FSP_HEADER:
		case log_phys_t::APPLIED_TO_ENCRYPTION:
			break;
		}

		if (fil_space_t* s = space
		    ? space
		    : fil_space_t::get(block->page.id().space())) {
			switch (a) {
			case log_phys_t::APPLIED_TO_FSP_HEADER:
				s->flags = mach_read_from_4(
					FSP_HEADER_OFFSET
					+ FSP_SPACE_FLAGS + frame);
				s->size_in_header = mach_read_from_4(
					FSP_HEADER_OFFSET + FSP_SIZE
					+ frame);
				s->free_limit = mach_read_from_4(
					FSP_HEADER_OFFSET
					+ FSP_FREE_LIMIT + frame);
				s->free_len = mach_read_from_4(
					FSP_HEADER_OFFSET + FSP_FREE
					+ FLST_LEN + frame);
				break;
			default:
				byte* b= frame
					+ fsp_header_get_encryption_offset(
						block->zip_size())
					+ FSP_HEADER_OFFSET;
				if (memcmp(b, CRYPT_MAGIC, MAGIC_SZ)) {
					break;
				}
				b += MAGIC_SZ;
				if (*b != CRYPT_SCHEME_UNENCRYPTED
				    && *b != CRYPT_SCHEME_1) {
					break;
				}
				if (b[1] != MY_AES_BLOCK_SIZE) {
					break;
				}
				if (b[2 + MY_AES_BLOCK_SIZE + 4 + 4]
				    > FIL_ENCRYPTION_OFF) {
					break;
				}
				fil_crypt_parse(s, b);
			}

			if (!space) {
				s->release();
			}
		}

set_start_lsn:
		ut_ad(a != log_phys_t::APPLIED_CORRUPTED);

		if (recv_sys.is_corrupt_log() && !srv_force_recovery) {
set_corrupted:
			mtr.discard_modifications();
			mtr.commit();

			buf_pool.corrupted_evict(&block->page,
						 block->page.state() &
						 buf_page_t::LRU_MASK);
			return nullptr;
		}

		if (!start_lsn) {
			start_lsn = l->start_lsn;
		}
	}

	if (start_lsn) {
		ut_ad(end_lsn >= start_lsn);
		ut_ad(!block->page.oldest_modification());
		mach_write_to_8(FIL_PAGE_LSN + frame, end_lsn);
		if (UNIV_LIKELY(!block->page.zip.data)) {
			mach_write_to_8(srv_page_size
					- FIL_PAGE_END_LSN_OLD_CHKSUM
					+ frame, end_lsn);
		} else {
			buf_zip_decompress(block, false);
		}
		/* The following is adapted from
		buf_pool_t::insert_into_flush_list() */
		mysql_mutex_lock(&buf_pool.flush_list_mutex);
		buf_pool.flush_list_bytes+= block->physical_size();
		block->page.set_oldest_modification(start_lsn);
		UT_LIST_ADD_FIRST(buf_pool.flush_list, &block->page);
		buf_pool.page_cleaner_wakeup();
		mysql_mutex_unlock(&buf_pool.flush_list_mutex);
	} else if (free_page && init_lsn) {
		/* There have been no operations that modify the page.
		Any buffered changes will be merged in ibuf_upgrade(). */
		ut_ad(!mtr.has_modifications());
		block->page.set_freed(block->page.state());
	}

	/* Make sure that committing mtr does not change the modification
	lsn values of page */

	mtr.discard_modifications();
	ut_d(const auto f=) block->page.fix();
	ut_ad(f == buf_page_t::FREED + 1 || f == buf_page_t::UNFIXED + 1 ||
	      f == buf_page_t::REINIT + 1);
	mtr.commit();

	return block;
}

/** Remove records for a corrupted page.
@param page_id  corrupted page identifier
@param node     file for which an error is to be reported
@return whether an error message was reported */
ATTRIBUTE_COLD
bool recv_sys_t::free_corrupted_page(page_id_t page_id,
                                     const fil_node_t &node) noexcept
{
  if (!recovery_on)
    return false;

  mysql_mutex_lock(&mutex);
  map::iterator p= pages.find(page_id);
  if (p == pages.end())
  {
    mysql_mutex_unlock(&mutex);
    return false;
  }

  p->second.being_processed= -1;
  if (!srv_force_recovery)
    set_corrupt_fs();
  mysql_mutex_unlock(&mutex);

  (srv_force_recovery ? sql_print_warning : sql_print_error)
    ("InnoDB: Unable to apply log to corrupted page " UINT32PF
     " in file %s", page_id.page_no(), node.name);
  return true;
}

ATTRIBUTE_COLD void recv_sys_t::set_corrupt_fs() noexcept
{
  mysql_mutex_assert_owner(&mutex);
  if (!srv_force_recovery)
    sql_print_information("InnoDB: Set innodb_force_recovery=1"
                          " to ignore corrupted pages.");
  found_corrupt_fs= true;
}

/** Apply any buffered redo log to a page.
@param space     tablespace
@param bpage     buffer pool page
@return whether the page was recovered correctly */
bool recv_recover_page(fil_space_t* space, buf_page_t* bpage)
{
  mtr_t mtr{nullptr};
  mtr.start();
  mtr.set_log_mode(MTR_LOG_NO_REDO);

  ut_ad(bpage->frame);
  /* Move the ownership of the x-latch on the page to this OS thread,
  so that we can acquire a second x-latch on it. This is needed for
  the operations to the page to pass the debug checks. */
  bpage->lock.claim_ownership();
  bpage->lock.x_lock_recursive();
  bpage->fix_on_recovery();
  mtr.memo_push(reinterpret_cast<buf_block_t*>(bpage), MTR_MEMO_PAGE_X_FIX);

  buf_block_t *success= reinterpret_cast<buf_block_t*>(bpage);

  mysql_mutex_lock(&recv_sys.mutex);
  if (recv_sys.apply_log_recs)
  {
    const page_id_t id{bpage->id()};
    recv_sys_t::map::iterator p= recv_sys.pages.find(id);
    if (p == recv_sys.pages.end());
    else if (p->second.being_processed < 0)
    {
      recv_sys.pages_it_invalidate(p);
      recv_sys.erase(p);
    }
    else
    {
      p->second.being_processed= 1;
      const lsn_t init_lsn{p->second.skip_read ? mlog_init.last(id) : 0};
      mysql_mutex_unlock(&recv_sys.mutex);
      success= recv_recover_page(success, mtr, p->second, space, init_lsn);
      p->second.being_processed= -1;
      goto func_exit;
    }
  }

  mysql_mutex_unlock(&recv_sys.mutex);
  {
    ut_d(const auto f=) bpage->fix();
    ut_ad(f == buf_page_t::UNFIXED + 1 || f == buf_page_t::REINIT + 1);
  }
  mtr.commit();
func_exit:
  ut_ad(mtr.has_committed());
  return success;
}

void IORequest::fake_read_complete(os_offset_t offset) const noexcept
{
  ut_ad(node);
  ut_ad(is_read());
  ut_ad(bpage);
  ut_ad(bpage->frame);
  ut_ad(recv_recovery_is_on());
  ut_ad(offset);

  mtr_t mtr{nullptr};
  mtr.start();
  mtr.set_log_mode(MTR_LOG_NO_REDO);

  ut_ad(bpage->frame);
  /* Move the ownership of the x-latch on the page to this OS thread,
  so that we can acquire a second x-latch on it. This is needed for
  the operations to the page to pass the debug checks. */
  bpage->lock.claim_ownership();
  bpage->lock.x_lock_recursive();
  bpage->fix_on_recovery();
  mtr.memo_push(reinterpret_cast<buf_block_t*>(bpage), MTR_MEMO_PAGE_X_FIX);

  page_recv_t &recs= *reinterpret_cast<page_recv_t*>(slot);
  ut_ad(recs.being_processed == 1);
  const lsn_t init_lsn{offset};
  ut_ad(init_lsn > 1);

  if (recv_recover_page(reinterpret_cast<buf_block_t*>(bpage),
                        mtr, recs, node->space, init_lsn))
  {
    ut_ad(bpage->oldest_modification() || bpage->is_freed());
    ut_d(const auto f=) bpage->unfix();
    ut_ad(f == buf_page_t::FREED ||
          f == buf_page_t::UNFIXED || f == buf_page_t::REINIT);
    bpage->lock.x_unlock(true);
  }
  else
    /* The page was evicted. Prevent the completion of recovery,
    so that a checkpoint will not discard the log. */
    log_set_corrupt();
  recs.being_processed= -1;
  ut_ad(mtr.has_committed());

  node->space->release();
}

/** @return whether a page has been freed */
inline bool fil_space_t::is_freed(uint32_t page) noexcept
{
  std::lock_guard<std::mutex> freed_lock(freed_range_mutex);
  return freed_ranges.contains(page);
}

bool recv_sys_t::report(time_t time)
{
  if (time - progress_time < 15)
    return false;
  progress_time= time;
  return true;
}

ATTRIBUTE_COLD
void recv_sys_t::report_progress() const
{
  mysql_mutex_assert_owner(&mutex);
  const size_t n{pages.size()};
  if (recv_sys.scanned_lsn == recv_sys.lsn)
  {
    sql_print_information("InnoDB: To recover: %zu pages", n);
    service_manager_extend_timeout(INNODB_EXTEND_TIMEOUT_INTERVAL,
                                   "To recover: %zu pages", n);
  }
  else
  {
    const lsn_t end{std::max(recv_sys.scanned_lsn, recv_sys.file_checkpoint)};
    sql_print_information("InnoDB: To recover: LSN " LSN_PF
                          "/" LSN_PF "; %zu pages",
                          recv_sys.lsn, end, n);
    service_manager_extend_timeout(INNODB_EXTEND_TIMEOUT_INTERVAL,
                                   "To recover: LSN " LSN_PF
                                   "/" LSN_PF "; %zu pages",
                                   recv_sys.lsn, end, n);
  }
}

/** Apply a recovery batch.
@param space_id       current tablespace identifier
@param space          current tablespace
@param free_block     spare buffer block
@param last_batch     whether it is possible to write more redo log
@return whether the caller must provide a new free_block */
bool recv_sys_t::apply_batch(uint32_t space_id, fil_space_t *&space,
                             buf_block_t *&free_block, bool last_batch)
{
  mysql_mutex_assert_owner(&mutex);
  ut_ad(pages_it != pages.end());
  ut_ad(!pages_it->second.log.empty());

  mysql_mutex_lock(&buf_pool.mutex);
  size_t n= 0, max_n= std::min<size_t>(BUF_LRU_MIN_LEN,
                                       UT_LIST_GET_LEN(buf_pool.LRU) +
                                       UT_LIST_GET_LEN(buf_pool.free));
  mysql_mutex_unlock(&buf_pool.mutex);

  map::iterator begin= pages.end();
  page_id_t begin_id{~0ULL};

  while (pages_it != pages.end() && n < max_n)
  {
    ut_ad(!buf_dblwr.is_inside(pages_it->first));
    if (!pages_it->second.being_processed)
    {
      if (space_id != pages_it->first.space())
      {
        space_id= pages_it->first.space();
        if (space)
          space->release();
        space= fil_space_t::get(space_id);
        if (!space)
        {
          auto d= deferred_spaces.defers.find(space_id);
          if (d == deferred_spaces.defers.end() || d->second.deleted)
            /* For deleted files we preserve the deferred_spaces entry */;
          else if (!free_block)
            return true;
          else
          {
            space= recover_deferred(pages_it, d->second.file_name, free_block);
            deferred_spaces.defers.erase(d);
            if (!space && !srv_force_recovery)
            {
              set_corrupt_fs();
              return false;
            }
          }
        }
      }
      if (!space || space->is_freed(pages_it->first.page_no()))
        pages_it->second.being_processed= -1;
      else if (!n++)
      {
        begin= pages_it;
        begin_id= pages_it->first;
      }
    }
    pages_it++;
  }

  if (!last_batch)
    log_sys.latch.wr_unlock();

  pages_it= begin;

  if (report(time(nullptr)))
    report_progress();

  if (!n)
    goto wait;

  mysql_mutex_lock(&buf_pool.mutex);

  if (UNIV_UNLIKELY(UT_LIST_GET_LEN(buf_pool.free) < n))
  {
    mysql_mutex_unlock(&buf_pool.mutex);
  wait:
    wait_for_pool(n);
    if (n);
    else if (!last_batch)
      goto unlock_relock;
    else
      goto get_last;
    pages_it= pages.lower_bound(begin_id);
    ut_ad(pages_it != pages.end());
  }
  else
    mysql_mutex_unlock(&buf_pool.mutex);

  while (pages_it != pages.end())
  {
    ut_ad(!buf_dblwr.is_inside(pages_it->first));
    if (!pages_it->second.being_processed)
    {
      const page_id_t id{pages_it->first};

      if (space_id != id.space())
      {
        space_id= id.space();
        if (space)
          space->release();
        space= fil_space_t::get(space_id);
      }
      if (!space)
      {
	const auto it= deferred_spaces.defers.find(space_id);
	if (it != deferred_spaces.defers.end() && !it->second.deleted)
          /* The records must be processed after recover_deferred(). */
	  goto next;
        goto space_not_found;
      }
      else if (space->is_freed(id.page_no()))
      {
      space_not_found:
        pages_it->second.being_processed= -1;
        goto next;
      }
      else
      {
        page_recv_t &recs= pages_it->second;
        ut_ad(!recs.log.empty());
        recs.being_processed= 1;
        const lsn_t init_lsn{recs.skip_read ? mlog_init.last(id) : 0};
        mysql_mutex_unlock(&mutex);
        buf_read_recover(space, id, recs, init_lsn);
      }

      if (!--n)
      {
        if (last_batch)
          goto relock_last;
        goto relock;
      }
      mysql_mutex_lock(&mutex);
      pages_it= pages.lower_bound(id);
    }
    else
    next:
      pages_it++;
  }

  if (!last_batch)
  {
  unlock_relock:
    mysql_mutex_unlock(&mutex);
  relock:
    log_sys.latch.wr_lock();
  relock_last:
    mysql_mutex_lock(&mutex);
  get_last:
    pages_it= pages.lower_bound(begin_id);
  }

  return false;
}

/** Attempt to initialize a page based on redo log records.
@param p        iterator
@param mtr      mini-transaction
@param b        pre-allocated buffer pool block
@param init     page initialization
@return the recovered block
@retval nullptr if the page cannot be initialized based on log records
@retval -1      if the page cannot be recovered due to corruption */
inline buf_block_t *recv_sys_t::recover_low(const map::iterator &p, mtr_t &mtr,
                                            buf_block_t *b, lsn_t init_lsn)
{
  mysql_mutex_assert_not_owner(&mutex);
  page_recv_t &recs= p->second;
  ut_ad(recs.skip_read);
  ut_ad(recs.being_processed == 1);
  buf_block_t* block= nullptr;
  const lsn_t end_lsn= recs.log.last()->lsn;
  if (end_lsn < init_lsn)
    DBUG_LOG("ib_log", "skip log for page " << p->first
             << " LSN " << end_lsn << " < " << init_lsn);
  fil_space_t *space= fil_space_t::get(p->first.space());
  mtr.start();
  mtr.set_log_mode(MTR_LOG_NO_REDO);

  ulint zip_size= space ? space->zip_size() : 0;

  if (!space)
  {
    if (p->first.page_no() != 0)
    {
    nothing_recoverable:
      mtr.commit();
      return nullptr;
    }
    auto it= recv_spaces.find(p->first.space());
    ut_ad(it != recv_spaces.end());
    uint32_t flags= it->second.flags;
    zip_size= fil_space_t::zip_size(flags);
    block= buf_page_create_deferred(p->first.space(), zip_size, &mtr, b);
    ut_ad(block == b);
  }
  else
  {
    block= buf_page_create(space, p->first.page_no(), zip_size, &mtr, b);

    if (UNIV_UNLIKELY(block != b))
    {
      /* The page happened to exist in the buffer pool, or it
      was just being read in. Before the exclusive page latch was acquired by
      buf_page_create(), all changes to the page must have been applied. */
      ut_d(mysql_mutex_lock(&mutex));
      ut_ad(pages.find(p->first) == pages.end());
      ut_d(mysql_mutex_unlock(&mutex));
      space->release();
      goto nothing_recoverable;
    }
  }

  /* Released in buf_pool_t::corrupted_evict(), recover_deferred() or below */
  block->page.lock.x_lock_recursive();
  ut_d(mysql_mutex_lock(&mutex));
  ut_ad(&recs == &pages.find(p->first)->second);
  ut_d(mysql_mutex_unlock(&mutex));
  block= recv_recover_page(block, mtr, recs, space, init_lsn);
  ut_ad(mtr.has_committed());

  if (space)
    space->release();

  if (!block)
    return reinterpret_cast<buf_block_t*>(-1);

  ut_d(const auto f=) block->page.unfix();
  ut_ad(f == buf_page_t::REINIT);

  if (space)
    block->page.lock.x_unlock();

  return block;
}

/** Read a page or recover it based on redo log records.
@param page_id  page identifier
@param mtr      mini-transaction
@param err      error code
@return the requested block
@retval nullptr if the page cannot be accessed due to corruption */
ATTRIBUTE_COLD
buf_block_t *
recv_sys_t::recover(const page_id_t page_id, mtr_t *mtr, dberr_t *err)
{
  if (!recovery_on)
  must_read:
    return buf_page_get_gen(page_id, 0, RW_NO_LATCH, nullptr, BUF_GET_RECOVER,
                            mtr, err);

  mysql_mutex_lock(&mutex);
  map::iterator p= pages.find(page_id);

  if (p == pages.end() || p->second.being_processed || !p->second.skip_read)
  {
    mysql_mutex_unlock(&mutex);
    goto must_read;
  }

  p->second.being_processed= 1;
  const lsn_t init_lsn{mlog_init.last(page_id)};
  mysql_mutex_unlock(&mutex);
  buf_block_t *free_block= buf_LRU_get_free_block(have_no_mutex);
  buf_block_t *block;
  {
    mtr_t local_mtr{nullptr};
    block= recover_low(p, local_mtr, free_block, init_lsn);
  }
  p->second.being_processed= -1;
  if (UNIV_UNLIKELY(!block))
  {
    buf_pool.free_block(free_block);
    goto must_read;
  }
  else if (block == reinterpret_cast<buf_block_t*>(-1))
  {
  corrupted:
    if (err)
      *err= DB_CORRUPTION;
    return nullptr;
  }

  ut_ad(block == free_block);
  auto s= block->page.fix();
  ut_ad(s >= buf_page_t::FREED);
  /* The block may be write-fixed at this point because we are not
  holding a latch, but it must not be read-fixed. */
  ut_ad(s < buf_page_t::READ_FIX || s >= buf_page_t::WRITE_FIX);
  if (s < buf_page_t::UNFIXED)
  {
    mysql_mutex_lock(&buf_pool.mutex);
    block->page.unfix();
    buf_LRU_free_page(&block->page, true);
    mysql_mutex_unlock(&buf_pool.mutex);
    goto corrupted;
  }

  mtr->page_lock(block, RW_NO_LATCH);
  return block;
}

inline fil_space_t *fil_system_t::find(const char *path) const noexcept
{
  mysql_mutex_assert_owner(&mutex);
  for (fil_space_t &space : fil_system.space_list)
    if (!strcmp(space.chain.start->name, path))
      return &space;
  return nullptr;
}

/** Thread-safe function which sorts flush_list by oldest_modification */
static void log_sort_flush_list() noexcept
{
  /* Ensure that oldest_modification() cannot change during std::sort() */
  {
    const double pct_lwm= srv_max_dirty_pages_pct_lwm;
    /* Disable "idle" flushing in order to minimize the wait time below. */
    srv_max_dirty_pages_pct_lwm= 0.0;

    for (;;)
    {
      os_aio_wait_until_no_pending_writes(false);
      mysql_mutex_lock(&buf_pool.flush_list_mutex);
      if (buf_pool.page_cleaner_active())
        my_cond_wait(&buf_pool.done_flush_list,
                     &buf_pool.flush_list_mutex.m_mutex);
      else if (!os_aio_pending_writes())
        break;
      mysql_mutex_unlock(&buf_pool.flush_list_mutex);
    }

    srv_max_dirty_pages_pct_lwm= pct_lwm;
  }

  const size_t size= UT_LIST_GET_LEN(buf_pool.flush_list);
  std::unique_ptr<buf_page_t *[]> list(new buf_page_t *[size]);

  /* Copy the dirty blocks from buf_pool.flush_list to an array for sorting. */
  size_t idx= 0;
  for (buf_page_t *p= UT_LIST_GET_FIRST(buf_pool.flush_list); p; )
  {
    const lsn_t lsn{p->oldest_modification()};
    ut_ad(lsn > 2 || lsn == 1);
    buf_page_t *n= UT_LIST_GET_NEXT(list, p);
    if (lsn > 1)
      list.get()[idx++]= p;
    else
      buf_pool.delete_from_flush_list(p);
    p= n;
  }

  std::sort(list.get(), list.get() + idx,
            [](const buf_page_t *lhs, const buf_page_t *rhs) {
              const lsn_t l{lhs->oldest_modification()};
              const lsn_t r{rhs->oldest_modification()};
              DBUG_ASSERT(l == 1 || l > 2); DBUG_ASSERT(r == 1 || r > 2);
              return r < l;
            });

  UT_LIST_INIT(buf_pool.flush_list, &buf_page_t::list);

  for (size_t i= 0; i < idx; i++)
  {
    buf_page_t *b= list[i];
    ut_d(const lsn_t lsn{b->oldest_modification()});
    ut_ad(lsn == 1 || lsn > 2);
    UT_LIST_ADD_LAST(buf_pool.flush_list, b);
  }

  mysql_mutex_unlock(&buf_pool.flush_list_mutex);
}

/** Apply buffered log to persistent data pages.
@param last_batch     whether it is possible to write more redo log */
void recv_sys_t::apply(bool last_batch)
{
  ut_ad(srv_operation <= SRV_OPERATION_EXPORT_RESTORED ||
        srv_operation == SRV_OPERATION_RESTORE ||
        srv_operation == SRV_OPERATION_RESTORE_EXPORT);

  mysql_mutex_assert_owner(&mutex);

  garbage_collect();

  if (truncated_sys_space.lsn)
  {
    trim({0, truncated_sys_space.pages}, truncated_sys_space.lsn);
    fil_node_t *file= UT_LIST_GET_LAST(fil_system.sys_space->chain);
    ut_ad(file->is_open());

    /* Last file new size after truncation */
    uint32_t new_last_file_size=
      truncated_sys_space.pages -
        (srv_sys_space.get_min_size()
         - srv_sys_space.m_files.at(
             srv_sys_space.m_files.size() - 1). param_size());

    os_file_truncate(
      file->name, file->handle,
      os_offset_t{new_last_file_size} << srv_page_size_shift, true);
    mysql_mutex_lock(&fil_system.mutex);
    fil_system.sys_space->size= truncated_sys_space.pages;
    fil_system.sys_space->chain.end->size= new_last_file_size;
    srv_sys_space.set_last_file_size(new_last_file_size);
    truncated_sys_space={0, 0};
    mysql_mutex_unlock(&fil_system.mutex);
  }

  for (auto id= srv_undo_tablespaces_open; id--;)
  {
    const trunc& t= truncated_undo_spaces[id];
    if (t.lsn)
    {
      /* The entire undo tablespace will be reinitialized by
      innodb_undo_log_truncate=ON. Discard old log for all pages.
      Even though we recv_sys_t::parse() already invoked trim(),
      this will be needed in case recovery consists of multiple batches
      (there was an invocation with !last_batch). */
      trim({id + srv_undo_space_id_start, 0}, t.lsn);
      if (fil_space_t *space = fil_space_get(id + srv_undo_space_id_start))
      {
        ut_ad(UT_LIST_GET_LEN(space->chain) == 1);
        ut_ad(space->recv_size >= t.pages);
        fil_node_t *file= UT_LIST_GET_FIRST(space->chain);
        ut_ad(file->is_open());
        os_file_truncate(file->name, file->handle,
                         os_offset_t{space->recv_size} <<
                         srv_page_size_shift, true);
      }
    }
  }

  if (!pages.empty())
  {
    ut_ad(!last_batch || lsn == scanned_lsn);
    progress_time= time(nullptr);
    report_progress();

    apply_log_recs= true;

    fil_system.extend_to_recv_size();

    fil_space_t *space= nullptr;
    uint32_t space_id= ~0;
    buf_block_t *free_block= nullptr;

    for (pages_it= pages.begin(); pages_it != pages.end();
         pages_it= pages.begin())
    {
      if (!free_block)
      {
        if (!last_batch)
          log_sys.latch.wr_unlock();
        wait_for_pool(1);
        pages_it= pages.begin();
        mysql_mutex_unlock(&mutex);
        /* We must release log_sys.latch and recv_sys.mutex before
        invoking buf_LRU_get_free_block(). Allocating a block may initiate
        a redo log write and therefore acquire log_sys.latch. To avoid
        deadlocks, log_sys.latch must not be acquired while holding
        recv_sys.mutex. */
        free_block= buf_LRU_get_free_block(have_no_mutex);
        if (!last_batch)
          log_sys.latch.wr_lock();
        mysql_mutex_lock(&mutex);
        pages_it= pages.begin();
      }

      while (pages_it != pages.end())
      {
        if (is_corrupt_fs() || is_corrupt_log())
        {
          if (space)
            space->release();
          if (free_block)
          {
            mysql_mutex_unlock(&mutex);
            mysql_mutex_lock(&buf_pool.mutex);
            buf_LRU_block_free_non_file_page(free_block);
            mysql_mutex_unlock(&buf_pool.mutex);
            mysql_mutex_lock(&mutex);
          }
          return;
        }
        if (apply_batch(space_id, space, free_block, last_batch))
          break;
      }
    }

    if (space)
      space->release();

    if (free_block)
    {
      mysql_mutex_lock(&buf_pool.mutex);
      buf_LRU_block_free_non_file_page(free_block);
      mysql_mutex_unlock(&buf_pool.mutex);
    }
  }

  if (last_batch)
  {
    mlog_init.clear();
    dblwr.pages.clear();
  }
  else
    log_sys.latch.wr_unlock();

  mysql_mutex_unlock(&mutex);

  if (!last_batch)
  {
    buf_flush_sync_batch(lsn, false);
    buf_pool_invalidate();
    log_sys.latch.wr_lock();
  }
  else if (srv_operation == SRV_OPERATION_RESTORE ||
           srv_operation == SRV_OPERATION_RESTORE_EXPORT)
    buf_flush_sync_batch(lsn, false);
  else
    /* Instead of flushing, last_batch sorts the buf_pool.flush_list
    in ascending order of buf_page_t::oldest_modification. */
    log_sort_flush_list();

  mysql_mutex_lock(&mutex);

  ut_d(after_apply= true);
  clear();

  if (last_batch)
  {
#ifdef HAVE_PMEM
    if (log_sys.is_mmap() && !log_sys.is_opened())
      mprotect(log_sys.buf, len, PROT_READ | PROT_WRITE);
#endif
    recv_delete_orphan_files();
  }
}

/** Find the end of the circular log when multi-batch recovery is needed. */
static ATTRIBUTE_COLD recv_sys_t::parse_mtr_result
recv_scan_log_circular_skip_the_rest(const recv_sys_t::parser &parser)
{
  ut_ad(!log_sys.archive);
  recv_sys_t::parse_mtr_result r;
  while ((r= parser(false)) == recv_sys_t::OK);
  return r;
}

/** Find the end of the archived log when multi-batch recovery is needed. */
static ATTRIBUTE_COLD recv_sys_t::parse_mtr_result
recv_scan_log_archive_skip_the_rest(const recv_sys_t::parser &parser)
{
  ut_ad(log_sys.archive);
  recv_sys_t::parse_mtr_result r;
  lsn_t first_lsn{log_sys.get_first_lsn()};
  log_sys.archived_switch_recovery_prepare(first_lsn + log_sys.capacity());

  while ((r= parser(false)) == recv_sys_t::OK)
  {
    const lsn_t new_first_lsn{log_sys.get_first_lsn()};
    if (UNIV_UNLIKELY(first_lsn != new_first_lsn) &&
        log_sys.archived_switch_recovery_prepare(new_first_lsn +
                                                 log_sys.capacity()))
      first_lsn= new_first_lsn;
  }

  return r;
}

static recv_sys_t::parse_mtr_result (*recv_scan_skip_the_rest[2])
(const recv_sys_t::parser&)= {
  recv_scan_log_circular_skip_the_rest,
  recv_scan_log_archive_skip_the_rest
};

/** Report progress when recovery is taking a long time. */
static ATTRIBUTE_COLD void recv_report_progress()
{
  if (recv_sys.report(time(nullptr)))
  {
    const size_t n= recv_sys.pages.size();
    sql_print_information("InnoDB: Parsed redo log up to LSN=" LSN_PF
                          "; to recover: %zu pages", recv_sys.lsn, n);
    service_manager_extend_timeout(INNODB_EXTEND_TIMEOUT_INTERVAL,
                                   "Parsed redo log up to LSN=" LSN_PF
                                   "; to recover: %zu pages", recv_sys.lsn, n);
  }
}

/** Parse and store records in a circular log file. */
static ATTRIBUTE_COLD recv_sys_t::parse_mtr_result
recv_scan_circular_store(const recv_sys_t::parser &parser, bool last_phase)
{
  ut_ad(!log_sys.archive);
  recv_sys_t::parse_mtr_result r;
  uint16_t count= 0;
  while ((r= parser(last_phase)) == recv_sys_t::OK)
    if (!++count)
      recv_report_progress();
  return r;
}

/** Parse and store records in the archived log. */
static ATTRIBUTE_COLD recv_sys_t::parse_mtr_result
recv_scan_archive_store(const recv_sys_t::parser &parser, bool last_phase)
{
  ut_ad(log_sys.archive);
  lsn_t first_lsn{log_sys.get_first_lsn()};
  log_sys.archived_switch_recovery_prepare(first_lsn + log_sys.capacity());
  recv_sys_t::parse_mtr_result r;
  uint16_t count= 0;
  while ((r= parser(last_phase)) == recv_sys_t::OK)
  {
    const lsn_t new_first_lsn{log_sys.get_first_lsn()};
    if (UNIV_UNLIKELY(first_lsn != new_first_lsn) &&
        log_sys.archived_switch_recovery_prepare(new_first_lsn +
                                                 log_sys.capacity()))
      first_lsn= new_first_lsn;
    if (!++count)
      recv_report_progress();
  }
  return r;
}

static recv_sys_t::parse_mtr_result (*recv_scan_store[2])
(const recv_sys_t::parser&,bool)= {
  recv_scan_circular_store, recv_scan_archive_store
};

ATTRIBUTE_COLD void log_t::unstash_archive_file() noexcept
{
  ut_ad(latch_have_wr());
  ut_ad(archive);
  ut_ad(is_mmap() == !checkpoint_buf);

  if (resize_log.is_opened())
  {
    ut_ad(!is_mmap() == !resize_buf);
    if (resize_buf)
    {
      my_munmap(resize_buf, size_t(resize_target));
      resize_buf= nullptr;
    }
    resize_log.close();
  }
}

ATTRIBUTE_COLD void log_t::recovery_rewind(lsn_t lsn) noexcept
{
  mysql_mutex_assert_owner(&recv_sys.mutex);
  ut_ad(latch_have_wr());
  ut_ad(uint16_t(~next_checkpoint_no) || !archive);
  ut_ad(!resize_in_progress());
  ut_ad(!resize_flush_buf);
  ut_ad(recv_sys.file_checkpoint);
  ut_ad(recv_sys.lsn >= lsn);
  recv_sys.lsn= lsn;

  if (lsn >= first_lsn)
    return;
  ut_ad(archive);
  ut_ad(log.is_opened());
  if (!archive)
    return; /* safety */

  unstash_archive_file();
  recv_sys_t::archive_map::const_iterator i=
    recv_sys.log_archive.upper_bound(lsn);
  if (i == recv_sys.log_archive.cbegin() ||
      !archived_switch_recovery_prepare((--i)->first))
    recv_sys.set_corrupt_log();
  else
  {
    ut_ad(lsn_t(i->second.end - i->first + START_OFFSET) == resize_target);
    first_lsn= i->first;
    log.close();
    if (is_mmap())
    {
      my_munmap(buf, size_t(file_size));
      buf= resize_buf;
      resize_buf= nullptr;
    }
    std::swap(log, resize_log);
    std::swap(file_size, resize_target);
  }
}

/** Scan log and store records to the parsing buffer.
@param last_phase     whether changes can be applied to the tablespaces
@param parser         log parsers for store::NO and store::YES
@return whether rescan is needed (not everything was stored) */
static bool
recv_scan_log(const bool last_phase, const recv_sys_t::parser *parser) noexcept
{
  DBUG_ENTER("recv_scan_log");

  ut_ad(log_sys.is_recoverable());
  const size_t block_size_1{log_sys.write_size - 1};

  mysql_mutex_lock(&recv_sys.mutex);
  if (!last_phase)
    recv_sys.clear();
  else
    ut_ad(recv_sys.file_checkpoint);

  bool store{recv_sys.file_checkpoint != 0}, archive_exhausted{false};
  ut_ad(store || !last_phase);
  size_t buf_size= log_sys.buf_size;
  if (log_sys.is_mmap())
  {
    recv_sys.offset= size_t(log_sys.calc_lsn_offset(recv_sys.lsn));
    buf_size= size_t(log_sys.file_size);
    recv_sys.len= size_t(log_sys.file_size);
  }
  else
  {
    recv_sys.offset= size_t(recv_sys.lsn - log_sys.get_first_lsn()) &
      block_size_1;
    recv_sys.len= 0;
  }

  if (log_sys.archive && log_sys.next_checkpoint_no)
    log_sys.archived_switch_recovery_prepare(log_sys.get_first_lsn() +
                                             log_sys.capacity());
  lsn_t rewound_lsn= 0;
  for (ut_d(lsn_t source_offset= 0);;)
  {
    ut_ad(log_sys.latch_have_wr());
#ifdef UNIV_DEBUG
    const bool wrap{source_offset + recv_sys.len == log_sys.file_size};
#endif
    if (size_t size= buf_size - recv_sys.len)
    {
      ut_ad(!log_sys.is_mmap());
      const lsn_t end_lsn{recv_sys.lsn + recv_sys.len - recv_sys.offset};
#ifndef UNIV_DEBUG
      lsn_t
#endif
      source_offset= log_sys.calc_lsn_offset(end_lsn);
      ut_ad(!wrap || source_offset == log_t::START_OFFSET);
      source_offset&= ~block_size_1;

      if (source_offset + size > log_sys.file_size)
        size= static_cast<size_t>(log_sys.file_size - source_offset);

      if (log_sys.archive &&
          end_lsn >= log_sys.get_first_lsn() + log_sys.capacity() &&
          !log_sys.archived_switch_recovery())
      {
        ut_ad(!archive_exhausted);
        archive_exhausted= true;
        ut_ad(end_lsn == log_sys.get_first_lsn() + log_sys.capacity());
        ut_d(auto i= recv_sys.log_archive.find(log_sys.get_first_lsn()));
        ut_ad(i != recv_sys.log_archive.end());
        ut_ad(i->second.end == end_lsn);
        ut_d(i++);
        ut_ad(i == recv_sys.log_archive.end());
      }
      else if (dberr_t err=
               log_sys.log.read(source_offset,
                                {log_sys.buf + recv_sys.len, size}))
      {
        sql_print_error("InnoDB: Failed to read log at %" PRIu64 ": %s",
                        source_offset, ut_strerr(err));
        recv_sys.set_corrupt_log();
      }
      else
        recv_sys.len+= size;
    }

    if (recv_sys.report(time(nullptr)))
    {
      sql_print_information("InnoDB: Read redo log up to LSN=" LSN_PF,
                            recv_sys.lsn);
      service_manager_extend_timeout(INNODB_EXTEND_TIMEOUT_INTERVAL,
                                     "Read redo log up to LSN=" LSN_PF,
                                     recv_sys.lsn);
    }

    recv_sys_t::parse_mtr_result r;

    if (UNIV_UNLIKELY(!recv_needed_recovery))
    {
      ut_ad(!last_phase);
      ut_ad(recv_sys.lsn >= log_sys.last_checkpoint_lsn);

      if (!store)
      {
        ut_ad(!recv_sys.file_checkpoint);
        for (;;)
        {
          const byte b{log_sys.buf[recv_sys.offset]};
          r= parser[false](false);
          switch (r) {
          case recv_sys_t::PREMATURE_EOF:
            goto read_more;
          default:
            ut_ad(r == recv_sys_t::GOT_EOF);
            break;
          case recv_sys_t::OK:
            if (b == FILE_CHECKPOINT + 2 + 8 || (b & 0xf0) == FILE_MODIFY)
              continue;
          }

          const lsn_t end{recv_sys.file_checkpoint};
          ut_ad(!end || end == recv_sys.lsn);
          bool corrupt_fs= recv_sys.is_corrupt_fs();

          if (!end && !corrupt_fs && !log_sys.archive)
          {
            recv_sys.set_corrupt_log();
            if (!recv_sys_rpo_exceeded)
              sql_print_error("InnoDB: Missing FILE_CHECKPOINT(" LSN_PF
                              ") at " LSN_PF,
                              log_sys.last_checkpoint_lsn.load(),
                              recv_sys.lsn);
          }
          mysql_mutex_unlock(&recv_sys.mutex);
          DBUG_RETURN(true);
        }
      }
      else
      {
        ut_ad(recv_sys.file_checkpoint != 0);
        switch ((r= parser[true](false))) {
        case recv_sys_t::PREMATURE_EOF:
          goto read_more;
        case recv_sys_t::GOT_EOF:
          break;
        default:
          ut_ad(r == recv_sys_t::OK);
          recv_needed_recovery= true;
          if (srv_read_only_mode)
          {
            mysql_mutex_unlock(&recv_sys.mutex);
            DBUG_RETURN(false);
          }
          sql_print_information("InnoDB: Starting crash recovery from"
                                " checkpoint LSN="  LSN_PF,
                                log_sys.last_checkpoint_lsn.load());
        }
      }
    }

    if (store)
    {
      r= recv_scan_store[bool(log_sys.archive)](parser[true], last_phase);
      if (r == recv_sys_t::GOT_OOM)
      {
        ut_ad(!last_phase);
        rewound_lsn= recv_sys.lsn;
        store= false;
        if (recv_sys.scanned_lsn <= 1)
          goto skip_the_rest;
        ut_ad(recv_sys.file_checkpoint);
        goto rewind_exit;
      }
    }
    else
    skip_the_rest:
      r= recv_scan_skip_the_rest[bool(log_sys.archive)](parser[false]);

    if (r != recv_sys_t::PREMATURE_EOF)
    {
      ut_ad(r == recv_sys_t::GOT_EOF);
    got_eof:
      ut_ad(recv_sys.is_initialised());
      if (recv_sys.scanned_lsn > 1)
      {
        ut_ad(recv_sys.is_corrupt_fs() ||
              recv_sys.scanned_lsn == recv_sys.lsn);
        break;
      }
      recv_sys.scanned_lsn= recv_sys.lsn;
      sql_print_information("InnoDB: End of log at LSN=" LSN_PF, recv_sys.lsn);
      break;
    }

  read_more:
    if (log_sys.is_mmap())
      break;

    if (recv_sys.is_corrupt_log())
      break;

    if (recv_sys.offset < log_sys.write_size &&
        recv_sys.lsn == recv_sys.scanned_lsn)
      goto got_eof;

    if (archive_exhausted)
      goto got_eof;

    if (recv_sys.offset > buf_size / 4 ||
        (recv_sys.offset > block_size_1 &&
         recv_sys.len >= buf_size - recv_sys.MTR_SIZE_MAX))
    {
      const size_t ofs{recv_sys.offset & ~block_size_1};
      memmove_aligned<512>(log_sys.buf, log_sys.buf + ofs, recv_sys.len - ofs);
      recv_sys.len-= ofs;
      recv_sys.offset&= block_size_1;
    }
  }

  if (last_phase)
  {
    ut_ad(!rewound_lsn);
    ut_ad(recv_sys.lsn >= recv_sys.file_checkpoint);
    log_sys.set_recovered_lsn(recv_sys.lsn);
  recover_end:
    binlog_recover_end(recv_sys.lsn);
  }
  else if (rewound_lsn)
  {
  rewind_exit:
    ut_ad(!store);
    log_sys.recovery_rewind(rewound_lsn);
  }
  else if (store)
    goto recover_end;

  ut_d(recv_sys.after_apply= last_phase);
  mysql_mutex_unlock(&recv_sys.mutex);
  DBUG_RETURN(!store);
}

/** Report a missing tablespace for which page-redo log exists.
@param[in]	err	previous error code
@param[in]	i	tablespace descriptor
@return new error code */
static
dberr_t
recv_init_missing_space(dberr_t err, const recv_spaces_t::const_iterator& i)
{
	switch (srv_operation) {
	default:
		break;
	case SRV_OPERATION_RESTORE:
	case SRV_OPERATION_RESTORE_EXPORT:
		if (i->second.name.find("/#sql") == std::string::npos) {
			sql_print_warning("InnoDB: Tablespace " UINT32PF
					  " was not found at %.*s when"
					  " restoring a (partial?) backup."
					  " All redo log"
					  " for this file will be ignored!",
					  i->first, int(i->second.name.size()),
					  i->second.name.data());
		}
		return(err);
	}

	if (srv_force_recovery == 0) {
		sql_print_error("InnoDB: Tablespace " UINT32PF " was not"
				" found at %.*s.", i->first,
				int(i->second.name.size()),
				i->second.name.data());

		if (err == DB_SUCCESS) {
			sql_print_information(
				"InnoDB: Set innodb_force_recovery=1 to"
				" ignore this and to permanently lose"
				" all changes to the tablespace.");
			err = DB_TABLESPACE_NOT_FOUND;
		}
	} else {
		sql_print_warning("InnoDB: Tablespace " UINT32PF
				  " was not found at %.*s"
				  ", and innodb_force_recovery was set."
				  " All redo log for this tablespace"
				  " will be ignored!",
				  i->first, int(i->second.name.size()),
				  i->second.name.data());
	}

	return(err);
}

/** Report the missing tablespace and discard the redo logs for the deleted
tablespace.
@param[in]	rescan			rescan of redo logs is needed
					if hash table ran out of memory
@param[out]	missing_tablespace	missing tablespace exists or not
@return error code or DB_SUCCESS. */
static MY_ATTRIBUTE((warn_unused_result))
dberr_t
recv_validate_tablespace(bool rescan, bool& missing_tablespace)
{
	dberr_t err = DB_SUCCESS;

	mysql_mutex_lock(&recv_sys.mutex);

	for (recv_sys_t::map::iterator p = recv_sys.pages.begin();
	     p != recv_sys.pages.end();) {
		ut_ad(!p->second.log.empty());
		const uint32_t space = p->first.space();
		if (space == TRX_SYS_SPACE || srv_is_undo_tablespace(space)) {
next:
			if (++p == recv_sys.pages.end()) {
				break;
			}
			if (p->first.space() == space) {
				goto next;
			}
			continue;
		}

		if (deferred_spaces.find(space)) {
			/* Skip redo logs belonging to
			incomplete tablespaces */
			goto next;
		}

		recv_spaces_t::iterator i = recv_spaces.find(space);
		ut_ad(i != recv_spaces.end());

		switch (i->second.status) {
		case file_name_t::NORMAL:
			goto next;
		case file_name_t::MISSING:
			err = recv_init_missing_space(err, i);
			i->second.status = file_name_t::DELETED;
			/* fall through */
		case file_name_t::DELETED:
			recv_sys_t::map::iterator r = p++;
			recv_sys.pages_it_invalidate(r);
			recv_sys.erase(r);
			continue;
		}
		ut_ad(0);
	}

	if (err != DB_SUCCESS) {
func_exit:
		mysql_mutex_unlock(&recv_sys.mutex);
		return(err);
	}

	/* When rescan is not needed, recv_sys.pages will contain the
	entire redo log. If rescan is needed or innodb_force_recovery
	is set, we can ignore missing tablespaces. */
	for (const recv_spaces_t::value_type& rs : recv_spaces) {
		if (UNIV_LIKELY(rs.second.status != file_name_t::MISSING)) {
			continue;
		}

		if (deferred_spaces.find(rs.first)) {
			continue;
		}

		if (srv_force_recovery) {
			sql_print_warning("InnoDB: Tablespace " UINT32PF
					  " was not found at %.*s,"
					  " and innodb_force_recovery was set."
					  " All redo log for this tablespace"
					  " will be ignored!",
					  rs.first, int(rs.second.name.size()),
					  rs.second.name.data());
			continue;
		}

		if (!rescan) {
			sql_print_information("InnoDB: Tablespace " UINT32PF
					      " was not found at '%.*s',"
					      " but there were"
					      " no modifications either.",
					      rs.first,
					      int(rs.second.name.size()),
					      rs.second.name.data());
		} else {
			missing_tablespace = true;
		}
	}

	goto func_exit;
}

/** Check if all tablespaces were found for crash recovery.
@param[in]	rescan			rescan of redo logs is needed
@param[out]	missing_tablespace	missing table exists
@return error code or DB_SUCCESS */
static MY_ATTRIBUTE((warn_unused_result))
dberr_t
recv_init_crash_recovery_spaces(bool rescan, bool& missing_tablespace)
{
	bool		flag_deleted	= false;

	ut_ad(!srv_read_only_mode);
	ut_ad(recv_needed_recovery);

	for (recv_spaces_t::value_type& rs : recv_spaces) {
		ut_ad(!is_predefined_tablespace(rs.first));
		ut_ad(rs.second.status != file_name_t::DELETED
		      || !rs.second.space);

		if (rs.second.status == file_name_t::DELETED) {
			/* The tablespace was deleted,
			so we can ignore any redo log for it. */
			flag_deleted = true;
		} else if (rs.second.space != NULL) {
			/* The tablespace was found, and there
			are some redo log records for it. */
			fil_names_dirty(rs.second.space);

			/* Add the freed page ranges in the respective
			tablespace */
			if (!rs.second.freed_ranges.empty()
			    && (srv_immediate_scrub_data_uncompressed
				|| rs.second.space->is_compressed())) {

				rs.second.space->add_free_ranges(
					std::move(rs.second.freed_ranges));
			}
		} else if (rs.second.name == "") {
			sql_print_error("InnoDB: Missing FILE_CREATE,"
					" FILE_DELETE or FILE_MODIFY"
					" before FILE_CHECKPOINT"
					" for tablespace " UINT32PF, rs.first);
			log_set_corrupt();
			return(DB_CORRUPTION);
		} else {
			rs.second.status = file_name_t::MISSING;
			flag_deleted = true;
		}

		ut_ad(rs.second.status == file_name_t::DELETED
		      || rs.second.name != "");
	}

	if (flag_deleted) {
		return recv_validate_tablespace(rescan, missing_tablespace);
	}

	return DB_SUCCESS;
}

/** Apply any FILE_RENAME records.

The server executed the renames sequentially, and each rename
required its target file name to be unoccupied. Hence the file names
in use after a crash are the state after some prefix of the records.
We find the latest such prefix by comparing the file names with the
tablespace names that the records produce, and replay the remaining
records in log order. That can never be blocked by an existing file,
and it never replays a rename that was already executed and
then reverted */
static dberr_t recv_rename_files()
{
  mysql_mutex_assert_owner(&recv_sys.mutex);
  ut_ad(log_sys.latch_have_wr());

  dberr_t err= DB_SUCCESS;

  mysql_mutex_lock(&fil_system.mutex);

  /* The number of tablespaces whose file name differs from the name
  that the records give it, starting from the state after
  all records. */
  size_t n_mismatch_spaces= 0;
  std::unordered_set<uint32_t> spaces_counted;
  for (auto r= renamed_spaces.rbegin(); r != renamed_spaces.rend(); ++r)
    if (fil_space_t *space= fil_space_get_by_id(r->id))
    {
      ut_ad(UT_LIST_GET_LEN(space->chain) == 1);
      r->node= space->chain.start;
      if (spaces_counted.emplace(r->id).second)
        n_mismatch_spaces+= r->to != r->node->name;
    }

  /* Undo the records from the end, until the state matches the file
  system. start will be the number of records that were executed. */
  size_t start= renamed_spaces.size();
  for (; n_mismatch_spaces; start--)
  {
    if (!start)
    {
      sql_print_error("InnoDB: The tablespace file names do not match"
                      " any state of the logged FILE_RENAME records");
      recv_sys.set_corrupt_fs();
      mysql_mutex_unlock(&fil_system.mutex);
      renamed_spaces.clear();
      return DB_CORRUPTION;
    }
    const recv_rename &r= renamed_spaces[start - 1];
    if (!r.node)
      continue;
    /* The later records of the tablespace have been undone, so its
    name is r.to now, and r.from after this record has been undone. */
    n_mismatch_spaces+= r.from != r.node->name;
    n_mismatch_spaces-= r.to != r.node->name;
  }

  for (size_t i= start; i < renamed_spaces.size() && err == DB_SUCCESS; i++)
  {
    const recv_rename &r= renamed_spaces[i];
    if (!r.node)
      continue;
    const uint32_t id= r.id;
    fil_node_t *node= r.node;
    fil_space_t *space= node->space;
    char *old= node->name;
    ut_ad(r.from == old);
    bool exists;
    os_file_type_t ftype;
    const char *new_name= r.to.c_str();
    const fil_space_t *other= nullptr;
    if (!node->is_open() && node->deferred &&
        (other= fil_system.find(new_name)) &&
        (other->chain.start->is_open() || !other->chain.start->deferred))
      other= nullptr;

    if (other)
    {
      /* Two tablespaces are associated with the same file name.
      In normal crash recovery, at most one file rename or creation
      would normally need to be replayed, so this could only arise
      if the recovery of both files was deferred (no valid page 0
      is contained in either file). But when recovering from a
      backup that was taken with innodb_log_archive=ON, many more
      FILE_RENAME records may need to be replayed, and the same
      file name can be freed and reused by different tablespaces
      more than once, so this situation can legitimately occur
      even outside that deferred-recovery case. We shall not
      rename the file, just rename the metadata. */
      sql_print_information("InnoDB: Renaming tablespace metadata " UINT32PF
                            " from '%s' to '%s' that is also associated"
                            " with tablespace " UINT32PF,
                            id, old, new_name, other->id);
      node->name= mem_strdup(new_name);
      ut_free(old);
    }
    else if (!os_file_status(new_name, &exists, &ftype) || exists)
    {
      sql_print_error("InnoDB: Cannot replay rename of tablespace " UINT32PF
                      " from '%s' to '%s'%s",
                      id, old, new_name, exists ?
                      " because the target file exists" : "");
      err= DB_TABLESPACE_EXISTS;
    }
    else
    {
      mysql_mutex_unlock(&fil_system.mutex);
      err= space->rename(new_name, false);
      if (err != DB_SUCCESS)
        sql_print_error("InnoDB: Cannot replay rename of tablespace "
                        UINT32PF " to '%s': %s", id, new_name, ut_strerr(err));
      mysql_mutex_lock(&fil_system.mutex);
    }
  }

  mysql_mutex_unlock(&fil_system.mutex);
  renamed_spaces.clear();

  if (err != DB_SUCCESS)
    recv_sys.set_corrupt_fs();
  return err;
}

inline void log_t::set_recovered() noexcept
{
  ut_ad(get_flushed_lsn() == get_lsn());
  ut_ad(recv_sys.lsn == get_flushed_lsn() ||
        (recv_sys.rpo && recv_sys.rpo < get_flushed_lsn()));
  ut_ad(!resize_log.is_opened());
  ut_ad(!resize_buf);
  ut_ad(!resize_flush_buf);
  ut_ad(!archive || !recv_sys.log_archive.empty());
  /*
    Remember if a subsequent set_archive(false) must wait for a
    checkpoint, to guarantee that recovery with innodb_log_archive=OFF
    will observe all sequence bits as 1.

    While innodb_log_archive=ON always writes the sequence bit as 1,
    some earlier records may have been written in the
    innodb_log_archive=OFF format as 0 at the time set_archive(true)
    rewrote the header. It is only possible that the server had been
    killed between SET GLOBAL innodb_log_archive=ON and a checkpoint
    if we recovered from a single log file.
  */
  circular_recovery_from_sequence_bit_0= archive
    ? recv_sys.log_archive.size() < 2 &&
    /*
      Single-file innodb_log_archive=ON may have been converted from
      innodb_log_archive=OFF. A conversion back must write a
      checkpoint, unless the log contents since the latest checkpoint
      is a single FILE_CHECKPOINT record.
    */
    get_flushed_lsn() !=
    last_checkpoint_lsn + SIZE_OF_FILE_CHECKPOINT + 8 * is_encrypted()
    : !get_sequence_bit(last_checkpoint_lsn);
  ut_ad(write_size >= 512);
  ut_ad(ut_is_2pow(write_size));

  if (is_mmap())
    clear_mmap();
  else if (const size_t offset= recv_sys.offset & ~size_t(write_size - 1))
    memmove_aligned<512>(buf, buf + offset, write_size);
}

/** During recovery, rename an archived log file to ib_logfile0. */
ATTRIBUTE_COLD bool log_t::archive_rename() noexcept
{
  ut_ad(!archive);
  ut_ad(!srv_read_only_mode);
  /* Only rename if we successfully applied all the log. */
  bool success= recv_sys.rpo && recv_sys.rpo < get_flushed_lsn();
  if (!success)
  {
    {
      const std::string old_name{get_archive_path(get_first_lsn())};
      sql_print_warning("InnoDB: Renaming %.*s to ib_logfile0",
                        int(old_name.size()), old_name.data());
#ifdef _WIN32
      /* On Windows, open files cannot be renamed. */
      ut_ad(!is_mmap());
      log.close();
#endif
      success= !rename(old_name);
    }
#ifdef _WIN32
    if (success)
    {
      log.m_file= os_file_create_func(get_path().c_str(), OS_FILE_OPEN,
                                      OS_LOG_FILE, false, &success);
      ut_ad(success == log.is_opened());
    }
#endif
  }
  return success;
}

inline bool recv_sys_t::validate_checkpoint() const noexcept
{
  const lsn_t last_checkpoint_lsn{log_sys.last_checkpoint_lsn};
  if (scanned_lsn >= file_checkpoint && scanned_lsn >= last_checkpoint_lsn)
    return false;
  sql_print_error("InnoDB: The log was only scanned up to "
                  LSN_PF ", while the current LSN at the "
                  "time of the latest checkpoint " LSN_PF
                  " was " LSN_PF "!",
                  scanned_lsn, last_checkpoint_lsn, file_checkpoint);
  return true;
}

/** Get the log parser.
@tparam storing  NO or YES
@return the recv_sys_t::parse_mmap() for the current log_sys.format */
template<recv_sys_t::store storing>
static recv_sys_t::parser get_parse_mmap() noexcept
{
  static_assert(storing == recv_sys_t::store::NO ||
                storing == recv_sys_t::store::YES, "");
  switch (log_sys.format) {
  case log_t::FORMAT_10_8:
    return recv_sys_t::parse_mmap<storing, log_t::FORMAT_10_8>;
  case log_t::FORMAT_ENC_10_8:
    return recv_sys_t::parse_mmap<storing, log_t::FORMAT_ENC_10_8>;
  case log_t::FORMAT_ENC_11:
    return recv_sys_t::parse_mmap<storing, log_t::FORMAT_ENC_11>;
  }
  ut_error;
}

dberr_t recv_sys_t::find_checkpoint_archived(lsn_t first_lsn, bool silent)
{
  ut_ad(log_sys.archive);
  ut_ad(!log_sys.checkpoint_buf == log_sys.is_mmap());
  ut_ad(!uint16_t(~log_sys.next_checkpoint_no));
  const byte *buf;
  if (byte *c= log_sys.checkpoint_buf)
  {
    buf= c;
    if (dberr_t err= log_sys.log.read(0, {c, log_sys.write_size}))
      return err;
  }
  else
    buf= log_sys.buf;
  uint16_t n_checkpoint= 0;
  {
    const uint64_t format{my_betoh64(*reinterpret_cast<const uint64_t*>(buf))};
    if (srv_encrypt_log ? format != 1 : format < log_t::START_OFFSET)
    {
      /* If we are able to start recovery from a previous file and
      recover up to the end of the last file, the subsequent call to
      log_t::write_checkpoint() will fix the last file header. */
      if (!silent)
        sql_print_error((format == 1 || format >= log_t::START_OFFSET)
                        ? "InnoDB: " LOG_ARCHIVE_NAME
                        " does not match innodb_encrypt_log"
                        : "InnoDB: " LOG_ARCHIVE_NAME
                        " is in unrecognized format",
                        first_lsn);
      return DB_ERROR;
    }

    if (!srv_encrypt_log);
    else if (!log_crypt_read_header(buf, true))
      return DB_ERROR;
    else
    {
      buf+= 32/*log_crypt_read_header()*/, n_checkpoint= 4/* 32/8 */;
      if (!tmp_buf)
      {
        tmp_buf= static_cast<byte*>(malloc(tmp_buf_size));
        if (!tmp_buf)
          return DB_OUT_OF_MEMORY;
      }
    }
  }

  log_sys.last_checkpoint_lsn= 0;
  log_sys.set_first_lsn(first_lsn);
  lsn= 0;
  /* Validate the checkpoints */
  lsn_t end_lsn{0}, checkpoint{0}, recovery_start_checkpoint{0};
  const recv_sys_t::parser parser[2] {
    get_parse_mmap<store::NO>(), get_parse_mmap<store::YES>()
  };
  ut_ad(recv_spaces.empty());
  while (n_checkpoint < log_sys.START_OFFSET / 8)
  {
    const uint64_t d{my_betoh64(*reinterpret_cast<const uint64_t*>(buf))};
    if (d < log_sys.START_OFFSET || d >= log_sys.file_size)
      break;
    const lsn_t parse_start{first_lsn + d - log_sys.START_OFFSET};
    if (parse_start < end_lsn)
      break;
    lsn= parse_start;
    file_checkpoint= 0;
    log_sys.last_checkpoint_lsn= 0;
    ut_d(const bool rescan=) recv_scan_log(false, parser);
    ut_ad(rescan);
    ut_ad(recv_spaces.empty());
    if (!file_checkpoint)
    {
      found_corrupt_log= false;
      break;
    }
    ut_ad(file_checkpoint == lsn);
    checkpoint= log_sys.last_checkpoint_lsn;
    ut_ad(checkpoint);
    ut_ad(checkpoint < lsn);
    if (!log_sys.archived_lsn)
      log_sys.archived_lsn= parse_start;
    end_lsn= parse_start;
    if (end_lsn == recovery_start)
      recovery_start_checkpoint= checkpoint;
    n_checkpoint++;

    if (first_lsn != log_sys.get_first_lsn())
    {
      /* This checkpoint spanned two files, and it therefore should be
      the last valid checkpoint in the file. Either
      log_t::archived_switch_recovery() switched log_sys.log to point
      to the second file, or log_t::archived_mmap_switch_recovery_complete()
      switched both log_sys.log and log_sys.buf. */
      log_sys.archived_switch_recovery_rewind_checkpoint();
      break;
    }

    buf+= 8;
    if (byte *c= log_sys.checkpoint_buf)
    {
      uint offset(n_checkpoint * 8);
      if (offset & (log_sys.write_size - 1) || offset == log_sys.START_OFFSET)
        continue;
      buf= c;
      if (dberr_t err= log_sys.log.read(offset, {c, log_sys.write_size}))
        return err;
    }
  }

  if (recv_sys_invalid_rpo(recv_sys_rpo_exceeded))
    return DB_READ_ONLY;

  if (!checkpoint)
  {
    if (!silent)
      sql_print_error("InnoDB: Did not find any checkpoint after LSN=" LSN_PF,
                      first_lsn);
    return DB_CORRUPTION;
  }

  if (recovery_start < log_sys.get_first_lsn());
  else if (recovery_start_checkpoint)
    checkpoint= recovery_start_checkpoint, end_lsn= recovery_start;
  else
  {
    end_lsn= lsn= recovery_start;
    file_checkpoint= 0;
    log_sys.last_checkpoint_lsn= 0;
    ut_d(const bool rescan=) recv_scan_log(false, parser);
    ut_ad(rescan);
    ut_ad(recv_spaces.empty());
    if (!file_checkpoint)
    {
      ut_ad(!silent);
      sql_print_error("InnoDB: Did not find innodb_log_recovery_start=" LSN_PF
                      " in " LOG_ARCHIVE_NAME,
                      recovery_start, first_lsn);
      return DB_CORRUPTION;
    }
    checkpoint= log_sys.last_checkpoint_lsn;
  }

  file_checkpoint= 0;
  log_sys.set_recovered_checkpoint(checkpoint, lsn= end_lsn, n_checkpoint);
  return DB_SUCCESS;
}

/** Start recovering from a redo log checkpoint.
of first system tablespace page
@return error code or DB_SUCCESS */
dberr_t recv_recovery_from_checkpoint_start()
{
	bool rescan = false;
	dberr_t err = DB_SUCCESS;

	ut_ad(srv_operation <= SRV_OPERATION_EXPORT_RESTORED
	      || srv_operation == SRV_OPERATION_RESTORE
	      || srv_operation == SRV_OPERATION_RESTORE_EXPORT);
	ut_d(mysql_mutex_lock(&buf_pool.flush_list_mutex));
	ut_ad(UT_LIST_GET_LEN(buf_pool.LRU) == 0);
	ut_ad(UT_LIST_GET_LEN(buf_pool.unzip_LRU) == 0);
	ut_d(mysql_mutex_unlock(&buf_pool.flush_list_mutex));

	if (srv_force_recovery >= SRV_FORCE_NO_LOG_REDO) {
		sql_print_information("InnoDB: innodb_force_recovery=6"
				      " skips redo log apply");
		recv_sys.rpo = LSN_MAX;
		return err;
	}

	recv_sys.recovery_on = true;
	recv_sys_rpo_exceeded = 0;

	log_sys.latch.wr_lock();
	log_sys.set_capacity();

	/* Start reading the log from the checkpoint lsn. */

	ut_ad(recv_sys.pages.empty());

	if (log_sys.format == log_t::FORMAT_3_23) {
func_exit:
		log_sys.latch.wr_unlock();
		return err;
	}

	recv_sys_t::parser parser[2];

	if (log_sys.is_recoverable()) {
		if (recv_sys.recovery_start > recv_sys.lsn) {
			/* recv_sys_t::find_checkpoint_archived()
			already checked this */
			ut_ad(!log_sys.archive);
			sql_print_error("InnoDB: Did not find"
					" innodb_log_recovery_start=%" PRIu64
					" between %" PRIu64 " and %" PRIu64,
					recv_sys.recovery_start,
					log_sys.last_checkpoint_lsn.load(),
					recv_sys.lsn);
			err = DB_CORRUPTION;
			goto func_exit;
		}
		const bool rewind = recv_sys.lsn
			!= log_sys.last_checkpoint_lsn;
		parser[false] = get_parse_mmap<recv_sys_t::store::NO>();
		parser[true] = get_parse_mmap<recv_sys_t::store::YES>();
		recv_scan_log(false, parser);
		if (recv_needed_recovery) {
			goto read_only_recovery;
		}
		if (recv_sys.is_corrupt_log()) {
corrupt_log:
			if (recv_sys_invalid_rpo(recv_sys_rpo_exceeded)) {
				goto err_exit;
			}
			sql_print_error("InnoDB: Log scan aborted at LSN "
					LSN_PF, recv_sys.lsn);
			goto err_exit;
		}
		if (recv_sys.is_corrupt_fs()) {
			goto err_exit;
		}
		ut_ad(recv_sys.file_checkpoint);
		ut_ad(log_sys.get_flushed_lsn() >= recv_sys.scanned_lsn);
		if (rewind) {
			mysql_mutex_lock(&recv_sys.mutex);
			recv_sys.offset = 0;
			recv_sys.len = 0;
			log_sys.recovery_rewind(log_sys.last_checkpoint_lsn);
			mysql_mutex_unlock(&recv_sys.mutex);
			if (recv_sys.is_corrupt_log()) {
				goto corrupt_log;
			}
		}

		rescan = recv_scan_log(false, parser);

		if (srv_read_only_mode) {
			if (recv_needed_recovery) {
				goto read_only_recovery;
			}
			recv_sys.rpo = recv_sys.scanned_lsn;
		}

		if (recv_sys.is_corrupt_log() && !srv_force_recovery) {
			goto corrupt_log;
		}
		if (recv_sys.is_corrupt_fs()) {
			goto err_exit;
		}
	}

	ut_ad(recv_sys.scanned_lsn >= recv_sys.lsn);
	ut_ad(recv_sys.scanned_lsn == recv_sys.lsn || rescan);

	if (recv_sys_invalid_rpo(recv_sys_rpo_exceeded)) {
		high_level_read_only = true;
	} else {
		ut_ad(recv_sys.scanned_lsn >= recv_sys.lsn);
		ut_ad(recv_sys.scanned_lsn == recv_sys.lsn || rescan);
		log_sys.set_recovered_lsn(recv_sys.scanned_lsn);
	}

	if (recv_needed_recovery) {
		if (srv_read_only_mode) {
read_only_recovery:
			recv_sys.rpo = recv_sys.scanned_lsn;
			sql_print_warning("InnoDB: innodb_read_only"
					  " prevents crash recovery"
					  " between " LSN_PF " and " LSN_PF,
					  log_sys.last_checkpoint_lsn.load(),
					  recv_sys.lsn);
			err = DB_READ_ONLY;
			goto func_exit;
		}

		bool missing_tablespace = false;

		err = recv_init_crash_recovery_spaces(
			rescan, missing_tablespace);

		if (err != DB_SUCCESS) {
			goto func_exit;
		}

		if (missing_tablespace) {
			ut_ad(rescan);
			/* If any tablespaces seem to be missing,
			validate the remaining log records. */

			do {
				rescan = recv_scan_log(false, parser);

				if (recv_sys.is_corrupt_log() ||
				    recv_sys.is_corrupt_fs()) {
					goto err_exit;
				}

				missing_tablespace = false;

				err = recv_validate_tablespace(
					rescan, missing_tablespace);

				if (err != DB_SUCCESS) {
					goto func_exit;
				}
			} while (missing_tablespace);

			rescan = true;
			/* Because in the loop above we overwrote the
			initially stored recv_sys.pages, we must
			restart parsing the log from the very beginning. */

			/* FIXME: Use a separate loop for checking for
			tablespaces (not individual pages), while retaining
			the initial recv_sys.pages. */
			mysql_mutex_lock(&recv_sys.mutex);
			ut_ad(log_sys.get_flushed_lsn() >= recv_sys.lsn);
			recv_sys.clear();
			log_sys.recovery_rewind(log_sys.last_checkpoint_lsn);
			mysql_mutex_unlock(&recv_sys.mutex);
		}

		if (srv_operation <= SRV_OPERATION_EXPORT_RESTORED) {
			mysql_mutex_lock(&recv_sys.mutex);
			deferred_spaces.deferred_dblwr(
				log_sys.get_flushed_lsn());
			buf_dblwr.recover();
			mysql_mutex_unlock(&recv_sys.mutex);
		}

		ut_ad(srv_force_recovery <= SRV_FORCE_NO_UNDO_LOG_SCAN);
	} else {
		ut_ad(recv_sys.pages.empty());
	}

	if (recv_sys_rpo_exceeded) {
		goto err_exit;
	}

	DBUG_EXECUTE_IF("before_final_redo_apply", goto err_exit;);
	mysql_mutex_lock(&recv_sys.mutex);
	ut_d(recv_no_log_write = srv_operation == SRV_OPERATION_RESTORE
	     || srv_operation == SRV_OPERATION_RESTORE_EXPORT);
	if (srv_operation == SRV_OPERATION_NORMAL) {
		err = recv_rename_files();
	}
	mysql_mutex_unlock(&recv_sys.mutex);

	if (err != DB_SUCCESS) {
	          goto func_exit;
	}

	if (rescan) {
		recv_scan_log(true, parser);
		if ((recv_sys.is_corrupt_log() && !srv_force_recovery)
		    || recv_sys.is_corrupt_fs()) {
	        err_exit:
			err = DB_ERROR;
			goto func_exit;
		}

		/* In case of multi-batch recovery, redo log
		for the last batch is not applied yet. */
		ut_d(recv_sys.after_apply = false);
	}

	ut_ad(recv_sys.scanned_lsn == recv_sys.lsn);
	if (recv_sys.validate_checkpoint()) {
		goto err_exit;
	}
	recv_sys.apply_log_recs = true;

	if (log_sys.is_recoverable() && !srv_read_only_mode) {
		log_sys.set_recovered();
		if (UNIV_UNLIKELY(recv_sys.was_archive)
		    && !log_sys.archive_rename()) {
			goto err_exit;
		}
	}

	/* The database is now ready to start almost normal processing of user
	transactions: transaction rollbacks and the application of the log
	records in the hash table can be run in background. */
	if (deferred_spaces.reinit_all() && !srv_force_recovery) {
		err = DB_CORRUPTION;
	}

	goto func_exit;
}

bool recv_dblwr_t::validate_page(const page_id_t page_id, lsn_t max_lsn,
                                 const fil_space_t *space,
                                 const byte *page, byte *tmp_buf)
  const noexcept
{
  mysql_mutex_assert_owner(&recv_sys.mutex);
  uint32_t flags;

  if (page_id.page_no() == 0)
  {
    flags= fsp_header_get_flags(page);
    if (!fil_space_t::is_valid_flags(flags, page_id.space()))
    {
      uint32_t cflags= fsp_flags_convert_from_101(flags);
      if (cflags == UINT32_MAX)
      {
        ib::warn() << "Ignoring a doublewrite copy of page " << page_id
                   << "due to invalid flags " << ib::hex(flags);
        return false;
      }

      flags= cflags;
    }

    /* Page 0 is never page_compressed or encrypted. */
    goto check_if_corrupted;
  }

  flags= space->flags;

  if (space->full_crc32())
  check_if_corrupted:
    return !buf_page_is_corrupted(max_lsn < LSN_MAX, page, flags);

  ut_ad(tmp_buf);
  byte *tmp_frame= tmp_buf;
  byte *tmp_page= tmp_buf + srv_page_size;
  const uint16_t page_type= mach_read_from_2(page + FIL_PAGE_TYPE);
  const bool expect_encrypted= space->crypt_data &&
    space->crypt_data->type != CRYPT_SCHEME_UNENCRYPTED;

  if (expect_encrypted &&
      mach_read_from_4(page + FIL_PAGE_FILE_FLUSH_LSN_OR_KEY_VERSION))
  {
    if (!fil_space_verify_crypt_checksum(page, space->zip_size()))
      return false;
    if (page_type != FIL_PAGE_PAGE_COMPRESSED_ENCRYPTED)
      return true;
    if (space->zip_size())
      return false;
    memcpy(tmp_page, page, space->physical_size());
    if (!fil_space_decrypt(space, tmp_frame, tmp_page))
      return false;
  }

  switch (page_type) {
  case FIL_PAGE_PAGE_COMPRESSED:
    memcpy(tmp_page, page, space->physical_size());
    /* fall through */
  case FIL_PAGE_PAGE_COMPRESSED_ENCRYPTED:
    if (space->zip_size())
      return false; /* ROW_FORMAT=COMPRESSED cannot be page_compressed */
    ulint decomp= fil_page_decompress(tmp_frame, tmp_page, space->flags);
    if (!decomp)
      return false; /* decompression failed */
    if (decomp == srv_page_size)
      return false; /* the page was not compressed (invalid page type) */
    page= tmp_page;
  }

  goto check_if_corrupted;
}

ATTRIBUTE_COLD
byte *recv_dblwr_t::find_deferred_page(const fil_node_t &node,
                                       uint32_t page_no,
                                       byte *buf) noexcept
{
  ut_ad(node.space->full_crc32());
  mysql_mutex_lock(&recv_sys.mutex);
  byte *result_page= nullptr;
  bool is_encrypted= node.space->crypt_data &&
                     node.space->crypt_data->is_encrypted();
  for (list::iterator page_it= pages.begin(); page_it != pages.end();
       page_it++)
  {
    if (page_get_page_no(*page_it) != page_no ||
        buf_page_is_corrupted(true, *page_it, node.space->flags))
      continue;

    if (is_encrypted &&
        !mach_read_from_4(*page_it + FIL_PAGE_FCRC32_KEY_VERSION))
      continue;

    memcpy(buf, *page_it, node.space->physical_size());
    buf_tmp_buffer_t *slot= buf_pool.io_buf_reserve(false);
    ut_a(slot);
    slot->allocate();

    bool invalidate= false;
    if (is_encrypted)
    {
      invalidate= !fil_space_decrypt(node.space, slot->crypt_buf, buf);
      if (!invalidate && node.space->is_compressed())
        goto decompress;
    }
    else
decompress:
      invalidate= !fil_page_decompress(slot->crypt_buf, buf,
                                       node.space->flags);
    slot->release();

    if (invalidate ||
        mach_read_from_4(buf + FIL_PAGE_SPACE_ID) != node.space->id)
      continue;

    result_page= *page_it;
    pages.erase(page_it);
    break;
  }
  mysql_mutex_unlock(&recv_sys.mutex);
  if (result_page)
    sql_print_information("InnoDB: Recovered page [page id: space="
                          UINT32PF ", page number=" UINT32PF "] "
                          "to '%s' from the doublewrite buffer.",
                          node.space->id, page_no,
                          node.name);
  return result_page;
}

const byte *recv_dblwr_t::find_page(const page_id_t page_id, lsn_t max_lsn,
                                    const fil_space_t *space, byte *tmp_buf)
  const noexcept
{
  mysql_mutex_assert_owner(&recv_sys.mutex);

  for (byte *page : pages)
  {
    if (page_get_page_no(page) != page_id.page_no() ||
        page_get_space_id(page) != page_id.space())
      continue;
    const lsn_t lsn= mach_read_from_8(page + FIL_PAGE_LSN);
    if (page_id.page_no() == 0)
    {
      if (!lsn)
        continue;
      uint32_t flags= mach_read_from_4(
        FSP_HEADER_OFFSET + FSP_SPACE_FLAGS + page);
      if (!fil_space_t::is_valid_flags(flags, page_id.space()))
        continue;
    }

    if (lsn > max_lsn || lsn < log_sys.last_checkpoint_lsn ||
        !validate_page(page_id, max_lsn, space, page, tmp_buf))
    {
      /* Mark processed for subsequent iterations in buf_dblwr_t::recover() */
      memset_aligned<8>(page + FIL_PAGE_LSN, 0, 8);
      continue;
    }

    return page;
  }

  return nullptr;
}
