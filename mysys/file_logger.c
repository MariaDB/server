/* Copyright (C) 2012 Monty Program Ab

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1335 USA */


#ifndef FLOGGER_SKIP_INCLUDES
#include "my_global.h"
#include <my_sys.h>
#include <m_string.h>
#include <mysql/service_logger.h>
#include <my_pthread.h>
#ifdef _WIN32
#include "mysys_priv.h"
#endif
#endif /*FLOGGER_SKIP_INCLUDES*/

#ifdef HAVE_PSI_INTERFACE
/* These belong to the service initialization */
static PSI_mutex_key key_LOCK_logger_service;
static PSI_mutex_info mutex_list[]=
{{ &key_LOCK_logger_service, "logger_service_file_st::lock", PSI_FLAG_GLOBAL}};
#endif

typedef struct logger_handle_st {
  /* -1 when the file is not open */
  File file;
  /*
    The data that is not yet written to the file. NULL when buffer_size is
    0. Data that a write could not write stays here and is written at the
    next flush, also to a file opened again after rotation or
    logger_reopen().
  */
  uchar *buffer;
  /* Bytes of data in buffer. More than buffer_size after a large write */
  size_t buffer_used;
  /*
    Bytes allocated for buffer. More than buffer_size while it holds the
    rest of a write larger than buffer_size.
  */
  size_t buffer_alloc;
  char path[FN_REFLEN];
  unsigned long long size_limit;
  unsigned int rotations;
  size_t path_len, buffer_size;
  mysql_mutex_t lock;
  my_off_t filesize;
  /* Streams that are reopened on the new log file after a rotation */
  FILE *out_stream, *err_stream;
  /*
    Set by logger_report_rotate_errors(): a failed rotation does not fail
    the write, and logger_rotate_error() gives the error
  */
  my_bool report_rotate_errors;
  /*
    The step that failed first since the last rotation that worked, and
    its errno. LOGGER_ROTATE_NONE when the last rotation worked.
  */
  enum logger_rotate_step rotate_error_step;
  int rotate_error;
  /* The failure is not yet returned by logger_rotate_error() */
  my_bool rotate_error_new;
  /* After a failed rotation, the file size at which rotation is tried again */
  my_off_t rotate_retry_size;
} LSFS;


#define LOG_FLAGS (O_APPEND | O_CREAT | O_WRONLY)

static unsigned int n_dig(unsigned int i)
{
  return (i == 0) ? 0 : ((i < 10) ? 1 : ((i < 100) ? 2 : 3));
}


/* Copy the name of the log file, without a rotation suffix, to buf */
static char *log_base_name(LOGGER_HANDLE *log, char *buf)
{
  memcpy(buf, log->path, log->path_len);
  buf[log->path_len]= 0;
  return buf;
}


/*
  Open the log file.

  @return 0 on success, -1 on error. On error the file is not open.
*/
static int open_file(LOGGER_HANDLE *log)
{
  char name[FN_REFLEN];

  if ((log->file= my_open(log_base_name(log, name), LOG_FLAGS, MYF(0))) < 0)
    return -1;
  log->filesize= my_seek(log->file, 0L, MY_SEEK_END, MYF(0));
  if (log->filesize == MY_FILEPOS_ERROR)
    log->filesize= 0;
  /* The data in the buffer is counted in the size of the file */
  log->filesize+= log->buffer_used;
  return 0;
}


/*
  Write data to the file, as much as possible. Not my_write(): it does
  not return the number of bytes written when a write fails after a part
  of the data.

  @return 0 on success, -1 on error with my_errno set. *written is the
  number of bytes written, also on error.
*/
static int write_data(File file, const uchar *data, size_t size,
                      size_t *written)
{
  *written= 0;
  /* Same keyword and errno as the simulated error in my_write() */
  DBUG_EXECUTE_IF("simulate_file_write_error",
                  { my_errno= errno= ENOSPC; return -1; });
  while (*written < size)
  {
#ifdef _WIN32
    size_t n= my_win_write(file, data + *written, size - *written);
    if (n == (size_t) -1)
    {
      my_errno= errno;
      return -1;
    }
#else
    ssize_t n= write(file, data + *written, size - *written);
    if (n < 0)
    {
      if (errno == EINTR)
        continue;
      my_errno= errno;
      return -1;
    }
#endif
    if (n == 0)
    {
      /* A write of a regular file does not give 0. Treat it as a full disk */
      my_errno= ENOSPC;
      return -1;
    }
    *written+= (size_t) n;
  }
  return 0;
}


