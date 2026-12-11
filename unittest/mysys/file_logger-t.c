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
#include <my_dir.h>
#include <mysql/service_logger.h>
#include "tap.h"
#ifdef _WIN32
#include <direct.h>   /* rmdir() */
#else
#include <signal.h>
#include <sys/resource.h>
#endif

#define FULL_DEVICE "/dev/full"
#define WRITES 64
#define LINE "0123456789\n"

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


/*
  Make the name of a log file in the temporary directory: TMPDIR, else the
  temporary directory of Windows, else /tmp.
*/
static void tmp_log_name(char *buf, size_t size, const char *suffix)
{
  const char *dir= getenv("TMPDIR");
#ifdef _WIN32
  char win_dir[MAX_PATH + 1];
  if (!(dir && *dir))
  {
    DWORD len= GetTempPathA(sizeof(win_dir), win_dir);
    if (len && len < sizeof(win_dir))
    {
      win_dir[len - 1]= 0; /* The name ends with a backslash */
      dir= win_dir;
    }
  }
#endif
  snprintf(buf, size, "%s/file_logger-t.%d.log%s",
           dir && *dir ? dir : "/tmp", (int) getpid(), suffix);
}


static void remove_logs()
{
  char name[FN_REFLEN];
  static const char *const suffix[]= { "", ".1", ".2" };
  uint i;
  for (i= 0; i < array_elements(suffix); i++)
  {
    tmp_log_name(name, sizeof(name), suffix[i]);
    if (my_delete(name, MYF(0)))
      rmdir(name);
  }
}


/* Write the lines and count the failed writes and the rotation errors */
static void write_lines(LOGGER_HANDLE *log, int lines, int *errors,
                        int *rotate_errors, int *step)
{
  const int len= (int) sizeof(LINE) - 1;
  int i, error;
  enum logger_rotate_step s;
  for (i= 0; i < lines; i++)
  {
    if (logger_write(log, LINE, len) != len)
      (*errors)++;
    if ((s= logger_rotate_error(log, &error)) != LOGGER_ROTATE_NONE)
    {
      (*rotate_errors)++;
      *step= s;
      diag("rotate error %d, step %d", error, *step);
    }
  }
}


/* The size of a file, or -1 when it is not a regular file */
static long long file_size(const char *suffix)
{
  char name[FN_REFLEN];
  MY_STAT st;
  tmp_log_name(name, sizeof(name), suffix);
  if (!my_stat(name, &st, MYF(0)) || !MY_S_ISREG(st.st_mode))
    return -1;
  return (long long) st.st_size;
}


/*
  Rotate when the name of the second rotated file is a directory, so the
  rename of the first rotated file fails. The data goes on to the current
  file, logger_rotate_error() gives the error once, and the rotation works
  again when the directory is removed. After logger_reopen() a failure is
  reported again.
*/
static void test_rotate_error()
{
  char path[FN_REFLEN], name[FN_REFLEN];
  LOGGER_HANDLE *log;
  int errors= 0, rotate_errors= 0, step= 0, error;

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  tmp_log_name(name, sizeof(name), ".2");
  (void) my_mkdir(name, 0777, MYF(0));
  hook_calls= 0;

  log= logger_open(path, 1, 2, 1024);
  ok(log != NULL, "rotate: logger_open() of %s", path);
  if (!log)
  {
    skip(7, "no logger");
    remove_logs();
    return;
  }
  logger_report_rotate_errors(log);

  /*
    The second write renames the file to .1. The third write must rename
    .1 to .2, which fails.
  */
  write_lines(log, 6, &errors, &rotate_errors, &step);
  ok(errors == 0, "rotate: logger_write() writes when rotation fails "
     "(errors: %d)", errors);
  ok(rotate_errors == 1 && step == LOGGER_ROTATE_RENAME,
     "rotate: logger_rotate_error() gives the error once (errors: %d, "
     "step: %d)", rotate_errors, step);

  /* A failure after logger_reopen() is reported again */
  rotate_errors= 0;
  ok(logger_reopen(log) == 0, "rotate: logger_reopen()");
  write_lines(log, 2, &errors, &rotate_errors, &step);
  ok(errors == 0 && rotate_errors == 1,
     "rotate: the error is given again after logger_reopen() (errors: %d, "
     "rotate errors: %d)", errors, rotate_errors);

  rmdir(name);
  errors= rotate_errors= 0;
  write_lines(log, 4, &errors, &rotate_errors, &step);
  ok(errors == 0 && rotate_errors == 0 && file_size(".2") > 0,
     "rotate: the rotation works again (errors: %d, rotate errors: %d)",
     errors, rotate_errors);
  ok(logger_rotate_error(log, &error) == LOGGER_ROTATE_NONE,
     "rotate: no error after the rotation");
  logger_close(log);
  ok(hook_calls == 0, "rotate: error_handler_hook is not called (calls: %u)",
     hook_calls);
  remove_logs();
}


