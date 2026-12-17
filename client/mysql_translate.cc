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

#include "mysql_translate.h"
#include <m_string.h>

/* Die if a DYNAMIC_STRING call failed to allocate. */
static void check_alloc(bool failed)
{
  if (failed)
    die(EX_EOM, "Couldn't allocate memory");
}

static void append(DYNAMIC_STRING *ds, const char *str)
{
  check_alloc(dynstr_append(ds, str));
}

static void append_mem(DYNAMIC_STRING *ds, const char *str, size_t len)
{
  check_alloc(dynstr_append_mem(ds, str, uint(len)));
}


std::string dump_literal(CHARSET_INFO *cs, const char *s)
{
  size_t len= strlen(s);
  std::string buf(2*len + 1, '\0');
  my_bool overflow;
  buf.resize(escape_string_for_mysql(cs, &buf[0], buf.size(), s, len,
                                     &overflow));
  std::string out("'");
  for (size_t i= 0; i < buf.size(); i++)
  {
    out+= buf[i];
    /* '*' and '/' are never a part of a multi-byte character */
    if (buf[i] == '*' && i + 1 < buf.size() && buf[i + 1] == '/')
      out+= '\\';
  }
  return out+= '\'';
}


std::string dump_account(CHARSET_INFO *cs, const char *user, const char *host)
{
  return dump_literal(cs, user) + "@" + dump_literal(cs, host);
}


void dump_warning(FILE *out, const char *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  int len= vsnprintf(NULL, 0, fmt, args);
  va_end(args);
  if (len < 0)
    die(EX_EOM, "Couldn't format a warning");
  char *buf= static_cast<char*>(my_malloc(PSI_NOT_INSTRUMENTED, len + 1,
                                          MYF(MY_WME)));
  if (!buf)
    die(EX_EOM, "Couldn't allocate memory");
  va_start(args, fmt);
  vsnprintf(buf, len + 1, fmt, args);
  va_end(args);
  for (char *s= buf; *s; s++)
    if (*s == '\n' || *s == '\r')
      *s= ' ';
  fprintf(out, "# %s\n", buf);
  my_free(buf);
}


/*
  The MySQL privileges MariaDB has. One with no MariaDB name is kept as it is,
  column list included; a dynamic one is replaced by its MariaDB names. A
  privilege not listed is dropped with a # WARNING.

  ALLOW_NONEXISTENT_DEFINER and SERVICE_CONNECTION_ADMIN are not mapped: the
  nearest MariaDB privileges (SET USER, CONNECTION ADMIN) grant more.
*/
struct Mysql_priv
{
  const char *mysql_priv;
  size_t len;
  const char *mariadb_priv[2];
};
static const struct Mysql_priv mysql_privs[]=
{
  {STRING_WITH_LEN("ALL"), {}},
  {STRING_WITH_LEN("ALL PRIVILEGES"), {}},
  {STRING_WITH_LEN("ALTER"), {}},
  {STRING_WITH_LEN("ALTER ROUTINE"), {}},
  {STRING_WITH_LEN("CREATE"), {}},
  {STRING_WITH_LEN("CREATE ROUTINE"), {}},
  {STRING_WITH_LEN("CREATE TABLESPACE"), {}},
  {STRING_WITH_LEN("CREATE TEMPORARY TABLES"), {}},
  {STRING_WITH_LEN("CREATE USER"), {}},
  {STRING_WITH_LEN("CREATE VIEW"), {}},
  {STRING_WITH_LEN("DELETE"), {}},
  {STRING_WITH_LEN("DROP"), {}},
  {STRING_WITH_LEN("EVENT"), {}},
  {STRING_WITH_LEN("EXECUTE"), {}},
  {STRING_WITH_LEN("FILE"), {}},
  {STRING_WITH_LEN("GRANT OPTION"), {}},
  {STRING_WITH_LEN("INDEX"), {}},
  {STRING_WITH_LEN("INSERT"), {}},
  {STRING_WITH_LEN("LOCK TABLES"), {}},
  {STRING_WITH_LEN("PROCESS"), {}},
  {STRING_WITH_LEN("PROXY"), {}},
  {STRING_WITH_LEN("REFERENCES"), {}},
  {STRING_WITH_LEN("RELOAD"), {}},
  {STRING_WITH_LEN("REPLICATION CLIENT"), {}},
  {STRING_WITH_LEN("REPLICATION SLAVE"), {}},
  {STRING_WITH_LEN("SELECT"), {}},
  {STRING_WITH_LEN("SHOW DATABASES"), {}},
  {STRING_WITH_LEN("SHOW VIEW"), {}},
  {STRING_WITH_LEN("SHUTDOWN"), {}},
  {STRING_WITH_LEN("SUPER"), {}},
  {STRING_WITH_LEN("TRIGGER"), {}},
  {STRING_WITH_LEN("UPDATE"), {}},
  {STRING_WITH_LEN("USAGE"), {}},
  {STRING_WITH_LEN("BINLOG_ADMIN"),        {"BINLOG REPLAY", "BINLOG ADMIN"}},
  {STRING_WITH_LEN("CONNECTION_ADMIN"),    {"CONNECTION ADMIN", NULL}},
  {STRING_WITH_LEN("REPLICATION_APPLIER"), {"BINLOG REPLAY", NULL}},
  {STRING_WITH_LEN("REPLICATION_SLAVE_ADMIN"),
                                           {"REPLICATION SLAVE ADMIN", NULL}},
  {STRING_WITH_LEN("SET_ANY_DEFINER"),     {"SET USER", NULL}},
  {STRING_WITH_LEN("SET_USER_ID"),         {"SET USER", NULL}},
  {STRING_WITH_LEN("SHOW_ROUTINE"),        {"SHOW CREATE ROUTINE", NULL}}
};


