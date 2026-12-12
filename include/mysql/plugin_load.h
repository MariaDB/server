/* Copyright (c) 2026, Mohammad El-Shennawy and MariaDB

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

#ifndef _my_plugin_load_h_
#define _my_plugin_load_h_

/**
  @file

  Plugin API for LOAD DATA / LOAD XML source and parser plugins
  (MDEV-28395). A LOAD statement is served by two plugins: a
  source plugin (see @ref load_source_plugin_data) that provides the
  bytes of the statement, and a parser plugin (see
  @ref load_parser_plugin_data) that turns the bytes into rows.
*/

#include "plugin.h"

/**
   @defgroup load_source_plugin_data LOAD Data Source Plugin
   @ingroup plugin_types

   A LOAD data source plugin decides where the bytes of a
   LOAD DATA / LOAD XML ... INFILE statement come from: a file on the
   server, the client stream behind LOCAL, and, in the future, network
   locations such as http or s3. This version of the interface is the
   reading side only; the writing side for SELECT ... INTO OUTFILE /
   DUMPFILE will be a separate design under a new interface version,
   together with the OUTFILE syntax change of MDEV-28395.

   @section load_source_overview How a source is used

   For every LOAD statement the server resolves one source plugin
   (by the INFILE / LOCAL syntax until the syntax change of
   MDEV-28395 opens an explicit source slot), calls open(), and then
   read() in a loop, handing the bytes over to the parser plugin of
   the statement. When the parser reports the end of the input, or on
   any error, the server calls close(). A source is used by one
   statement at a time and from one thread only: no method has to be
   reentrant or thread safe.

   This version of the interface has no writing methods: a source
   opens a location for reading and serves bytes. The OUTFILE side
   will be added under a new interface version, designed together
   with the syntax change that names a source in SELECT ... INTO
   OUTFILE, so that both directions follow the same dispatch rules.

   @section load_source_dispatch How the server selects a source

   There is no separate scheme registry: the mapping between a
   location's scheme and the plugin that serves it is the plugin name
   itself, resolved through the plugin system. The server selects the
   source of a statement in this order:

   1. the LOCAL keyword selects the built-in client-stream source;
      a keyword always wins over a plugin name;
   2. an explicit source name in the statement - the syntax slot of
      MDEV-28395, parsed like an engine name - is looked up with
      plugin_lock_by_name(), the way a storage engine name is
      resolved;
   3. otherwise, if the location begins with "scheme://" and a
      plugin of this type with that name is installed, that plugin is
      selected: installing a plugin installs its scheme, uninstalling
      the plugin removes the scheme, and mysql.plugin persists the
      mapping;
   4. otherwise the built-in file source reads the location, with the
      semantics - including the secure_file_priv check - of the
      current server-side code.

   The server splits the location at the first "://" and never
   interprets the rest: the syntax of everything but the scheme
   belongs to the selected plugin. A location whose scheme has no
   installed plugin of this type is an error, not a fallback to the
   file source, so that a typo cannot read a local file. The
   reference returned by the lookup stays locked for the whole
   statement, so the selected plugin cannot be uninstalled while the
   statement reads from it.

   Aliasing - a scheme different from the plugin name, or one plugin
   serving several schemes - is not supported by this version of the
   interface: it would need a scheme list in the descriptor and a map
   maintained at INSTALL time, added under a new interface version
   when a plugin needs it.

   @section load_source_locations Locations

   The location is passed to open() exactly as the user wrote it in
   the statement, as a MYSQL_CONST_LEX_STRING:
   not necessarily NUL-terminated, and with no conversion and no
   charset assumption done by the server. The plugin owns the syntax
   of its locations ('/tmp/load.txt' for the file source,
   's3://bucket/key' for an s3 source) and, if it needs something the
   server does not understand (a filesystem path in a particular
   encoding, for example), converts it itself.

   @section load_source_security Security

   The server checks the locations that the server itself dispatches:
   the built-in file source keeps the secure_file_priv check of the
   current server-side code, and the LOCAL source is gated by
   local_infile, exactly as before this MDEV. Everything else belongs
   to the source plugin: it parses its own location syntax (an
   s3:// URL, for example, where the plugin also extracts the host for its
   own host-based rules) and enforces its own policy, e.g. with
   plugin system variables. Plugins are trusted code that runs
   inside the server - like a storage engine - and secure_file_priv
   was never a sandbox against them.

   @section load_source_errors Errors and blocking

   Every method may block until it can do its work; there is no
   non-blocking mode in this version of the interface. On failure a
   method reports the error itself, with my_error() or
   my_printf_error(), and returns a failure value (NULL from open(),
   nonzero from the rest); the server then aborts the
   statement. A plugin that can hit transient failures, e.g. a
   network source, is free to retry internally before reporting the
   error; the server does not distinguish transient and permanent
   failures in this version of the interface.

   @section load_source_example A minimal source plugin

   A plugin keeps its private state in a structure of its own and
   hands it to the server as an opaque MYSQL_LOAD_SOURCE_HANDLE:

@code
  #include <fcntl.h>
  #include <my_sys.h>
  #include <mysql/plugin.h>
  #include <mysql/plugin_load.h>

  struct my_source_state
  {
    File file;
  };

  static MYSQL_LOAD_SOURCE_HANDLE my_source_open(MYSQL_THD thd,
                                                 MYSQL_CONST_LEX_STRING location)
  {
    struct my_source_state *state;
    if (! (state= (struct my_source_state *)
           my_malloc(sizeof(*state), MYF(MY_WME))))
      return NULL;                 // my_malloc() has reported the error
    if ((state->file= my_open(location.str, O_RDONLY, MYF(MY_WME))) < 0)
    {
      my_free(state);
      return NULL;                 // my_open() has reported the error
    }
    return (MYSQL_LOAD_SOURCE_HANDLE) state;
  }

  static int my_source_read(MYSQL_LOAD_SOURCE_HANDLE handle,
                            unsigned char *buffer, size_t length,
                            size_t *n_read)
  {
    struct my_source_state *state= (struct my_source_state *) handle;
    size_t n= my_read(state->file, buffer, length, MYF(MY_WME));
    if (n == (size_t) -1)
      return 1;                    // my_read() has reported the error
    *n_read= n;                    // 0 means end of input
    return 0;
  }

  static int my_source_close(MYSQL_LOAD_SOURCE_HANDLE handle)
  {
    struct my_source_state *state= (struct my_source_state *) handle;
    int rc= my_close(state->file, MYF(MY_WME));
    my_free(state);
    return rc;
  }

  struct st_mysql_load_source my_source_descriptor=
  {
    MariaDB_LOAD_SOURCE_INTERFACE_VERSION,
    my_source_open, my_source_read, my_source_close
  };

  mysql_declare_plugin(my_source)
  {
    MariaDB_LOAD_SOURCE_PLUGIN,
    &my_source_descriptor,
    "MY_SOURCE",
    "Author Name",
    "Example LOAD DATA source",
    PLUGIN_LICENSE_GPL,
    NULL,                          // plugin init
    NULL,                          // plugin deinit
    0x0100,                        // version
    NULL,                          // status variables
    NULL,                          // system variables
    NULL,                          // config options
    0,                             // flags
  }
  mysql_declare_plugin_end;
@endcode

   @{
*/

