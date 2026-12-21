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
#include <sys/ioctl.h>
#include <fcntl.h>
#endif

#define FULL_DEVICE "/dev/full"
#define WRITES 64
#define LINE "0123456789\n"

static uint hook_calls= 0;

/*
  The error_handler_hook of the test: count the calls in hook_calls.

  @param error  Not used
  @param str    Not used
  @param flags  Not used
*/
static void count_error(uint error __attribute__((unused)),
                        const char *str __attribute__((unused)),
                        myf flags __attribute__((unused)))
{
  hook_calls++;
}


/*
  Write to a device where every write fails with ENOSPC. logger_write()
  gives an error, and error_handler_hook is not called.

  @param buffer_size  The buffer size for logger_open() in bytes, 0 for
                      no buffer
*/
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
  Make the name of a log file in the temporary directory: TMPDIR, else
  the temporary directory of Windows, else /tmp. The name has the process
  id in it.

  @param buf     The buffer that the function sets to the name
  @param size    The size of buf in bytes
  @param suffix  The text after ".log", for example "" or ".1"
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


/*
  Remove the log files of the tests: the names that tmp_log_name() makes
  with the suffixes "", ".1", ".2", ".target", ".target.1" and
  ".target.2". A name that is a directory is removed with rmdir().
*/
static void remove_logs()
{
  char name[FN_REFLEN];
  static const char *const suffix[]= { "", ".1", ".2", ".target",
                                       ".target.1", ".target.2",
                                       ".stderr" };
  uint i;
  for (i= 0; i < array_elements(suffix); i++)
  {
    tmp_log_name(name, sizeof(name), suffix[i]);
    if (my_delete(name, MYF(0)))
      rmdir(name);
  }
}


/*
  Write the lines and count the failed writes and the rotation errors.
  logger_rotate_error() is called after each write.

  @param log            The log handle
  @param lines          The number of lines to write
  @param errors         The function adds 1 for each failed write
  @param rotate_errors  The function adds 1 for each rotation error
  @param step           The function sets it to the step of the last
                        rotation error
*/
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


/*
  Give the size of a log file.

  @param suffix  The suffix of the name, see tmp_log_name()

  @return the size in bytes, or -1 when the file does not exist or is not
  a regular file
*/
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
  A buffer size that cannot be allocated with the header of the buffer
  is an error, at the open and at a resize.
