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
#include <my_dir.h>
#include <m_string.h>
#include <mysql/service_logger.h>
#include <my_pthread.h>
#include <my_atomic.h>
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
  /*
    Odd while the fields that logger_write_buffer_on_crash() reads (file,
    buffer, buffer_start, buffer_used and the write_ fields) or the data
    in the buffer are changed, see begin_change(). Changed only with the
    lock.
  */
  volatile int32 change_count;
  /* -1 when the file is not open */
  File file;
  /*
    The data that is not yet written to the file. NULL when buffer_size is
    0. Data that a write could not write stays here and is written at the
    next flush, also to a file opened again after rotation or
    logger_reopen(). The memory begins with a BUFFER_HEADER, see
    alloc_buffer().
  */
  uchar *buffer;
  /*
    The data is buffer[buffer_start .. buffer_used). flush_buffer() moves
    buffer_start after each write(), and compact_buffer() moves the data
    to the start of the buffer only before more is added, and when the
    buffer is resized. buffer_used can be more than buffer_size after a
    large write.
  */
  volatile size_t buffer_start, buffer_used;
  /*
    Bytes allocated for buffer. More than buffer_size while it holds the
    rest of a write larger than buffer_size.
  */
  size_t buffer_alloc;
  /*
    The write() that flush_buffer() runs, for
    logger_write_buffer_on_crash(): write_size bytes from write_start in
    the buffer, to a file of write_base bytes, by write_thread. write_size
    is 0 when no write() runs.
  */
  volatile size_t write_start, write_size;
  volatile my_off_t write_base;
  pthread_t write_thread;
  /*
    Set by logger_write_buffer_on_crash(). After that alloc_buffer() does
    not release a buffer, which the crash write can still use, and keeps
    it in kept_buffers until logger_close().
  */
  volatile int32 crash_write;
  uchar *kept_buffers;
  char path[FN_REFLEN];
  unsigned long long size_limit;
  unsigned int rotations;
  size_t path_len, buffer_size;
  mysql_mutex_t lock;
  my_off_t filesize;
  /*
    The open file is a regular file. Only a regular file is rotated: a
    named pipe or a device keeps its name, and the data goes on to it.
  */
  my_bool regular_file;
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
  Begin a change of the fields that logger_write_buffer_on_crash() reads:
  make change_count odd.

  begin_change() and end_change() enclose a change of the fields that
  logger_write_buffer_on_crash() reads, so that it reads them again when
  they changed while it read them. The atomic increments order the
  changes after the first one and before the second one. The caller holds
  log->lock, or is logger_open() or logger_close(), where no other thread
  changes the handle.

  @param log  The log handle
*/
static void begin_change(LOGGER_HANDLE *log)
{
  my_atomic_add32(&log->change_count, 1);
}

/*
  End a change that begin_change() began: make change_count even again.

  @param log  The log handle
*/
static void end_change(LOGGER_HANDLE *log)
{
  my_atomic_add32(&log->change_count, 1);
}

static unsigned int n_dig(unsigned int i)
{
  return (i == 0) ? 0 : ((i < 10) ? 1 : ((i < 100) ? 2 : 3));
}


/*
  Copy the name of the log file, without a rotation suffix, to buf.

  @param log  The log handle
  @param buf  The buffer that the function sets to the name. FN_REFLEN
              bytes are enough: logger_open() checks the length.

  @return buf
*/
static char *log_base_name(LOGGER_HANDLE *log, char *buf)
{
  memcpy(buf, log->path, log->path_len);
  buf[log->path_len]= 0;
  return buf;
}


/*
  Check whether an open file is a regular file.

  @param file  The open file

  @retval 0  The file is not a regular file, such as a named pipe or a
             device
  @retval 1  The file is a regular file, or my_fstat() failed and its type
             is unknown: a rotation then reports its own error
*/
static my_bool is_regular_file(File file)
{
  MY_STAT stat;
  return my_fstat(file, &stat, MYF(0)) || MY_S_ISREG(stat.st_mode);
}