#ifdef __cplusplus
extern "C" {
#endif

/**
  Version of the LOAD source plugin interface. It has to be incremented
  whenever the structures below are changed in an incompatible way.
*/
#define MariaDB_LOAD_SOURCE_INTERFACE_VERSION (MYSQL_VERSION_ID << 8)

/**
  An opaque handle of an open source. open() allocates it, the server
  passes it back to read() and close(). The plugin defines the
  structure behind the handle itself (or uses a tag of its own), so
  that a handle of one source cannot be passed to another by mistake.
*/
typedef struct st_mysql_load_source_handle *MYSQL_LOAD_SOURCE_HANDLE;

/**
  The descriptor of a LOAD source plugin. It is referred to from
  st_mysql_plugin::info.

  This version of the descriptor is the reading side of a transfer
  only: open(), read() and close() serve LOAD DATA / LOAD XML
  ... INFILE. The writing methods for SELECT ... INTO OUTFILE /
  DUMPFILE will be added under a new interface version, together with
  the OUTFILE syntax change of MDEV-28395.
*/
struct st_mysql_load_source
{
  int interface_version;

  /**
    Prepare the location for reading and return a handle. It is called
    once per statement, before any read().

    @param thd        the thread of the statement; can be passed to
                      server plugin services, e.g. for progress
                      reporting
    @param location   where to read from, as the user wrote it in the
                      statement (see the group documentation)

    @return A handle that the server will pass to read() and close(),
    or NULL on error, with the error reported (my_error() etc.).

    The plugin has to check that the location is valid for its syntax
    and allowed by its own policy.
  */
  MYSQL_LOAD_SOURCE_HANDLE (*open)(MYSQL_THD thd,
                                   MYSQL_CONST_LEX_STRING location);

  /**
    Read up to 'length' bytes into 'buffer', after the semantics of
    read(2): store the number of bytes read in '*n_read'.

    @param handle  the handle returned by open()
    @param buffer  where to store the bytes
    @param length  the size of 'buffer', the maximum to read
    @param n_read  where to store the number of bytes read

    @return 0 on success, nonzero on error, with the error already
    reported by the plugin.

    A successful read stores between 1 and 'length' in '*n_read': a
    short read is not an error, the source does not have to fill the
    buffer. '*n_read' set to 0 means end of input; the server will not
    call read() again afterwards.
  */
  int (*read)(MYSQL_LOAD_SOURCE_HANDLE handle, unsigned char *buffer,
              size_t length, size_t *n_read);

  /**
    Release the source and free everything that open() has allocated.
    It is always called once after a successful open(), even if a
    read() has failed.

    @param handle  the handle returned by open()

    @return 0 on success, nonzero on error, with the error already
    reported by the plugin.
  */
  int (*close)(MYSQL_LOAD_SOURCE_HANDLE handle);
};

#ifdef __cplusplus
}
#endif

