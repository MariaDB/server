/* SPDX-License-Identifier: GPL-2.0-only */
#include "tap.h"
#include "my_sys.h"
#include "tpool.h"
#include "aio_atomic.h"
#include <future>
#include <thread>

static constexpr unsigned page_size= 16U << 10;
alignas(page_size) static char page[page_size];
static unsigned calls;
static ssize_t result;
static bool right_request, interrupt_first;
static std::thread::id submitter;

static ssize_t record_write(int fd, const iovec *v, int n, off64_t off,
                            int flags)
{
  ++calls;
  right_request&= std::this_thread::get_id() != submitter && fd == 42 &&
    off == 7 * page_size && n == 1 && v[0].iov_base == page &&
    v[0].iov_len == page_size && flags == (RWF_ATOMIC | RWF_DSYNC);
  if (interrupt_first && calls == 1)
  {
    errno= EINTR;
    return -1;
  }
  if (result < 0)
    errno= EOPNOTSUPP;
  return result;
}

extern "C" ssize_t __wrap_pwritev2(int fd, const iovec *v, int n, off_t off,
                                  int flags)
{ return record_write(fd, v, n, off, flags); }

extern "C" ssize_t __wrap_pwritev64v2(int fd, const iovec *v, int n,
                                     off64_t off, int flags)
{ return record_write(fd, v, n, off, flags); }

static void test_simulated_writes()
{
  constexpr struct { ssize_t bytes; int error; bool interrupt; } cases[]={
    {page_size, 0, false}, {4096, EIO, false}, {0, EIO, false},
    {-1, EOPNOTSUPP, false}, {page_size, 0, true}
  };
  struct Request : tpool::aiocb { std::promise<void> completed; };
  Request requests[array_elements(cases)];
  tpool::task_group group(1, false);
  std::unique_ptr<tpool::thread_pool> pool(tpool::create_thread_pool_generic(1, 1));
  submitter= std::this_thread::get_id();

  for (size_t i= 0; i < array_elements(cases); ++i)
  {
    Request &cb= requests[i];
    cb.m_fh= 42;
    cb.m_opcode= tpool::aio_opcode::AIO_PWRITE;
    cb.m_buffer= page;
    cb.m_len= page_size;
    cb.m_offset= 7 * page_size;
    cb.m_group= &group;
    cb.m_callback= [](void *p) {
      static_cast<Request*>(static_cast<tpool::aiocb*>(p))->completed.set_value();
    };
    auto done= cb.completed.get_future();
    calls= 0;
    right_request= true;
    result= cases[i].bytes;
    interrupt_first= cases[i].interrupt;
    tpool::submit_simulated_atomic_write(*pool, &cb);
    if (done.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
      BAIL_OUT("simulated atomic write did not complete");
    ok(right_request && calls == (interrupt_first ? 2U : 1U) &&
       cb.m_err == cases[i].error &&
       cb.m_ret_len == static_cast<size_t>(result < 0 ? 0 : result) &&
       cb.m_buffer == page && cb.m_len == page_size && cb.m_offset == 7 * page_size,
       "worker completed result %zd (interrupted: %d) without a suffix write",
       result, interrupt_first);
  }
}

int main(int, char **argv)
{
  MY_INIT(argv[0]);
  plan(11);
  struct statx st{};
  st.stx_mask= tpool::atomic_statx_mask;
  st.stx_mode= S_IFREG;
  st.stx_attributes= st.stx_attributes_mask= STATX_ATTR_WRITE_ATOMIC;
  st.stx_atomic_write_segments_max= 1;
  st.stx_dio_mem_align= st.stx_dio_offset_align= 4096;
  st.stx_atomic_write_unit_min= st.stx_atomic_write_unit_max= page_size;
  ok(tpool::atomic_write_alignment(st, page_size) == 4096 &&
     !tpool::atomic_write_alignment(st, page_size / 2) &&
     !tpool::atomic_write_alignment(st, page_size * 2),
     "only sizes inside the advertised atomic range are eligible");
  st.stx_dio_offset_align= page_size * 2;
  ok(!tpool::atomic_write_alignment(st, page_size),
     "a page must also satisfy the direct I/O offset alignment");
  st.stx_dio_offset_align= 4096;
  st.stx_dio_mem_align= page_size * 2;
  ok(!tpool::atomic_write_alignment(st, page_size),
     "a page-aligned InnoDB frame must satisfy the memory alignment");
  st.stx_dio_mem_align= 4096;
  st.stx_mask&= ~STATX_WRITE_ATOMIC;
  ok(!tpool::atomic_write_alignment(st, page_size),
     "ignore fields that statx did not report");

  FILE *buffered= tmpfile();
  if (!buffered)
    BAIL_OUT("cannot create a temporary file");
  ok(!tpool::atomic_write_alignment(fileno(buffered), page_size),
     "reject the actual buffered fd even if direct I/O was requested");
  fclose(buffered);
  ok(tpool::atomic_pwrite(42, page, 4096, 0) < 0 && errno == EINVAL &&
     tpool::atomic_pwrite(42, page, page_size, 4096) < 0 && errno == EINVAL &&
     !calls, "reject partial pages and misaligned offsets before submission");
  test_simulated_writes();
  my_end(0);
  return exit_status();
}