/*
  Open the log file. When the name is a symbolic link, the file that it
  points to is opened, and created when it does not exist. A named pipe
  with no reader is not opened: the open fails with ENXIO, rather than
  wait for a reader while the lock is held.

  On success the function sets log->file, log->regular_file and
  log->filesize. The size counts the data that waits in the buffer. The
  caller holds log->lock, or is logger_open() or logger_close(). The
  debug keyword logger_open_file_fail makes the open fail with EACCES.

  @param log  The log handle. Its file must not be open: the function
              does not close it.

  @retval 0   Success
  @retval -1  Error, with my_errno set. The file is not open.
*/
static int open_file(LOGGER_HANDLE *log)
{
  char name[FN_REFLEN];
  File file;

  DBUG_EXECUTE_IF("logger_open_file_fail",
                  { my_errno= errno= EACCES; return -1; });
  if ((file= my_open_nowait(log_base_name(log, name), LOG_FLAGS,
                            MYF(0))) < 0)
    return -1;
  begin_change(log);
  log->file= file;
  end_change(log);
  log->regular_file= is_regular_file(file);
  log->filesize= my_seek(log->file, 0L, MY_SEEK_END, MYF(0));
  if (log->filesize == MY_FILEPOS_ERROR)
    log->filesize= 0;
  /* The data in the buffer is counted in the size of the file */
  log->filesize+= log->buffer_used - log->buffer_start;
  return 0;
}


/*
  Give the size of an open file. Async-signal-safe: outside Windows it
  calls fstat() only.

  @param file  The open file

  @return the size in bytes, or MY_FILEPOS_ERROR when the size cannot be
  read
*/
static my_off_t file_size(File file)
{
#ifdef _WIN32
  MY_STAT stat;
  return my_fstat(file, &stat, MYF(0)) ? MY_FILEPOS_ERROR :
                                         (my_off_t) stat.st_size;
#else
  struct stat stat;
  return fstat(file, &stat) ? MY_FILEPOS_ERROR : (my_off_t) stat.st_size;
#endif
}


#if !defined(DBUG_OFF) && !defined(_WIN32)
#include <signal.h>
/*
  For a test: a crash in a thread that does not write the log. The thread
  function of the debug keyword logger_crash_in_other_thread_after_write
  in write_buffer(). It raises SIGSEGV.

  @param arg  Not used

  @return NULL, when the signal does not end the process
*/
static void *crash_thread(void *arg __attribute__((unused)))
{
  raise(SIGSEGV);
  return NULL;
}
#endif


/*
  Write the data in the buffer to file, as much as possible. Not
  my_write(): it does not return the number of bytes written when a write
  fails after a part of the data. buffer_start moves after each write(),
  so that the data that was written is not written again.

  Before each write() the function records it in write_start, write_base,
  write_thread and write_size, for logger_write_buffer_on_crash(). A
  write() that a signal interrupts (EINTR) is tried again, except on
  Windows. A write() that writes 0 bytes is an error with ENOSPC. The
  caller holds log->lock, or is logger_close().

  @param log   The log handle
  @param file  The file to write to: the log file, or the file of the
               registered stderr stream

  @retval 0   All the data is written: buffer_start is buffer_used
  @retval -1  Error, with my_errno and errno set. The data that is not
              written stays in the buffer.
*/
static int write_buffer(LOGGER_HANDLE *log, File file)
{
  /* Same keyword and errno as the simulated error in my_write() */
  DBUG_EXECUTE_IF("simulate_file_write_error",
                  { my_errno= errno= ENOSPC; return -1; });
  while (log->buffer_start < log->buffer_used)
  {
    size_t start= log->buffer_start, size= log->buffer_used - start;
    /* A write of a regular file does not give 0. Treat it as a full disk */
    int error= ENOSPC;
#ifdef _WIN32
    size_t n;
#else
    ssize_t n;
#endif
    begin_change(log);
    log->write_start= start;
    log->write_base= file_size(file);
    log->write_thread= pthread_self();
    log->write_size= size;
    end_change(log);
#ifdef _WIN32
    n= my_win_write(file, log->buffer + start, size);
    if (n == (size_t) -1)
    {
      error= errno;
      n= 0;
    }
#else
    n= write(file, log->buffer + start, size);
    if (n < 0)
    {
      error= errno;
      n= 0;
    }
#ifndef DBUG_OFF
    /*
      For a test of logger_write_buffer_on_crash(): a crash after the write
      and before buffer_start moves, in this thread or in another thread
    */
    DBUG_EXECUTE_IF("logger_crash_after_write", raise(SIGSEGV););
    DBUG_EXECUTE_IF("logger_crash_in_other_thread_after_write",
                    {
                      pthread_t thread;
                      if (!pthread_create(&thread, NULL, crash_thread, NULL))
                        pthread_join(thread, NULL);
                    });
#endif
#endif
    begin_change(log);
    log->buffer_start= start + (size_t) n;
    log->write_size= 0;
    end_change(log);
    if (!n)
    {
#ifndef _WIN32
      if (error == EINTR)
        continue;
#endif
      my_errno= errno= error;
      return -1;
    }
  }
  return 0;
}


