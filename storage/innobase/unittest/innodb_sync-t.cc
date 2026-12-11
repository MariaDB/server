/* Copyright (c) 2021, MariaDB Corporation.

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License as
   published by the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA */

#include <thread>
#include <chrono>
#include <cstdlib>
#include "tap.h"
#include "my_sys.h"
#include "sux_lock.h"

static std::atomic<bool> critical;

ulong srv_n_spin_wait_rounds= 30;
uint srv_spin_wait_delay= 4;

constexpr unsigned N_THREADS= 30;
constexpr unsigned N_ROUNDS= 100;
constexpr unsigned M_ROUNDS= 100;

static srw_mutex m;

static void test_srw_mutex()
{
  for (auto i= N_ROUNDS * M_ROUNDS; i--; )
  {
    m.wr_lock();
    assert(!critical);
    critical= true;
    critical= false;
    m.wr_unlock();
  }
}

static srw_lock_low l;

static void test_srw_lock()
{
  for (auto i= N_ROUNDS; i--; )
  {
    l.wr_lock();
    assert(!critical);
    critical= true;
    critical= false;
    l.wr_unlock();

    for (auto j= M_ROUNDS; j--; )
    {
      l.rd_lock();
      assert(!critical);
      l.rd_unlock();
    }
  }
}

static ssux_lock_impl<false> ssux;

static void test_ssux_lock()
{
  for (auto i= N_ROUNDS; i--; )
  {
    ssux.wr_lock();
    assert(!critical);
    critical= true;
    critical= false;
    ssux.wr_unlock();

    for (auto j= M_ROUNDS; j--; )
    {
      ssux.rd_lock();
      assert(!critical);
      ssux.rd_unlock();
    }

    for (auto j= M_ROUNDS; j--; )
    {
      ssux.u_lock();
      assert(!critical);
      ssux.u_wr_upgrade();
      assert(!critical);
      critical= true;
      critical= false;
      ssux.wr_u_downgrade();
      ssux.u_unlock();
    }

    for (auto j= M_ROUNDS; j--; )
    {
      ssux.rd_lock();
      assert(!critical);
      if (ssux.rd_u_upgrade_try())
      {
        assert(!critical);
        ssux.rd_unlock();
        ssux.u_wr_upgrade();
        assert(!critical);
        critical= true;
        critical= false;
        ssux.wr_u_downgrade();
        ssux.u_rd_downgrade();
      }
      assert(!critical);
      ssux.rd_unlock();
    }
  }
}

static sux_lock<ssux_lock_impl<true>> sux;

static void test_sux_lock()
{
  for (auto i= N_ROUNDS; i--; )
  {
    sux.x_lock();
    assert(!critical);
    critical= true;
    for (auto j= M_ROUNDS; j--; )
      sux.x_lock();
    critical= false;
    for (auto j= M_ROUNDS + 1; j--; )
      sux.x_unlock();

    for (auto j= M_ROUNDS; j--; )
    {
      sux.s_lock();
      assert(!critical);
      sux.s_unlock();
    }

    for (auto j= M_ROUNDS / 2; j--; )
    {
      sux.u_lock();
      assert(!critical);
      sux.u_lock();
      sux.u_x_upgrade();
      assert(!critical);
      critical= true;
      sux.x_unlock();
      critical= false;
      sux.x_u_downgrade();
      sux.u_unlock();
      sux.s_lock();
      std::ignore= sux.s_x_upgrade();
      assert(!critical);
      sux.x_lock();
      critical= true;
      sux.x_unlock();
      critical= false;
      sux.x_unlock();
    }
  }
}

static ssux_lock_impl<true> ssux_spin;
static std::atomic<unsigned> n_readers;

template<typename L> static void reader_nospin(L *latch)
{
  latch->rd_lock_nospin();
  n_readers++;
  latch->rd_unlock();
}

template<typename L> static void reader(L *latch)
{
  latch->rd_lock();
  n_readers++;
  latch->rd_unlock();
}

/* Wait up to 10 seconds for a condition. */
template<typename F> static bool wait_for(F cond)
{
  for (auto i= 1000; i-- && !cond(); )
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  return cond();
}

static bool n_readers_is(unsigned n)
{ return wait_for([n]{ return n_readers == n; }); }

static bool all_readers() { return n_readers_is(N_THREADS); }

/* The X holder counts once, each reader queued behind it twice. */
template<typename L> static bool all_queued(const L &latch)
{
  const uint32_t n= 1 + 2 * N_THREADS;
  return wait_for([&]{ return latch.writer_lock_units() == n; });
}

/* Report a missed wake-up and exit, because joining would hang. */
static void lost_wakeup(const char *name)
{
  ok(false, "%s: missed wake-up", name);
  std::_Exit(1);
}

template<typename L, typename R>
static void start_readers(std::thread *t, L &latch, R r)
{
  n_readers= 0;
  for (auto i= N_THREADS; i--; )
    t[i]= std::thread(r, &latch);
}

static void join_readers(std::thread *t, const char *name,
                         unsigned n= N_THREADS)
{
  if (!n_readers_is(n))
    lost_wakeup(name);
  for (auto i= N_THREADS; i--; )
    t[i].join();
}

