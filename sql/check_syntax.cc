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

#ifdef USE_PRAGMA_IMPLEMENTATION
#pragma implementation                          // gcc: Class implementation
#endif

#ifndef EMBEDDED_LIBRARY

#include "mariadb.h"
#include "sql_class.h"
#include "m_ctype.h"
#include "mysys_err.h"
#include "sql_parse.h"
#include "sp_head.h"
#include "sp_cache.h"
#include "check_syntax.h"

class Syntax_checker_state
{
public:
  LEX_STRING delimiter;
  /* Statement being parsed, up to the end of a multi-statement query */
  const char *query;
  uint query_line;                      // Line where 'query' starts
  uint start_line, end_line;
  char delimiter_buff[16];     // matches mariadb client
  String rest_of_line;

  Syntax_checker_state()
  {
    delimiter_buff[0]= ';';
    delimiter_buff[1]= 0;
    delimiter.str= delimiter_buff;
    delimiter.length= 1;
    start_line= end_line= 1;
  }
  void set_delimiter(const char *str, size_t length)
  {
    length= MY_MIN(sizeof(delimiter_buff)-1, length);
    strmake(delimiter.str, str, length);
    delimiter.length= length;
  }
};


static bool is_empty_line(String *line)
{
  const char *pos, *end;
  for (pos= line->ptr(), end= pos + line->length() ; pos < end; pos++)
  {
    if (!my_isspace(line->charset(), *pos))
      return 0;
  }
  return 1;
}


/* Remove leading space, left after a delimiter */

static void remove_pre_space(String *line)
{
  size_t line_length= line->length();
  char *ptr= (char*) line->ptr();
  char *pos, *end;

  for (pos= ptr, end= pos + line_length ; pos < end; pos++)
  {
    if (!my_isspace(line->charset(), *pos))
    {
      if (pos != ptr)
      {
        size_t length= (size_t) (end - pos);
        bmove(ptr, pos, length);
        line->length(length);
      }
      return;
    }
  }
  line->length(0);                              // Line only had spaces
}


/*
  Like fgets(), but returns the number of bytes read, so that a NUL byte
  in the input can be found. Returns 0 on end of file or read error.
*/

static size_t read_line(MYSQL_FILE *file, char *buffer, size_t size)
{
  /* fgets() never writes '\n' after the end '\0' */
  memset(buffer, '\n', size);
  if (!mysql_file_fgets(buffer, (int) size, file))
    return 0;
  char *end= buffer + size - 1;
  while (*end == '\n')
    end--;
  return (size_t) (end - buffer);
}


/* Print one error. All errors of the checker have this format */

static void print_error(uint line_no, const char *query, size_t length,
                        const char *more, const char *msg, uint code)
{
  fprintf(stdout, "Line: %6u  Query: '%.*s%s'  Error '%s' (%u)\n",
          line_no, (int) length, query, more, msg, code);
}


/*
  Print an error found while reading the input. Shows the start of the
  query read so far, or of the current line if no query is started.
*/

static void print_input_error(const Syntax_checker_state *state,
                              const String *query, const String *line,
                              const char *msg, uint code)
{
  const String *text= query->length() ? query : line;
  print_error(query->length() ? state->start_line : state->end_line,
              text->ptr(), MY_MIN(text->length(), 64), "...", msg, code);
}


/**
  Read the next query from the input, up to the delimiter

  Note that query always ends with a newline, even for the last line
  of a file that may not have a newline.

  @return 0 if ok
  @return 1 if end of file
  @return 2 if error (error is printed)
*/

