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

#include <my_global.h>
#include <my_sys.h>
#include "mysql_translate.h"
#include "mysql_roles.h"

#include <tap.h>
#include <string>

/*
  Inputs marked "captured" are SHOW GRANTS / SHOW CREATE USER output of
  a MySQL 26.7.0 or 5.7 server, the rest are hand-written edge cases.
*/

/* Run fn(out) and return what it wrote to out. */
template <class F> static std::string capture(F fn)
{
  FILE *f= tmpfile();
  if (!f)
  {
    diag("tmpfile() failed");
    return "<tmpfile() failed>";
  }
  fn(f);
  std::string res;
  char buf[512];
  size_t n;
  rewind(f);
  while ((n= fread(buf, 1, sizeof(buf), f)) > 0)
    res.append(buf, n);
  fclose(f);
  return res;
}

static void report(const char *name, bool pass, const std::string &out)
{
  ok(pass, "%s", name);
  if (!pass)
    diag("output:\n%s", out.c_str());
}

/*
  @CTX@ in expected is what a warning says about the statement: from " ON ",
  without the grant option, and the role.
*/
static std::string expand_ctx(const char *grant, const char *role_name,
                              const char *expected)
{
  std::string ctx= strstr(grant, " ON ") ? strstr(grant, " ON ") : "";
  static const std::string opt= " WITH GRANT OPTION";
  if (ctx.size() >= opt.size() &&
      ctx.compare(ctx.size() - opt.size(), opt.size(), opt) == 0)
    ctx.resize(ctx.size() - opt.size());
  if (role_name)
    ctx+= std::string(", role ") + role_name;
  std::string exp= expected;
  for (size_t at; (at= exp.find("@CTX@")) != std::string::npos; )
    exp.replace(at, 5, ctx);
  return exp;
}

static void check_grant(const char *name, const char *grant,
                        const char *expected, const char *role_name= NULL,
                        bool drop_global_option= false)
{
  bool understood= false;
  std::string out= capture([&](FILE *f)
  {
    Mysql_grant g;
    parse_mysql_grant(grant, &g);
    understood= emit_mysql_grant(&g, f, role_name, drop_global_option);
    free_mysql_grant(&g);
  });
  std::string exp= expand_ctx(grant, role_name, expected);
  report(name, out == exp &&
         understood == !strstr(expected, "unrecognized statement"), out);
}

/* The rows of one account, in the order SHOW GRANTS gives them */
static void check_drop_option(const char *name,
                              std::initializer_list<const char*> rows,
                              bool drop_global_option)
{
  Mysql_grant grants[8];
  size_t n= 0;
  std::string all;
  for (const char *row : rows)
  {
    parse_mysql_grant(row, &grants[n++]);
    all+= std::string(row) + "\n";
  }
  report(name, mysql_drop_global_option(grants, n) == drop_global_option, all);
  for (size_t i= 0; i < n; i++)
    free_mysql_grant(&grants[i]);
}

/* expected is the warnings, then the statement */
static void check_user(const char *name, const char *user_str,
                       const char *expected)
{
  DYNAMIC_STRING stmt;
  init_dynamic_string(&stmt, "", 256, 256);
  std::string out= capture([&](FILE *f)
    { translate_mysql_create_user(user_str, f, &stmt); });
  out+= std::string("CREATE USER") + stmt.str + ";\n";
  dynstr_free(&stmt);
  report(name, out == expected, out);
}

/* expected is the warnings, then the statement */
static void check_table(const char *name, const char *create,
                        const char *expected,
                        bool (*lat_first)(ulong)= NULL)
{
  DYNAMIC_STRING res;
  init_dynamic_string(&res, "", 256, 256);
  std::string out= capture([&](FILE *f)
    { translate_mysql_create_table(create, f, &res, lat_first); });
  out+= res.str;
  dynstr_free(&res);
  report(name, out == expected, out);
}

#define DROPPED(priv) \
  "# WARNING: dropped MySQL privilege(s) " priv \
  " (no MariaDB equivalent):@CTX@\n"
#define GRANT_OPT_DROPPED \
  "# WARNING: WITH GRANT OPTION dropped from a translated privilege: " \
  "MariaDB would make all global privileges of the account grantable:@CTX@\n"
#define OPT_DROPPED \
  "# WARNING: WITH GRANT OPTION dropped: MariaDB would let the account " \
  "grant its translated privileges, which MySQL did not:@CTX@\n"
#define DENY_NEEDS_13_1_1(ctx) \
  "# WARNING: a partial REVOKE is a DENY, which needs MariaDB 13.1.1:" ctx "\n"
#define POLICY_DROPPED(clause) \
  "# WARNING: password policy clause dropped (no MariaDB equivalent): " \
  clause "\n"
#define OPTION_DROPPED(clause) \
  "# WARNING: account option dropped (no MariaDB equivalent): " clause "\n"
#define AUTH_LOCKED(plugin) \
  "# WARNING: auth plugin '" plugin "' not shipped with MariaDB; user " \
  "created with no password and ACCOUNT LOCK - set a password and " \
  "ACCOUNT UNLOCK before login\n"