/*
  Skip the quoted token at *p (' " or `): doubled quotes, and backslash
  escapes in a string. A " is an identifier: SHOW CREATE quotes no string
  with it. Returns the position after the closing quote, or the end of string
  if unterminated.
*/
static const char *skip_quoted(const char *p)
{
  char q= *p++;
  while (*p)
  {
    if (*p == '\\' && p[1] && q == '\'')
      p+= 2;
    else if (*p == q)
    {
      if (p[1] == q)
        p+= 2;
      else
        return p + 1;
    }
    else
      p++;
  }
  return p;
}


/*
  Find the first position in [start, end) where match(p) is true, outside
  quoted and parenthesised regions (the column lists of a GRANT, as in
  SELECT (a, b)).
*/
template <class Match>
static const char *scan_top_level(const char *start, const char *end,
                                  Match match)
{
  int depth= 0;
  for (const char *p= start; p < end; )
  {
    if (*p == '\'' || *p == '"' || *p == '`') { p= skip_quoted(p); continue; }
    if (*p == '(') { depth++; p++; continue; }
    if (*p == ')') { depth--; p++; continue; }
    if (depth == 0 && match(p))
      return p;
    p++;
  }
  return NULL;
}

/* The first top-level keyword in the string; it must begin with a space. */
static const char *scan_keyword(const char *start, const LEX_CSTRING &kw)
{
  DBUG_ASSERT(kw.str[0] == ' ');
  return scan_top_level(start, start + strlen(start), [&kw](const char *p)
  { return strncmp(p, kw.str, kw.length) == 0; });
}

static bool ident_char(char c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '$';
}

/* Trim whitespace around [*s, e): advance *s, return the length. */
static size_t trim(const char **s, const char *e)
{
  while (*s < e && my_isspace(&my_charset_latin1, **s)) (*s)++;
  while (e > *s && my_isspace(&my_charset_latin1, e[-1])) e--;
  return size_t(e - *s);
}


/* Is s an item of the ", " separated list? */
static bool in_list(const DYNAMIC_STRING *list, const char *s)
{
  size_t len= strlen(s);
  for (const char *p= list->str; (p= strstr(p, s)); p+= len)
    if ((p == list->str || p[-1] == ' ') && (!p[len] || p[len] == ','))
      return true;
  return false;
}

static void append_list(DYNAMIC_STRING *list, const char *s, size_t len)
{
  if (list->length)
    append(list, ", ");
  append_mem(list, s, len);
}