/*
  Allocate size bytes for the buffer and keep its data, which must fit.
  Size 0 frees the buffer.

  @return 0 on success, -1 when the allocation fails. The buffer is not
  changed on error.
*/
static int alloc_buffer(LOGGER_HANDLE *log, size_t size)
{
  uchar *buf;

  DBUG_ASSERT(size >= log->buffer_used);
  if (size == log->buffer_alloc)
    return 0;
  if (!size)
  {
    my_free(log->buffer);
    log->buffer= NULL;
    log->buffer_alloc= 0;
    return 0;
  }
  /* my_realloc() of NULL allocates */
  if (!(buf= (uchar *) my_realloc(PSI_INSTRUMENT_ME, log->buffer, size,
                                  MYF(MY_ALLOW_ZERO_PTR))))
    return -1;
  log->buffer= buf;
  log->buffer_alloc= size;
  return 0;
}


/*
  Write the data in the buffer to the file. The data that was written is
  removed from the buffer, also when the write fails after a part of it,
  so no data is written twice. A buffer that grew for a large write gets
  buffer_size bytes again when it is empty.

  @return 0 on success, -1 on error with my_errno set
*/
static int flush_buffer(LOGGER_HANDLE *log)
{
  size_t written;
  int result;

  if (!log->buffer_used)
    return 0;
  if (log->file < 0)
  {
    my_errno= EBADF;
    return -1;
  }
  result= write_data(log->file, log->buffer, log->buffer_used, &written);
  if (written)
  {
    memmove(log->buffer, log->buffer + written, log->buffer_used - written);
    log->buffer_used-= written;
  }
  /* A failed allocation keeps the larger buffer, which is not an error */
  if (!log->buffer_used && log->buffer_alloc > log->buffer_size)
    (void) alloc_buffer(log, log->buffer_size);
  return result;
}


/*
  Write the buffer to the log file and close the file.

  @return 0 on success, -1 on error. The file is closed also on error. The
  data that could not be written stays in the buffer.
*/
static int close_file(LOGGER_HANDLE *log)
{
  int result= 0;

  if (log->file < 0)
    return 0;
  if (flush_buffer(log))
    result= -1;
  if (my_close(log->file, MYF(0)))
    result= -1;
  log->file= -1;
  return result;
}


/*
  When the file is not open, write the data in the buffer to the
  registered stderr stream, which can still be on the file where it
  belongs. The data that was written is removed from the buffer.

  @return 0 when the buffer is empty after it, -1 else
*/
static int write_buffer_to_err_stream(LOGGER_HANDLE *log)
{
  size_t written;
  if (!log->buffer_used)
    return 0;
  if (log->file >= 0 || !log->err_stream || fflush(log->err_stream))
    return -1;
  (void) write_data(my_fileno(log->err_stream), log->buffer,
                    log->buffer_used, &written);
  if (written)
  {
    memmove(log->buffer, log->buffer + written, log->buffer_used - written);
    log->buffer_used-= written;
  }
  return log->buffer_used ? -1 : 0;
}


/* Forget a failed rotation: the next one is tried, and reported if it fails */
static void clear_rotate_error(LOGGER_HANDLE *log)
{
  log->rotate_error= 0;
  log->rotate_error_step= LOGGER_ROTATE_NONE;
  log->rotate_error_new= FALSE;
  log->rotate_retry_size= 0;
}


/*
  Point the registered streams at the log file.

  @return 0 on success, -1 with my_errno set when a stream could not be
  pointed at the file. freopen() closes a stream that it could not open.
*/
static int reopen_std_streams(LOGGER_HANDLE *log)
{
#ifdef _WIN32
  static const char mode[]= "at";
#else
  static const char mode[]= "a";
#endif
  char name[FN_REFLEN];
  int error= 0;

  /* The errno of a failed freopen(). The streams stay on the old file */
  DBUG_EXECUTE_IF("logger_reopen_streams_fail",
                  { my_errno= errno= EMFILE; return -1; });
  if (log->out_stream &&
      !my_freopen(log_base_name(log, name), mode, log->out_stream))
    error= errno;
  if (log->err_stream)
  {
    if (my_freopen(log_base_name(log, name), mode, log->err_stream))
      setbuf(log->err_stream, NULL);
    else
      error= errno;
  }
  if (!error)
    return 0;
  my_errno= error;
  return -1;
}