static int get_query(THD *thd, MYSQL_FILE *file, String *query,
                     Syntax_checker_state *state)
{
  char buffer[1024], line_buffer[1024];
  /* Use the current client charset, it may be changed by SET NAMES */
  CHARSET_INFO *charset_info= thd->variables.character_set_client;
  String line(line_buffer, sizeof(line_buffer), charset_info);
  bool eof= 0, found_end= 0;

  query->set_charset(charset_info);
  query->length(0);
  while (!eof && !found_end)
  {
    const char *pos, *end;
    bool in_comment= 0;
    char in_quote= 0;

    line.length(0);
    state->start_line= state->end_line;
    remove_pre_space(&state->rest_of_line);
    if (state->rest_of_line.length())
      state->start_line--;            // Query starts on previous line

    for (found_end= 0 ; !found_end ;)
    {
      if (state->rest_of_line.length())
      {
        /* Data left from previous line */
        line.copy(state->rest_of_line);
        state->rest_of_line.length(0);
      }
      else
      {
        /*
          Read a full line. These errors stop the check, as we can't find
          where the next query starts.
        */
        size_t length;
        while ((length= read_line(file, buffer, sizeof(buffer))))
        {
          line.append(buffer, length);
          if (strlen(buffer) != length)
          {
            /* Like the client without --binary-mode */
            print_input_error(state, query, &line,
                              "ASCII '\\0' appeared in the statement",
                              ER_PARSE_ERROR);
            return 2;
          }
          if (buffer[length-1] == '\n')
            break;
        }
        eof= !length;
        if (eof && ferror(file->m_file))
        {
          char msg[100];
          my_snprintf(msg, sizeof(msg), "Error reading input (Errcode: %d)",
                      errno);
          print_input_error(state, query, &line, msg,
                            ER_ERROR_ON_READ);
          return 2;
        }
        state->end_line++;
        found_end= eof;
      }

      if (!line.length() || *(line.ptr()+line.length()-1) != '\n')
      {
        /* Add \n as a safeguard for testing of quotes and comments later */
        line.append('\n');
      }
      line.length(line.length()-1);           // Remove end '\n'
      /* Like the client, remove '\r' of a Windows line end */
      if (line.length() && line.ptr()[line.length()-1] == '\r')
        line.length(line.length()-1);

      /*
        Start of a new statement. Like the client, '--' without a space
        is a comment and DELIMITER is a command only here.
      */
      const char *query_start= NULL;
      if (!query->length())
      {
        const char *line_end= line.ptr() + line.length();
        for (query_start= line.ptr();
             query_start < line_end && my_isspace(charset_info, *query_start);
             query_start++) ;
      }

      /* Check if complete line */
      for (pos= line.ptr(), end= pos + line.length() ; pos < end; )
      {
        int length;
        if (charset_info->use_mb() &&
            (length= my_ismbchar(charset_info, pos, end)))
        {
          while (length--)
            pos++;
          continue;
        }
        if (in_quote)
        {
          /*
            Like the client: backslash escapes only in strings, not in
            identifiers, and not with NO_BACKSLASH_ESCAPES.
          */
          if (pos[0] == '\\' && pos != end-1 &&
              in_quote != '`' &&
              !(in_quote == '"' &&
                (thd->variables.sql_mode & MODE_ANSI_QUOTES)) &&
              !(thd->variables.sql_mode & MODE_NO_BACKSLASH_ESCAPES))
          {
            pos+= 2;
            continue;
          }
          if (pos[0] != in_quote)
            pos++;
          else if (pos[1] == in_quote)
            pos+= 2;
          else
          {
            in_quote= 0;
            pos++;
          }
          continue;
        }
        if (in_comment)
        {
          if (pos[0] == '*' && pos[1] == '/')
          {
            in_comment= 0;
            pos+= 2;
          }
          else
            pos++;
          continue;
        }
        /* No active comment or quote */
        if (pos[0] == '/' && pos[1] == '*')
        {
          in_comment= 1;
          pos+= 2;
          continue;
        }
        if (pos[0] == '#' ||
            ((pos[0] == '-' && pos[1] == '-') &&
             (pos == query_start || my_isspace(charset_info, pos[2]))))
        {
          /* Found end of line comment. Remove comment */
          line.length(pos - line.ptr());
          break;
        }
        if (*pos == '\'' || *pos == '"' || *pos == '`')
        {
          in_quote= *pos++;
          continue;
        }
        if (*pos == '\\' && pos < end-1)
        {
          pos+=2;                               // Escaped character
          continue;
        }

        /* DELIMITER xxx or DELIMITER 'xxx', like the client */
        if (pos == query_start && (size_t) (end - pos) > 9 &&
            !charset_info->strnncoll(pos, 9, STRING_WITH_LEN("DELIMITER")) &&
            my_isspace(charset_info, pos[9]))
        {
          const char *p= pos + 9, *delim_start;
          char quote= 0;
          while (p < end && my_isspace(charset_info, *p)) p++;
          if (p < end && (*p == '\'' || *p == '"' || *p == '`'))
            quote= *p++;
          for (delim_start= p;
               p < end && (quote ? *p != quote : !my_isspace(charset_info, *p));
               p++) ;
          if (p > delim_start && (!quote || p < end))
          {
            state->set_delimiter(delim_start, (size_t) (p - delim_start));
            line.length(0);
            break;
          }
        }
        if (!strncmp(pos, state->delimiter.str,
                     state->delimiter.length))
        {
          size_t length= (size_t) (pos - line.ptr());
          found_end= 1;
          /* Remember rest of line */
          state->rest_of_line.copy(pos + state->delimiter.length,
                                   line.length() - length -
                                   state->delimiter.length,
                                   line.charset());
          line.length(length);        // Remove delimiter
          break;
        }
        pos++;
      }
      /* Comments are already removed above */
      if (!in_comment && !in_quote && !found_end && !line.length())
      {
        if (!query->length())
          state->start_line= state->end_line;
        else
          query->append('\n');   // keep line count for multi-stmts
        continue;                // Skip empty or comment lines
      }

      query->append(line);

      /*
        Like the server for the query sent by the client: the limit is for
        the query up to the delimiter, not for the line. Checked also for
        an unfinished query, as it can only grow.
      */
      if (query->length() > thd->variables.max_allowed_packet)
      {
        char msg[100];
        my_snprintf(msg, sizeof(msg), "Query is bigger than "
                    "max_allowed_packet (%lu). Aborting parsing",
                    thd->variables.max_allowed_packet);
        print_input_error(state, query, &line, msg,
                          ER_NET_PACKET_TOO_LARGE);
        return 2;
      }

      if (eof && !query->length())
        return 1;
      query->append('\n');
      line.length(0);
    }
    if (is_empty_line(query) && !eof)           // Skip empty lines
    {
      query->length(0);
      found_end= 0;
      continue;
    }
  }
  /*
    Ensure we do not return empty lines. Note that all found lines
    will end with a newline.
  */
  DBUG_ASSERT(query->length() > 1 || eof);
  return eof && query->length() == 0;
}