static void test_grant()
{
  check_grant("captured: dynamic privileges mapped or dropped",
    "GRANT AUDIT_ABORT_EXEMPT,AUTHENTICATION_POLICY_ADMIN,BACKUP_ADMIN,"
    "CLONE_ADMIN,CONNECTION_ADMIN,FIREWALL_EXEMPT,PERSIST_RO_VARIABLES_ADMIN,"
    "SESSION_VARIABLES_ADMIN,SYSTEM_USER,SYSTEM_VARIABLES_ADMIN "
    "ON *.* TO `mysql.session`@`localhost`",
    DROPPED("AUDIT_ABORT_EXEMPT, AUTHENTICATION_POLICY_ADMIN, "
            "BACKUP_ADMIN, CLONE_ADMIN, FIREWALL_EXEMPT, "
            "PERSIST_RO_VARIABLES_ADMIN, SESSION_VARIABLES_ADMIN, "
            "SYSTEM_USER, SYSTEM_VARIABLES_ADMIN")
    "GRANT CONNECTION ADMIN ON *.* TO `mysql.session`@`localhost`;\n");

  check_grant("captured: static privileges are kept",
    "GRANT SHUTDOWN, SUPER ON *.* TO `mysql.session`@`localhost`",
    "GRANT SHUTDOWN, SUPER ON *.* TO `mysql.session`@`localhost`;\n");

  check_grant("unlisted dynamic privilege is dropped",
    "GRANT MANAGE_DATA_MASKING_POLICY,SELECT ON *.* TO `u`@`h`",
    DROPPED("MANAGE_DATA_MASKING_POLICY")
    "GRANT SELECT ON *.* TO `u`@`h`;\n");

  check_grant("two privileges mapped to one are deduplicated",
    "GRANT BINLOG_ADMIN,REPLICATION_APPLIER ON *.* TO `u`@`h`",
    "GRANT BINLOG REPLAY, BINLOG ADMIN ON *.* TO `u`@`h`;\n");

  check_grant("privileges whose MariaDB counterpart is wider are dropped",
    "GRANT ALLOW_NONEXISTENT_DEFINER,SERVICE_CONNECTION_ADMIN,SET_ANY_DEFINER "
    "ON *.* TO `u`@`h`",
    DROPPED("ALLOW_NONEXISTENT_DEFINER, SERVICE_CONNECTION_ADMIN")
    "GRANT SET USER ON *.* TO `u`@`h`;\n");

  check_grant("SET_USER_ID and SET_ANY_DEFINER give one SET USER",
    "GRANT SET_ANY_DEFINER,SET_USER_ID ON *.* TO `u`@`h`",
    "GRANT SET USER ON *.* TO `u`@`h`;\n");

  check_grant("REPLICATION SLAVE is not taken for REPLICATION SLAVE ADMIN",
    "GRANT REPLICATION SLAVE, REPLICATION_SLAVE_ADMIN ON *.* TO `u`@`h`",
    "GRANT REPLICATION SLAVE, REPLICATION SLAVE ADMIN ON *.* TO `u`@`h`;\n");

  check_grant("a privilege MariaDB does not know is dropped, a column list is kept",
    "GRANT SELECT (a, b), CREATE TABLESPACE, FOO BAR ON `d`.`t` TO `u`@`h`",
    DROPPED("FOO BAR")
    "GRANT SELECT (a, b), CREATE TABLESPACE ON `d`.`t` TO `u`@`h`;\n");

  check_grant("grant option of a translated privilege is dropped",
    "GRANT BINLOG_ADMIN ON *.* TO `u`@`h` WITH GRANT OPTION",
    GRANT_OPT_DROPPED
    "GRANT BINLOG REPLAY, BINLOG ADMIN ON *.* TO `u`@`h`;\n");

  check_grant("grant option of a translated privilege on a role grantee",
    "GRANT BINLOG_ADMIN ON *.* TO `r1`@`%` WITH GRANT OPTION",
    GRANT_OPT_DROPPED
    "GRANT BINLOG REPLAY, BINLOG ADMIN ON *.* TO `r1`;\n", "`r1`");

  check_grant("REPLICATION_SLAVE_ADMIN, SHOW_ROUTINE and SET_ANY_DEFINER map",
    "GRANT REPLICATION_SLAVE_ADMIN,SHOW_ROUTINE,SET_ANY_DEFINER,"
    "CONNECTION_ADMIN,REPLICATION_APPLIER ON *.* TO `u`@`h`",
    "GRANT REPLICATION SLAVE ADMIN, SHOW CREATE ROUTINE, "
    "SET USER, CONNECTION ADMIN, BINLOG REPLAY ON *.* TO `u`@`h`;\n");

  check_grant("SHOW_ROUTINE alone maps",
    "GRANT SHOW_ROUTINE ON *.* TO `u`@`h` WITH GRANT OPTION",
    GRANT_OPT_DROPPED
    "GRANT SHOW CREATE ROUTINE ON *.* TO `u`@`h`;\n");

  check_grant("grant option of a static privilege survives a dropped one",
    "GRANT SELECT, CREATE ROLE ON *.* TO `u`@`h` WITH GRANT OPTION",
    DROPPED("CREATE ROLE")
    "GRANT SELECT ON *.* TO `u`@`h` WITH GRANT OPTION;\n");

  check_grant("column list is one privilege",
    "GRANT SELECT (a, b), BACKUP_ADMIN ON `d`.`t` TO `u`@`h`",
    DROPPED("BACKUP_ADMIN")
    "GRANT SELECT (a, b) ON `d`.`t` TO `u`@`h`;\n");

  check_grant("role grant is skipped", "GRANT `r1`@`%` TO `u`@`%`", "");

  check_grant("nothing left to grant",
    "GRANT BACKUP_ADMIN ON *.* TO `u`@`h`", DROPPED("BACKUP_ADMIN"));

  check_grant("backtick name ending in a backslash",
    "GRANT SELECT ON `a\\`.* TO `u`@`h`",
    "GRANT SELECT ON `a\\`.* TO `u`@`h`;\n");

  check_grant("role grantee loses its host",
    "GRANT SELECT ON `d`.* TO `r1`@`%`",
    "GRANT SELECT ON `d`.* TO `r1`;\n", "`r1`");

  check_grant("long GRANT",
    ("GRANT SELECT ON `" + std::string(1100, 'd') + "`.* TO `r1`@`%`").c_str(),
    ("GRANT SELECT ON `" + std::string(1100, 'd') + "`.* TO `r1`;\n").c_str(),
    "`r1`");

  check_grant("role grantee with GRANT OPTION and USAGE",
    "GRANT USAGE ON *.* TO `r1`@`%` WITH GRANT OPTION",
    "GRANT USAGE ON *.* TO `r1` WITH GRANT OPTION;\n", "`r1`");

  check_grant("comment terminator in an identifier needs no care",
    "GRANT SELECT ON `d*/x`.* TO `u`@`h`",
    "GRANT SELECT ON `d*/x`.* TO `u`@`h`;\n");

  check_grant("a statement with no grantee is warned about",
    "GRANT SELECT ON `d`.*",
    "# WARNING: unrecognized statement ignored: GRANT SELECT ON `d`.*\n");

  /* drop_global_option: the account also has a mapped privilege without it */
  check_grant("global option dropped: static grant",
    "GRANT SELECT ON *.* TO `u`@`h` WITH GRANT OPTION",
    OPT_DROPPED "GRANT SELECT ON *.* TO `u`@`h`;\n", NULL, true);

  check_grant("global option dropped: USAGE",
    "GRANT USAGE ON *.* TO `u`@`h` WITH GRANT OPTION",
    OPT_DROPPED "GRANT USAGE ON *.* TO `u`@`h`;\n", NULL, true);

  check_grant("global option dropped: with a dropped privilege",
    "GRANT SELECT, CREATE ROLE ON *.* TO `u`@`h` WITH GRANT OPTION",
    DROPPED("CREATE ROLE")
    OPT_DROPPED "GRANT SELECT ON *.* TO `u`@`h`;\n", NULL, true);

  check_grant("global option dropped: role grantee",
    "GRANT SELECT ON *.* TO `r1`@`%` WITH GRANT OPTION",
    OPT_DROPPED "GRANT SELECT ON *.* TO `r1`;\n", "`r1`", true);

  check_grant("global option dropped: a mapped line says why",
    "GRANT BINLOG_ADMIN ON *.* TO `u`@`h` WITH GRANT OPTION",
    GRANT_OPT_DROPPED
    "GRANT BINLOG REPLAY, BINLOG ADMIN ON *.* TO `u`@`h`;\n", NULL, true);

  check_grant("global option dropped: not at database level",
    "GRANT SELECT ON `d`.* TO `u`@`h` WITH GRANT OPTION",
    "GRANT SELECT ON `d`.* TO `u`@`h` WITH GRANT OPTION;\n", NULL, true);
}

