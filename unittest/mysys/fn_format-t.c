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
#include <m_string.h>
#include "tap.h"

/* prefix + "./" repeated n times + suffix */
static char *dots(char *to, const char *prefix, int n, const char *suffix)
{
  char *pos= strmov(to, prefix);
  while (n--)
    pos= strmov(pos, "./");
  strmov(pos, suffix);
  return to;
}

int main(int argc __attribute__((unused)),char *argv[])
{
  char name[2*FN_REFLEN], dir[2*FN_REFLEN], to[FN_REFLEN];
  const uint flags= MY_UNPACK_FILENAME | MY_SAFE_PATH;

  MY_INIT(argv[0]);

  plan(6);

  ok(fn_format(to, "/tmp/x", "", "", flags) &&
     !strcmp(to, "/tmp/x"), "short path");

  dots(name, "/tmp/", 300, "x");
  ok(!fn_format(to, name, "", "", flags), "long directory in the name");
  ok(fn_format(to, name, "", "", MY_UNPACK_FILENAME) != NULL,
     "long directory in the name, no MY_SAFE_PATH");

  dots(dir, "/", 300, "");
  ok(!fn_format(to, "x", dir, "", flags), "long default directory");

  dots(name, "", 200, "x");
  memset(dir, 'd', 400);
  dir[0]= '/';
  dir[400]= 0;
  ok(!fn_format(to, name, dir, "", flags | MY_RELATIVE_PATH),
     "long relative directory");
  ok(fn_format(to, "./x", dir, "", flags | MY_RELATIVE_PATH) != NULL,
     "short relative directory");

  my_end(0);
  return exit_status();
}