/** @} */

/**
   @defgroup load_parser_plugin_data LOAD Data Parser Plugin
   @ingroup plugin_types

   A LOAD parser plugin decides how the byte stream of a statement is
   turned into rows: it implements the LOAD DATA (flat file) and
   LOAD XML formats now, and formats like JSON documents or
   XSLT/XPath-filtered XML later.

   @section load_parser_overview How a parser is used

   After the server has opened the source of the statement it calls
   init(). The parser then pulls the input bytes with the read()
   callback from MYSQL_LOAD_PARSER_PARAM - the parser is deliberately
   source-agnostic, it reads through a server-provided callback, so
   that any parser works with any source. It pushes the fields of
   every row it has parsed with add_field() from the same structure,
   in order. One next_row() call parses one row and returns 0, or
   returns 1 at the end of the input, or 2 on an error. When the last
   row is parsed (or on an error) the server calls deinit(), exactly
   once after a successful init(). A parser serves one statement at
   a time, from one thread.

   The server does everything around the parser: it converts,
   validates and stores the fields into the table, handles short and
   long rows, and converts the character sets of the data, if needed.
   The parser never touches the table.

   @section load_parser_syntax Format options are not part of this API

   The FIELDS/LINES clauses of LOAD DATA belong to the built-in DATA
   parser, not to the plugin contract: this API deliberately has no
   flat-file members, a JSON parser would not use a single one of
   them. The built-in parsers, being compiled into the server,
   receive the statement syntax through a server-private structure.
   A loadable parser will get its own options from its own statement
   syntax, to be added with the LOAD syntax change of MDEV-28395.

   @section load_parser_example A minimal parser plugin

   A plugin keeps its private state in a structure of its own and
   hands it to the server as an opaque MYSQL_LOAD_PARSER_HANDLE:

@code
  #include <my_sys.h>
  #include <mysql/plugin.h>
  #include <mysql/plugin_load.h>

  struct my_parser_state
  {
    MYSQL_LOAD_PARSER_PARAM *param;
  };

  static MYSQL_LOAD_PARSER_HANDLE my_parser_init(
      MYSQL_LOAD_PARSER_PARAM *param)
  {
    struct my_parser_state *state;
    if (! (state= (struct my_parser_state *)
           my_malloc(sizeof(*state), MYF(MY_WME))))
      return NULL;                 // my_malloc() has reported the error
    state->param= param;           // remember the callbacks
    return (MYSQL_LOAD_PARSER_HANDLE) state;
  }

  static int my_parser_next_row(MYSQL_LOAD_PARSER_HANDLE handle)
  {
    struct my_parser_state *state= (struct my_parser_state *) handle;
    MYSQL_LOAD_PARSER_PARAM *param= state->param;
    unsigned char buffer[1024];
    size_t n_read;

    if (param->read(param->read_context, buffer, sizeof(buffer),
                    &n_read))
      return 2;                    // the error was reported by the source
    if (n_read == 0)
      return 1;                    // end of input
    if (param->add_field(param->row_context, buffer, n_read, 0))
      return 2;                    // the error was reported by the server
    return 0;                      // a row was parsed
  }

  static int my_parser_deinit(MYSQL_LOAD_PARSER_HANDLE handle)
  {
    my_free(handle);
    return 0;
  }

  struct st_mysql_load_parser my_parser_descriptor=
  {
    MariaDB_LOAD_PARSER_INTERFACE_VERSION,
    my_parser_init, my_parser_next_row, my_parser_deinit
  };

  mysql_declare_plugin(my_parser)
  {
    MariaDB_LOAD_PARSER_PLUGIN,
    &my_parser_descriptor,
    "MY_PARSER",
    "Author Name",
    "Example LOAD DATA parser",
    PLUGIN_LICENSE_GPL,
    NULL,                          // plugin init
    NULL,                          // plugin deinit
    0x0100,                        // version
    NULL,                          // status variables
    NULL,                          // system variables
    NULL,                          // config options
    0,                             // flags
  }
  mysql_declare_plugin_end;
@endcode

   @{
*/

