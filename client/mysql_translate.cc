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


/* Translation of MySQL SHOW CREATE TABLE output. */

/* The end of the first token at p: a quoted name or a word */
static const char *token_end(const char *p, const char *end)
{
  if (*p == '`' || *p == '"')
    return skip_quoted(p);
  while (p < end && ident_char(*p))
    p++;
  return p;
}

/* True if [start, end) has the top-level keyword kw, which begins with a space */
static bool def_has(const char *start, const char *end, const char *kw)
{
  size_t len= strlen(kw);
  return scan_top_level(start, end, [&](const char *p)
  {
    return size_t(end - p) >= len && !strncmp(p, kw, len) &&
           (p + len == end || !ident_char(p[len]));
  }) != NULL;
}

/*
  If p is at a version comment (an executable comment with a 5-digit
  version), set its body and the position after it.
*/
static bool version_comment(const char *p, const char *end, LEX_CSTRING *body,
                            const char **after)
{
  if (end - p < 12 || strncmp(p, "/*!", 3) || p[8] != ' ')
    return false;
  for (int i= 3; i < 8; i++)
    if (p[i] < '0' || p[i] > '9')
      return false;
  for (const char *c= p + 9; c + 3 <= end; c++)
    if (!strncmp(c, " */", 3))
    {
      body->str= p + 9;
      body->length= size_t(c - body->str);
      *after= c + 3;
      return true;
    }
  return false;
}

static bool lex_eq(const LEX_CSTRING &s, const char *str)
{
  return s.length == strlen(str) && !memcmp(s.str, str, s.length);
}

static bool lex_starts(const LEX_CSTRING &s, const char *prefix)
{
  return s.length > strlen(prefix) && !strncmp(s.str, prefix, strlen(prefix));
}

enum Def_kind { DEF_COLUMN, DEF_INDEX, DEF_CONSTRAINT };

static Def_kind def_kind(const char *p, const char *end)
{
  static const char *const index_words[]=
    {"PRIMARY", "UNIQUE", "KEY", "INDEX", "FULLTEXT", "SPATIAL"};
  if (*p == '`' || *p == '"')
    return DEF_COLUMN;
  size_t len= size_t(token_end(p, end) - p);
  for (const char *w : index_words)
    if (len == strlen(w) && !strncmp(p, w, len))
      return DEF_INDEX;
  if ((len == 10 && !strncmp(p, "CONSTRAINT", len)) ||
      (len == 5 && !strncmp(p, "CHECK", len)))
    return DEF_CONSTRAINT;
  return DEF_COLUMN;
}

/* The parser of a "WITH PARSER" comment body if MariaDB lacks it, else NULL */
static const char *mysql_only_parser(const LEX_CSTRING &body)
{
  static const char *const parsers[]= {"ngram", "mecab"};
  static const char with[]= "WITH PARSER ";
  if (body.length <= sizeof(with) - 1 ||
      strncmp(body.str, with, sizeof(with) - 1))
    return NULL;
  const char *n= body.str + sizeof(with) - 1;
  size_t len= body.length - (sizeof(with) - 1);
  if (len > 2 && (*n == '`' || *n == '"') && n[len - 1] == *n)
  {
    n++;
    len-= 2;
  }
  for (const char *p : parsers)
    if (len == strlen(p) && !strncmp(n, p, len))
      return p;
  return NULL;
}

/* The name of an index definition that starts at first */
static std::string index_name(const char *first, const char *end)
{
  const char *p= token_end(first, end);
  for (int i= 0; i < 2; i++)
  {
    while (p < end && *p == ' ')
      p++;
    const char *e= token_end(p, end);
    if (!(e - p == 3 && !strncmp(p, "KEY", 3)) &&
        !(e - p == 5 && !strncmp(p, "INDEX", 5)))
      return std::string(p, e);
    p= e;
  }
  return std::string();
}

static const LEX_CSTRING kw_srid= {STRING_WITH_LEN("SRID ")};

