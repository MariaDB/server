/*
   Copyright (c) 2026, MariaDB

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA
*/

/*
  Receive the stream of BACKUP SERVER over a client connection
  and write the backup files to a directory.

  The stream is a result set of (offset, filename_or_data) rows:
  (NULL, name) starts a file, (size, '') sets its size,
  and (offset, data) writes data at offset.
*/

#define VER "1.0"
#include "client_priv.h"
#include <my_sys.h>
#include <m_string.h>
#include <mysql.h>
#include <welcome_copyright_notice.h>

static char *host, *user, *opt_password, *opt_mysql_unix_port;
static char *opt_plugin_dir;
static uint opt_mysql_port;

static const char *load_default_groups[]=
{ "mariadb-fetch-backup", "client", "client-server", "client-mariadb", 0 };

static struct my_option my_long_options[]=
{
  {"character-sets-dir", 'c', "Directory for character set files.",
   (char**) &charsets_dir, (char**) &charsets_dir, 0, GET_STR, REQUIRED_ARG, 0,
   0, 0, 0, 0, 0},
  {"help", '?', "Display this help and exit.", 0, 0, 0, GET_NO_ARG, NO_ARG,
   0, 0, 0, 0, 0, 0},
  {"host", 'h', "Connect to host.",
   &host, &host, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"password", 'p', "Password to use when connecting to server.",
   &opt_password, &opt_password, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"plugin_dir", 0, "Directory for client-side plugins.",
   &opt_plugin_dir, &opt_plugin_dir, 0,
   GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"port", 'P', "Port number to use for connection.",
   &opt_mysql_port, &opt_mysql_port, 0, GET_UINT, REQUIRED_ARG, 0, 0, 0, 0, 0,
   0},
  {"socket", 'S', "The socket file to use for connection.",
   &opt_mysql_unix_port, &opt_mysql_unix_port, 0, GET_STR,
   REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"user", 'u', "User for login if not current user.", &user,
   &user, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {0, 0, 0, 0, 0, 0, GET_NO_ARG, NO_ARG, 0, 0, 0, 0, 0, 0}
};


static void usage(void)
{
  print_version();
  puts("Receives a backup with BACKUP SERVER and writes it to a directory.\n");
  printf("Usage: %s [OPTIONS] target_directory\n", my_progname);
  print_defaults("my", load_default_groups);
  puts("");
  my_print_help(my_long_options);
  my_print_variables(my_long_options);
}


static my_bool
get_one_option(const struct my_option *opt, const char *, const char *)
{
  if (opt->id == '?')
  {
    usage();
    exit(0);
  }
  return 0;
}


static void get_options(int *argc, char ***argv)
{
  if (int ho_error= handle_options(argc, argv, my_long_options,
                                   get_one_option))
    exit(ho_error);
  if (*argc != 1)
  {
    usage();
    exit(1);
  }
}


/**
  Check that a received file name stays inside the target directory.
  @param name   file name
  @param len    length of the name, in bytes
  @return whether the name is acceptable
*/
static bool valid_name(const char *name, size_t len)
{
  if (!len || len != strlen(name) || *name == '/' || *name == '\\')
    return false;
#ifdef _WIN32
  if (strchr(name, ':'))
    return false;
#endif
  for (const char *c= name;;)
  {
    const size_t n= strcspn(c, "/\\");
    if (n == 2 && c[0] == '.' && c[1] == '.')
      return false;
    if (!c[n])
      return true;
    c+= n + 1;
  }
}


/**
  Create a file and any missing parent directories.
  @param path   target directory, followed by the file name
  @param name   the file name in path
  @return file handle
  @retval -1 on error
*/
static File create_file(char *path, char *name)
{
  for (char *c= name; (c= strpbrk(c, "/\\")); *c++= FN_LIBCHAR)
  {
    *c= '\0';
    if (my_mkdir(path, 0777, MYF(0)) && my_errno != EEXIST)
    {
      fprintf(stderr, "%s: cannot create directory '%s' (errno: %d)\n",
              my_progname, path, my_errno);
      return -1;
    }
  }
  return my_open(path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, MYF(MY_WME));
}


/**
  Execute BACKUP SERVER and write the received files.
  @param mysql  connection
  @param dir    target directory
  @return whether the operation failed
*/
static bool fetch_backup(MYSQL *mysql, const char *dir)
{
  if (my_mkdir(dir, 0777, MYF(0)) && my_errno != EEXIST)
  {
    fprintf(stderr, "%s: cannot create directory '%s' (errno: %d)\n",
            my_progname, dir, my_errno);
    return true;
  }

  char path[FN_REFLEN];
  char *const name= strxnmov(path, sizeof path - 2, dir, "/", NullS);
  const size_t max_name= path + sizeof path - 1 - name;

  if (mysql_query(mysql, "BACKUP SERVER"))
  {
    fprintf(stderr, "%s: %s\n", my_progname, mysql_error(mysql));
    return true;
  }

  MYSQL_RES *res= mysql_use_result(mysql);
  if (!res)
  {
    fprintf(stderr, "%s: %s\n", my_progname, mysql_error(mysql));
    return true;
  }

  bool fail= mysql_num_fields(res) != 2;
  if (fail)
    fprintf(stderr, "%s: unexpected result set\n", my_progname);

  File fd= -1;

  while (!fail)
  {
    MYSQL_ROW row= mysql_fetch_row(res);
    if (!row)
    {
      if ((fail= mysql_errno(mysql)))
        fprintf(stderr, "%s: %s\n", my_progname, mysql_error(mysql));
      break;
    }
    const unsigned long *len= mysql_fetch_lengths(res);

    if (!row[0])
    {
      if (fd >= 0 && (fail= my_close(fd, MYF(MY_WME))))
        break;
      fd= -1;
      if ((fail= len[1] >= max_name || !valid_name(row[1], len[1])))
      {
        fprintf(stderr, "%s: invalid file name '%.*s'\n", my_progname,
                int(len[1]), row[1]);
        break;
      }
      memcpy(name, row[1], len[1] + 1);
      if ((fail= (fd= create_file(path, name)) < 0))
        break;
      continue;
    }

    char *e;
    const my_off_t offset= strtoull(row[0], &e, 10);
    if ((fail= fd < 0 || e != row[0] + len[0]))
    {
      fprintf(stderr, "%s: unexpected row\n", my_progname);
      break;
    }

    /* (size, '') comes before the data and sets the file size. */
    if ((fail= len[1]
         ? my_pwrite(fd, reinterpret_cast<const uchar*>(row[1]), len[1],
                     offset, MYF(MY_WME | MY_NABP))
         : offset && my_pwrite(fd, reinterpret_cast<const uchar*>(""), 1,
                               offset - 1, MYF(MY_WME | MY_NABP))))
      break;
  }

  if (fd >= 0 && my_close(fd, MYF(MY_WME)))
    fail= true;
  mysql_close(mysql);
  mysql_free_result(res);
  return fail;
}


int main(int argc, char **argv)
{
  MY_INIT(argv[0]);
  sf_leaking_memory= 1; /* don't report memory leaks on early exits */
  load_defaults_or_exit("my", load_default_groups, &argc, &argv);
  char **defaults_argv= argv;
  get_options(&argc, &argv);
  sf_leaking_memory= 0;

  MYSQL mysql;
  mysql_init(&mysql);
  if (opt_plugin_dir && *opt_plugin_dir)
    mysql_options(&mysql, MYSQL_PLUGIN_DIR, opt_plugin_dir);

  bool fail;
  if (!mysql_real_connect(&mysql, host, user, opt_password, NullS,
                          opt_mysql_port, opt_mysql_unix_port, 0))
  {
    fprintf(stderr, "%s: %s\n", my_progname, mysql_error(&mysql));
    mysql_close(&mysql);
    fail= true;
  }
  else
    fail= fetch_backup(&mysql, argv[0]);

  mysql_server_end();
  free_defaults(defaults_argv);
  my_end(0);
  return fail;
}
