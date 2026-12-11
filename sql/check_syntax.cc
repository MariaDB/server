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
#include "sql_parse.h"
#include "sp_head.h"
#include "sp_cache.h"
#include "check_syntax.h"

class Syntax_checker_state
{
public:
  LEX_STRING delimiter;
  const char *query;                    // Statement being checked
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
  void free()
  {
    rest_of_line.free();
  }
};

Syntax_checker_state syntax_parser;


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


/*
  Remove pre-space in string
*/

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


/*
  Print an error found while reading the input. Shows the query
  read so far, or the current line if no query is started.
*/

static void print_input_error(const String *query, const String *line,
                              uint line_no, const char *msg, int code)
{
  const String *text= query->length() ? query : line;
  fprintf(stdout, "Line: %6u  Query: '%.*s...'  Error '%s' (%d)\n",
          query->length() ? syntax_parser.start_line : line_no,
          (int) MY_MIN(text->length(), 64), text->ptr(), msg, code);
}


/**
  Read a query from stdin

  Note that query always ends with a newline, even for the last line
  of a file that may not have a newline.

  @return 0 if ok
  @return 1 if end of file
  @return 2 if error (error is printed)
*/

static int get_query(THD *thd, MYSQL_FILE *file, String *query)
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
    syntax_parser.start_line= syntax_parser.end_line;
    remove_pre_space(&syntax_parser.rest_of_line);
    if (syntax_parser.rest_of_line.length())
      syntax_parser.start_line--;            // Query starts on previous line

    for (found_end= 0 ; !found_end ;)
    {
      if (syntax_parser.rest_of_line.length())
      {
        /* Data left from prevous line */
        line.copy(syntax_parser.rest_of_line);
        syntax_parser.rest_of_line.length(0);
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
            print_input_error(query, &line, syntax_parser.end_line,
                              "ASCII '\\0' appeared in the statement",
                              ER_PARSE_ERROR);
            return 2;
          }
          if (line.length() + query->length() >
              thd->variables.max_allowed_packet)
          {
            char msg[100];
            my_snprintf(msg, sizeof(msg), "Query is bigger than "
                        "max_allowed_packet (%lu). Aborting parsing",
                        thd->variables.max_allowed_packet);
            print_input_error(query, &line, syntax_parser.end_line, msg,
                              ER_NET_PACKET_TOO_LARGE);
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
          print_input_error(query, &line, syntax_parser.end_line, msg,
                            ER_ERROR_ON_READ);
          return 2;
        }
        syntax_parser.end_line++;
        found_end= eof;
      }

      if (!line.length() || *(line.ptr()+line.length()-1) != '\n')
      {
        /* Add \n as a safe guard for testing of quotes and comments later */
        line.append('\n');
      }
      line.length(line.length()-1);           // Remove end '\n'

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
            syntax_parser.set_delimiter(delim_start, (size_t) (p - delim_start));
            line.length(0);
            break;
          }
        }
        if (!strncmp(pos, syntax_parser.delimiter.str,
                     syntax_parser.delimiter.length))
        {
          size_t length= (size_t) (pos - line.ptr());
          found_end= 1;
          /* Remember rest of line */
          syntax_parser.rest_of_line.copy(pos + syntax_parser.delimiter.length,
                                          line.length() - length -
                                          syntax_parser.delimiter.length,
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
          syntax_parser.start_line= syntax_parser.end_line;
        else
          query->append('\n');   // keep line count for multi-stmts
        continue;                // Skip empty or comment lines
      }

      query->append(line);

      if (eof && !query->length())
        return 1;
      query->append('\n');
      line.length(0);

#ifdef NOT_TO_BE_USED_BY_DEFAULT
      /*
        If line ends with delimiter + newline then return the line
        if we are in a comment or in a quote. This is to detect
        lines with bad comments or bad quoting
      */
      if (!found_end && !eof && (in_comment || in_quote))
      {
        const char *end= query->ptr() + query->length();
        if (query->length() > syntax_parser.delimiter.length &&
            !strncmp(end - syntax_parser.delimiter.length -1,
                     syntax_parser.delimiter.str,
                     syntax_parser.delimiter.length))
          found_end= 1;
        break;
      }
#endif
    }
    if (is_empty_line(query) && !eof)           // Skipp empty lines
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