static void test_drop_option()
{
  check_drop_option("static option, mapped without it",
    {"GRANT SELECT ON *.* TO `u`@`h` WITH GRANT OPTION",
     "GRANT CONNECTION_ADMIN ON *.* TO `u`@`h`"}, true);
  check_drop_option("the other order",
    {"GRANT CONNECTION_ADMIN ON *.* TO `u`@`h`",
     "GRANT SELECT ON *.* TO `u`@`h` WITH GRANT OPTION"}, true);
  check_drop_option("USAGE with the option, mapped without it",
    {"GRANT USAGE ON *.* TO `u`@`h` WITH GRANT OPTION",
     "GRANT CONNECTION_ADMIN ON *.* TO `u`@`h`"}, true);
  check_drop_option("static option, mapped with it",
    {"GRANT SELECT ON *.* TO `u`@`h` WITH GRANT OPTION",
     "GRANT CONNECTION_ADMIN ON *.* TO `u`@`h` WITH GRANT OPTION"}, false);
  check_drop_option("no option at all",
    {"GRANT SELECT ON *.* TO `u`@`h`",
     "GRANT CONNECTION_ADMIN ON *.* TO `u`@`h`"}, false);
  check_drop_option("option at database level",
    {"GRANT SELECT ON `d`.* TO `u`@`h` WITH GRANT OPTION",
     "GRANT CONNECTION_ADMIN ON *.* TO `u`@`h`"}, false);
  check_drop_option("only dropped privileges with the option",
    {"GRANT BACKUP_ADMIN ON *.* TO `u`@`h` WITH GRANT OPTION",
     "GRANT CONNECTION_ADMIN ON *.* TO `u`@`h`"}, false);
  check_drop_option("role grant and REVOKE do not count",
    {"GRANT `r1`@`%` TO `u`@`h` WITH ADMIN OPTION",
     "REVOKE SELECT ON `d`.* FROM `u`@`h`",
     "GRANT CONNECTION_ADMIN ON *.* TO `u`@`h`"}, false);
}

static void check_revoke(const char *name, const char *revoke,
                         const char *role_name, const char *expected)
{
  bool understood= false;
  std::string out= capture([&](FILE *f)
  {
    Mysql_grant g;
    parse_mysql_grant(revoke, &g);
    understood= emit_mysql_grant(&g, f, role_name, false);
    free_mysql_grant(&g);
  });
  report(name, out == expected &&
         understood == !strstr(expected, "unrecognized statement"), out);
}

static void test_revoke()
{
  check_revoke("partial REVOKE is a DENY",
    "REVOKE INSERT ON `d\nx`.* FROM `u`@`h`", NULL,
    DENY_NEEDS_13_1_1(" ON `d x`.* FROM `u`@`h`")
    "DENY INSERT ON `d\nx`.* TO `u`@`h`;\n");

  check_revoke("role grantee replaced, unknown privilege dropped",
    "REVOKE INSERT, BACKUP_ADMIN ON `d`.* FROM `r`@`%`", "`r_0001`",
    "# WARNING: dropped MySQL privilege(s) BACKUP_ADMIN (no MariaDB "
    "equivalent): ON `d`.* FROM `r`@`%`, role `r_0001`\n"
    DENY_NEEDS_13_1_1(" ON `d`.* FROM `r`@`%`, role `r_0001`")
    "DENY INSERT ON `d`.* TO `r_0001`;\n");

  check_revoke("comment terminator in an identifier is kept",
    "REVOKE INSERT ON `d*/x`.* FROM `u`@`h`", NULL,
    DENY_NEEDS_13_1_1(" ON `d*/x`.* FROM `u`@`h`")
    "DENY INSERT ON `d*/x`.* TO `u`@`h`;\n");

  check_revoke("nothing left to DENY",
    "REVOKE BACKUP_ADMIN ON `d`.* FROM `u`@`h`", NULL,
    "# WARNING: dropped MySQL privilege(s) BACKUP_ADMIN (no MariaDB "
    "equivalent): ON `d`.* FROM `u`@`h`\n");

  check_revoke("malformed REVOKE is ignored", "REVOKE INSERT `d`.*", NULL,
    "# WARNING: unrecognized statement ignored: REVOKE INSERT `d`.*\n");
}

