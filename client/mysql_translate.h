/*
   Copyright (c) 2026, MariaDB Corporation.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335  USA
*/

#ifndef MYSQL_TRANSLATE_INCLUDED
#define MYSQL_TRANSLATE_INCLUDED

#include <my_global.h>
#include <my_sys.h>
#include <m_ctype.h>
#include <stdio.h>
#include <string>

/* Dump output helpers, for MariaDB and MySQL sources alike. */

#define EX_EOM 4                        /* the exit code for out of memory */

/* Print the message and exit; defined by the host. */
[[noreturn]] void die(int error, const char *reason, ...)
  ATTRIBUTE_FORMAT(printf, 2, 3);

/*
  s as a '' literal, escaped for cs, with each comment end as *\/: safe inside
  a version comment.
*/
std::string dump_literal(CHARSET_INFO *cs, const char *s);
/* 'user'@'host' */
std::string dump_account(CHARSET_INFO *cs, const char *user, const char *host);

/*
  Print a "# " comment line. CR/LF are folded: neither QUOTE() nor backticks
  escape them, and the rest of the line would run as SQL.
*/
void dump_warning(FILE *out, const char *fmt, ...) ATTRIBUTE_FORMAT(printf, 2, 3);

/* Translation of MySQL 5.7+ SHOW GRANTS / SHOW CREATE USER output. */

/* One SHOW GRANTS row of a MySQL account, see parse_mysql_grant() */
struct Mysql_grant
{
  const char *text;             /* the row, which must outlive this */
  bool revoke;                  /* a partial revoke, emitted as DENY */
  const char *on;               /* " ON <object>"; NULL: not a privilege grant */
  const char *on_end;           /* the end of the object */
  const char *grantee;          /* after " TO " / " FROM " */
  int grantee_len;              /* without " WITH GRANT OPTION" */
  bool with_opt;                /* WITH GRANT OPTION */
  bool global;                  /* ON *.* */
  bool translated;              /* privs has a dynamic privilege, renamed */
  DYNAMIC_STRING privs;         /* the MariaDB privileges */
  DYNAMIC_STRING dropped;       /* the privileges with no MariaDB equivalent */
};

void parse_mysql_grant(const char *row, Mysql_grant *g);
void free_mysql_grant(Mysql_grant *g);

/*
  MySQL keeps the grant option per dynamic privilege, MariaDB one per level.
  True if the account has ON *.* privileges WITH GRANT OPTION and a translated
  dynamic one without: then the option is dropped, or the account could grant
  the dynamic one.
*/
bool mysql_drop_global_option(const Mysql_grant *grants, size_t n);

/*
  Print the GRANT (or DENY for a revoke) with its "# WARNING" lines. A role
  grant (no ON) prints nothing: role grants are dumped separately.
  role_name, if not NULL, is the quoted role replacing the grantee: a MariaDB
  role has no host. False if the row is not understood (with a warning).
*/
bool emit_mysql_grant(const Mysql_grant *g, FILE *out, const char *role_name,
                      bool drop_global_option);

/*
  Return user_str (the SHOW CREATE USER text after "CREATE USER") with the
  REQUIRE values escaped: MySQL prints them as they are, so a quote would let
  the rest run as SQL. values are x509_subject, x509_issuer and ssl_cipher of
  mysql.user; REQUIRE is built from them. If the text after REQUIRE does not
  match them, the later clauses are replaced with ACCOUNT LOCK, and a
  "# WARNING" is printed. The text and the values must be in utf8mb4.
*/
std::string quote_mysql_require(CHARSET_INFO *cs, const char *user_str,
                                const char *const *values, FILE *out);

/*
  Translate user_str, the result of quote_mysql_require(), into stmt, and
  print a "# WARNING" for each dropped part.
*/
void translate_mysql_create_user(const char *user_str, FILE *out,
                                 DYNAMIC_STRING *stmt);

/*
  Translate the MySQL SHOW CREATE TABLE text create into res, and print a
  "# WARNING" for each part that changes meaning. MariaDB skips the version
  comments of MySQL 5.7+ and runs older ones: their attributes are translated
  or dropped.
  lat_first, if given, tells whether MySQL reads an SRID latitude first.
*/
void translate_mysql_create_table(const char *create, FILE *out,
                                  DYNAMIC_STRING *res,
                                  bool (*lat_first)(ulong srid)= NULL);

/* True if a MySQL SRS definition is geographic with latitude first */
bool mysql_srs_lat_first(const char *definition);

/*
  The sql_mode of a MySQL trigger, event or routine for MariaDB: MySQL rounds
  fractional seconds unless TIME_TRUNCATE_FRACTIONAL, MariaDB truncates unless
  TIME_ROUND_FRACTIONAL. ORACLE (MySQL 5.7) is dropped: its flags are listed
  beside it, and in MariaDB it means the PL/SQL parser.
*/
std::string translate_mysql_sql_mode(const char *mode);

#endif