LOGGER_HANDLE *logger_open(const char *path,
                           unsigned long long size_limit,
                           unsigned int rotations, size_t buffer_size)
{
  LOGGER_HANDLE new_log, *l_perm;
  /*
    I don't think we ever need more rotations,
    but if it's so, the rotation procedure should be adapted to it.
  */
  if (rotations > 999)
    return 0;

  if (buffer_size > 0 && buffer_size < 1024)
    buffer_size= 1024;

  if (rotations > 0 && size_limit < buffer_size)
    buffer_size= size_limit;

  new_log.rotations= rotations;
  new_log.size_limit= size_limit;
  new_log.path_len= strlen(fn_format(new_log.path, path,
        mysql_data_home, "", MY_UNPACK_FILENAME));

  if (new_log.path_len+n_dig(rotations)+1 > FN_REFLEN)
  {
    errno= ENAMETOOLONG;
    /* File path too long */
    return 0;
  }
  new_log.buffer_size= buffer_size;
  new_log.buffer= NULL;
  new_log.buffer_used= 0;
  new_log.buffer_alloc= 0;
  new_log.out_stream= new_log.err_stream= NULL;
  new_log.report_rotate_errors= FALSE;
  clear_rotate_error(&new_log);

  if (!(l_perm= (LOGGER_HANDLE *) my_malloc(PSI_INSTRUMENT_ME,
                                            sizeof(LOGGER_HANDLE), MYF(0))))
    return 0; /* End of memory */
  *l_perm= new_log;

  if (alloc_buffer(l_perm, buffer_size) || open_file(l_perm))
  {
    int error= my_errno;
    my_free(l_perm->buffer);
    my_free(l_perm);
    /* Check errno for the cause */
    errno= error;
    return 0;
  }

  mysql_mutex_init(key_LOCK_logger_service, &l_perm->lock,
                    MY_MUTEX_INIT_FAST);
  return l_perm;
}

int logger_close(LOGGER_HANDLE *log)
{
  int result= 0;
  mysql_mutex_destroy(&log->lock);
  /* The file is not open after an error: open it to write the buffer */
  if (log->file < 0 && log->buffer_used && open_file(log))
    result= -1;
  if (close_file(log))
    result= -1;
  if (result)
  {
    int error= my_errno;
    /* The data that could not be written goes to stderr */
    (void) write_buffer_to_err_stream(log);
    errno= error;
  }
  my_free(log->buffer);
  my_free(log);
  return result;
}


static char *logname(LOGGER_HANDLE *log, char *buf, size_t buf_size,
                     unsigned int n_log)
{
  snprintf(buf + log->path_len, buf_size - log->path_len,
           ".%0*u", n_dig(log->rotations), n_log);
  return buf;
}


/*
  Record a failed step of a rotation, with the error in my_errno, for
  logger_rotate_error()
*/
static void set_rotate_error(LOGGER_HANDLE *log, enum logger_rotate_step step)
{
  if (!log->report_rotate_errors)
    return;
  /* Report the first failure, and not again until a rotation works */
  if (log->rotate_error_step == LOGGER_ROTATE_NONE)
  {
    log->rotate_error_new= TRUE;
    log->rotate_error_step= step;
    log->rotate_error= my_errno;
  }
  /*
    Try again when the file has grown by another buffer_size bytes, to
    not try the rotation at every write while it keeps failing. With
    buffer_size 0 it is tried at every write.
  */
  log->rotate_retry_size= log->filesize +
    MY_MIN(log->buffer_size, ~(my_off_t) 0 - log->filesize);
}


static int do_rotate(LOGGER_HANDLE *log)
{
  char namebuf[FN_REFLEN];
  int result;
  enum logger_rotate_step step= LOGGER_ROTATE_RENAME;
  unsigned int i;
  char *buf_old, *buf_new, *tmp;

  if (log->rotations == 0)
    return 0;

  memcpy(namebuf, log->path, log->path_len);

  buf_new= logname(log, namebuf, sizeof(namebuf), log->rotations);
  buf_old= log->path;
  for (i=log->rotations-1; i>0; i--)
  {
    logname(log, buf_old, FN_REFLEN, i);
    if (!access(buf_old, F_OK) &&
        (result= my_rename(buf_old, buf_new, MYF(0))))
      goto exit;
    tmp= buf_old;
    buf_old= buf_new;
    buf_new= tmp;
  }

  if ((result= close_file(log)))
    step= LOGGER_ROTATE_WRITE;
  else
  {
    namebuf[log->path_len]= 0;
    result= my_rename(namebuf, logname(log, log->path, FN_REFLEN, 1),
                      MYF(0));
  }

  /* Open the log file also when the rename failed, to go on writing */
  if (open_file(log))
  {
    if (!result)
      step= LOGGER_ROTATE_OPEN;
    result= -1;
  }
  else if (!result && reopen_std_streams(log))
  {
    step= LOGGER_ROTATE_STREAMS;
    result= -1;
  }
exit:
  errno= my_errno;
  if (!result)
    clear_rotate_error(log);
  else
    set_rotate_error(log, step);
  return result;
}