/* Add privilege [start, end), maybe with a column list, to g */
static void add_priv(const char *start, const char *end, Mysql_grant *g)
{
  size_t len= trim(&start, end);
  if (!len)
    return;
  const char *name= start;
  const char *paren= static_cast<const char*>(memchr(start, '(', len));
  size_t name_len= paren ? trim(&name, paren) : len;

  for (const Mysql_priv &p : mysql_privs)
  {
    if (p.len != name_len || memcmp(p.mysql_priv, name, name_len))
      continue;
    if (!p.mariadb_priv[0])
    {
      append_list(&g->privs, start, len);
      return;
    }
    /* Several MySQL ones map to one MariaDB privilege: add it once */
    for (const char *mariadb_priv : p.mariadb_priv)
      if (mariadb_priv && !in_list(&g->privs, mariadb_priv))
        append_list(&g->privs, mariadb_priv, strlen(mariadb_priv));
    g->translated= true;
    return;
  }
  append_list(&g->dropped, start, len);
}


static const LEX_CSTRING grant_opt= {STRING_WITH_LEN(" WITH GRANT OPTION")};

void parse_mysql_grant(const char *row, Mysql_grant *g)
{
  static const LEX_CSTRING kw_grant= {STRING_WITH_LEN("GRANT ")};
  static const LEX_CSTRING kw_revoke= {STRING_WITH_LEN("REVOKE ")};
  static const LEX_CSTRING kw_on= {STRING_WITH_LEN(" ON ")};
  static const LEX_CSTRING kw_to= {STRING_WITH_LEN(" TO ")};
  static const LEX_CSTRING kw_from= {STRING_WITH_LEN(" FROM ")};

  g->text= row;
  g->revoke= !strncmp(row, kw_revoke.str, kw_revoke.length);
  g->on= g->on_end= g->grantee= NULL;
  g->grantee_len= 0;
  g->with_opt= g->global= g->translated= false;
  check_alloc(init_dynamic_string(&g->privs, "", 256, 256));
  check_alloc(init_dynamic_string(&g->dropped, "", 64, 256));

  if (!g->revoke && strncmp(row, kw_grant.str, kw_grant.length))
    return;
  const char *on= scan_keyword(row, kw_on);
  const LEX_CSTRING &kw_grantee= g->revoke ? kw_from : kw_to;
  const char *to= on ? scan_keyword(on, kw_grantee) : NULL;
  if (!to)
    return;

  g->on= on;
  g->on_end= to;
  g->grantee= to + kw_grantee.length;
  size_t len= strlen(g->grantee);
  g->with_opt= !g->revoke && len >= grant_opt.length &&
               !strcmp(g->grantee + len - grant_opt.length, grant_opt.str);
  g->grantee_len= int(g->with_opt ? len - grant_opt.length : len);
  g->global= !strncmp(on, STRING_WITH_LEN(" ON *.*")) && on + 7 == to;

  const char *start= row + (g->revoke ? kw_revoke.length : kw_grant.length);
  auto is_comma= [](const char *p) { return *p == ','; };
  for (const char *comma; (comma= scan_top_level(start, on, is_comma));
       start= comma + 1)
    add_priv(start, comma, g);
  add_priv(start, on, g);
}


void free_mysql_grant(Mysql_grant *g)
{
  dynstr_free(&g->privs);
  dynstr_free(&g->dropped);
}


bool mysql_drop_global_option(const Mysql_grant *grants, size_t n)
{
  bool grantable= false, translated_not_grantable= false;
  for (size_t i= 0; i < n; i++)
  {
    const Mysql_grant &g= grants[i];
    if (!g.on || g.revoke || !g.global)
      continue;
    if (g.with_opt && !g.translated && g.privs.length)
      grantable= true;
    if (!g.with_opt && g.translated)
      translated_not_grantable= true;
  }
  return grantable && translated_not_grantable;
}


