/* Copyright (c) 2026, MariaDB plc.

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

#include <my_global.h>
#include <my_sys.h>
#include <my_dir.h>
#include <m_string.h>
#include "tap.h"

#define DIR_NAME "my_dir-t.tmp"

/* DIR_NAME + "/./" repeated n times */
static char *dots(char *to, int n)
{
  char *pos= strmov(to, DIR_NAME);
  while (n--)
    pos= strmov(pos, "/.");
  return to;
}

int main(int argc __attribute__((unused)),char *argv[])
{
  char path[2*FN_REFLEN], file[FN_REFLEN];
  MY_DIR *dir;
  File fd;

  MY_INIT(argv[0]);

  plan(4);

  my_mkdir(DIR_NAME, 0777, MYF(0));
  memset(strmov(file, DIR_NAME "/"), 'a', 150);
  file[sizeof(DIR_NAME) + 150]= 0;
  fd= my_create(file, 0, O_WRONLY, MYF(0));
  ok(fd >= 0, "create a file with a long name");
  my_close(fd, MYF(0));

  dir= my_dir(DIR_NAME, MYF(MY_WANT_STAT));
  ok(dir && dir->number_of_files == 1, "short directory name");
  my_dirend(dir);

  dots(path, 300);
  ok(!my_dir(path, MYF(0)) && my_errno == ENAMETOOLONG,
     "too long directory name");

#ifdef _WIN32
  skip(1, "my_dir() does not build file paths for stat on Windows");
#else
  dots(path, 200);
  ok(!my_dir(path, MYF(MY_WANT_STAT)) && my_errno == ENAMETOOLONG,
     "directory and file name too long for stat");
#endif

  my_rmtree(DIR_NAME, MYF(0));
  my_end(0);
  return exit_status();
}