static void test_create_user()
{
  check_user("captured: clauses without MariaDB equivalent are dropped",
    " `root`@`localhost` IDENTIFIED WITH 'caching_sha2_password' REQUIRE NONE "
    "PASSWORD EXPIRE DEFAULT ACCOUNT UNLOCK PASSWORD HISTORY DEFAULT "
    "PASSWORD REUSE INTERVAL DEFAULT PASSWORD REQUIRE CURRENT DEFAULT",
    "CREATE USER `root`@`localhost` IDENTIFIED WITH 'caching_sha2_password' "
    "REQUIRE NONE PASSWORD EXPIRE DEFAULT ACCOUNT UNLOCK;\n");

  check_user("captured: locked account keeps ACCOUNT LOCK",
    " `mysql.session`@`localhost` IDENTIFIED WITH 'caching_sha2_password' "
    "AS '$A$005$THISISACOMBINATIONOFINVALIDSALTANDPASSWORDTHATMUSTNEVERBRBEUSED' "
    "REQUIRE NONE PASSWORD EXPIRE DEFAULT ACCOUNT LOCK PASSWORD HISTORY DEFAULT "
    "PASSWORD REUSE INTERVAL DEFAULT PASSWORD REQUIRE CURRENT DEFAULT",
    "CREATE USER `mysql.session`@`localhost` IDENTIFIED WITH "
    "'caching_sha2_password' AS "
    "'$A$005$THISISACOMBINATIONOFINVALIDSALTANDPASSWORDTHATMUSTNEVERBRBEUSED' "
    "REQUIRE NONE PASSWORD EXPIRE DEFAULT ACCOUNT LOCK;\n");

  check_user("captured: auth_socket is unix_socket",
    " `root`@`localhost` IDENTIFIED WITH 'auth_socket' REQUIRE NONE "
    "PASSWORD EXPIRE DEFAULT ACCOUNT UNLOCK",
    "CREATE USER `root`@`localhost` IDENTIFIED WITH 'unix_socket' "
    "REQUIRE NONE PASSWORD EXPIRE DEFAULT ACCOUNT UNLOCK;\n");

  check_user("auth_socket keeps the OS user",
    " `u`@`localhost` IDENTIFIED WITH 'auth_socket' AS 'osuser' REQUIRE NONE",
    "CREATE USER `u`@`localhost` IDENTIFIED WITH 'unix_socket' AS 'osuser' "
    "REQUIRE NONE;\n");

  check_user("unsupported plugin: IDENTIFIED dropped, account locked",
    " `u`@`h` IDENTIFIED WITH 'sha256_password' AS 'x' REQUIRE NONE "
    "PASSWORD EXPIRE DEFAULT ACCOUNT UNLOCK",
    AUTH_LOCKED("sha256_password")
    "CREATE USER `u`@`h` REQUIRE NONE PASSWORD EXPIRE DEFAULT ACCOUNT LOCK;\n");

  check_user("unsupported plugin without an ACCOUNT clause",
    " `u`@`h` IDENTIFIED WITH 'sha256_password' AS 'x'",
    AUTH_LOCKED("sha256_password")
    "CREATE USER `u`@`h` ACCOUNT LOCK;\n");

  check_user("second authentication factor is dropped",
    " `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' AND IDENTIFIED "
    "WITH 'authentication_ldap_simple' AS 'x' REQUIRE NONE",
    "# WARNING: additional authentication factor 'authentication_ldap_simple' "
    "dropped: MariaDB cannot require it\n"
    "CREATE USER `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' "
    "REQUIRE NONE;\n");

  check_user("second factor with a supported plugin is warned about",
    " `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' AND IDENTIFIED "
    "WITH 'mysql_native_password' AS 'h2' REQUIRE NONE",
    "# WARNING: additional authentication factor 'mysql_native_password' "
    "dropped: MariaDB cannot require it\n"
    "CREATE USER `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' "
    "REQUIRE NONE;\n");

  check_user("newline in a plugin name is folded",
    " `u`@`h` IDENTIFIED WITH 'bad\nDROP USER x;\nplug' AS 'x'",
    AUTH_LOCKED("bad DROP USER x; plug")
    "CREATE USER `u`@`h` ACCOUNT LOCK;\n");

  {
    std::string name(700, 'p');
    check_user("long plugin name keeps the warning on its own line",
      (" `u`@`h` IDENTIFIED WITH '" + name + "' AS 'x'").c_str(),
      ("# WARNING: auth plugin '" + name + "' not shipped with MariaDB; user "
       "created with no password and ACCOUNT LOCK - set a password and "
       "ACCOUNT UNLOCK before login\n"
       "CREATE USER `u`@`h` ACCOUNT LOCK;\n").c_str());
  }

  check_user("dropped clauses around kept ones",
    " `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' COMMENT 'c' "
    "FAILED_LOGIN_ATTEMPTS 3 REQUIRE SSL PASSWORD EXPIRE DEFAULT ACCOUNT UNLOCK "
    "PASSWORD REQUIRE CURRENT DEFAULT PASSWORD_LOCK_TIME 2 ATTRIBUTE '{}'",
    OPTION_DROPPED("COMMENT 'c'")
    OPTION_DROPPED("FAILED_LOGIN_ATTEMPTS 3")
    OPTION_DROPPED("PASSWORD_LOCK_TIME 2")
    OPTION_DROPPED("ATTRIBUTE '{}'")
    "CREATE USER `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' "
    "REQUIRE SSL PASSWORD EXPIRE DEFAULT ACCOUNT UNLOCK;\n");

  check_user("captured from 5.7: native password and policy are kept",
    " `u`@`h` IDENTIFIED WITH 'mysql_native_password' AS '*ABC' REQUIRE "
    "SUBJECT '/C=SE' ISSUER '/C=SE' CIPHER 'AES256-SHA' WITH "
    "MAX_QUERIES_PER_HOUR 10 PASSWORD EXPIRE INTERVAL 30 DAY ACCOUNT UNLOCK",
    "CREATE USER `u`@`h` IDENTIFIED WITH 'mysql_native_password' AS '*ABC' "
    "REQUIRE SUBJECT '/C=SE' ISSUER '/C=SE' CIPHER 'AES256-SHA' WITH "
    "MAX_QUERIES_PER_HOUR 10 PASSWORD EXPIRE INTERVAL 30 DAY ACCOUNT UNLOCK;\n");

  check_user("keyword inside a quoted name is not a clause",
    " `x REQUIRE y`@`h` REQUIRE SSL",
    "CREATE USER `x REQUIRE y`@`h` REQUIRE SSL;\n");

  check_user("escaped quote inside the hash",
    " `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS '$A$005$x\\'y REQUIRE "
    "z' PASSWORD HISTORY DEFAULT",
    "CREATE USER `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS "
    "'$A$005$x\\'y REQUIRE z';\n");

  check_user("non-default password policy clauses are warned about",
    " `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' "
    "PASSWORD HISTORY 5 PASSWORD REUSE INTERVAL 30 DAY "
    "PASSWORD REQUIRE CURRENT OPTIONAL",
    POLICY_DROPPED("PASSWORD HISTORY 5")
    POLICY_DROPPED("PASSWORD REUSE INTERVAL 30 DAY")
    POLICY_DROPPED("PASSWORD REQUIRE CURRENT OPTIONAL")
    "CREATE USER `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1';\n");

  check_user("account options are warned about",
    " `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' "
    "FAILED_LOGIN_ATTEMPTS 3 PASSWORD_LOCK_TIME UNBOUNDED COMMENT 'a\nb' "
    "ATTRIBUTE '{\"x\": 1}'",
    OPTION_DROPPED("FAILED_LOGIN_ATTEMPTS 3")
    OPTION_DROPPED("PASSWORD_LOCK_TIME UNBOUNDED")
    OPTION_DROPPED("COMMENT 'a b'")
    OPTION_DROPPED("ATTRIBUTE '{\"x\": 1}'")
    "CREATE USER `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1';\n");

  check_user("zero values are the absence of a policy",
    " `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' "
    "PASSWORD HISTORY 0 PASSWORD REUSE INTERVAL 0 DAY "
    "FAILED_LOGIN_ATTEMPTS 0 PASSWORD_LOCK_TIME 0",
    "CREATE USER `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1';\n");

  check_user("a value starting with 0 is a policy",
    " `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' "
    "PASSWORD HISTORY 05",
    POLICY_DROPPED("PASSWORD HISTORY 05")
    "CREATE USER `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1';\n");

  check_user("bare PASSWORD REQUIRE CURRENT is warned about",
    " `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' "
    "PASSWORD REQUIRE CURRENT",
    POLICY_DROPPED("PASSWORD REQUIRE CURRENT")
    "CREATE USER `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1';\n");

  check_user("unsupported first plugin and a second factor",
    " `u`@`h` IDENTIFIED WITH 'sha256_password' AS 'x' AND IDENTIFIED WITH "
    "'caching_sha2_password' AS 'y' REQUIRE NONE",
    AUTH_LOCKED("sha256_password")
    "# WARNING: additional authentication factor 'caching_sha2_password' "
    "dropped: MariaDB cannot require it\n"
    "CREATE USER `u`@`h` REQUIRE NONE ACCOUNT LOCK;\n");

  check_user("DEFAULT ROLE is dropped",
    " `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' DEFAULT ROLE "
    "`r`@`%` REQUIRE NONE",
    "CREATE USER `u`@`h` IDENTIFIED WITH 'caching_sha2_password' AS 'h1' "
    "REQUIRE NONE;\n");
}

static CHARSET_INFO *const cs= &my_charset_utf8mb4_general_ci;

struct Require { const char *subject, *issuer, *cipher; };

/* expected is the warnings, then the text; NULL: user_str is not changed */
static void check_require(const char *name, const char *user_str,
                          const Require &require, const char *expected= NULL)
{
  const char *const values[]= {require.subject, require.issuer,
                               require.cipher};
  std::string res;
  std::string out= capture([&](FILE *f)
    { res= quote_mysql_require(cs, user_str, values, f); });
  out+= res;
  report(name, out == (expected ? expected : user_str), out);
}

#define REQUIRE_LOCKED(text) \
  "# WARNING: SHOW CREATE USER does not match mysql.user: REQUIRE is from " \
  "mysql.user, the clauses after it are dropped; user created with ACCOUNT " \
  "LOCK - compare it with the source before ACCOUNT UNLOCK:" text "\n" \
  text " ACCOUNT LOCK"