bool emit_mysql_grant(const Mysql_grant *g, FILE *out, const char *role_name,
                      bool drop_global_option)
{
  if (!g->on)
  {
    /* A role grant, which has no ON, is dumped from role_edges */
    if (!strncmp(g->text, STRING_WITH_LEN("GRANT ")) &&
        !scan_keyword(g->text, {STRING_WITH_LEN(" ON ")}))
      return true;
    dump_warning(out, "WARNING: unrecognized statement ignored: %s", g->text);
    return false;
  }

  int on_len= int(g->on_end - g->on);
  int grantee_len= role_name ? int(strlen(role_name)) : g->grantee_len;
  const char *grantee= role_name ? role_name : g->grantee;
  /* A warning names the MySQL grant, and the role it is dumped to */
  std::string context(g->on, on_len);
  context.append(g->revoke ? " FROM " : " TO ");
  context.append(g->grantee, g->grantee_len);
  if (role_name)
    context.append(", role ").append(role_name);

  if (g->dropped.length)
    dump_warning(out, "WARNING: dropped MySQL privilege(s) %s (no MariaDB "
                 "equivalent):%s", g->dropped.str, context.c_str());
  if (!g->privs.length)
    return true;

  if (g->revoke)
  {
    /* DENY is not in a version comment: an older MariaDB fails on it */
    dump_warning(out, "WARNING: a partial REVOKE is a DENY, which needs "
                 "MariaDB 13.1.1:%s", context.c_str());
    fprintf(out, "DENY %s%.*s TO %.*s;\n", g->privs.str, on_len, g->on,
            grantee_len, grantee);
    return true;
  }

  /*
    Keeping the option would make every global privilege grantable: drop it
    from a translated privilege, and from the static ones if the account has
    a translated privilege without it.
  */
  bool with_opt= g->with_opt;
  if (with_opt && (g->translated || (drop_global_option && g->global)))
  {
    dump_warning(out, g->translated ?
                 "WARNING: WITH GRANT OPTION dropped from a translated "
                 "privilege: MariaDB would make all global privileges of the "
                 "account grantable:%s" :
                 "WARNING: WITH GRANT OPTION dropped: MariaDB would let the "
                 "account grant its translated privileges, which MySQL did "
                 "not:%s", context.c_str());
    with_opt= false;
  }
  fprintf(out, "GRANT %s%.*s TO %.*s%s;\n", g->privs.str, on_len, g->on,
          grantee_len, grantee, with_opt ? grant_opt.str : "");
  return true;
}


/*
  What to do with a CREATE USER clause (see user_clauses): keep, drop, drop
  with a warning unless the value is DEFAULT or 0 (CL_DROP_WARN: password
  policy, CL_DROP_WARN_OPT: other options), or the authentication (CL_AUTH)
  or account lock (CL_ACCOUNT) clause.
*/
enum Clause_action { CL_KEEP, CL_DROP, CL_DROP_WARN, CL_DROP_WARN_OPT, CL_AUTH,
                     CL_ACCOUNT };

/* A clause keyword; it must begin with a space. */
struct User_clause
{
  LEX_CSTRING kw;
  enum Clause_action action;
};

/* SHOW CREATE USER clauses. A clause runs to the next, taking its value. */
static const struct User_clause user_clauses[]=
{
  {{STRING_WITH_LEN(" IDENTIFIED ")},               CL_AUTH},
  {{STRING_WITH_LEN(" AND IDENTIFIED ")},           CL_DROP},
  {{STRING_WITH_LEN(" INITIAL AUTHENTICATION ")},   CL_DROP},
  {{STRING_WITH_LEN(" DEFAULT ROLE ")},             CL_DROP},
  {{STRING_WITH_LEN(" REQUIRE ")},                  CL_KEEP},
  {{STRING_WITH_LEN(" WITH MAX_")},                 CL_KEEP},
  {{STRING_WITH_LEN(" PASSWORD EXPIRE")},           CL_KEEP},
  {{STRING_WITH_LEN(" PASSWORD HISTORY ")},         CL_DROP_WARN},
  {{STRING_WITH_LEN(" PASSWORD REUSE INTERVAL ")},  CL_DROP_WARN},
  /* No trailing space: the bare form can end the string, and " REQUIRE "
     would match instead. */
  {{STRING_WITH_LEN(" PASSWORD REQUIRE CURRENT")},  CL_DROP_WARN},
  {{STRING_WITH_LEN(" FAILED_LOGIN_ATTEMPTS ")},    CL_DROP_WARN_OPT},
  {{STRING_WITH_LEN(" PASSWORD_LOCK_TIME ")},       CL_DROP_WARN_OPT},
  {{STRING_WITH_LEN(" COMMENT ")},                  CL_DROP_WARN_OPT},
  {{STRING_WITH_LEN(" ATTRIBUTE ")},                CL_DROP_WARN_OPT},
  {{STRING_WITH_LEN(" ACCOUNT UNLOCK")},            CL_ACCOUNT},
  {{STRING_WITH_LEN(" ACCOUNT LOCK")},              CL_ACCOUNT},
  {{NULL, 0}, CL_KEEP}
};

