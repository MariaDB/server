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
#include <mutex>
#include <condition_variable>
#include <chrono>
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

/* MDEV-43288 Since MDEV-37244, every shared acquisition of a
non-spinning InnoDB latch takes the slow path even when the latch
is free, and each mini-transaction commit pays for it on
log_sys.latch

A shared lock is compatible with an update lock, so rd_lock() must
be granted at once while another thread holds u_lock(). The slow
path waits for the update lock holder to release writer. */
static std::mutex rd_granted_mutex;
static std::condition_variable rd_granted_cond;
static bool rd_granted;

static void test_rd_lock_while_u_locked()
{
  ssux.rd_lock();
  ssux.rd_unlock();
  std::lock_guard<std::mutex> g{rd_granted_mutex};
  rd_granted= true;
  rd_granted_cond.notify_one();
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

int main(int argc __attribute__((unused)), char **argv)
{
  std::thread t[N_THREADS];

  MY_INIT(argv[0]);

  plan(5);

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

  ssux.u_lock();
  t[0]= std::thread(test_rd_lock_while_u_locked);
  std::unique_lock<std::mutex> g{rd_granted_mutex};
  const bool granted=
    rd_granted_cond.wait_for(g, std::chrono::seconds(10),
                             []{ return rd_granted; });
  g.unlock();
  ssux.u_unlock();
  t[0].join();
  ok(granted, "ssux_lock_impl<false>::rd_lock() while u_lock() is held");
  ssux.destroy();

  sux.init();
  for (auto i= N_THREADS; i--; )
    t[i]= std::thread(test_sux_lock);

  for (auto i= N_THREADS; i--; )
    t[i].join();

  ok(true, "sux_lock");
  sux.free();

  my_end(MY_CHECK_ERROR);
  return exit_status();
}
