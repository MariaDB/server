/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#ifndef RWF_ATOMIC
#include <linux/fs.h>
#endif

namespace tpool
{
class thread_pool;
struct aiocb;

/** Queue one atomic write and its completion on the simulated I/O worker pool. */
void submit_simulated_atomic_write(thread_pool &pool, aiocb *cb);

/* Atomicity alone does not provide durability. */
constexpr int atomic_write_flags= RWF_ATOMIC | RWF_DSYNC;
constexpr size_t atomic_page_size= 16U << 10;

constexpr unsigned atomic_statx_mask= STATX_TYPE | STATX_WRITE_ATOMIC |
                                      STATX_DIOALIGN;

inline unsigned atomic_write_alignment(const struct statx &st, size_t page_size)
{
  if (!page_size || (page_size & (page_size - 1)) ||
      (st.stx_mask & atomic_statx_mask) != atomic_statx_mask ||
      !S_ISREG(st.stx_mode) ||
      !(st.stx_attributes_mask & st.stx_attributes & STATX_ATTR_WRITE_ATOMIC) ||
      !st.stx_atomic_write_unit_min ||
      page_size < st.stx_atomic_write_unit_min ||
      page_size > st.stx_atomic_write_unit_max ||
      !st.stx_atomic_write_segments_max || !st.stx_dio_offset_align ||
      page_size % st.stx_dio_offset_align)
    return 0;

  return st.stx_dio_mem_align && !(page_size % st.stx_dio_mem_align)
    ? st.stx_dio_mem_align : 0;
}

/** Return the required buffer alignment, or 0 if this fd cannot be used. */
inline unsigned atomic_write_alignment(int fd, size_t page_size)
{
  const int flags= fcntl(fd, F_GETFL);
  if (flags == -1 || !(flags & O_DIRECT) || (flags & O_APPEND) ||
      (flags & O_ACCMODE) == O_RDONLY)
    return 0;
  struct statx st{};
  return statx(fd, "", AT_EMPTY_PATH, atomic_statx_mask, &st)
    ? 0 : atomic_write_alignment(st, page_size);
}

inline ssize_t atomic_pwrite(int fd, const void *buf, size_t len, off_t offset)
{
  if (len != atomic_page_size || offset < 0 || offset % atomic_page_size)
  {
    errno= EINVAL;
    return -1;
  }
  const struct iovec iov{const_cast<void*>(buf), len};
  ssize_t n;
  do
    n= pwritev2(fd, &iov, 1, offset, atomic_write_flags);
  while (n < 0 && errno == EINTR);
  return n;
}
}