/*
  Move the data to the start of the buffer, so that buffer_used is the
  size of the data and buffer_start is 0. Does nothing when buffer_start
  is 0. The caller holds log->lock.

  @param log  The log handle
*/
static void compact_buffer(LOGGER_HANDLE *log)
{
  size_t start= log->buffer_start, used= log->buffer_used;
  if (!start)
    return;
  begin_change(log);
  memmove(log->buffer, log->buffer + start, used - start);
  log->buffer_used= used - start;
  log->buffer_start= 0;
  end_change(log);
}


/* The memory of a buffer begins with this header */
typedef struct buffer_header_st {
  /* The size of the buffer, for logger_write_buffer_on_crash() */
  size_t size;
  /* The next buffer in kept_buffers */
  uchar *next_kept;
} BUFFER_HEADER;

/*
  Give the header in front of a buffer, see alloc_buffer().

  @param buffer  A buffer that alloc_buffer() allocated. Not NULL.

  @return the header of the buffer
*/
static BUFFER_HEADER *buffer_header(const uchar *buffer)
{
  return (BUFFER_HEADER *) (buffer - sizeof(BUFFER_HEADER));
}


/*
  Free a buffer that alloc_buffer() allocated, with its header.

  @param buffer  The buffer, or NULL. NULL does nothing.
*/
static void release_buffer(uchar *buffer)
{
  if (buffer)
    my_free(buffer_header(buffer));
}


/*
  Allocate size bytes for the buffer and keep its data, which must fit.
  Size 0 frees the buffer.

  The data is copied to the new buffer before the new buffer is set, and
  the old buffer is released after. A crash write in another thread takes
  the old buffer or the new one. When the crash write began, the old
  buffer is kept until logger_close(): the crash write can still use it.

  The function does nothing when the buffer has size bytes already. The
  caller holds log->lock, or is logger_open() or logger_close().

  @param log   The log handle. buffer_start must be 0, see
               compact_buffer().
  @param size  The new size of the buffer in bytes, at least buffer_used.
               0 frees the buffer.

  @retval 0   Success
  @retval -1  The allocation failed, or the size with the header of the
              buffer is more than SIZE_T_MAX. my_errno is ENOMEM. The
              buffer is not changed.
*/
static int alloc_buffer(LOGGER_HANDLE *log, size_t size)
{
  uchar *old= log->buffer, *buf= NULL;

  DBUG_ASSERT(!log->buffer_start && size >= log->buffer_used);
  if (size == log->buffer_alloc)
    return 0;
  if (size)
  {
    BUFFER_HEADER *header= NULL;
    if (size <= SIZE_T_MAX - sizeof(BUFFER_HEADER))
      header= (BUFFER_HEADER *)
        my_malloc(PSI_INSTRUMENT_ME, sizeof(BUFFER_HEADER) + size, MYF(0));
    if (!header)
    {
      my_errno= ENOMEM;
      return -1;
    }
    header->size= size;
    header->next_kept= NULL;
    buf= (uchar *) (header + 1);
    if (log->buffer_used)
      memcpy(buf, old, log->buffer_used);
  }
  begin_change(log);
  my_atomic_storeptr((void * volatile *) &log->buffer, buf);
  end_change(log);
  log->buffer_alloc= size;
  if (!my_atomic_load32(&log->crash_write))
    release_buffer(old);
  else if (old)
  {
    buffer_header(old)->next_kept= log->kept_buffers;
    log->kept_buffers= old;
  }
  return 0;
}


