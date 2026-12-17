/* This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA */

/*
  MDEV-24071: the embedded server must be able to start again in the same
  process after mysql_library_end().

  The server is started, used and stopped three times. The paths of the
  data directory, the error messages and the character sets are given by
  CMake (TEST_RESTART_DATADIR, TEST_RESTART_LC_MESSAGES_DIR and
  TEST_RESTART_CHARSETS_DIR).

  InnoDB is disabled: its global state (e.g. the system tables of the data
  dictionary) is not reset when it is shut down, so it can not be started
  again in the same process.
*/

#include <mysql.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir(dir, mode) _mkdir(dir)
#endif

static int run_query(MYSQL *mysql, const char *query, const char *expected)
{
  MYSQL_RES *res;
  if (mysql_query(mysql, query))
  {
    printf("query failed: %s: %s\n", query, mysql_error(mysql));
    return 1;
  }
  if (!(res= mysql_store_result(mysql)))
    return expected != NULL;
  MYSQL_ROW row= mysql_fetch_row(res);
  int error= !row || !row[0] || strcmp(row[0], expected);
  if (error)
    printf("query %s returned %s instead of %s\n", query,
           row && row[0] ? row[0] : "NULL", expected);
  mysql_free_result(res);
  return error;
}

int main(int argc, char *argv[])
{
  char *server_args[]=
  {
    (char *) "test-restart",
    (char *) "--datadir=" TEST_RESTART_DATADIR,
    (char *) "--lc-messages-dir=" TEST_RESTART_LC_MESSAGES_DIR,
    (char *) "--character-sets-dir=" TEST_RESTART_CHARSETS_DIR,
    (char *) "--default-storage-engine=MyISAM",
    (char *) "--default-tmp-storage-engine=MyISAM",
    /* InnoDB can not be restarted in the same process yet */
    (char *) "--loose-innodb=OFF",
    NULL
  };
  int server_argc= (int) (sizeof(server_args) / sizeof(server_args[0])) - 1;
  char *server_groups[]= { (char *) "embedded", NULL };
  const char *counts[]= { "1", "2", "3" };

  setvbuf(stdout, NULL, _IONBF, 0);
  mkdir(TEST_RESTART_DATADIR, 0777);

  for (int i= 0; i < 3; i++)
  {
    MYSQL *mysql;
    printf("start %d\n", i + 1);
    if (mysql_library_init(server_argc, server_args, server_groups))
    {
      printf("mysql_library_init failed\n");
      return 1;
    }
    if (!(mysql= mysql_init(NULL)))
    {
      printf("mysql_init failed\n");
      return 1;
    }
    mysql_options(mysql, MYSQL_OPT_USE_EMBEDDED_CONNECTION, NULL);
    if (!mysql_real_connect(mysql, NULL, NULL, NULL, NULL, 0, NULL, 0))
    {
      printf("mysql_real_connect failed: %s\n", mysql_error(mysql));
      return 1;
    }
    /* The parser uses the character sets: check them after a restart */
    if ((i == 0 &&
         (run_query(mysql, "DROP DATABASE IF EXISTS mdev24071", NULL) ||
          run_query(mysql, "CREATE DATABASE mdev24071", NULL) ||
          run_query(mysql, "CREATE TABLE mdev24071.t1 (a INT)", NULL))) ||
        run_query(mysql, "INSERT INTO mdev24071.t1 VALUES (1)", NULL) ||
        run_query(mysql, "SELECT COUNT(*) FROM mdev24071.t1", counts[i]) ||
        run_query(mysql, "SELECT _utf8mb4'a' COLLATE utf8mb4_unicode_ci = _utf8mb4'A'",
                  "1"))
      return 1;
    if (i == 2 && run_query(mysql, "DROP DATABASE mdev24071", NULL))
      return 1;
    mysql_close(mysql);
    mysql_library_end();
    printf("stop %d\n", i + 1);
  }
  return 0;
}