/*
  Print errors. Notes and warnings are skipped, as the statement would
  still succeed on the server (e.g. a stored function with the name of a
  native function gives a note, while a UDF with such a name is an error).

  Error status is set by THD::raise_condition() when we return false.
*/

class Syntax_checker_error_handler : public Internal_error_handler
{
  const Syntax_checker_state *state;
public:
  Syntax_checker_error_handler(const Syntax_checker_state *state_arg)
    :state(state_arg) {}
  bool handle_condition(THD *thd,
                        uint sql_errno,
                        const char* sqlstate,
                        Sql_condition::enum_warning_level *level,
                        const char* msg,
                        Sql_condition ** cond_hdl) override
  {
    if (*level != Sql_condition::WARN_LEVEL_ERROR)
      return false;
    size_t length= strlen(state->query);
    DBUG_ASSERT(length != 0);
    print_error(state->query_line, state->query,
                MY_MIN(length - 1, 1024),          // No end newline
                "", msg, sql_errno);
    return false;
  }
};


/*
  Variables that change how the following statements are parsed:
  sql_mode (ANSI_QUOTES, ORACLE, ...) and character_set_client
  (how the bytes of the query are read).
*/

static bool is_parser_var(const sys_var *var)
{
  return var == Sys_sql_mode_ptr || var == Sys_character_set_client_ptr;
}


/*
  Can the value be computed in --check-syntax mode?
  Only constants, user variables and the variables in is_parser_var()
  are accepted. Other expressions may have side effects (SLEEP(),
  LOAD_FILE(), ...) or need things that are not initialized (tables,
  time zones, ...).
*/

static bool syntax_checker_known_value(Item *value)
{
  if (!value)                                   // SET ... = DEFAULT
    return true;
  if (value->basic_const_item())
    return true;
  if (value->type() != Item::FUNC_ITEM)
    return false;
  Item_func *func= static_cast<Item_func*>(value);
  if (func->functype() == Item_func::GUSERVAR_FUNC)
    return true;
  return (func->functype() == Item_func::GSYSVAR_FUNC &&
          is_parser_var(static_cast<Item_func_get_system_var*>(func)->
                        get_var()));
}


/*
  Is the value a user variable that is not set? This happens when it was
  set to a value that could not be computed, or was never set in the
  input (e.g. a dump that expects it from an earlier session).
*/