#define TAIL " PASSWORD EXPIRE DEFAULT ACCOUNT UNLOCK"

static void test_require()
{
  check_require("REQUIRE NONE is kept",
    " `u`@`h` IDENTIFIED WITH 'p' REQUIRE NONE" TAIL, {"", "", ""});
  check_require("REQUIRE X509 with limits is kept",
    " `u`@`h` REQUIRE X509 WITH MAX_USER_CONNECTIONS 3" TAIL, {"", "", ""});
  check_require("plain values are kept",
    " `u`@`h` REQUIRE SUBJECT '/CN=a' ISSUER '/CN=b' CIPHER 'c'" TAIL,
    {"/CN=a", "/CN=b", "c"});

  check_require("captured: quotes and backslashes are escaped",
    " `q1`@`localhost` IDENTIFIED WITH 'caching_sha2_password' REQUIRE "
    "SUBJECT 'a'b\\c' ISSUER 'i\"'x' CIPHER 'c'd'" TAIL,
    {"a'b\\c", "i\"'x", "c'd"},
    " `q1`@`localhost` IDENTIFIED WITH 'caching_sha2_password' REQUIRE "
    "SUBJECT 'a\\'b\\\\c' ISSUER 'i\\\"\\'x' CIPHER 'c\\'d'" TAIL);
  check_require("captured from 5.7: a newline is escaped",
    " 'q3'@'localhost' REQUIRE SUBJECT 'line\nbreak'" TAIL,
    {"line\nbreak", "", ""},
    " 'q3'@'localhost' REQUIRE SUBJECT 'line\\nbreak'" TAIL);
  check_require("a statement in a value stays in it",
    " `u`@`h` REQUIRE ISSUER 'x'; DROP DATABASE d; -- '" TAIL,
    {"", "x'; DROP DATABASE d; -- ", ""},
    " `u`@`h` REQUIRE ISSUER 'x\\'; DROP DATABASE d; -- '" TAIL);
  check_require("clauses in a value stay in it",
    " `u`@`h` REQUIRE SUBJECT 'x' PASSWORD EXPIRE NEVER '' ISSUER 'y'" TAIL,
    {"x' PASSWORD EXPIRE NEVER '", "y", ""},
    " `u`@`h` REQUIRE SUBJECT 'x\\' PASSWORD EXPIRE NEVER \\'' ISSUER 'y'" TAIL);
  check_require("REQUIRE in the names is not the clause",
    " `a REQUIRE SUBJECT 'x`@`h` IDENTIFIED WITH 'p' AS 'o\\' REQUIRE ' "
    "REQUIRE NONE" TAIL, {"", "", ""});

  check_require("captured: an empty value",
    " `q2`@`localhost` REQUIRE ISSUER ''" TAIL, {"", "", ""},
    " `q2`@`localhost` REQUIRE X509" TAIL);
  check_require("captured: an empty value after FLUSH PRIVILEGES",
    " `q2`@`localhost` REQUIRE" TAIL, {"", "", ""},
    " `q2`@`localhost` REQUIRE X509" TAIL);

  check_require("a value truncated in mysql.user",
    " `u`@`h` REQUIRE SUBJECT 'a' PASSWORD EXPIRE; DROP DATABASE d; -- '" TAIL,
    {"a", "", ""},
    REQUIRE_LOCKED(" `u`@`h` REQUIRE SUBJECT 'a'"));
  check_require("a truncated value with clauses and a literal",
    " `u`@`h` REQUIRE SUBJECT 'a' PASSWORD EXPIRE NEVER ATTRIBUTE '" "'" TAIL
    " ATTRIBUTE '{}'",
    {"a", "", ""},
    REQUIRE_LOCKED(" `u`@`h` REQUIRE SUBJECT 'a'"));
  check_require("a truncated value that leaves a literal open",
    " `u`@`h` REQUIRE SUBJECT 'a' PASSWORD EXPIRE NEVER'" TAIL,
    {"a", "", ""},
    REQUIRE_LOCKED(" `u`@`h` REQUIRE SUBJECT 'a'"));
  check_require("a value changed in mysql.user",
    " `u`@`h` REQUIRE SUBJECT 'old'" TAIL, {"it's new", "", ""},
    REQUIRE_LOCKED(" `u`@`h` REQUIRE SUBJECT 'it\\'s new'"));
  check_require("a value removed from mysql.user",
    " `u`@`h` REQUIRE SUBJECT 'old'" TAIL, {NULL, NULL, NULL},
    REQUIRE_LOCKED(" `u`@`h` REQUIRE X509"));
  check_require("8.0 password clauses and a quote in an attribute",
    " `u`@`h` REQUIRE CIPHER 'c'" TAIL " PASSWORD HISTORY DEFAULT PASSWORD "
    "REUSE INTERVAL DEFAULT PASSWORD REQUIRE CURRENT DEFAULT "
    "ATTRIBUTE '{\"k\": \"it\\'s\"}'", {"", "", "c"});
}

static void check_name(Mysql_roles &roles, const char *base, bool plain_ok,
                       const std::string &expected, const char *name)
{
  std::string got= roles.unique_name(base, plain_ok);
  ok(got == expected, "%s", name);
  if (got != expected)
    diag("got %s, expected %s", got.c_str(), expected.c_str());
}

static void test_role_names()
{
  Mysql_roles r(cs);
  check_name(r, "foo", true, "foo", "a free name is used as it is");
  check_name(r, "foo", true, "foo_0001", "a taken name gets a suffix");
  check_name(r, "bar", false, "bar_0002", "a name with a host gets a suffix");
  check_name(r, "PUBLIC", true, "PUBLIC_0003", "PUBLIC is never used");
  check_name(r, "public", true, "public_0004", "public is never used");
  check_name(r, "None", true, "None_0005", "NONE is never used, any case");

  /* The counter skips a name that is taken */
  check_name(r, "a_0007", true, "a_0007", "a suffixed name can be free");
  check_name(r, "a", true, "a", "a is free");
  check_name(r, "a", true, "a_0006", "a is taken, the counter goes on");
  check_name(r, "a", true, "a_0008", "the counter skips a taken a_0007");

  check_name(r, "mariadb_dump_import_role", true,
             "mariadb_dump_import_role_0009", "the import role is taken");
}