/*
  The name of the first rotated file is a directory, so the rename of the
  current file fails. The buffer was written before the rename, and the
  same file is opened again, so no line is lost.
*/
static void test_rotate_rename_current()
{
  char path[FN_REFLEN], name[FN_REFLEN];
  const int lines= 8, len= (int) sizeof(LINE) - 1;
  LOGGER_HANDLE *log;
  int errors= 0, rotate_errors= 0, step= 0;

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  tmp_log_name(name, sizeof(name), ".1");
  (void) my_mkdir(name, 0777, MYF(0));

  log= logger_open(path, 1, 1, 1024);
  ok(log != NULL, "rename current: logger_open() of %s", path);
  if (!log)
  {
    skip(2, "no logger");
    remove_logs();
    return;
  }
  logger_report_rotate_errors(log);
  write_lines(log, lines, &errors, &rotate_errors, &step);
  logger_close(log);
  ok(errors == 0 && rotate_errors == 1 && step == LOGGER_ROTATE_RENAME,
     "rename current: the error is given once (errors: %d, rotate errors: "
     "%d, step: %d)", errors, rotate_errors, step);
  ok(file_size("") == (long long) lines * len,
     "rename current: every line is in the file (size: %lld)",
     file_size(""));
  remove_logs();
}


/*
  Without logger_report_rotate_errors(), as for the plugins of the logger
  service, logger_write() gives an error while the rotation fails.
*/
static void test_rotate_error_default()
{
  char path[FN_REFLEN], name[FN_REFLEN];
  LOGGER_HANDLE *log;
  int errors= 0, rotate_errors= 0, step= 0;

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  tmp_log_name(name, sizeof(name), ".1");
  (void) my_mkdir(name, 0777, MYF(0));

  log= logger_open(path, 1, 1, 1024);
  ok(log != NULL, "default: logger_open() of %s", path);
  if (!log)
  {
    skip(1, "no logger");
    remove_logs();
    return;
  }
  write_lines(log, 4, &errors, &rotate_errors, &step);
  logger_close(log);
  ok(errors == 3 && rotate_errors == 0,
     "default: logger_write() gives an error when rotation fails (errors: "
     "%d, rotate errors: %d)", errors, rotate_errors);
  remove_logs();
}


#ifndef _WIN32
/*
  Two rotations fail before logger_rotate_error() is called: the first
  because the name of the second rotated file is a directory, the second
  because the directory of the log cannot be written. The step and the
  errno of the first failure are given.
*/
static void test_rotate_error_first()
{
  char dir[FN_REFLEN], path[FN_REFLEN], name[FN_REFLEN];
  const char *tmp= getenv("TMPDIR");
  const int len= (int) sizeof(LINE) - 1;
  LOGGER_HANDLE *log;
  int i, errors= 0, error= 0;
  enum logger_rotate_step step;

  if (geteuid() == 0)
  {
    skip(2, "root can write to a read-only directory");
    return;
  }
  snprintf(dir, sizeof(dir), "%s/file_logger-t.%d.dir",
           tmp && *tmp ? tmp : "/tmp", (int) getpid());
  snprintf(path, sizeof(path), "%s/log", dir);
  snprintf(name, sizeof(name), "%s/log.2", dir);
  (void) my_mkdir(dir, 0777, MYF(0));
  (void) my_mkdir(name, 0777, MYF(0));

  log= logger_open(path, 1, 2, 1024);
  ok(log != NULL, "first error: logger_open() of %s", path);
  if (log)
  {
    logger_report_rotate_errors(log);
    /* The third write renames .1 to .2, which fails with EISDIR */
    for (i= 0; i < 3; i++)
      if (logger_write(log, LINE, len) != len)
        errors++;
    /* The fourth write fails to rename it again, with EACCES */
    rmdir(name);
    (void) chmod(dir, 0500);
    if (logger_write(log, LINE, len) != len)
      errors++;
    (void) chmod(dir, 0700);
    step= logger_rotate_error(log, &error);
    ok(errors == 0 && step == LOGGER_ROTATE_RENAME && error == EISDIR,
       "first error: the step and the errno of the first failure are given "
       "(errors: %d, step: %d, errno: %d)", errors, step, error);
    logger_close(log);
  }
  else
    skip(1, "no logger");
  (void) my_delete(path, MYF(0));
  snprintf(name, sizeof(name), "%s/log.1", dir);
  (void) my_delete(name, MYF(0));
  snprintf(name, sizeof(name), "%s/log.2", dir);
  if (my_delete(name, MYF(0)))
    rmdir(name);
  rmdir(dir);
}
#endif


#ifndef _WIN32
#define RETRY_LINES_MAX 4000
#define RETRY_AFTER 10