/*
  Write the data in the buffer to the file. The data that was written is
  removed from the buffer, also when the write fails after a part of it,
  so no data is written twice. A buffer that grew for a large write gets
  buffer_size bytes again when it is empty. The caller holds log->lock,
  or is logger_close().

  @param log  The log handle

  @retval 0   Success, also when the buffer is empty
  @retval -1  Error, with my_errno set: EBADF when the file is not open,
              else the error of the write. The data that is not written
              stays in the buffer.
*/
static int flush_buffer(LOGGER_HANDLE *log)
{
  int result;

  if (log->buffer_start == log->buffer_used)
    return 0;
  if (log->file < 0)
  {
    my_errno= EBADF;
    return -1;
  }
  result= write_buffer(log, log->file);
  if (log->buffer_start == log->buffer_used)
  {
    begin_change(log);
    log->buffer_used= 0;
    log->buffer_start= 0;
    end_change(log);
    /* A failed allocation keeps the larger buffer, which is not an error */
    if (log->buffer_alloc > log->buffer_size)
      (void) alloc_buffer(log, log->buffer_size);
  }
  return result;
}


/*
  Write the buffer to the log file and close the file. Does nothing when
  the file is not open. log->file is -1 before the file is closed. The
  caller holds log->lock, or is logger_close().

  @param log  The log handle

  @retval 0   Success, also when the file is not open
  @retval -1  The write or the close failed, with my_errno set. The file
              is closed also on error. The data that could not be written
              stays in the buffer.
*/
static int close_file(LOGGER_HANDLE *log)
{
  int result= 0;
  File file;

  if (log->file < 0)
    return 0;
  if (flush_buffer(log))
    result= -1;
  /*
    -1 before the close: another file opened after it can get the same
    number, and logger_write_buffer_on_crash() must not write to it
  */
  file= log->file;
  begin_change(log);
  log->file= -1;
  end_change(log);
  if (my_close(file, MYF(0)))
    result= -1;
  return result;
}


/*
  When the file is not open, write the data in the buffer to the
  registered stderr stream, which can still be on the file where it
  belongs. The data that was written is removed from the buffer. When the
  file is open, or no stderr stream is registered, nothing is written.
  The caller holds log->lock, or is logger_close().

  @param log  The log handle

  @retval 0   The buffer is empty after the call
  @retval -1  Data is still in the buffer
*/
static int write_buffer_to_err_stream(LOGGER_HANDLE *log)
{
  int result= 0;
  if (log->buffer_start < log->buffer_used)
  {
    if (log->file >= 0 || !log->err_stream || fflush(log->err_stream) ||
        write_buffer(log, my_fileno(log->err_stream)))
      result= -1;
    if (log->buffer_start == log->buffer_used)
    {
      begin_change(log);
      log->buffer_used= 0;
      log->buffer_start= 0;
      end_change(log);
      result= 0;
    }
  }
  return result;
}


