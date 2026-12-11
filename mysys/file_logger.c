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
  /* Initialized when buffer_size > 0 and the file is open */
  IO_CACHE cache;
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

/*
  No MY_WME: a write error is returned to the caller. my_error() would
  write to the server error log, which can be this log.
*/
#define LOG_CACHE_FLAGS MYF(MY_NABP)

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
  Open the log file and its buffer.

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
  if (log->buffer_size &&
      init_io_cache(&log->cache, log->file, log->buffer_size, WRITE_CACHE,
                    log->filesize, FALSE, LOG_CACHE_FLAGS))
  {
    my_close(log->file, MYF(0));
    log->file= -1;
    return -1;
  }
  return 0;
}


/*
  Write the buffer to the log file and close the file.

  @return 0 on success, -1 on error. The file is closed also on error.
*/
static int close_file(LOGGER_HANDLE *log)
{
  int result= 0;

  if (log->file < 0)
    return 0;
  if (log->buffer_size && end_io_cache(&log->cache))
    result= -1;
  if (my_close(log->file, MYF(0)))
    result= -1;
  log->file= -1;
  return result;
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
  new_log.out_stream= new_log.err_stream= NULL;
  new_log.report_rotate_errors= FALSE;
  clear_rotate_error(&new_log);

  if (!(l_perm= (LOGGER_HANDLE *) my_malloc(PSI_INSTRUMENT_ME,
                                            sizeof(LOGGER_HANDLE), MYF(0))))
    return 0; /* End of memory */
  *l_perm= new_log;

  if (open_file(l_perm))
  {
    int error= my_errno;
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
  int result;
  mysql_mutex_destroy(&log->lock);
  if ((result= close_file(log)))
    errno= my_errno;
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
    result= my_b_write(&log->cache, (uchar *) buffer, size) ? -1 : (int) size;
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

  if (log->buffer_size == 0)
    goto sync_file;

  result= my_b_flush_io_cache(&log->cache, 0);

sync_file:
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
  if (log->file >= 0 && log->buffer_size && end_io_cache(&log->cache))
    result= -1;

  log->buffer_size= new_buffer_size;
  if (log->file >= 0 && new_buffer_size &&
      init_io_cache(&log->cache, log->file, new_buffer_size, WRITE_CACHE,
                    log->filesize, FALSE, LOG_CACHE_FLAGS))
  {
    /* Without the buffer the file cannot be written: open it again later */
    my_close(log->file, MYF(0));
    log->file= -1;
    result= -1;
  }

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
  Used for the server error log, which is also written through stdout
  and stderr.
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
  written to the old file.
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
  Write the data in the buffer to the log file. For the fatal signal
  handler only: it takes no lock and frees nothing. A thread that writes
  to the log at the same time can make the written data incomplete.
*/
void logger_write_buffer_on_crash(LOGGER_HANDLE *log)
{
  const uchar *start, *end;

  if (log->file < 0 || !log->buffer_size)
    return;
  start= log->cache.write_buffer;
  end= log->cache.write_pos;
  if (end > start)
#ifdef _WIN32
    (void) my_write(log->file, start, (size_t) (end - start), MYF(0));
#else
    (void) !write(log->file, start, (size_t) (end - start));
#endif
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