/* Readers blocked by an X latch must queue on the writer mutex, and all
get the latch after its release. */
template<typename L>
static void test_queued(std::thread *t, L &latch, void (*r)(L*),
                        const char *name)
{
  latch.init();
  latch.wr_lock();
  start_readers(t, latch, r);
  const bool queued= all_queued(latch);
  const bool blocked= !n_readers;
  latch.wr_unlock();
  join_readers(t, name);
  ok(queued && blocked, "%s: readers queued behind X", name);
  latch.destroy();
}

/* After an X to U downgrade, new readers must get the latch while U is
held, and the readers queued behind X after U is released. */
template<typename L>
static void test_downgrade(std::thread *t, L &latch, const char *name)
{
  static std::thread t2[N_THREADS];
  latch.init();
  latch.wr_lock();
  start_readers(t, latch, reader_nospin<L>);
  const bool queued= all_queued(latch);
  latch.wr_u_downgrade();
  for (auto i= N_THREADS; i--; )
    t2[i]= std::thread(reader_nospin<L>, &latch);
  const bool shared= n_readers_is(N_THREADS);
  latch.u_unlock();
  join_readers(t2, name, 2 * N_THREADS);
  for (auto i= N_THREADS; i--; )
    t[i].join();
  ok(queued && shared, "%s: readers after X to U downgrade", name);
  latch.destroy();
}

/* A U latch with no X pending must not block readers in rd_lock_nospin(). */
template<typename L>
static void test_u(std::thread *t, L &latch, const char *name)
{
  latch.init();
  latch.u_lock();
  start_readers(t, latch, reader_nospin<L>);
  const bool shared= all_readers();
  latch.u_unlock();
  join_readers(t, name);
  ok(shared, "%s: readers not blocked by U without X", name);
  latch.destroy();
}

#ifndef _WIN32
# include <sys/resource.h>
/** @return the CPU time of this process in milliseconds, or -1 */
static long cpu_ms()
{
  rusage ru;
  if (getrusage(RUSAGE_SELF, &ru))
    return -1;
  return (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000L +
    (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000;
}
#endif

/* Spinning readers would use about this long each; sleeping ones nothing. */
constexpr unsigned WATCH_MS= 200;
/* CPU time allowed for all queued readers during WATCH_MS */
constexpr long MAX_CPU_MS= 100;

/* Readers queued behind X must sleep, not spin: in rd_lock_nospin() even
with a long spin loop configured, and in rd_lock() if spinning is off. */
template<typename R>
static void test_sleep(std::thread *t, R r, ulong rounds, const char *name)
{
#ifdef _WIN32
  skip(1, "getrusage() is not available");
#else
  const auto saved= srv_n_spin_wait_rounds;
  srv_n_spin_wait_rounds= rounds;
  ssux_spin.init();
  ssux_spin.wr_lock();
  start_readers(t, ssux_spin, r);
  const bool queued= all_queued(ssux_spin);
  const long start= cpu_ms();
  std::this_thread::sleep_for(std::chrono::milliseconds(WATCH_MS));
  const long spent= cpu_ms() - start;
  ssux_spin.wr_unlock();
  srv_n_spin_wait_rounds= saved;
  join_readers(t, name);
  ssux_spin.destroy();
  ok(queued && start >= 0 && spent < MAX_CPU_MS,
     "%s: queued readers do not spin (%ld ms CPU)", name, spent);
#endif
}

int main(int argc __attribute__((unused)), char **argv)
{
  std::thread t[N_THREADS];

  MY_INIT(argv[0]);

  plan(13);

  m.init();
  for (auto i= N_THREADS; i--; )
    t[i]= std::thread(test_srw_mutex);

  for (auto i= N_THREADS; i--; )
    t[i].join();

  m.destroy();
  ok(true, "srw_mutex");

  l.init();

  for (auto i= N_THREADS; i--; )
    t[i]= std::thread(test_srw_lock);

  for (auto i= N_THREADS; i--; )
    t[i].join();

  ok(true, "srw_lock");

  l.destroy();

  ssux.init();
  for (auto i= N_THREADS; i--; )
    t[i]= std::thread(test_ssux_lock);

  for (auto i= N_THREADS; i--; )
    t[i].join();

  ok(true, "ssux_lock");
  ssux.destroy();

  sux.init();
  for (auto i= N_THREADS; i--; )
    t[i]= std::thread(test_sux_lock);

  for (auto i= N_THREADS; i--; )
    t[i].join();

  ok(true, "sux_lock");
  sux.free();

  test_queued(t, ssux, reader_nospin,
              "ssux_lock_impl<false>::rd_lock_nospin()");
  test_u(t, ssux, "ssux_lock_impl<false>::rd_lock_nospin()");
  test_queued(t, ssux_spin, reader_nospin,
              "ssux_lock_impl<true>::rd_lock_nospin()");
  test_u(t, ssux_spin, "ssux_lock_impl<true>::rd_lock_nospin()");
  test_queued(t, ssux_spin, reader, "ssux_lock_impl<true>::rd_lock()");
  test_downgrade(t, ssux, "ssux_lock_impl<false>::rd_lock_nospin()");
  test_downgrade(t, ssux_spin, "ssux_lock_impl<true>::rd_lock_nospin()");
  test_sleep(t, reader_nospin<ssux_lock_impl<true>>, ~0UL,
             "ssux_lock_impl<true>::rd_lock_nospin()");
  test_sleep(t, reader<ssux_lock_impl<true>>, 0,
             "ssux_lock_impl<true>::rd_lock(), innodb_sync_spin_loops=0");

  my_end(MY_CHECK_ERROR);
  return exit_status();
}