class plugin_parser_error_handler : public Internal_error_handler
{
public:
  bool handle_condition(THD *thd,
                        uint sql_errno,
                        const char* sqlstate,
                        Sql_condition::enum_warning_level *level,
                        const char* msg,
                        Sql_condition ** cond_hdl) override
  {
    if (*level != Sql_condition::WARN_LEVEL_ERROR)
      return false;
    DBUG_ASSERT(strlen(syntax_parser.query) != 0);
    /*
      CREATE PACKAGE BODY looks for its CREATE PACKAGE in the cache filled
      by cache_package_for_syntax_checker() and then in mysql.proc, which
      doesn't exist here. This is the only place where the parser opens
      mysql.proc and reports errors, so this error means that CREATE PACKAGE
      was not found earlier in the input. lex->sql_command can't be used,
      as open_system_tables_for_read() sets it to SQLCOM_SELECT.
      The package name is not known here.
    */
    if (sql_errno == ER_NO_SUCH_TABLE && strstr(msg, "mysql.proc"))
    {
      sql_errno= ER_SP_DOES_NOT_EXIST;
      msg= "PACKAGE does not exist: CREATE PACKAGE must come before "
           "CREATE PACKAGE BODY";
    }
    fprintf(stdout, "Line: %6u  Query: '%.*s'  Error '%s' (%d)\n",
            syntax_parser.query_line,
            MY_MIN((int) strlen(syntax_parser.query)-1, // No newline
                   1024),
            syntax_parser.query,
            msg, sql_errno);
    /* Mark error for mysql_parse */
    thd->get_stmt_da()->set_error_status(sql_errno);
    return false;
  }
};


/*
  Keep a parsed CREATE PACKAGE, so that a following CREATE PACKAGE BODY
  finds it. Parsing the body needs the package specification: the body
  is allowed only after CREATE PACKAGE, and the specification tells which
  routine calls go to the package. A server reads it from mysql.proc and
  caches it in thd->sp_package_spec_cache, we put it into the cache
  directly, like sp_compile() + sp_cache_insert() do.
  DROP PACKAGE removes it again. DROP PACKAGE BODY keeps the specification.

  Called from mysql_parse() with --check-syntax for CREATE PACKAGE and
  DROP PACKAGE.
*/

void cache_package_for_syntax_checker(THD *thd)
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


/* This is needed as we have THD on the stack */
PRAGMA_DISABLE_CHECK_STACK_FRAME

bool syntax_checker(MYSQL_FILE *file)
{
  String query;
  bool error= 0;
  int res;
  THD thd(next_thread_id());
  plugin_parser_error_handler err_handler;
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
    fprintf(stderr, "Enter SQL statement followed by a semicolon(;). Press Ctrl-D to exit.\n\n");
  }

  while (!(res= get_query(&thd, file, &query)))
  {
    Parser_state parser_state;
    char *stmt, *query_end;

    /* queries should always end with an end \0 to allow easy printing of it */
    query.append('\0'); query.length(query.length()-1);
    stmt= (char*) query.ptr();
    query_end= stmt + query.length();
    syntax_parser.query_line= syntax_parser.start_line;

    if (parser_state.init(&thd, stmt, query.length()))
    {
      thd.protocol->end_statement();
      fprintf(stderr, "Got fatal error while initialising parser\n");
      error= 1;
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
      syntax_parser.query= stmt;                 // For error printing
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
        syntax_parser.query_line+= (*stmt == '\n');
      while (stmt < query_end && my_isspace(thd.charset(), *stmt))
        syntax_parser.query_line+= (*stmt++ == '\n');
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
  if (res == 2)
    error= 1;                           // Input could not be read
  thd.pop_internal_handler();
  query.free();
  syntax_parser.free();
  set_current_thd(0);
  DBUG_RETURN(error);
}

#endif /* EMBEDDED_LIBRARY */
