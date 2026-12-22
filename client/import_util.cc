/*
   Copyright (c) 2024, MariaDB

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
  This file contains some routines to do client-side parsing of CREATE TABLE
  statements. The goal is to extract the primary key, constraints, and
  secondary key. his is useful for optimizing the import process, to delay
  secondary index creation until after the data has been loaded.
*/

#include <string>
#include <vector>
#include <my_global.h>
#include <m_ctype.h>
#include <pcre2posix.h>

#include "import_util.h"
#include <assert.h>

/**
 * Extract the first CREATE TABLE statement from a script.
 *
 * @param script The input script containing SQL statements.
 * @return std::string The first CREATE TABLE statement found, or an empty
 * string if not found.
 */
std::string extract_first_create_table(const std::string &script)
{
  regex_t create_table_regex;
  regmatch_t match[2];
  const char *pattern= "(CREATE\\s+TABLE\\s+[^;]+;)\\s*\\n";
  regcomp(&create_table_regex, pattern, REG_EXTENDED);

  if (regexec(&create_table_regex, script.c_str(), 2, match, 0) == 0)
  {
    std::string result=
        script.substr(match[1].rm_so, match[1].rm_eo - match[1].rm_so);
    regfree(&create_table_regex);
    return result;
  }

  regfree(&create_table_regex);
  return "";
}

/*
  Return a same-length copy of the script with the text inside quoted
  identifiers, strings and comments replaced by 'x' (line feeds inside
  comments are kept). An identifier, or the database name in the dump
  header comment, can hold any character, so the patterns below must
  not match on that text. Offsets in the copy map back to the original.
  Executable comments, with ! or M! after the opening, are code for the
  server, so they are left as code.

  The quotes are read as the server reads them in the given sql_mode and
  character set, as a quote that closes for us but not for the server
  would hide statements from the patterns.
*/
std::string mask_non_code(const std::string &script, const MaskOptions &opts)
{
  std::string res(script);
  const size_t len= res.size();
  /* Length of the character at i, a multibyte one is never split */
  auto char_len= [&](size_t i) -> size_t
  {
    if (!opts.cs || !opts.cs->use_mb())
      return 1;
    int l= opts.cs->charlen(script.data() + i, script.data() + len);
    return l > 1 ? l : 1;
  };
  /* A "--" starts a comment if a space, a control character or the end follows */
  auto blank= [&](unsigned char ch) -> bool
  {
    if (opts.cs && opts.cs->m_ctype)
      return my_isspace(opts.cs, ch) || my_iscntrl(opts.cs, ch);
    return ch <= ' ' || ch == 0x7F;
  };
  for (size_t i= 0; i < len; i++)
  {
    const char c= res[i];
    const size_t cl= char_len(i);
    if (cl > 1)
    {
      i+= cl - 1;
    }
    else if (c == '`' || c == '"' || c == '\'' || (c == '[' && opts.mssql))
    {
      const char close= c == '[' ? ']' : c;
      /* A backslash escapes in a string, not in an identifier */
      const bool escapes= c != '`' && c != '[' &&
                          !(c == '"' && (opts.ansi_quotes || opts.mssql)) &&
                          !opts.no_backslash_escapes;
      /* Up to the closing quote; a doubled quote does not close */
      for (i++; i < len; i++)
      {
        const size_t l= char_len(i);
        if (l > 1)
        {
          for (size_t k= 0; k < l; k++)
            res[i + k]= 'x';
          i+= l - 1;
          continue;
        }
        if (res[i] == close)
        {
          if (i + 1 < len && res[i + 1] == close)
            res[i++]= 'x';
          else
            break;
        }
        else if (res[i] == '\\' && escapes && i + 1 < len)
          res[i++]= 'x';
        res[i]= 'x';
      }
    }
    else if (c == '#' ||
             (c == '-' && i + 1 < len && res[i + 1] == '-' &&
              (i + 2 == len || blank(res[i + 2]))))
    {
      /* Up to the end of the line */
      for (; i < len && res[i] != '\n'; i++)
        res[i]= 'x';
    }
    else if (c == '/' && i + 1 < len && res[i + 1] == '*' &&
             !(i + 2 < len && res[i + 2] == '!') &&
             !(i + 3 < len && res[i + 2] == 'M' && res[i + 3] == '!'))
    {
      /* Up to the closing star and slash */
      size_t end= res.find("*/", i + 2);
      end= end == std::string::npos ? len : end + 2;
      for (; i < end; i++)
      {
        if (res[i] != '\n')
          res[i]= 'x';
      }
      i--;
    }
  }
  assert(res.size() == script.size());
  return res;
}

