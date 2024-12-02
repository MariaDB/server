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

/*
  Test of the file logger (mysys/file_logger.c).

  A failed write must not call error_handler_hook. In the server the hook
  writes to the error log, and the error log can be the logger that
  failed.
*/

#include <my_global.h>
#include <my_sys.h>
#include <mysql/service_logger.h>
#include "tap.h"

#define FULL_DEVICE "/dev/full"
#define WRITES 64

static uint hook_calls= 0;

static void count_error(uint error __attribute__((unused)),
                        const char *str __attribute__((unused)),
                        myf flags __attribute__((unused)))
{
  hook_calls++;
}


/* Write to a device where every write fails with ENOSPC */
static void test_write_error(size_t buffer_size)
{
  char data[2048];
  LOGGER_HANDLE *log;
  uint i, errors= 0;

  memset(data, 'a', sizeof(data));
  hook_calls= 0;

  log= logger_open(FULL_DEVICE, 0, 0, buffer_size);
  ok(log != NULL, "buffer %zu: logger_open() of " FULL_DEVICE, buffer_size);
  if (!log)
  {
    skip(2, "no logger");
    return;
  }

  /* Write more than any buffer holds, so that the buffer is flushed */
  for (i= 0; i < WRITES; i++)
    if (logger_write(log, data, sizeof(data)) != (int) sizeof(data))
      errors++;
  ok(errors > 0, "buffer %zu: logger_write() gives an error (errors: %u)",
     buffer_size, errors);
  logger_close(log);
  ok(hook_calls == 0,
     "buffer %zu: error_handler_hook is not called (calls: %u)",
     buffer_size, hook_calls);
}


int main(int argc __attribute__((unused)), char *argv[])
{
  MY_INIT(argv[0]);

  if (access(FULL_DEVICE, W_OK))
    skip_all("no writable " FULL_DEVICE);

  plan(6);
  error_handler_hook= count_error;

  test_write_error(0);
  test_write_error(1024);

  my_end(0);
  return exit_status();
}