static void test_roles()
{
  Mysql_roles r(cs);
  ok(dump_literal(cs, "a'b\\c*/d\ne") == "'a\\'b\\\\c*\\/d\\ne'",
     "a quote, a backslash and a newline are escaped, and a comment end");
  ok(dump_account(cs, "u'", "h") == "'u\\''@'h'", "an account is quoted");

  r.add("u", "%", false, false);
  r.add("v", "h1", true, true);
  /* Added before the role it could take the name of */
  r.add("Public", "%", false, true);
  r.add("Public_0001", "%", false, true);
  r.name_roles();
  ok(r.count() == 4, "four roles added");
  const Mysql_role *u= r.find("u", "%");
  ok(u && !u->renamed && std::string(u->name) == "'u'" &&
     std::string(u->account) == "'u'@'%'" && !u->mandatory && !u->locked,
     "a role of host %% keeps the user name");
  const Mysql_role *v= r.find("v", "h1");
  ok(v && v->renamed && std::string(v->name) == "'v_0001'" &&
     std::string(v->account) == "'v'@'h1'" && v->mandatory && v->locked,
     "a role of another host is renamed");
  ok(!r.find("u", "h1"), "an account that is no role is not found");
  const Mysql_role *p= r.find("Public", "%");
  const Mysql_role *p1= r.find("Public_0001", "%");
  ok(p && p1 && std::string(p->name) == "'Public_0002'" &&
     std::string(p1->name) == "'Public_0001'" && !p1->renamed,
     "a plain name is not taken by a generated one");

  ok(std::string(r.default_roles_name("w")) == "'w_default_roles'",
     "the role of several default roles");
  ok(std::string(r.default_roles_name("w")) == "'w_default_roles_0003'",
     "it is renamed if taken");
}

static void test_emit()
{
  std::string out= capture([](FILE *f)
    { dump_warning(f, "a %s b", "x\ny\rz"); });
  ok(out == "# a x y z b\n", "CR/LF are folded in a comment warning");

  out= capture([](FILE *f)
    { dump_warning(f, "%s", std::string(3000, 'x').c_str()); });
  ok(out == "# " + std::string(3000, 'x') + "\n",
     "a long comment warning is not truncated");

  ok(dump_literal(cs, "a*/b*/") == "'a*\\/b*\\/'", "comment ends are escaped");
  ok(dump_literal(&my_charset_latin1, "*\\/") == "'*\\\\/'",
     "an escaped slash is no comment end");
}

[[noreturn]] void die(int error, const char *reason, ...)
{
  va_list args;
  va_start(args, reason);
  vfprintf(stderr, reason, args);
  va_end(args);
  fputc('\n', stderr);
  exit(error);
}