#ifdef __cplusplus
extern "C" {
#endif

/**
  Version of the LOAD parser plugin interface. It has to be incremented
  whenever the structures below are changed in an incompatible way.
*/
#define MariaDB_LOAD_PARSER_INTERFACE_VERSION (MYSQL_VERSION_ID << 8)

/**
  An opaque handle of a parsing statement. init() allocates it, the
  server passes it back to next_row() and deinit(). The plugin defines
  the structure behind the handle itself.
*/
typedef struct st_mysql_load_parser_handle *MYSQL_LOAD_PARSER_HANDLE;

/**
  The flag of MYSQL_LOAD_PARSER_PARAM::add_field():
  the field is SQL NULL, the parser has recognized the NULL marker
  ('\\N' in the DATA format). The field value is ignored.
*/
#define MariaDB_LOAD_FIELD_NULL 1

/**
  The parameters of a parser plugin, prepared by the server for one
  statement. A structure is used here (and not inlined parameters)
  because it carries the two callbacks below, in the same way as
  MYSQL_FTPARSER_PARAM does for the fulltext parser plugin.
*/
typedef struct st_mysql_load_parser_param
{
  /**
    The thread of the statement. It can be passed to server plugin
    services, for example for progress reporting.
  */
  MYSQL_THD thd;
  /**
    Read the next chunk of input bytes into 'buffer'. It is set by the
    server; it reads from the source plugin that was opened for the
    statement. It returns 0 on success and stores between 1 and
    'length' bytes in '*n_read', or 0 for the end of the input (it
    will not be called again afterwards). It returns nonzero on error,
    with the error already reported. A parser must not assume any
    particular chunk size.
  */
  int (*read)(void *read_context, unsigned char *buffer, size_t length,
              size_t *n_read);
  /** The context of the read callback, opaque for the plugin. */
  void *read_context;
  /**
    Called by the parser for every field of the row being parsed, in
    order, after the parser has removed the enclosing characters (if
    any) and resolved the escape sequences, so that the value is ready
    to be stored in the table. It returns 0 on success, nonzero on
    error, with the error already reported by the server.
    'flags' is a combination of MariaDB_LOAD_FIELD_* flags.
  */
  int (*add_field)(void *row_context, const unsigned char *field,
                   size_t length, unsigned int flags);
  /**
    The server private context of add_field(). The plugin must pass it
    back unchanged.
  */
  void *row_context;
  /**
    The number of columns that the table of the statement expects. The
    parser does not have to produce exactly this many fields - the
    server handles short and long rows - but it may use the number to
    report a more helpful warning.
  */
  unsigned int field_count;
} MYSQL_LOAD_PARSER_PARAM;

/**
  The descriptor of a LOAD parser plugin. It is referred to from
  st_mysql_plugin::info.
*/
struct st_mysql_load_parser
{
  int interface_version;

  /**
    Prepare to parse the input of the statement and return a handle.
    It is called once per statement, before any next_row().

    @param param  the parameters of the statement; the plugin usually
                  keeps the pointer in its handle, to reach the
                  callbacks later

    @return A handle that the server will pass to next_row() and
    deinit(), or NULL on error, with the error reported by the plugin
    (my_error() etc.).
  */
  MYSQL_LOAD_PARSER_HANDLE (*init)(MYSQL_LOAD_PARSER_PARAM *param);

  /**
    Parse one row of the input, calling add_field() of the
    MYSQL_LOAD_PARSER_PARAM for every field of the row, in order.

    @param handle  the handle returned by init()

    @return 0 - a row was parsed
            1 - end of input
            2 - error, already reported with my_error()
  */
  int (*next_row)(MYSQL_LOAD_PARSER_HANDLE handle);

  /**
    Release the parser and free everything that init() has allocated.
    It is always called once after a successful init(), even if a
    next_row() has failed.

    @param handle  the handle returned by init()

    @return 0 on success, nonzero on error, with the error already
    reported by the plugin.
  */
  int (*deinit)(MYSQL_LOAD_PARSER_HANDLE handle);
};

#ifdef __cplusplus
}
#endif

/** @} */

#endif