static bool syntax_checker_unset_user_var(THD *thd, Item *value)
{
  if (!value || value->type() != Item::FUNC_ITEM ||
      static_cast<Item_func*>(value)->functype() != Item_func::GUSERVAR_FUNC)
    return false;
  LEX_CSTRING name= static_cast<Item_func_get_user_var*>(value)->name;
  user_var_entry *entry= get_variable(&thd->user_vars, &name, false);
  return !entry || !entry->value;
}


/*
  Should this SET item be applied in --check-syntax mode?

  Kept: user variables, session sql_mode and character_set_client,
  SET NAMES and SET CHARACTER SET. Everything else (GLOBAL, other
  variables, SET PASSWORD/ROLE) is irrelevant for parsing or needs
  things that are not initialized.

  A user variable whose value can't be computed is set to NULL, as its
  real value is not known. sql_mode or character_set_client set from such
  a value is skipped.
*/

static bool syntax_checker_should_apply(THD *thd, set_var_base *base)
{
  if (set_var_user *user_var= dynamic_cast<set_var_user*>(base))
  {
    Item **value= user_var->item()->arguments();
    if (!syntax_checker_known_value(*value))
      *value= new (thd->mem_root) Item_null(thd);
    return true;
  }
  if (base->is_system())
  {
    set_var *sv= static_cast<set_var*>(base);
    return sv->type != OPT_GLOBAL && is_parser_var(sv->var) &&
           syntax_checker_known_value(sv->value) &&
           !syntax_checker_unset_user_var(thd, sv->value);
  }
  return dynamic_cast<set_var_collation_client*>(base);   // SET NAMES, ...
}


/*
  Apply SET in --check-syntax (parse_only) mode, so that the following
  statements are parsed with the right sql_mode and client character set.
  User variables are kept for dumps that do:
    SET @OLD_SQL_MODE=@@SQL_MODE, SQL_MODE='...';
    ...
    SET SQL_MODE=@OLD_SQL_MODE;
*/

static void set_vars_for_syntax_checker(THD *thd)
{
  List_iterator_fast<set_var_base> it(thd->lex->var_list);
  List<set_var_base> vars;
  set_var_base *base;

  while ((base= it++))
    if (syntax_checker_should_apply(thd, base))
      vars.push_back(base, thd->mem_root);
  sql_set_variables(thd, &vars, false);   // Check all, then update all
}


/*
  Keep a parsed CREATE PACKAGE, so that a following CREATE PACKAGE BODY
  finds it. Parsing the body needs the package specification: the body
  is allowed only after CREATE PACKAGE, and the specification tells which
  routine calls go to the package. A server reads it from mysql.proc and
  caches it in thd->sp_package_spec_cache (see
  Sp_handler::db_find_and_cache_routine()), we put it into the cache
  directly.
  DROP PACKAGE removes it again. DROP PACKAGE BODY keeps the specification.
*/

static void cache_package_for_syntax_checker(THD *thd)
{
  LEX *lex= thd->lex;
  sp_head *sp= lex->sphead, *old;

  if (thd->is_error())
    return;
  if (lex->sql_command == SQLCOM_DROP_PACKAGE)
  {
    if ((old= sp_cache_lookup(&thd->sp_package_spec_cache, lex->spname)))
      sp_cache_remove(&thd->sp_package_spec_cache, &old);
    return;
  }
  if (!sp)
    return;
  if ((old= sp_cache_lookup(&thd->sp_package_spec_cache, sp)))
  {
    if (lex->create_info.if_not_exists())
      return;                       // Keep the old one, like the server
    sp_cache_remove(&thd->sp_package_spec_cache, &old);
  }
  sp_cache_insert(&thd->sp_package_spec_cache, sp);
  lex->sphead= NULL;                // Now owned by the cache
}


/*
  USE db: change the current database, so that unqualified names in
  later statements (packages) get it. Only the name is checked, like
  mysql_change_db(), the database doesn't need to exist.
*/

static void change_db_for_syntax_checker(THD *thd)
{
  LEX_CSTRING db= thd->lex->first_select_lex()->db;
  DBNameBuffer db_buff;

  if (lower_case_table_names == 1)
    db= db_buff.copy_casedn(&my_charset_utf8mb3_general_ci,
                            db).to_lex_cstring();
  if (!Lex_ident_db::check_name_with_error(db))
    thd->set_db(&db);
}


/*
  Called by mysql_parse() instead of mysql_execute_command() with
  --check-syntax. Only statements that change how the following
  statements are parsed have an effect.
*/