/*
  The first top-level clause keyword in `start`, the longest at a position.
  Sets *idx to its index in user_clauses, unchanged if none matches. Resume
  past a hit at pos + user_clauses[*idx].kw.length.
*/
static const char *scan_clause(const char *start, int *idx)
{
  return scan_top_level(start, start + strlen(start), [idx](const char *p)
  {
    int best= -1;
    size_t best_len= 0;
    for (int i= 0; user_clauses[i].kw.str; i++)
    {
      DBUG_ASSERT(user_clauses[i].kw.str[0] == ' ');
      if (user_clauses[i].kw.length > best_len &&
          strncmp(p, user_clauses[i].kw.str, user_clauses[i].kw.length) == 0)
      { best= i; best_len= user_clauses[i].kw.length; }
    }
    if (best < 0)
      return false;
    *idx= best;
    return true;
  });
}

/*
  Auth plugins MariaDB can use on import, and their MariaDB names:
  caching_sha2_password needs the auth_mysql_sha2 plugin, else the statement
  fails. Any other leading plugin gets a warning, loses its IDENTIFIED clause
  and gets ACCOUNT LOCK, see translate_mysql_create_user().
*/
static const struct
{
  LEX_CSTRING mysql, mariadb;
} known_auth_plugins[]=
{
  {{STRING_WITH_LEN("mysql_native_password")},
   {STRING_WITH_LEN("mysql_native_password")}},
  {{STRING_WITH_LEN("caching_sha2_password")},
   {STRING_WITH_LEN("caching_sha2_password")}},
  /* The same, AS 'osuser' included */
  {{STRING_WITH_LEN("auth_socket")}, {STRING_WITH_LEN("unix_socket")}}
};

static const LEX_CSTRING kw_identified_with=
  {STRING_WITH_LEN(" IDENTIFIED WITH '")};


/*
  The MariaDB name of the first IDENTIFIED WITH plugin, NULL if MariaDB has
  none (with a warning). Warns of each further factor: MariaDB has no second
  factor.
*/
static const LEX_CSTRING *scan_identified_plugins(const char *user_str,
                                                  FILE *out, bool *unsupported)
{
  const LEX_CSTRING *first_plugin= NULL;
  bool first= true;
  *unsupported= false;

  for (const char *p= user_str;
       (p= scan_keyword(p, kw_identified_with)) != NULL; )
  {
    const char *plugin_start= p + kw_identified_with.length;
    const char *plugin_end= strchr(plugin_start, '\'');
    if (!plugin_end)
      break;                /* malformed: unterminated plugin name */
    size_t plen= plugin_end - plugin_start;

    if (!first)
      dump_warning(out, "WARNING: additional authentication factor '%.*s' "
                   "dropped: MariaDB cannot require it", int(plen),
                   plugin_start);
    else
    {
      for (auto &known : known_auth_plugins)
        if (known.mysql.length == plen &&
            !memcmp(known.mysql.str, plugin_start, plen))
          first_plugin= &known.mariadb;
      if (!first_plugin)
      {
        dump_warning(out, "WARNING: auth plugin '%.*s' not shipped with "
                     "MariaDB; user created with no password and ACCOUNT "
                     "LOCK - set a password and ACCOUNT UNLOCK before login",
                     int(plen), plugin_start);
        *unsupported= true;
      }
    }
    first= false;
    p= plugin_end + 1;
  }
  return first_plugin;
}


/*
  True if p is what MySQL prints after the REQUIRE values: words, then at most
  one literal (ATTRIBUTE), at the end. The rest of a value that mysql.user has
  truncated fails: its closing quote is never at the end.
*/
static bool is_after_require(const char *p)
{
  if (strncmp(p, STRING_WITH_LEN(" WITH MAX_")) &&
      strncmp(p, STRING_WITH_LEN(" PASSWORD EXPIRE")))
    return false;
  while (*p == ' ' || ident_char(*p))
    p++;
  if (*p != '\'')
    return !*p;
  while (*++p != '\'')
    if (!*p || (*p == '\\' && !*++p))
      return false;
  return !p[1];
}