/*
  Write numbered lines of line_len bytes while a file size limit of
  fsize bytes makes the writes fail after a part of the data, then remove
  the limit. Every line that logger_write() took is in the file once and
  whole, and the lines logger_write() refused are not in the file. A line
  of 3000 bytes is longer than the buffer of 1024 bytes, and with a limit
  of 19000 bytes the write of the seventh line stops after 1000 bytes.
*/
static void test_write_retry(size_t line_len, int lines, rlim_t fsize)
{
  static int accepted[RETRY_LINES_MAX + RETRY_AFTER];
  static int count[RETRY_LINES_MAX + RETRY_AFTER];
  char path[FN_REFLEN], line[3001], *read_buf;
  int i, errors= 0, bad= 0;
  struct rlimit old_limit, limit;
  LOGGER_HANDLE *log;
  FILE *f;

  DBUG_ASSERT(line_len >= 11 && line_len < sizeof(line) &&
              lines <= RETRY_LINES_MAX);
  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  log= logger_open(path, 0, 0, 1024);
  ok(log != NULL, "write retry %zu: logger_open() of %s", line_len, path);
  if (!log)
  {
    skip(3, "no logger");
    return;
  }

  signal(SIGXFSZ, SIG_IGN);
  getrlimit(RLIMIT_FSIZE, &old_limit);
  limit= old_limit;
  limit.rlim_cur= fsize;
  setrlimit(RLIMIT_FSIZE, &limit);
  for (i= 0; i < lines + RETRY_AFTER; i++)
  {
    if (i == lines)
      setrlimit(RLIMIT_FSIZE, &old_limit);
    snprintf(line, sizeof(line), "line %05d", i);
    memset(line + 10, 'x', line_len - 11);
    line[line_len - 1]= '\n';
    accepted[i]= logger_write(log, line, line_len) == (int) line_len;
    errors+= !accepted[i];
    count[i]= 0;
  }
  ok(logger_close(log) == 0, "write retry %zu: logger_close()", line_len);
  ok(errors > 0, "write retry %zu: logger_write() gives errors at the limit "
     "(errors: %d)", line_len, errors);

  read_buf= (char *) malloc(line_len + 2);
  if (read_buf && (f= fopen(path, "r")))
  {
    while (fgets(read_buf, (int) line_len + 2, f))
    {
      if (sscanf(read_buf, "line %05d", &i) != 1 ||
          strlen(read_buf) != line_len || i < 0 || i >= lines + RETRY_AFTER)
        bad++;
      else
        count[i]++;
    }
    fclose(f);
  }
  else
    bad++;
  free(read_buf);
  for (i= 0; i < lines + RETRY_AFTER; i++)
    if (count[i] != accepted[i])
      bad++;
  ok(bad == 0, "write retry %zu: every line that was taken is in the file "
     "once and whole, and no other (wrong lines: %d)", line_len, bad);
  remove_logs();
}


/*
  A write fails, and the file cannot be opened again: the buffered line
  stays in the buffer while the file is not open. logger_close() writes
  it when the file can be opened, and gives an error when it cannot.
*/
static void test_close_unwritten(my_bool can_open)
{
  char path[FN_REFLEN];
  struct rlimit old_limit, limit;
  LOGGER_HANDLE *log;
  long long size;
  int close_result;

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  log= logger_open(path, 0, 0, 1024);
  ok(log != NULL, "close unwritten %d: logger_open() of %s", can_open, path);
  if (!log)
  {
    skip(3, "no logger");
    return;
  }
  ok(logger_write(log, LINE, sizeof(LINE) - 1) == (int) sizeof(LINE) - 1,
     "close unwritten %d: the line is in the buffer", can_open);

  /* The write of the buffer fails, and a directory is in place of the file */
  signal(SIGXFSZ, SIG_IGN);
  getrlimit(RLIMIT_FSIZE, &old_limit);
  limit= old_limit;
  limit.rlim_cur= 0;
  setrlimit(RLIMIT_FSIZE, &limit);
  my_delete(path, MYF(0));
  (void) my_mkdir(path, 0777, MYF(0));
  ok(logger_reopen(log) != 0, "close unwritten %d: logger_reopen() fails",
     can_open);
  setrlimit(RLIMIT_FSIZE, &old_limit);
  if (can_open)
    rmdir(path);

  close_result= logger_close(log);
  size= file_size("");
  if (can_open)
    ok(close_result == 0 && size == (long long) sizeof(LINE) - 1,
       "close unwritten 1: logger_close() writes the line (result: %d, "
       "file size: %lld)", close_result, size);
  else
    ok(close_result != 0, "close unwritten 0: logger_close() gives an "
       "error (result: %d)", close_result);
  remove_logs();
}
#endif


int main(int argc __attribute__((unused)), char *argv[])
{
  MY_INIT(argv[0]);

  plan(37);
  error_handler_hook= count_error;

  if (access(FULL_DEVICE, W_OK))
    skip(6, "no writable " FULL_DEVICE);
  else
  {
    test_write_error(0);
    test_write_error(1024);
  }
  test_rotate_error();
  test_rotate_rename_current();
  test_rotate_error_default();
#ifdef _WIN32
  skip(2, "no read-only directory");
#else
  test_rotate_error_first();
#endif
#ifdef _WIN32
  skip(16, "no file size limit");
#else
  test_write_retry(11, 4000, 20000);
  test_write_retry(3000, 40, 19000);
  test_close_unwritten(TRUE);
  test_close_unwritten(FALSE);
#endif

  my_end(0);
  return exit_status();
}