/*
  Translate one column, index or constraint definition into d. False if it
  is dropped.
*/
static bool translate_definition(const char *start, const char *end,
                                 const std::string &table, FILE *out,
                                 std::string *d, bool (*lat_first)(ulong))
{
  const char *first= start;
  while (first < end && my_isspace(&my_charset_latin1, *first))
    first++;
  Def_kind kind= def_kind(first, end);
  std::string name(first, token_end(first, end));
  std::string srid;
  const char *cur= start;

  for (const char *p= start; p < end; )
  {
    LEX_CSTRING body;
    const char *after;
    if (*p == '\'' || *p == '"' || *p == '`')
    {
      p= skip_quoted(p);
      continue;
    }
    if (!version_comment(p, end, &body, &after))
    {
      p++;
      continue;
    }
    const char *repl= NULL;               /* NULL: keep the comment */
    if (kind == DEF_COLUMN && lex_eq(body, "INVISIBLE"))
    {
      /* MariaDB has no invisible NOT NULL column without a default */
      if (def_has(start, end, " NOT NULL") &&
          !def_has(start, end, " DEFAULT") &&
          !def_has(start, end, " AUTO_INCREMENT") &&
          !def_has(start, end, " GENERATED"))
      {
        dump_warning(out, "WARNING: column %s of table %s is visible: an "
                     "invisible NOT NULL column needs a DEFAULT in MariaDB",
                     name.c_str(), table.c_str());
        repl= "";
      }
      else
        repl= " INVISIBLE";
    }
    else if (kind == DEF_INDEX && lex_eq(body, "INVISIBLE"))
      repl= " IGNORED";
    else if (const char *parser= kind == DEF_INDEX ? mysql_only_parser(body)
                                                   : NULL)
    {
      dump_warning(out, "WARNING: parser %s of FULLTEXT index %s of table %s "
                   "dropped: MariaDB has no such parser", parser,
                   index_name(first, end).c_str(), table.c_str());
      repl= "";
    }
    else if (kind == DEF_CONSTRAINT && lex_eq(body, "NOT ENFORCED"))
    {
      if (name == "CONSTRAINT")
      {
        const char *n= first + name.size();
        while (n < end && *n == ' ')
          n++;
        name.assign(n, token_end(n, end));
      }
      dump_warning(out, "WARNING: NOT ENFORCED CHECK constraint %s of table "
                   "%s dropped: MariaDB enforces every CHECK constraint",
                   name.c_str(), table.c_str());
      return false;
    }
    else if (kind == DEF_COLUMN && body.length > kw_srid.length &&
             !strncmp(body.str, kw_srid.str, kw_srid.length))
    {
      /* REF_SYSTEM_ID must follow the type, MySQL puts SRID after NOT NULL */
      srid.assign(body.str + kw_srid.length, body.length - kw_srid.length);
      repl= "";
    }
    else if (kind == DEF_COLUMN && (lex_starts(body, "STORAGE ") ||
                                    lex_starts(body, "COLUMN_FORMAT ")))
      repl= "";                     /* NDB only, MariaDB has no such syntax */
    if (repl)
    {
      const char *from= p > start && p[-1] == ' ' ? p - 1 : p;
      d->append(cur, from);
      d->append(repl);
      cur= after;
      /* MySQL puts a space after a comment that ends a key */
      if (!*repl && after + 1 == end && *after == ' ')
        cur= end;
    }
    p= after;
  }
  d->append(cur, end);
  const char *type= token_end(first, end);
  while (type < end && *type == ' ')
    type++;
  size_t type_pos= size_t(type - start);
  size_t pos= size_t(token_end(type, end) - start);
  /* The edits below need the name and type where they were */
  bool type_kept= pos <= d->size() && !d->compare(0, pos, start, pos);
  if (!srid.empty())
  {
    /* MariaDB takes a signed INT, MySQL any 32-bit unsigned */
    if (type_kept && srid.size() <= 10 &&
        srid.find_first_not_of("0123456789") == std::string::npos &&
        strtoull(srid.c_str(), NULL, 10) <= INT_MAX32)
    {
      d->insert(pos, " REF_SYSTEM_ID=" + srid);
      if (lat_first && lat_first(strtoul(srid.c_str(), NULL, 10)))
        dump_warning(out, "WARNING: SRID %s of column %s of table %s is "
                     "latitude first in MySQL: ST_X(), ST_Y() and WKT give "
                     "its coordinates the other way round in MariaDB",
                     srid.c_str(), name.c_str(), table.c_str());
    }
    else
      dump_warning(out, "WARNING: SRID %s of column %s of table %s dropped: "
                   "MariaDB takes at most 2147483647", srid.c_str(),
                   name.c_str(), table.c_str());
  }
  static const LEX_CSTRING gc= {STRING_WITH_LEN("geomcollection")};
  if (kind == DEF_COLUMN && type_kept && pos - type_pos == gc.length &&
      !d->compare(type_pos, gc.length, gc.str))
    d->replace(type_pos, gc.length, "geometrycollection");
  return true;
}


std::string translate_mysql_sql_mode(const char *mode)
{
  static const LEX_CSTRING ttf= {STRING_WITH_LEN("TIME_TRUNCATE_FRACTIONAL")};
  static const LEX_CSTRING oracle= {STRING_WITH_LEN("ORACLE")};
  std::string res;
  bool truncate= false;
  for (const char *p= mode, *end; *p; p= *end ? end + 1 : end)
  {
    if (!(end= strchr(p, ',')))
      end= p + strlen(p);
    size_t len= size_t(end - p);
    if (len == ttf.length && !memcmp(p, ttf.str, len))
    {
      truncate= true;
      continue;
    }
    if (len == oracle.length && !memcmp(p, oracle.str, len))
      continue;
    if (!res.empty())
      res+= ',';
    res.append(p, len);
  }
  if (!truncate)
    res+= res.empty() ? "TIME_ROUND_FRACTIONAL" : ",TIME_ROUND_FRACTIONAL";
  return res;
}