/* Inputs are SHOW CREATE TABLE output of MySQL 26.7.0, or hand-written */
static void test_create_table()
{
  check_table("generated invisible primary key",
    "CREATE TABLE `g` (\n"
    "  `my_row_id` bigint unsigned NOT NULL AUTO_INCREMENT /*!80023 INVISIBLE */,\n"
    "  `a` int DEFAULT NULL,\n"
    "  PRIMARY KEY (`my_row_id`)\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci",
    "CREATE TABLE `g` (\n"
    "  `my_row_id` bigint unsigned NOT NULL AUTO_INCREMENT INVISIBLE,\n"
    "  `a` int DEFAULT NULL,\n"
    "  PRIMARY KEY (`my_row_id`)\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci");

  check_table("invisible columns",
    "CREATE TABLE `iv` (\n"
    "  `id` int NOT NULL,\n"
    "  `a` int DEFAULT NULL /*!80023 INVISIBLE */,\n"
    "  `b` int NOT NULL /*!80023 INVISIBLE */,\n"
    "  `c` int NOT NULL DEFAULT '3' /*!80023 INVISIBLE */,\n"
    "  `d` varchar(10) DEFAULT NULL /*!80023 INVISIBLE */ COMMENT 'x, INVISIBLE',\n"
    "  `e` int GENERATED ALWAYS AS ((`id` + 1)) VIRTUAL /*!80023 INVISIBLE */,\n"
    "  PRIMARY KEY (`id`)\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci",
    "# WARNING: column `b` of table `iv` is visible: an invisible NOT NULL "
    "column needs a DEFAULT in MariaDB\n"
    "CREATE TABLE `iv` (\n"
    "  `id` int NOT NULL,\n"
    "  `a` int DEFAULT NULL INVISIBLE,\n"
    "  `b` int NOT NULL,\n"
    "  `c` int NOT NULL DEFAULT '3' INVISIBLE,\n"
    "  `d` varchar(10) DEFAULT NULL INVISIBLE COMMENT 'x, INVISIBLE',\n"
    "  `e` int GENERATED ALWAYS AS ((`id` + 1)) VIRTUAL INVISIBLE,\n"
    "  PRIMARY KEY (`id`)\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci");

  check_table("invisible indexes",
    "CREATE TABLE `ix` (\n"
    "  `a` int DEFAULT NULL,\n"
    "  `b` int DEFAULT NULL,\n"
    "  `k,y` int DEFAULT NULL,\n"
    "  UNIQUE KEY `i2` (`b`) COMMENT 'c' /*!80000 INVISIBLE */,\n"
    "  KEY `i1` (`a`) /*!80000 INVISIBLE */,\n"
    "  KEY `i3` (`k,y`) COMMENT 'INVISIBLE'\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci",
    "CREATE TABLE `ix` (\n"
    "  `a` int DEFAULT NULL,\n"
    "  `b` int DEFAULT NULL,\n"
    "  `k,y` int DEFAULT NULL,\n"
    "  UNIQUE KEY `i2` (`b`) COMMENT 'c' IGNORED,\n"
    "  KEY `i1` (`a`) IGNORED,\n"
    "  KEY `i3` (`k,y`) COMMENT 'INVISIBLE'\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci");

  check_table("invisible FULLTEXT and SPATIAL indexes",
    "CREATE TABLE `ixf` (\n"
    "  `t` text,\n"
    "  SPATIAL KEY `sp` (`p`) /*!80000 INVISIBLE */,\n"
    "  FULLTEXT KEY `ft` (`t`) /*!80000 INVISIBLE */\n"
    ") ENGINE=InnoDB",
    "CREATE TABLE `ixf` (\n"
    "  `t` text,\n"
    "  SPATIAL KEY `sp` (`p`) IGNORED,\n"
    "  FULLTEXT KEY `ft` (`t`) IGNORED\n"
    ") ENGINE=InnoDB");

  check_table("SRID",
    "CREATE TABLE `sr` (\n"
    "  `id` int NOT NULL,\n"
    "  `p` point NOT NULL /*!80003 SRID 4326 */,\n"
    "  `q` geometry /*!80003 SRID 0 */ DEFAULT NULL,\n"
    "  `r` point /*!80003 SRID 4326 */ DEFAULT NULL COMMENT 'p',\n"
    "  PRIMARY KEY (`id`),\n"
    "  SPATIAL KEY `p` (`p`)\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci",
    "CREATE TABLE `sr` (\n"
    "  `id` int NOT NULL,\n"
    "  `p` point REF_SYSTEM_ID=4326 NOT NULL,\n"
    "  `q` geometry REF_SYSTEM_ID=0 DEFAULT NULL,\n"
    "  `r` point REF_SYSTEM_ID=4326 DEFAULT NULL COMMENT 'p',\n"
    "  PRIMARY KEY (`id`),\n"
    "  SPATIAL KEY `p` (`p`)\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci");

  check_table("SRID of an invisible column",
    "CREATE TABLE `a` (\n"
    "  `p` point NOT NULL /*!80003 SRID 4326 */ DEFAULT (point(0,0)) /*!80023 INVISIBLE */\n"
    ") ENGINE=InnoDB",
    "CREATE TABLE `a` (\n"
    "  `p` point REF_SYSTEM_ID=4326 NOT NULL DEFAULT (point(0,0)) INVISIBLE\n"
    ") ENGINE=InnoDB");

  check_table("SRID above INT_MAX32",
    "CREATE TABLE `b` (\n"
    "  `p` point /*!80003 SRID 2147483647 */ DEFAULT NULL,\n"
    "  `q` point /*!80003 SRID 2147483648 */ DEFAULT NULL\n"
    ") ENGINE=InnoDB",
    "# WARNING: SRID 2147483648 of column `q` of table `b` dropped: "
    "MariaDB takes at most 2147483647\n"
    "CREATE TABLE `b` (\n"
    "  `p` point REF_SYSTEM_ID=2147483647 DEFAULT NULL,\n"
    "  `q` point DEFAULT NULL\n"
    ") ENGINE=InnoDB");

  check_table("SRID with no type before it",
    "CREATE TABLE `m` (\n"
    "  `p` /*!80003 SRID 1 */\n"
    ") ENGINE=InnoDB",
    "# WARNING: SRID 1 of column `p` of table `m` dropped: "
    "MariaDB takes at most 2147483647\n"
    "CREATE TABLE `m` (\n"
    "  `p`\n"
    ") ENGINE=InnoDB");

  check_table("GEOMCOLLECTION",
    "CREATE TABLE `gc` (\n"
    "  `g` geomcollection DEFAULT NULL,\n"
    "  `h` geomcollection NOT NULL /*!80003 SRID 0 */,\n"
    "  `geomcollection` int DEFAULT NULL,\n"
    "  `c` varchar(20) DEFAULT 'geomcollection'\n"
    ") ENGINE=InnoDB",
    "CREATE TABLE `gc` (\n"
    "  `g` geometrycollection DEFAULT NULL,\n"
    "  `h` geometrycollection REF_SYSTEM_ID=0 NOT NULL,\n"
    "  `geomcollection` int DEFAULT NULL,\n"
    "  `c` varchar(20) DEFAULT 'geomcollection'\n"
    ") ENGINE=InnoDB");

  check_table("FULLTEXT parsers MariaDB lacks",
    "CREATE TABLE `ng` (\n"
    "  `a` text,\n"
    "  `b` text,\n"
    "  `c` text,\n"
    "  FULLTEXT KEY `fa` (`a`) /*!50100 WITH PARSER `ngram` */ ,\n"
    "  FULLTEXT KEY `fb` (`b`) /*!50100 WITH PARSER \"mecab\" */ ,\n"
    "  FULLTEXT KEY `fc` (`c`) /*!50100 WITH PARSER `my_parser` */ \n"
    ") ENGINE=InnoDB",
    "# WARNING: parser ngram of FULLTEXT index `fa` of table `ng` dropped: "
    "MariaDB has no such parser\n"
    "# WARNING: parser mecab of FULLTEXT index `fb` of table `ng` dropped: "
    "MariaDB has no such parser\n"
    "CREATE TABLE `ng` (\n"
    "  `a` text,\n"
    "  `b` text,\n"
    "  `c` text,\n"
    "  FULLTEXT KEY `fa` (`a`),\n"
    "  FULLTEXT KEY `fb` (`b`),\n"
    "  FULLTEXT KEY `fc` (`c`) /*!50100 WITH PARSER `my_parser` */\n"
    ") ENGINE=InnoDB");

  check_table("SRID read latitude first",
    "CREATE TABLE `ax` (\n"
    "  `p` point NOT NULL /*!80003 SRID 4326 */,\n"
    "  `q` point /*!80003 SRID 3857 */ DEFAULT NULL\n"
    ") ENGINE=InnoDB",
    "# WARNING: SRID 4326 of column `p` of table `ax` is latitude first in "
    "MySQL: ST_X(), ST_Y() and WKT give its coordinates the other way round "
    "in MariaDB\n"
    "CREATE TABLE `ax` (\n"
    "  `p` point REF_SYSTEM_ID=4326 NOT NULL,\n"
    "  `q` point REF_SYSTEM_ID=3857 DEFAULT NULL\n"
    ") ENGINE=InnoDB",
    [](ulong srid) { return srid == 4326; });

  ok(mysql_srs_lat_first("GEOGCS[\"WGS 84\",DATUM[\"World Geodetic System "
       "1984\",SPHEROID[\"WGS 84\",6378137,298.257223563]],PRIMEM["
       "\"Greenwich\",0],UNIT[\"degree\",0.017453292519943278],AXIS["
       "\"Lat\",NORTH],AXIS[\"Lon\",EAST],AUTHORITY[\"EPSG\",\"4326\"]]") &&
     !mysql_srs_lat_first("GEOGCS[\"RGSPM06 (lon-lat)\",DATUM[\"x\"],AXIS["
       "\"Lon\",EAST],AXIS[\"Lat\",NORTH]]") &&
     !mysql_srs_lat_first("PROJCS[\"WGS 84 / Pseudo-Mercator\",GEOGCS["
       "\"WGS 84\",AXIS[\"Lat\",NORTH],AXIS[\"Lon\",EAST]],AXIS["
       "\"X\",EAST],AXIS[\"Y\",NORTH]]") &&
     !mysql_srs_lat_first("GEOGCS[\"no axis\"]"),
     "SRS definitions read latitude first");

  ok(translate_mysql_sql_mode("") == "TIME_ROUND_FRACTIONAL" &&
     translate_mysql_sql_mode("STRICT_TRANS_TABLES") ==
       "STRICT_TRANS_TABLES,TIME_ROUND_FRACTIONAL" &&
     translate_mysql_sql_mode("A,TIME_TRUNCATE_FRACTIONAL,B") == "A,B" &&
     translate_mysql_sql_mode("TIME_TRUNCATE_FRACTIONAL") == "",
     "sql_mode of MySQL objects rounds unless TIME_TRUNCATE_FRACTIONAL");
  ok(translate_mysql_sql_mode("PIPES_AS_CONCAT,ORACLE,NO_KEY_OPTIONS") ==
     "PIPES_AS_CONCAT,NO_KEY_OPTIONS,TIME_ROUND_FRACTIONAL" &&
     translate_mysql_sql_mode("ORACLE") == "TIME_ROUND_FRACTIONAL",
     "ORACLE of MySQL 5.7 is dropped");

  check_table("NOT ENFORCED CHECK constraints",
    "CREATE TABLE `ck` (\n"
    "  `a` int DEFAULT NULL,\n"
    "  `b` int DEFAULT NULL,\n"
    "  `c` int DEFAULT NULL,\n"
    "  CONSTRAINT `c1` CHECK ((`a` > 0)) /*!80016 NOT ENFORCED */,\n"
    "  CONSTRAINT `c2` CHECK ((`b` > 0)),\n"
    "  CONSTRAINT `c3` CHECK ((`b` < 100)) /*!80016 NOT ENFORCED */,\n"
    "  CONSTRAINT `ck_chk_1` CHECK ((`c` <> _utf8mb4'NOT ENFORCED'))\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci",
    "# WARNING: NOT ENFORCED CHECK constraint `c1` of table `ck` dropped: "
    "MariaDB enforces every CHECK constraint\n"
    "# WARNING: NOT ENFORCED CHECK constraint `c3` of table `ck` dropped: "
    "MariaDB enforces every CHECK constraint\n"
    "CREATE TABLE `ck` (\n"
    "  `a` int DEFAULT NULL,\n"
    "  `b` int DEFAULT NULL,\n"
    "  `c` int DEFAULT NULL,\n"
    "  CONSTRAINT `c2` CHECK ((`b` > 0)),\n"
    "  CONSTRAINT `ck_chk_1` CHECK ((`c` <> _utf8mb4'NOT ENFORCED'))\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci");

  check_table("the last definition dropped",
    "CREATE TABLE `allx` (\n"
    "  `id` int NOT NULL,\n"
    "  PRIMARY KEY (`id`),\n"
    "  KEY `id` (`id`) /*!80000 INVISIBLE */,\n"
    "  CONSTRAINT `x` CHECK ((`id` > 0)) /*!80016 NOT ENFORCED */\n"
    ") ENGINE=InnoDB",
    "# WARNING: NOT ENFORCED CHECK constraint `x` of table `allx` dropped: "
    "MariaDB enforces every CHECK constraint\n"
    "CREATE TABLE `allx` (\n"
    "  `id` int NOT NULL,\n"
    "  PRIMARY KEY (`id`),\n"
    "  KEY `id` (`id`) IGNORED\n"
    ") ENGINE=InnoDB");

  check_table("COMPRESSION",
    "CREATE TABLE `cm2` (\n"
    "  `a` int DEFAULT NULL\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci "
    "ROW_FORMAT=DYNAMIC COMPRESSION='lz4' COMMENT='COMPRESSION=x'",
    "# WARNING: table option COMPRESSION='lz4' of table `cm2` dropped: "
    "MariaDB has PAGE_COMPRESSED instead\n"
    "CREATE TABLE `cm2` (\n"
    "  `a` int DEFAULT NULL\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci "
    "ROW_FORMAT=DYNAMIC COMMENT='COMPRESSION=x'");

  check_table("COMPRESSION='None'",
    "CREATE TABLE `cm3` (\n"
    "  `a` int DEFAULT NULL\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci "
    "COMPRESSION='None'",
    "CREATE TABLE `cm3` (\n"
    "  `a` int DEFAULT NULL\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci");

  static const char cmt[]=
    "CREATE TABLE `t` (\n"
    "  `a` int DEFAULT NULL\n"
    ") ENGINE=InnoDB COMMENT=' COMPRESSION=''zlib'''";
  check_table("COMPRESSION in a table comment is kept", cmt, cmt);

  static const char plain[]=
    "CREATE TABLE `plain` (\n"
    "  `a` int DEFAULT NULL COMMENT '/*!80023 INVISIBLE */',\n"
    "  `b` text\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci";
  check_table("a version comment in a string is kept", plain, plain);

  check_table("--skip-quote-names",
    "CREATE TABLE g (\n"
    "  my_row_id bigint unsigned NOT NULL AUTO_INCREMENT /*!80023 INVISIBLE */,\n"
    "  PRIMARY KEY (my_row_id)\n"
    ") ENGINE=InnoDB",
    "CREATE TABLE g (\n"
    "  my_row_id bigint unsigned NOT NULL AUTO_INCREMENT INVISIBLE,\n"
    "  PRIMARY KEY (my_row_id)\n"
    ") ENGINE=InnoDB");

  check_table("--compatible=ansi, a name ending in a backslash",
    "CREATE TABLE \"t\" (\n"
    "  \"a\\\" int DEFAULT '1' /*!80023 INVISIBLE */,\n"
    "  \"b\" int DEFAULT NULL /*!80023 INVISIBLE */\n"
    ") ENGINE=InnoDB",
    "CREATE TABLE \"t\" (\n"
    "  \"a\\\" int DEFAULT '1' INVISIBLE,\n"
    "  \"b\" int DEFAULT NULL INVISIBLE\n"
    ") ENGINE=InnoDB");

  static const char unbalanced[]= "CREATE TABLE `t` (`a` int /*!80023 INVISIBLE */";
  check_table("unbalanced text is kept", unbalanced, unbalanced);

  check_table("STORAGE and COLUMN_FORMAT",
    "CREATE TABLE `c2` (\n"
    "  `id` int NOT NULL /*!50606 COLUMN_FORMAT FIXED */,\n"
    "  `j` json /*!50606 STORAGE MEMORY */ DEFAULT NULL /*!80023 INVISIBLE */,\n"
    "  `g` point NOT NULL /*!80003 SRID 0 */ /*!50606 COLUMN_FORMAT DYNAMIC */,\n"
    "  `t` text /*!50606 STORAGE DISK */ /*!50606 COLUMN_FORMAT DYNAMIC */,\n"
    "  PRIMARY KEY (`id`)\n"
    ") ENGINE=InnoDB",
    "CREATE TABLE `c2` (\n"
    "  `id` int NOT NULL,\n"
    "  `j` json DEFAULT NULL INVISIBLE,\n"
    "  `g` point REF_SYSTEM_ID=0 NOT NULL,\n"
    "  `t` text,\n"
    "  PRIMARY KEY (`id`)\n"
    ") ENGINE=InnoDB");

  check_table("ENCRYPTION='N' after COMPRESSION",
    "CREATE TABLE `e5` (\n"
    "  `a` int DEFAULT NULL\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci "
    "COMPRESSION='zlib' ENCRYPTION='N' COMMENT='ENCRYPTION=''Y'''",
    "# WARNING: table option COMPRESSION='zlib' of table `e5` dropped: "
    "MariaDB has PAGE_COMPRESSED instead\n"
    "CREATE TABLE `e5` (\n"
    "  `a` int DEFAULT NULL\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci "
    "COMMENT='ENCRYPTION=''Y'''");

  check_table("ENCRYPTION='y' of MySQL 5.7",
    "CREATE TABLE `u` (\n"
    "  `a` int(11) DEFAULT NULL\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=latin1 ENCRYPTION='y'",
    "# WARNING: table `u` is encrypted: its restore needs an encryption "
    "plugin\n"
    "CREATE TABLE `u` (\n"
    "  `a` int(11) DEFAULT NULL\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=latin1 ENCRYPTED=YES");

  check_table("ENCRYPTION='N' of a partitioned table",
    "CREATE TABLE `p` (\n"
    "  `a` int DEFAULT NULL\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci "
    "ENCRYPTION='N'\n"
    "/*!50100 PARTITION BY HASH (`a`)\n"
    "PARTITIONS 2 */",
    "CREATE TABLE `p` (\n"
    "  `a` int DEFAULT NULL\n"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci\n"
    "/*!50100 PARTITION BY HASH (`a`)\n"
    "PARTITIONS 2 */");
}


int main(int, char **argv)
{
  MY_INIT(argv[0]);
  plan(NO_PLAN);
  test_grant();
  test_drop_option();
  test_revoke();
  test_create_user();
  test_require();
  test_emit();
  test_role_names();
  test_roles();
  test_create_table();
  my_end(0);
  return exit_status();
}