/*
   Return 1 if we should rotate the log
*/

static my_bool logger_time_to_rotate(LOGGER_HANDLE *log)
{
  return log->rotations > 0 && log->filesize >= log->size_limit &&
         log->filesize >= log->rotate_retry_size;
}


int logger_vprintf(LOGGER_HANDLE *log, const char* fmt, va_list ap)
{
  char cvtbuf[1024];
  size_t n_bytes;

  n_bytes= my_vsnprintf(cvtbuf, sizeof(cvtbuf), fmt, ap);
  if (n_bytes >= sizeof(cvtbuf))
    n_bytes= sizeof(cvtbuf) - 1;

  return logger_write(log, (uchar *) cvtbuf, n_bytes);
}


int logger_write(LOGGER_HANDLE *log, const void *buffer, size_t size)
{
  int result;

  mysql_mutex_lock(&log->lock);
  /* Open the file again after an earlier error */
  if (log->file < 0)
  {
    if (open_file(log))
      goto err;
    /* After a failed open at rotation, the streams are on the old file */
    if (reopen_std_streams(log))
      set_rotate_error(log, LOGGER_ROTATE_STREAMS);
  }

  /*
    With report_rotate_errors, the data is written to the current file
    when the rotation fails, and logger_rotate_error() gives the error.
  */
  if (logger_time_to_rotate(log) && do_rotate(log) &&
      !log->report_rotate_errors)
    goto err; /* Log rotation needed but failed */

  if (log->file < 0)
    goto err;

  if (log->buffer_size)
  {
    /*
      The data goes into the buffer whole, or not at all, so a failed write
      leaves no part of it in the file. Data larger than buffer_size goes
      into the empty buffer, which grows for it, and is written at once.
      The data that could not be written stays in the buffer.
    */
    if (log->buffer_used + size > log->buffer_size &&
        flush_buffer(log) && log->buffer_used + size > log->buffer_size)
      goto err;
    if (size > log->buffer_alloc - log->buffer_used &&
        alloc_buffer(log, size))
      goto err;
    memcpy(log->buffer + log->buffer_used, buffer, size);
    log->buffer_used+= size;
    if (log->buffer_used > log->buffer_size)
      (void) flush_buffer(log);
    result= (int) size;
  }
  else
  {
    result= (int) my_write(log->file, (uchar *) buffer, size, MYF(0));
  }

  if (result > 0)
    log->filesize+= result;

  mysql_mutex_unlock(&log->lock);
  return result;

err:
  errno= my_errno;
  mysql_mutex_unlock(&log->lock);
  return -1;
}


int logger_rotate(LOGGER_HANDLE *log)
{
  int result;
  mysql_mutex_lock(&log->lock);
  result= do_rotate(log);
  mysql_mutex_unlock(&log->lock);
  return result;
}



int logger_sync(LOGGER_HANDLE *log)
{
  int result= 0;

  mysql_mutex_lock(&log->lock);

  if (log->file < 0)
  {
    result= -1;
    goto exit;
  }

  result= flush_buffer(log);
  if (!result)
    result= my_sync(log->file, MYF(0));

exit:
  mysql_mutex_unlock(&log->lock);

  return result;
}


int logger_resize_buffer(LOGGER_HANDLE *log, size_t new_buffer_size)
{
  int result= 0;

  if (new_buffer_size > 0 && new_buffer_size < 1024)
    new_buffer_size= 1024;

  if (log->rotations > 0 && log->size_limit < new_buffer_size)
    new_buffer_size= log->size_limit;


  mysql_mutex_lock(&log->lock);
  /*
    Make room. A failed write is not an error of the resize: the data stays
    in the buffer and is written at the next flush.
  */
  (void) flush_buffer(log);

  /* The data that could not be written must fit in the new buffer */
  if (new_buffer_size < log->buffer_used ||
      alloc_buffer(log, new_buffer_size))
    result= -1;
  else
    log->buffer_size= new_buffer_size;

  mysql_mutex_unlock(&log->lock);
  return result;
}