/*
  A dump made with --compatible=ansi quotes identifiers with ", so read every
  dump that way. In the other dumps a " outside a string is only in a trigger
  body, which is masked again with the sql_mode of the trigger.
*/
MaskOptions dump_mask_options()
{
  MaskOptions opts;
  opts.ansi_quotes= true;
  return opts;
}

/* If the word w is at pos in s, with no letter, digit, _ or $ after it */
static bool word_at(const std::string &s, size_t pos, const std::string &w)
{
  const size_t n= w.size();
  if (pos >= s.size() || s.compare(pos, n, w))
    return false;
  const unsigned char c= pos + n < s.size() ? s[pos + n] : ' ';
  return !isalnum(c) && c != '_' && c != '$';
}

/*
  Offset of the code in the line [b, e) of s, after the opening of an
  executable comment, if the line has one.
*/
size_t line_code(const std::string &s, size_t b, size_t e)
{
  size_t i= s.find_first_not_of(" \t", b);
  if (i == std::string::npos || i >= e)
    return e;
  if (!s.compare(i, 3, "/*!") || !s.compare(i, 4, "/*M!"))
  {
    i= s.find_first_not_of(' ', s.find(' ', i));
    if (i == std::string::npos || i >= e)
      return e;
  }
  return i;
}

/*
  Check if the first line of code that starts with CREATE in a masked
  script makes a view. mariadb-dump writes every line before it in the
  character set of the dump: a quoted name there is masked, and an unquoted
  one does not start a line. The lines after it are not read, as a view
  body is in the character set the view was made with and a trigger body
  in its own sql_mode.
*/
bool creates_view(const std::string &masked)
{
  for (size_t b= 0; b < masked.size();)
  {
    size_t e= masked.find('\n', b);
    if (e == std::string::npos)
      e= masked.size();
    const size_t i= line_code(masked, b, e);
    if (word_at(masked, i, "CREATE"))
    {
      const size_t w= masked.find_first_not_of(" \t\n", i + 6);
      return word_at(masked, w, "ALGORITHM") || word_at(masked, w, "VIEW");
    }
    b= e + 1;
  }
  return false;
}