std::string quote_mysql_require(CHARSET_INFO *cs, const char *user_str,
                                const char *const *values, FILE *out)
{
  static const char *const attrs[]= {" SUBJECT ", " ISSUER ", " CIPHER "};
  const char *p= scan_keyword(user_str, {STRING_WITH_LEN(" REQUIRE ")});
  if (!p)
    return user_str;
  p+= sizeof(" REQUIRE") - 1;
  if (!strncmp(p, STRING_WITH_LEN(" NONE")) ||
      !strncmp(p, STRING_WITH_LEN(" SSL")) ||
      !strncmp(p, STRING_WITH_LEN(" X509")))
    return user_str;

  std::string res(user_str, p - user_str), require;
  for (uint i= 0; i < array_elements(attrs); i++)
  {
    const char *value= values[i] ? values[i] : "";
    std::string printed= std::string(attrs[i]) + "'" + value + "'";
    if (!strncmp(p, printed.c_str(), printed.length()))
      p+= printed.length();
    if (*value)
      require+= attrs[i] + dump_literal(cs, value);
  }
  /* With only empty values, MySQL accepts any valid client certificate */
  res+= require.empty() ? " X509" : require;
  if (is_after_require(p))
    return res + p;

  dump_warning(out, "WARNING: SHOW CREATE USER does not match mysql.user: "
               "REQUIRE is from mysql.user, the clauses after it are dropped; "
               "user created with ACCOUNT LOCK - compare it with the source "
               "before ACCOUNT UNLOCK:%s",
               res.c_str());
  return res + " ACCOUNT LOCK";
}


void translate_mysql_create_user(const char *user_str, FILE *out,
                                 DYNAMIC_STRING *stmt)
{
  bool ident_incompat;
  const LEX_CSTRING *plugin= scan_identified_plugins(user_str, out,
                                                     &ident_incompat);

  /* The text before the first clause (" `u`@`h`") is verbatim. */
  const char *cur= user_str;
  bool account_emitted= false;
  int idx= 0;
  const char *clause= scan_clause(user_str, &idx);
  while (clause)
  {
    int nidx= 0;
    const char *next= scan_clause(clause + user_clauses[idx].kw.length, &nidx);
    const char *clause_end= next ? next : user_str + strlen(user_str);

    append_mem(stmt, cur, clause - cur);

    switch (user_clauses[idx].action) {
    case CL_DROP:
      break;
    case CL_DROP_WARN:
    case CL_DROP_WARN_OPT:
    {
      /* The value follows the keyword; DEFAULT and 0 mean no policy. */
      const char *val= clause + user_clauses[idx].kw.length;
      while (val < clause_end && *val == ' ')
        val++;
      bool no_policy= !strncmp(val, STRING_WITH_LEN("DEFAULT")) ||
                      (*val == '0' && !my_isdigit(&my_charset_latin1, val[1]));
      if (!no_policy)
        dump_warning(out, user_clauses[idx].action == CL_DROP_WARN ?
                     "WARNING: password policy clause dropped (no MariaDB "
                     "equivalent):%.*s" :
                     "WARNING: account option dropped (no MariaDB "
                     "equivalent):%.*s", int(clause_end - clause), clause);
      break;
    }
    case CL_AUTH:
      if (ident_incompat)
        break;
      if (plugin &&
          !strncmp(clause, kw_identified_with.str, kw_identified_with.length))
      {
        /* Rename the plugin: the text after its name is kept */
        const char *rest= clause + kw_identified_with.length;
        rest= strchr(rest, '\'');
        append(stmt, kw_identified_with.str);
        append_mem(stmt, plugin->str, plugin->length);
        append_mem(stmt, rest, clause_end - rest);
      }
      else
        append_mem(stmt, clause, clause_end - clause);
      break;
    case CL_ACCOUNT:
      account_emitted= true;
      if (ident_incompat)
        append(stmt, " ACCOUNT LOCK");
      else
        append_mem(stmt, clause, clause_end - clause);
      break;
    case CL_KEEP:
      append_mem(stmt, clause, clause_end - clause);
      break;
    }

    cur= clause_end;
    clause= next;
    idx= nidx;
  }
  append(stmt, cur);
  if (ident_incompat && !account_emitted)
    append(stmt, " ACCOUNT LOCK");
}