int logger_printf(LOGGER_HANDLE *log, const char *fmt, ...)
{
  int result;
  va_list args;
  va_start(args,fmt);
  result= logger_vprintf(log, fmt, args);
  va_end(args);
  return result;
}


int logger_set_filesize_limit(LOGGER_HANDLE *log,
                              unsigned long long new_file_limit)
{
  log->size_limit= new_file_limit;
  return 0;
}


int logger_set_rotations(LOGGER_HANDLE *log, unsigned int new_rotations)
{
  log->rotations= new_rotations;
  return 0;
}

/*
  Reopen the registered streams on the log file after each rotation.
  logger_close() writes the data that it could not write to the file to
  err. Used for the server error log, which is also written through
  stdout and stderr.
*/
void logger_set_std_streams(LOGGER_HANDLE *log, FILE *out, FILE *err)
{
  mysql_mutex_lock(&log->lock);
  log->out_stream= out;
  log->err_stream= err;
  mysql_mutex_unlock(&log->lock);
}


/*
  Close the log file and open it again by name, for example after the file
  was renamed by an external log rotation tool. The data in the buffer is
  written to the old file. The data that could not be written there is
  written to the new file, so a line can begin in the old file and end in
  the new one.
*/
int logger_reopen(LOGGER_HANDLE *log)
{
  int result;
  mysql_mutex_lock(&log->lock);
  result= close_file(log);
  if (open_file(log))
    result= -1;
  /* A rotation of the new file is tried at the size limit */
  clear_rotate_error(log);
  mysql_mutex_unlock(&log->lock);
  return result;
}


/*
  Write the data in the buffer to the log file, or to stderr when the file
  is not open after an error. For the fatal signal handler of the server
  error log only, whose stderr is the same file: it takes no lock and frees
  nothing. A thread that writes to the log at the same time can make the
  written data incomplete.
*/
void logger_write_buffer_on_crash(LOGGER_HANDLE *log)
{
  /* 2 is stderr */
  File file= log->file >= 0 ? log->file : 2;
  if (!log->buffer_used)
    return;
#ifdef _WIN32
  (void) my_write(file, log->buffer, log->buffer_used, MYF(0));
#else
  (void) !write(file, log->buffer, log->buffer_used);
#endif
}


/*
  When the file is not open after an error, write the data in the buffer
  to the registered stderr stream. See write_buffer_to_err_stream().
*/
int logger_write_buffer_to_err_stream(LOGGER_HANDLE *log)
{
  int result;
  mysql_mutex_lock(&log->lock);
  result= write_buffer_to_err_stream(log);
  mysql_mutex_unlock(&log->lock);
  return result;
}


void logger_init_mutexes(void)
{
#ifdef HAVE_PSI_INTERFACE
  if (unlikely(PSI_server))
    PSI_server->register_mutex("sql_logger", mutex_list, 1);
#endif
}


/*
  After this call, a failed rotation does not fail logger_write(): the
  data is written to the current file, the rotation is tried again later,
  and logger_rotate_error() gives the error. Used for the server error
  log. The plugins of the logger service keep the default: logger_write()
  gives an error and writes nothing while the rotation fails.
*/
void logger_report_rotate_errors(LOGGER_HANDLE *log)
{
  mysql_mutex_lock(&log->lock);
  log->report_rotate_errors= TRUE;
  mysql_mutex_unlock(&log->lock);
}


/*
  Return the step of a failed rotation that failed first, once: the first
  call after the failure gives it, and later calls give LOGGER_ROTATE_NONE
  until a rotation works or logger_reopen() is called, and a rotation
  fails again. *error is set to the errno of that step.
*/
enum logger_rotate_step logger_rotate_error(LOGGER_HANDLE *log, int *error)
{
  enum logger_rotate_step result= LOGGER_ROTATE_NONE;
  mysql_mutex_lock(&log->lock);
  if (log->rotate_error_new)
  {
    result= log->rotate_error_step;
    *error= log->rotate_error;
    log->rotate_error_new= FALSE;
  }
  mysql_mutex_unlock(&log->lock);
  return result;
}