TableDDLInfo::TableDDLInfo(const std::string &create_table_stmt)
{
  /* Match on the masked copy, take the text from the original script */
  const std::string masked= mask_non_code(create_table_stmt,
                                          dump_mask_options());
  /* A view has no keys or constraints */
  if (creates_view(masked))
    return;
  regex_t primary_key_regex, constraint_regex, index_regex, engine_regex,
      table_name_regex;
  constexpr size_t MAX_MATCHES= 10;
  regmatch_t match[10];

  regcomp(&primary_key_regex, "\\n\\s*(PRIMARY\\s+KEY\\s+(.*?)),?\\n",
          REG_EXTENDED);
  regcomp(&constraint_regex,
          "\\n\\s*(CONSTRAINT\\s+(`?(?:[^`]|``)+`?)\\s+.*?),?\\n",
          REG_EXTENDED);
  regcomp(&index_regex,
          "\\n\\s*(((?:UNIQUE|FULLTEXT|VECTOR|SPATIAL)\\s+)?(INDEX|KEY)\\s+(`(?:[^`]|``)+`)\\s+.*?),?\\n",
          REG_EXTENDED);
  regcomp(&engine_regex, "\\bENGINE\\s*=\\s*(\\w+)", REG_EXTENDED);
  regcomp(&table_name_regex, "CREATE\\s+TABLE\\s+(`?(?:[^`]|``)+`?)\\s*\\(",
          REG_EXTENDED);

  const char *stmt= masked.c_str();
  const char *orig= create_table_stmt.c_str();
  const char *search_start= stmt;

  // Extract primary key
  if (regexec(&primary_key_regex, search_start, MAX_MATCHES, match, 0) == 0)
  {
    primary_key= {std::string(orig + match[1].rm_so,  match[1].rm_eo - match[1].rm_so),
        "PRIMARY"};
  }

  // Extract constraints and foreign keys
  search_start= stmt;
  while (regexec(&constraint_regex, search_start, MAX_MATCHES, match, 0) == 0)
  {
    assert(match[2].rm_so != -1);
    assert(match[1].rm_so != -1);
    const char *start= orig + (search_start - stmt);
    std::string name(start + match[2].rm_so, match[2].rm_eo - match[2].rm_so);
    std::string definition(start + match[1].rm_so, match[1].rm_eo - match[1].rm_so);
    constraints.push_back({definition, name});
    search_start+= match[0].rm_eo - 1;
  }

  // Extract secondary indexes
  search_start= stmt;
  while (regexec(&index_regex, search_start, MAX_MATCHES, match, 0) == 0)
  {
    assert(match[4].rm_so != -1);
    const char *start= orig + (search_start - stmt);
    std::string name(start + match[4].rm_so, match[4].rm_eo - match[4].rm_so);
    std::string definition(start + match[1].rm_so, match[1].rm_eo - match[1].rm_so);
    secondary_indexes.push_back({definition, name});
    search_start+= match[0].rm_eo -1;
  }

  // Extract storage engine
  if (regexec(&engine_regex, stmt, MAX_MATCHES, match, 0) == 0)
  {
    storage_engine= std::string(orig + match[1].rm_so,  match[1].rm_eo - match[1].rm_so);
  }

  // Extract table name
  if (regexec(&table_name_regex, stmt, MAX_MATCHES, match, 0) == 0)
  {
    table_name= std::string(orig + match[1].rm_so,  match[1].rm_eo - match[1].rm_so);
  }
  if (primary_key.definition.empty() && storage_engine == "InnoDB")
  {
    for (const auto &index : secondary_indexes)
    {
      if (index.definition.find("UNIQUE") != std::string::npos)
      {
        non_pk_clustering_key_name= index.name;
        break;
      }
    }
  }
  regfree(&primary_key_regex);
  regfree(&constraint_regex);
  regfree(&index_regex);
  regfree(&engine_regex);
  regfree(&table_name_regex);
}

/**
 Convert a KeyOrConstraintDefinitionType enum value to its
 corresponding string representation.

 @param type The KeyOrConstraintDefinitionType enum value.
 @return std::string The string representation of the
  KeyOrConstraintDefinitionType.
*/
static std::string to_string(KeyOrConstraintType type)
{
  switch (type)
  {
  case KeyOrConstraintType::CONSTRAINT:
    return "CONSTRAINT";
  case KeyOrConstraintType::INDEX:
    return "INDEX";
  default:
    return "UNKNOWN";
  }
}

std::string TableDDLInfo::generate_alter_add(
    const std::vector<KeyDefinition> &definitions,
    KeyOrConstraintType type) const
{
  if (definitions.empty() ||
      (type == KeyOrConstraintType::INDEX && definitions.size() == 1
      && !non_pk_clustering_key_name.empty()))
  {
    return "";
  }

  std::string sql= "ALTER TABLE " + table_name + " ";
  bool need_comma= false;
  for (const auto &definition : definitions)
  {
    /*
      Do not add or drop clustering secondary index
    */
    if (type == KeyOrConstraintType::INDEX &&
        definition.name == non_pk_clustering_key_name)
      continue;

    if (need_comma)
      sql+= ", ";
    else
      need_comma= true;
    sql+= "ADD " + definition.definition;
  }
  return sql;
}

std::string TableDDLInfo::generate_alter_drop(
    const std::vector<KeyDefinition> &definitions, KeyOrConstraintType type) const
{
  if (definitions.empty() ||
      (type == KeyOrConstraintType::INDEX && definitions.size() == 1 &&
       !non_pk_clustering_key_name.empty()))
  {
    return "";
  }

  std::string sql= "ALTER TABLE " + table_name + " ";
  bool need_comma= false;
  for (const auto &definition : definitions)
  {
    if (type == KeyOrConstraintType::INDEX &&
        definition.name == non_pk_clustering_key_name)
      continue;

    if (need_comma)
      sql+= ", ";
    else
      need_comma= true;
    sql+= "DROP " + to_string(type) + " " +
          definition.name;
  }
  return sql;
}