void syntax_check_command(THD *thd)
{
  switch (thd->lex->sql_command) {
  case SQLCOM_SET_OPTION:
    set_vars_for_syntax_checker(thd);
    break;
  case SQLCOM_CREATE_PACKAGE:
  case SQLCOM_DROP_PACKAGE:
    cache_package_for_syntax_checker(thd);
    break;
  case SQLCOM_CHANGE_DB:
    change_db_for_syntax_checker(thd);
    break;
  default:
    break;
  }
}


/* This is needed as we have THD on the stack */
PRAGMA_DISABLE_CHECK_STACK_FRAME

/*
  Check the syntax of all queries in the input (--check-syntax).
  Queries are split like the mariadb client does, and parsed but not
  executed. Errors are printed on stdout, one line per error.

  @return 0                             no errors
  @return EXIT_CHECK_SYNTAX_ERROR       syntax errors, printed on stdout
  @return EXIT_CHECK_SYNTAX_INCOMPLETE  input could not be fully checked
*/

int syntax_checker(MYSQL_FILE *file)
{
  String query;
  bool error= 0;
  int res;
  THD thd(next_thread_id());
  Syntax_checker_state state;
  Syntax_checker_error_handler err_handler(&state);
  const LEX_CSTRING dummy_db= { STRING_WITH_LEN("dummy") };
  DBUG_ENTER("syntax_checker");

  thd.store_globals();                  // Setup current_thd and mysys_var
  thd.init();                           // Needed for error messages
  thd.set_db(&dummy_db);                // Needed when db not specified in query
  thd.push_internal_handler(&err_handler);
  thd.client_capabilities|= CLIENT_MULTI_QUERIES; // allow multi-stmt queries

  if (isatty(fileno(file->m_file)))
  {
    fprintf(stderr, "MariaDB syntax checker (interactive mode).\n");
    fprintf(stderr, "Enter SQL statement followed by a semicolon(;). "
            "Press Ctrl-D to exit.\n\n");
  }

  while (!(res= get_query(&thd, file, &query, &state)))
  {
    Parser_state parser_state;
    char *stmt, *query_end;

    /* queries should always end with an end \0 to allow easy printing of it */
    query.append('\0'); query.length(query.length()-1);
    stmt= (char*) query.ptr();
    query_end= stmt + query.length();
    state.query_line= state.start_line;

    if (parser_state.init(&thd, stmt, query.length()))
    {
      thd.protocol->end_statement();
      sql_print_error("Got fatal error while initialising parser");
      res= 2;
      break;
    }
    parser_state.parse_only= 1;

    /*
      Parse all statements in the query, like dispatch_command() does for
      COM_QUERY with multi-statements.
    */
    for (;;)
    {
      const char *next;
      bool stop;
      uint length= (uint) (query_end - stmt);   // <= max_allowed_packet

      thd.set_query_and_id(stmt, length, thd.charset(), next_query_id());
      thd.set_time();
      state.query= stmt;                 // For error printing
      mysql_parse(&thd, stmt, length, &parser_state);
      error|= thd.is_error();
      /* Like the server, don't continue after an error */
      stop= thd.is_error() || !parser_state.m_lip.found_semicolon;
      next= parser_state.m_lip.found_semicolon;
      thd.clear_error(1);
      delete_explain_query(thd.lex);
      thd.reset_kill_query();  /* Ensure that killed_errmsg is released */
      thd.get_stmt_da()->reset_diagnostics_area();
      if (stop)
        break;

      /* Skip to next statement, counting lines for error printing */
      for ( ; stmt < next; stmt++)
        state.query_line+= (*stmt == '\n');
      while (stmt < query_end && my_isspace(thd.charset(), *stmt))
        state.query_line+= (*stmt++ == '\n');
      if (stmt == query_end)
        break;
      parser_state.reset(stmt, (uint) (query_end - stmt));
    }
    /*
      Free memory only after all statements are parsed, like
      dispatch_command(). The parser buffers are on thd.mem_root.
    */
    free_root(thd.mem_root,MYF(MY_KEEP_PREALLOC));
  }
  thd.pop_internal_handler();
  query.free();
  set_current_thd(0);
  DBUG_RETURN(res == 2 ? EXIT_CHECK_SYNTAX_INCOMPLETE :
              error ? EXIT_CHECK_SYNTAX_ERROR : 0);
}

#endif /* EMBEDDED_LIBRARY */