bool mysql_srs_lat_first(const char *definition)
{
  if (strncmp(definition, "GEOGCS[", 7))
    return false;
  const char *axis= strstr(definition, "AXIS[");
  const char *axis_end= axis ? strchr(axis, ']') : NULL;
  if (!axis_end)
    return false;
  std::string first(axis, axis_end);
  return first.find(",NORTH") != std::string::npos ||
         first.find(",SOUTH") != std::string::npos;
}


static bool eq_nocase(const LEX_CSTRING &s, const char *str)
{
  return s.length == strlen(str) &&
         !my_strnncoll(&my_charset_latin1, (const uchar*) s.str, s.length,
                       (const uchar*) str, s.length);
}

/*
  Append close, the ")" that ends the definitions, and the table options
  after it, the MySQL ones translated or dropped.
*/
static void translate_table_options(const char *close, const char *end,
                                    const std::string &table, FILE *out,
                                    DYNAMIC_STRING *res)
{
  static const LEX_CSTRING compression= {STRING_WITH_LEN(" COMPRESSION=")};
  static const LEX_CSTRING encryption= {STRING_WITH_LEN(" ENCRYPTION=")};
  const LEX_CSTRING *opt= NULL;
  auto match= [&](const char *p)
  {
    for (const LEX_CSTRING *o : {&compression, &encryption})
      if (!strncmp(p, o->str, o->length))
      {
        opt= o;
        return true;
      }
    return false;
  };
  const char *cur= close;
  for (const char *p= close + 1; (p= scan_top_level(p, end, match)); )
  {
    const char *q= p + opt->length;
    const char *q_end= *q == '\'' || *q == '"' ? skip_quoted(q) : q;
    if (q_end - q < 2 || q_end[-1] != *q)
    {
      p= q;
      continue;
    }
    LEX_CSTRING val= {q + 1, size_t(q_end - q) - 2};
    const char *repl= "";
    if (opt == &compression)
    {
      if (!eq_nocase(val, "none"))
        dump_warning(out, "WARNING: table option COMPRESSION=%.*s of table %s "
                     "dropped: MariaDB has PAGE_COMPRESSED instead",
                     int(q_end - q), q, table.c_str());
    }
    else if (eq_nocase(val, "Y"))
    {
      /* ENCRYPTED=YES fails without an encryption plugin: no plain restore */
      dump_warning(out, "WARNING: table %s is encrypted: its restore needs "
                   "an encryption plugin", table.c_str());
      repl= " ENCRYPTED=YES";
    }
    append_mem(res, cur, size_t(p - cur));
    append(res, repl);
    cur= p= q_end;
  }
  append(res, cur);
}


void translate_mysql_create_table(const char *create, FILE *out,
                                  DYNAMIC_STRING *res,
                                  bool (*lat_first)(ulong))
{
  const char *end= create + strlen(create);
  const char *open= NULL, *close= NULL;
  int depth= 0;

  for (const char *p= create; p < end && !close; )
  {
    if (*p == '\'' || *p == '"' || *p == '`')
      p= skip_quoted(p);
    else
    {
      if (*p == '(' && !depth++ && !open)
        open= p;
      else if (*p == ')' && open && !--depth)
        close= p;
      p++;
    }
  }
  if (!close)
  {
    append(res, create);
    return;
  }

  static const LEX_CSTRING create_table= {STRING_WITH_LEN("CREATE TABLE ")};
  const char *name= create;
  if (!strncmp(name, create_table.str, create_table.length))
    name+= create_table.length;
  std::string table(name, token_end(name, open));

  /* The space before the ")" goes after the last kept definition */
  const char *defs_end= close;
  while (defs_end > open + 1 && my_isspace(&my_charset_latin1, defs_end[-1]))
    defs_end--;

  append_mem(res, create, size_t(open + 1 - create));
  bool any= false;
  for (const char *def= open + 1; def < defs_end; )
  {
    const char *def_end= scan_top_level(def, defs_end, [](const char *p)
                                        { return *p == ','; });
    if (!def_end)
      def_end= defs_end;
    std::string d;
    if (translate_definition(def, def_end, table, out, &d, lat_first))
    {
      if (any)
        append(res, ",");
      append_mem(res, d.data(), d.size());
      any= true;
    }
    def= def_end + (def_end < defs_end);
  }
  /* Without the space after a comment that ends the last key */
  while (defs_end < close && *defs_end == ' ')
    defs_end++;
  append_mem(res, defs_end, size_t(close - defs_end));

  translate_table_options(close, end, table, out, res);
}
