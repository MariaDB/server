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
  my_end(0);
  return exit_status();
}