*/
static void test_huge_buffer()
{
  char path[FN_REFLEN];
  const int len= (int) sizeof(LINE) - 1;
  LOGGER_HANDLE *log;
  int resize_result= 0, write_result= 0;

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  log= logger_open(path, 0, 0, SIZE_T_MAX);
  ok(log == NULL, "huge buffer: logger_open() fails");
  if (log)
    (void) logger_close(log);
  log= logger_open(path, 0, 0, 1024);
  if (log)
  {
    resize_result= logger_resize_buffer(log, SIZE_T_MAX);
    write_result= logger_write(log, LINE, len);
    (void) logger_close(log);
  }
  ok(log != NULL && resize_result != 0 && write_result == len &&
     file_size("") == len,
     "huge buffer: logger_resize_buffer() fails, and the log is written "
     "(resize: %d, write: %d, size: %lld)", resize_result, write_result,
     file_size(""));
  remove_logs();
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
  errno of the first failure are given. Skipped for root, who can write
  to a read-only directory.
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


/*
  Check whether a log file exists. A symbolic link is not followed.

  @param suffix  The suffix of the name, see tmp_log_name()

  @retval 1  A file of that name exists, also when it is not a regular
             file
  @retval 0  No file of that name exists
*/
static int log_exists(const char *suffix)
{
  char name[FN_REFLEN];
  tmp_log_name(name, sizeof(name), suffix);
#ifdef _WIN32
  return GetFileAttributesA(name) != INVALID_FILE_ATTRIBUTES;
#else
  {
    struct stat st;
    return !lstat(name, &st);
  }
#endif
}


#if defined(_WIN32) && !defined(SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif

/*
  Make a symbolic link. On Windows it needs a privilege, or the developer
  mode.

  @param target  The name that the link points to
  @param link    The name of the link

  @retval 0      Success
  @retval other  The link was not made
*/
static int make_symlink(const char *target, const char *link)
{
#ifdef _WIN32
  return !CreateSymbolicLinkA(link, target,
                              SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE);
#else
  return symlink(target, link);
#endif
}


/*
  The log is a symbolic link. The rotation renames the file that the link
  points to, and the link then points to the new file.
*/
static void test_rotate_symlink()
{
  char path[FN_REFLEN], target[FN_REFLEN];
  LOGGER_HANDLE *log;
  int errors= 0, rotate_errors= 0, step= 0;
  int is_link;

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  tmp_log_name(target, sizeof(target), ".target");
  if (make_symlink(target, path))
  {
    skip(2, "no symbolic link");
    return;
  }

  log= logger_open(path, 1, 2, 1024);
  ok(log != NULL, "symlink: logger_open() of %s", path);
  if (!log)
  {
    skip(1, "no logger");
    remove_logs();
    return;
  }
  logger_report_rotate_errors(log);
  write_lines(log, 6, &errors, &rotate_errors, &step);
  logger_close(log);
  is_link= my_is_symlink(path);
  ok(errors == 0 && rotate_errors == 0 && is_link && file_size("") > 0 &&
     file_size(".target.1") > 0 && file_size(".target.2") > 0 &&
     !log_exists(".1") && !log_exists(".2"),
     "symlink: the link stays, and the rotated files are beside the file "
     "it points to (errors: %d, rotate errors: %d, link: %d, .target.1: "
     "%lld, .1: %d)", errors, rotate_errors, is_link,
     file_size(".target.1"), log_exists(".1"));
  remove_logs();
}


/*
  The name of the log has the largest length that logger_open() takes: the
  name, a dot and the digits of the rotation number fill FN_REFLEN bytes,
  without the terminating NUL. The rotation must work. The name is in
  directories of at most 100 bytes each, under the resolved temporary
  directory, so that the name has no symbolic link.

  @param rotations  The number of rotations, which sets the number of
                    digits of the rotation suffix
*/
static void test_rotate_long_path(unsigned int rotations)
{
  char dir[FN_REFLEN], path[FN_REFLEN], name[FN_REFLEN + 4];
  const unsigned int digits= rotations < 10 ? 1 : rotations < 100 ? 2 : 3;
  const size_t len= FN_REFLEN - 1 - digits;
  size_t dirs[FN_REFLEN / 2], n_dirs= 0, path_len, i;
  LOGGER_HANDLE *log= NULL;
  int errors= 0, rotate_errors= 0, step= 0, rotated;

  tmp_log_name(path, sizeof(path), "");
  *strrchr(path, '/')= 0;
  if (my_realpath(dir, path, MYF(0)))
  {
    skip(2, "long path: the temporary directory %s cannot be resolved "
         "(errno: %d)", path, my_errno);
    return;
  }
  path_len= (size_t) snprintf(path, sizeof(path), "%s/file_logger-t.%d.d",
                              dir, (int) getpid());
  if (path_len + 8 > len)
  {
    skip(2, "long path: the temporary directory name %s is too long", dir);
    return;
  }
  /* Directories of at most 100 bytes, then a file name of at least 2 */
  for (;;)
  {
    size_t seg;
    if (my_mkdir(path, 0777, MYF(0)))
    {
      skip(2, "long path: mkdir of %s failed (errno: %d)", path, errno);
      break;
    }
    dirs[n_dirs++]= path_len;
    if (len - path_len - 1 <= 101)
    {
      path[path_len]= '/';
      memset(path + path_len + 1, 'e', len - path_len - 1);
      path[len]= 0;
      path_len= len;
      break;
    }
    seg= MY_MIN(100, len - path_len - 1 - 3);
    path[path_len]= '/';
    memset(path + path_len + 1, 'd', seg);
    path_len+= 1 + seg;
    path[path_len]= 0;
  }

  if (path_len == len)
  {
    log= logger_open(path, 1, rotations, 1024);
    ok(log != NULL, "long path: logger_open() of a name of %zu bytes with "
       "%u rotations", len, rotations);
    if (!log)
      skip(1, "no logger");
  }
  if (path_len == len && log)
  {
    logger_report_rotate_errors(log);
    write_lines(log, 4, &errors, &rotate_errors, &step);
    logger_close(log);
    snprintf(name, sizeof(name), "%s.%0*u", path, (int) digits, 1);
    rotated= !access(name, F_OK);
    ok(errors == 0 && rotate_errors == 0 && rotated,
       "long path: the log is rotated (errors: %d, rotate errors: %d, "
       "step: %d, rotated file: %d)", errors, rotate_errors, step, rotated);
  }

  if (path_len == len)
  {
    for (i= 0; i <= rotations; i++)
    {
      if (i)
        snprintf(name, sizeof(name), "%s.%0*u", path, (int) digits,
                 (unsigned int) i);
      else
        strcpy(name, path);
      (void) my_delete(name, MYF(0));
    }
  }
  while (n_dirs)
  {
    path[dirs[--n_dirs]]= 0;
    if (rmdir(path))
      diag("long path: rmdir of %s failed (errno: %d)", path, errno);
  }
}


/*
  The log file, or the file a symbolic link points to, is removed while
  it is open. The rotation cannot rename it, and it opens the log by name
  again, which creates the file, so the next lines are in it. The link
  stays.

  @param link  TRUE: the log is a symbolic link, and the file that it
               points to is removed. FALSE: the log file is removed.
*/
static void test_rotate_deleted(my_bool link)
{
  char path[FN_REFLEN], target[FN_REFLEN];
  const int len= (int) sizeof(LINE) - 1;
  LOGGER_HANDLE *log;
  int errors= 0, rotate_errors= 0, step= 0, is_link;
  const char *what= link ? "deleted link target" : "deleted file";

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  tmp_log_name(target, sizeof(target), ".target");
  if (link && make_symlink(target, path))
  {
    skip(2, "no symbolic link");
    return;
  }

  log= logger_open(path, 1, 2, 1024);
  ok(log != NULL, "%s: logger_open() of %s", what, path);
  if (!log)
  {
    skip(1, "no logger");
    remove_logs();
    return;
  }
  logger_report_rotate_errors(log);
  if (logger_write(log, LINE, len) != len)
    errors++;
  (void) my_delete(link ? target : path, MYF(0));
  write_lines(log, 4, &errors, &rotate_errors, &step);
  logger_close(log);
  is_link= my_is_symlink(path);
  ok(errors == 0 && file_size("") > 0 && is_link == link,
     "%s: the rotation creates the file again (errors: %d, size: %lld, "
     "link: %d)", what, errors, file_size(""), is_link);
  remove_logs();
}


#ifndef _WIN32
/*
  The log is a named pipe. It is not rotated: the data goes on to the
  pipe, and the pipe is not renamed.
*/
static void test_rotate_fifo()
{
  char path[FN_REFLEN], buf[1024];
  const int lines= 6, len= (int) sizeof(LINE) - 1;
  struct stat st;
  LOGGER_HANDLE *log;
  int errors= 0, rotate_errors= 0, step= 0;
  int is_fifo, reader;
  ssize_t n, total= 0;

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  if (mkfifo(path, 0600) ||
      (reader= open(path, O_RDONLY | O_NONBLOCK)) < 0)
  {
    skip(2, "no named pipe");
    remove_logs();
    return;
  }

  log= logger_open(path, 1, 2, 1024);
  ok(log != NULL, "fifo: logger_open() of %s", path);
  if (!log)
  {
    skip(1, "no logger");
    close(reader);
    remove_logs();
    return;
  }
  logger_report_rotate_errors(log);
  write_lines(log, lines, &errors, &rotate_errors, &step);
  if (logger_rotate(log))
    errors++;
  logger_close(log);
  while ((n= read(reader, buf, sizeof(buf))) > 0)
    total+= n;
  close(reader);
  is_fifo= !lstat(path, &st) && S_ISFIFO(st.st_mode);
  ok(errors == 0 && rotate_errors == 0 && is_fifo && !log_exists(".1") &&
     total == (ssize_t) lines * len,
     "fifo: the pipe is not rotated, and has every line (errors: %d, "
     "rotate errors: %d, fifo: %d, .1: %d, bytes: %zd)", errors,
     rotate_errors, is_fifo, log_exists(".1"), total);
  remove_logs();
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
  After the limit is removed, RETRY_AFTER more lines are written.

  @param line_len  The length of a line in bytes, line end included. At
                   least 11 and at most 3000.
  @param lines     The number of lines written with the limit. At most
                   RETRY_LINES_MAX.
  @param fsize     The file size limit (RLIMIT_FSIZE) in bytes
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

  @param can_open  TRUE: the directory in place of the file is removed
                   before logger_close(). FALSE: it stays.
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


#ifndef DBUG_OFF
#define CRASH_LINES 20

extern void (*logger_crash_write_hook)(LOGGER_HANDLE *log);
static int grow_result;

/*
  Grow the buffer to 65536 bytes while its data cannot be written, as
  another thread. The logger_crash_write_hook of test_crash_write_grow().
  It sets grow_result to the result of logger_resize_buffer().

  @param log  The log handle
*/
static void grow_buffer(LOGGER_HANDLE *log)
{
  DBUG_PUSH("d,simulate_file_write_error");
  grow_result= logger_resize_buffer(log, 65536);
  DBUG_POP();
}


/*
  The buffer grows in another thread while logger_write_buffer_on_crash()
  writes it. The crash write must write the data, and not memory that the
  growth released.
*/
static void test_crash_write_grow()
{
  char path[FN_REFLEN], data[CRASH_LINES * (sizeof(LINE) - 1) + 1];
  LOGGER_HANDLE *log;
  FILE *f;
  size_t n= 0;
  int i, matches= 1;

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  log= logger_open(path, 0, 0, 1024);
  ok(log != NULL, "crash write grow: logger_open() of %s", path);
  if (!log)
  {
    skip(2, "no logger");
    return;
  }
  for (i= 0; i < CRASH_LINES; i++)
    (void) logger_write(log, LINE, sizeof(LINE) - 1);
  grow_result= -1;
  logger_crash_write_hook= grow_buffer;
  logger_write_buffer_on_crash(log);
  logger_crash_write_hook= NULL;
  ok(grow_result == 0, "crash write grow: the buffer grew");

  if ((f= fopen(path, "r")))
  {
    n= fread(data, 1, sizeof(data), f);
    fclose(f);
  }
  for (i= 0; i < CRASH_LINES && matches; i++)
    matches= !memcmp(data + i * (sizeof(LINE) - 1), LINE, sizeof(LINE) - 1);
  ok(n == CRASH_LINES * (sizeof(LINE) - 1) && matches,
     "crash write grow: the file has the %d lines (%zu bytes, %s)",
     CRASH_LINES, n, matches ? "as written" : "other data");
  (void) logger_close(log);
  remove_logs();
}


/*
  The log file cannot be opened after an error, so the buffered line goes
  to stderr at a crash.
*/
static void test_crash_write_stderr()
{
  char path[FN_REFLEN], name[FN_REFLEN], data[sizeof(LINE)];
  LOGGER_HANDLE *log;
  FILE *f;
  size_t n= 0;
  int saved_fd, reopen_result;

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  tmp_log_name(name, sizeof(name), ".stderr");
  log= logger_open(path, 0, 0, 1024);
  ok(log != NULL, "crash write stderr: logger_open() of %s", path);
  if (!log)
  {
    skip(2, "no logger");
    return;
  }
  (void) logger_write(log, LINE, sizeof(LINE) - 1);
  /* The line stays in the buffer, and the file is not open after it */
  DBUG_PUSH("d,simulate_file_write_error,logger_open_file_fail");
  reopen_result= logger_reopen(log);
  DBUG_POP();
  ok(reopen_result != 0, "crash write stderr: logger_reopen() fails");

  fflush(stderr);
  saved_fd= dup(2);
  if (saved_fd >= 0 && (f= fopen(name, "w")))
  {
    if (dup2(fileno(f), 2) >= 0)
    {
      logger_write_buffer_on_crash(log);
      (void) dup2(saved_fd, 2);
    }
    fclose(f);
  }
  if (saved_fd >= 0)
    close(saved_fd);
  if ((f= fopen(name, "r")))
  {
    n= fread(data, 1, sizeof(data), f);
    fclose(f);
  }
  ok(n == sizeof(LINE) - 1 && !memcmp(data, LINE, n),
     "crash write stderr: stderr has the line (%zu bytes)", n);
  (void) logger_close(log);
  remove_logs();
}


#ifdef F_GETPIPE_SZ
#define PIPE_DATA (256 * 1024)
static int pipe_fds[2], pipe_log_fd;
static pthread_t pipe_writer;
static size_t pipe_read;

/*
  The SIGUSR2 handler of test_crash_write_partial(). It does nothing: the
  signal only ends the write() that waits.

  @param sig  Not used
*/
static void pipe_interrupt(int sig __attribute__((unused)))
{
}


/*
  Find the descriptor of the open file with the given name. Descriptors
  3 to 1023 are checked.

  @param path  The name of the file

  @return the descriptor, or -1 when the file is not open or does not
  exist
*/
static int open_fd(const char *path)
{
  struct stat st, fst;
  int fd;
  if (stat(path, &st))
    return -1;
  for (fd= 3; fd < 1024; fd++)
    if (!fstat(fd, &fst) && fst.st_dev == st.st_dev && fst.st_ino == st.st_ino)
      return fd;
  return -1;
}


/*
  When the pipe is full, the crash write waits in write(). A signal then
  ends the write() after a part of the data. Read the pipe to its end.

  The function waits until the pipe is full, sends SIGUSR2 to
  pipe_writer, and adds the bytes that it reads to pipe_read.

  @param arg  Not used

  @return NULL
*/
static void *pipe_reader(void *arg __attribute__((unused)))
{
  static char buf[65536];
  int size= fcntl(pipe_fds[0], F_GETPIPE_SZ), queued= 0;
  ssize_t n;
  while (!ioctl(pipe_fds[0], FIONREAD, &queued) && queued < size)
    my_sleep(1000);
  pthread_kill(pipe_writer, SIGUSR2);
  while ((n= read(pipe_fds[0], buf, sizeof(buf))) > 0)
    pipe_read+= (size_t) n;
  return NULL;
}


/*
  As the crash write takes the descriptor of the log, make it the pipe.
  The logger_crash_write_hook of test_crash_write_partial().

  @param log  Not used
*/
static void use_pipe(LOGGER_HANDLE *log __attribute__((unused)))
{
  (void) dup2(pipe_fds[1], pipe_log_fd);
}


/*
  A signal ends the write() of logger_write_buffer_on_crash() after a part
  of the data. The rest is written too.
*/
static void test_crash_write_partial()
{
  char path[FN_REFLEN];
  LOGGER_HANDLE *log;
  struct sigaction sa, old_sa;
  pthread_t reader;
  int i, saved_fd= -1;

  remove_logs();
  tmp_log_name(path, sizeof(path), "");
  log= logger_open(path, 0, 0, 2 * PIPE_DATA);
  pipe_log_fd= open_fd(path);
  ok(log != NULL && pipe_log_fd >= 0 && !pipe(pipe_fds),
     "crash write partial: logger_open() of %s", path);
  if (!log || pipe_log_fd < 0)
  {
    skip(1, "no logger");
    if (log)
      (void) logger_close(log);
    remove_logs();
    return;
  }
  for (i= 0; i < PIPE_DATA / (int) (sizeof(LINE) - 1); i++)
    (void) logger_write(log, LINE, sizeof(LINE) - 1);

  memset(&sa, 0, sizeof(sa));
  sa.sa_handler= pipe_interrupt;  /* no SA_RESTART */
  sigaction(SIGUSR2, &sa, &old_sa);
  saved_fd= dup(pipe_log_fd);
  pipe_writer= pthread_self();
  pipe_read= 0;
  pthread_create(&reader, NULL, pipe_reader, NULL);
  logger_crash_write_hook= use_pipe;
  logger_write_buffer_on_crash(log);
  logger_crash_write_hook= NULL;
  (void) dup2(saved_fd, pipe_log_fd);
  close(saved_fd);
  close(pipe_fds[1]);
  pthread_join(reader, NULL);
  close(pipe_fds[0]);
  sigaction(SIGUSR2, &old_sa, NULL);

  ok(pipe_read == (size_t) i * (sizeof(LINE) - 1),
     "crash write partial: every byte is written (%zu of %zu)",
     pipe_read, (size_t) i * (sizeof(LINE) - 1));
  (void) logger_close(log);
  remove_logs();
}
#endif
#endif


/*
  Run the tests. A test that the platform or the build does not support
  is skipped.

  @param argc  Not used
  @param argv  The arguments. argv[0] goes to MY_INIT().

  @return the exit status of the tests: 0 when all planned tests ran and
  passed
*/
int main(int argc __attribute__((unused)), char *argv[])
{
  MY_INIT(argv[0]);

  plan(59);
  error_handler_hook= count_error;

  if (access(FULL_DEVICE, W_OK))
    skip(6, "no writable " FULL_DEVICE);
  else
  {
    test_write_error(0);
    test_write_error(1024);
  }
  test_huge_buffer();
  test_rotate_error();
  test_rotate_rename_current();
  test_rotate_error_default();
#ifdef _WIN32
  skip(2, "no read-only directory");
#else
  test_rotate_error_first();
#endif
  test_rotate_symlink();
  test_rotate_long_path(3);
  test_rotate_long_path(999);
  test_rotate_deleted(FALSE);
  test_rotate_deleted(TRUE);
#ifdef _WIN32
  skip(2, "no named pipe");
#else
  test_rotate_fifo();
#endif
#ifdef _WIN32
  skip(16, "no file size limit");
#else
  test_write_retry(11, 4000, 20000);
  test_write_retry(3000, 40, 19000);
  test_close_unwritten(TRUE);
  test_close_unwritten(FALSE);
#endif
#ifdef DBUG_OFF
  skip(6, "no debug build");
#else
  test_crash_write_grow();
  test_crash_write_stderr();
#endif
#if defined(DBUG_OFF) || !defined(F_GETPIPE_SZ)
  skip(2, "no debug build, or no pipe size");
#else
  test_crash_write_partial();
#endif

  my_end(0);
  return exit_status();
}