/*
  Forget a failed rotation: the next one is tried, and reported if it
  fails. The function clears rotate_error, rotate_error_step,
  rotate_error_new and rotate_retry_size. The caller holds log->lock, or
  is logger_open().

  @param log  The log handle
*/
static void clear_rotate_error(LOGGER_HANDLE *log)
{
  log->rotate_error= 0;
  log->rotate_error_step= LOGGER_ROTATE_NONE;
  log->rotate_error_new= FALSE;
  log->rotate_retry_size= 0;
}


/*
  Point the registered streams at the log file, by its name, for
  appending. The stderr stream is unbuffered after it. A stream that is
  not registered is skipped. The caller holds log->lock.

  @param log  The log handle

  @retval 0   Success, also when no stream is registered
  @retval -1  A stream could not be pointed at the file, with my_errno
              set. freopen() closes a stream that it could not open.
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
  new_log.change_count= 0;
  new_log.file= -1;
  new_log.buffer= NULL;
  new_log.buffer_start= new_log.buffer_used= 0;
  new_log.buffer_alloc= 0;
  new_log.write_start= new_log.write_size= 0;
  new_log.write_base= 0;
  new_log.write_thread= pthread_self();
  new_log.crash_write= 0;
  new_log.kept_buffers= NULL;
  new_log.out_stream= new_log.err_stream= NULL;
  new_log.report_rotate_errors= FALSE;
  new_log.regular_file= FALSE;
  clear_rotate_error(&new_log);

  if (!(l_perm= (LOGGER_HANDLE *) my_malloc(PSI_INSTRUMENT_ME,
                                            sizeof(LOGGER_HANDLE), MYF(0))))
    return 0; /* End of memory */
  *l_perm= new_log;

  if (alloc_buffer(l_perm, buffer_size) || open_file(l_perm))
  {
    int error= my_errno;
    release_buffer(l_perm->buffer);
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
  if (log->file < 0 && log->buffer_start < log->buffer_used &&
      open_file(log))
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
  release_buffer(log->buffer);
  while (log->kept_buffers)
  {
    uchar *next= buffer_header(log->kept_buffers)->next_kept;
    release_buffer(log->kept_buffers);
    log->kept_buffers= next;
  }
  my_free(log);
  return result;
}


/*
  The size of a buffer for the name of a rotated file: a name of at most
  FN_REFLEN - 2 bytes, see real_log_name(), a dot, at most 3 digits
  (rotations <= 999) and the terminating NUL
*/
#define ROTATED_NAME_SIZE (FN_REFLEN + 3)


/*
  Put the name of rotated file n_log in buf, of buf_size bytes, which
  holds the name of the log file in its first name_len bytes. The suffix
  fits when name_len is at most FN_REFLEN - 2 and n_log at most 999.
*/
static char *logname(LOGGER_HANDLE *log, char *buf, size_t buf_size,
                     size_t name_len, unsigned int n_log)
{
  int len= snprintf(buf + name_len, buf_size - name_len,
                    ".%0*u", n_dig(log->rotations), n_log);
  DBUG_ASSERT(len > 0 && (size_t) len < buf_size - name_len);
  (void) len;
  return buf;
}


