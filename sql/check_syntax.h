/* Copyright (c) 2026, MariaDB Foundation

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335
   USA
*/

#ifndef CHECK_SYNTAX_INCLUDED
#define CHECK_SYNTAX_INCLUDED

class THD;
struct st_mysql_file;
typedef struct st_mysql_file MYSQL_FILE;

int syntax_checker(MYSQL_FILE *file);
void syntax_check_command(THD *thd);

#endif /* CHECK_SYNTAX_INCLUDED */