#ifdef _WIN32
/*
  Resolve the symbolic links in a file name, which my_realpath() does not
  do on Windows. The result is the final name that Windows gives for the
  file, without the \\?\ prefix.

  @param buf   The buffer of FN_REFLEN bytes that the function sets to the
               name
  @param name  The name to resolve

  @retval 0   Success
  @retval -1  Error, with my_errno set: the file does not exist, or the
              name is too long (ENAMETOOLONG)
*/
static int win_realpath(char *buf, const char *name)
{
  HANDLE handle;
  DWORD len;

  handle= CreateFileA(name, 0,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (handle == INVALID_HANDLE_VALUE)
  {
    my_osmaperr(GetLastError());
    my_errno= errno;
    return -1;
  }
  len= GetFinalPathNameByHandleA(handle, buf, FN_REFLEN,
                                 FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (!len)
  {
    my_osmaperr(GetLastError());
    my_errno= errno;
  }
  CloseHandle(handle);
  if (!len)
    return -1;
  if (len >= FN_REFLEN)
  {
    my_errno= ENAMETOOLONG;
    return -1;
  }
  /* The name begins with \\?\, or with \\?\UNC\ for a network share */
  if (!strncmp(buf, "\\\\?\\UNC\\", 8))
    memmove(buf + 2, buf + 8, len - 8 + 1);
  else if (!strncmp(buf, "\\\\?\\", 4))
    memmove(buf, buf + 4, len - 4 + 1);
  return 0;
}
#endif


/*
  Put the name of the file that the log file name points to in buf, and
  its length in *name_len. The symbolic links are resolved. The name has
  at most FN_REFLEN - 2 bytes, so that buf holds the name of a rotated
  file too.

  @param log       The log handle
  @param buf       The buffer of ROTATED_NAME_SIZE bytes that the function
                   sets to the name
  @param name_len  The function sets it to the length of the name

  @retval 0   Success
  @retval -1  Error, with my_errno set: the name cannot be resolved, for
              example when the file does not exist, or the resolved name
              is too long (ENAMETOOLONG)
*/
static int real_log_name(LOGGER_HANDLE *log, char *buf, size_t *name_len)
{
  char name[FN_REFLEN];

#ifdef _WIN32
  if (win_realpath(buf, log_base_name(log, name)))
#else
  if (my_realpath(buf, log_base_name(log, name), MYF(0)))
#endif
    return -1;
  *name_len= strlen(buf);
  /*
    my_realpath() cuts a longer name to FN_REFLEN - 1 bytes, so a name of
    that length may be cut. The suffix fits in ROTATED_NAME_SIZE bytes.
  */
  if (*name_len >= FN_REFLEN - 1)
  {
    my_errno= ENAMETOOLONG;
    return -1;
  }
  return 0;
}


/*
  Record a failed step of a rotation, with the error in my_errno, for
  logger_rotate_error(). Does nothing before logger_report_rotate_errors().
  Only the first failure is kept until a rotation works or
  logger_reopen() is called. Every call sets rotate_retry_size, so that the
  rotation is tried again when the file has grown by buffer_size bytes.
  The caller holds log->lock.

  @param log   The log handle
  @param step  The step that failed, not LOGGER_ROTATE_NONE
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


/*
  Rotate the log file. Only a regular file is rotated. When the name of
  the log file is a symbolic link, the file that it points to is renamed,
  and the rotated files are beside it. The link stays, and open_file()
  creates the new file through it. When the name cannot be resolved, for
  example because the file was removed, nothing is renamed, and the log
  file is opened by name again, which creates it.
*/
static int do_rotate(LOGGER_HANDLE *log)
{
  char name1[ROTATED_NAME_SIZE], name2[ROTATED_NAME_SIZE];
  size_t name_len;
  int result;
  enum logger_rotate_step step= LOGGER_ROTATE_RENAME;
  unsigned int i;
  char *buf_old, *buf_new, *tmp;

  if (log->rotations == 0 || !log->regular_file)
    return 0;

  result= real_log_name(log, name1, &name_len);
  if (!result)
  {
    memcpy(name2, name1, name_len);
    buf_new= logname(log, name2, sizeof(name2), name_len, log->rotations);
    buf_old= name1;
    for (i=log->rotations-1; i>0; i--)
    {
      logname(log, buf_old, ROTATED_NAME_SIZE, name_len, i);
      if (!access(buf_old, F_OK) &&
          (result= my_rename(buf_old, buf_new, MYF(0))))
        goto exit;
      tmp= buf_old;
      buf_old= buf_new;
      buf_new= tmp;
    }
  }

  if (close_file(log))
  {
    if (!result)
      step= LOGGER_ROTATE_WRITE;
    result= -1;
  }
  else if (!result)
  {
    /* buf_old and buf_new are name1 and name2, in some order */
    buf_old[name_len]= 0;
    result= my_rename(buf_old,
                      logname(log, buf_new, ROTATED_NAME_SIZE, name_len, 1),
                      MYF(0));
  }

  /*
    Open the log file also when the name could not be resolved or the
    rename failed, to go on writing
  */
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
  return log->rotations > 0 && log->regular_file &&
         log->filesize >= log->size_limit &&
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
    compact_buffer(log);
    if (log->buffer_used + size > log->buffer_size)
    {
      int error= flush_buffer(log);
      compact_buffer(log);
      if (error && log->buffer_used + size > log->buffer_size)
        goto err;
    }
    if (size > log->buffer_alloc - log->buffer_used &&
        alloc_buffer(log, log->buffer_used + size))
      goto err;
    begin_change(log);
    memcpy(log->buffer + log->buffer_used, buffer, size);
    log->buffer_used+= size;
    end_change(log);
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
  compact_buffer(log);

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
  Register the streams that are reopened on the log file after each
  rotation, and after logger_write() opens the file again after an error.
  logger_close() and logger_write_buffer_to_err_stream() write the data
  that they could not write to the file to err. Used for the server error
  log, which is also written through stdout and stderr. Takes log->lock.

  @param log  The log handle
  @param out  The stdout stream, or NULL for none
  @param err  The stderr stream, or NULL for none. It is unbuffered after
              each reopen.
*/
void logger_set_std_streams(LOGGER_HANDLE *log, FILE *out, FILE *err)
{
  mysql_mutex_lock(&log->lock);
  log->out_stream= out;
  log->err_stream= err;
  mysql_mutex_unlock(&log->lock);
}


/*
  Close the log file and open it again by name, for example after an
  external log rotation tool renames the file. The data in the buffer is
  written to the old file. The data that could not be written there is
  written to the new file, so a line can begin in the old file and end in
  the new one. The registered streams are not reopened. A failed rotation
  is forgotten, see clear_rotate_error(). Takes log->lock.

  @param log  The log handle

  @retval 0   Success
  @retval -1  The write or the close of the old file, or the open of the
              new file, failed, with my_errno set. When the open fails,
              the file is not open, and the next logger_write() tries to
              open it again.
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


#ifndef DBUG_OFF
/*
  For the unit test: logger_write_buffer_on_crash() calls it after it took
  the buffer, as another thread that changes the buffer at that time
*/
void (*logger_crash_write_hook)(LOGGER_HANDLE *log)= NULL;
#endif


/*
  Write the data in the buffer to the log file, or to stderr when the file
  is not open after an error. For the signal handlers of the server error
  log only, whose stderr is the same file: it takes no lock and frees
  nothing.

  The fields are read again while another thread changes them, see
  begin_change(). When the signal interrupted a change in this thread, or
  the change does not end soon, the data is written as it is, which can
  be incomplete or in part twice.

  When a write() of flush_buffer() runs in another thread, that write()
  finishes its data, and only the data after it is written here. When the
  signal interrupted the write() of this thread, the part it wrote is
  taken from the size of the file, and the rest is written here. The
  buffer that is written is not released by a growth of the buffer in
  another thread, see alloc_buffer().

  The data stays in the buffer: the function does not move buffer_start.
  Outside Windows it calls write(), fstat(), pthread_self() and
  pthread_equal() only. POSIX does not list the last two as
  async-signal-safe. On Windows the log file, a file of mysys, is written
  with my_write(), and stderr, a file of the C library, with write().

  @param log  The log handle. The caller does not free it after the call:
              another thread can still use it.
*/
void logger_write_buffer_on_crash(LOGGER_HANDLE *log)
{
  File file;
  size_t start, used, size, write_start;
  my_off_t write_base;
  pthread_t write_thread;
  const uchar *buffer;
  unsigned long tries;

  /* Before the buffer is taken: alloc_buffer() does not release it after */
  my_atomic_store32(&log->crash_write, 1);
  for (tries= 0;; tries++)
  {
    int32 count= my_atomic_load32(&log->change_count);
    file= log->file;
    buffer= (const uchar *) my_atomic_loadptr((void * volatile *) &log->buffer);
#ifndef DBUG_OFF
    if (logger_crash_write_hook && !tries)
      logger_crash_write_hook(log);
#endif
    start= log->buffer_start;
    used= log->buffer_used;
    size= log->write_size;
    write_start= log->write_start;
    write_base= log->write_base;
    write_thread= log->write_thread;
    /* The atomic add of 0 orders the reads before it */
    if (!(count & 1) && my_atomic_add32(&log->change_count, 0) == count)
      break;
    if (tries == 100000000)
      break;
  }
  if (!buffer)
    return;
  if (size)
  {
    my_off_t now;
    start= write_start;
    if (!pthread_equal(pthread_self(), write_thread))
      start+= size;
    else if (file >= 0 && write_base != MY_FILEPOS_ERROR &&
             (now= file_size(file)) != MY_FILEPOS_ERROR && now > write_base)
      start+= (size_t) MY_MIN(now - write_base, (my_off_t) size);
  }
  /* Do not read past the end of the buffer, when the fields are not valid */
  used= MY_MIN(used, buffer_header(buffer)->size);
  if (start >= used)
    return;
#ifdef _WIN32
  /* my_write() takes the files of mysys only, not stderr */
  if (file >= 0)
  {
    (void) my_write(file, buffer + start, used - start, MYF(0));
    return;
  }
#endif
  if (file < 0)
    file= 2; /* stderr */
  /* Go on after a partial write, or a signal before any data */
  while (start < used)
  {
    ssize_t written= write(file, buffer + start,
                           (unsigned int) MY_MIN(used - start, INT_MAX));
    if (written > 0)
      start+= (size_t) written;
    else if (written == 0 || errno != EINTR)
      break;
  }
}


/*
  When the file is not open after an error, write the data in the buffer
  to the registered stderr stream. See write_buffer_to_err_stream(). Takes
  log->lock.

  @param log  The log handle

  @retval 0   The buffer is empty after the call
  @retval -1  Data is still in the buffer: the file is open, no stderr
              stream is registered, or the write failed
*/
int logger_write_buffer_to_err_stream(LOGGER_HANDLE *log)
{
  int result;
  mysql_mutex_lock(&log->lock);
  result= write_buffer_to_err_stream(log);
  mysql_mutex_unlock(&log->lock);
  return result;
}


/*
  Give the size of the buffer in use: logger_open() and
  logger_resize_buffer() change a size below 1024, and with rotation a
  size above the size limit. Takes log->lock.

  @param log  The log handle

  @return the buffer size in bytes, 0 when the log is not buffered
*/
size_t logger_buffer_size(LOGGER_HANDLE *log)
{
  size_t result;
  mysql_mutex_lock(&log->lock);
  result= log->buffer_size;
  mysql_mutex_unlock(&log->lock);
  return result;
}


/*
  Check whether the log file is a regular file. A named pipe or a device
  is not rotated. The value is from the last open of the file. Takes
  log->lock.

  @param log  The log handle

  @retval 1  The file is a regular file, or its type is unknown, see
             is_regular_file()
  @retval 0  The file is not a regular file
*/
my_bool logger_is_regular_file(LOGGER_HANDLE *log)
{
  my_bool result;
  mysql_mutex_lock(&log->lock);
  result= log->regular_file;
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
  gives an error and writes nothing while the rotation fails. Takes
  log->lock.

  @param log  The log handle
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
  fails again. *error is set to the errno of that step. Takes log->lock.
  Without logger_report_rotate_errors() no failure is recorded.

  @param log    The log handle
  @param error  The function sets it to the errno of the failed step. It
                is not changed when the function returns
                LOGGER_ROTATE_NONE.

  @return the step that failed, or LOGGER_ROTATE_NONE when there is no
  failure to report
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
