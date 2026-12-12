# MDEV-28395: LOAD DATA plugins - design {#load_plugins_design}

This document describes the design of the LOAD DATA / LOAD XML plugin
API of MDEV-28395: the architecture, the dispatch rules, the security
model and the reasons behind the main decisions.

The exact contract of the interfaces - method signatures, the
`read()` semantics, the lifecycle guarantees - is documented in the
header `include/mysql/plugin_load.h`, which is authoritative:
see @ref load_source_plugin_data and @ref load_parser_plugin_data.
Where this document and the header differ, the header wins.

## 1. What problem this API solves {#load_plugins_problem}

`sql/sql_load.cc` hardcodes two decisions:

1. **where the bytes of a LOAD come from**: a server-side file, or the
   LOCAL client transfer.
2. **how those bytes become rows**: the READ_INFO flat-file parser or
   the XML parser.

MDEV-28395 makes both pluggable, so that an S3 or HTTP source, or a JSON
parser, can be added by installing a plugin, without server changes and
without changing any existing statement.

The design in one sentence:

> The server turns a **location string** into a **byte stream** through
> a *source plugin*, turns the byte stream into **fields** through a
> *parser plugin*, and keeps everything else - dispatch, statement
> lifecycle, field conversion, character sets, REPLACE/IGNORE, row
> storage, table privileges - in the server.

What the API standardizes, and what it deliberately does not:

- **standardized**: dispatch (location to plugin), the per-statement
  lifecycle, the error-reporting contract, and the authorization
  boundary of each source type;
- **not standardized**: the I/O itself. A source implements `read()`
  with whatever fits - `my_open`/`my_read` (file source), the client's
  NET stream (local source), libcurl or an S3 client library (future).
  The byte-pull will therefore always *look* like file I/O: pulling
  bytes is the irreducible interface between a parser and any source,
  and read(2) semantics is the right shape for it. Everything around
  it (sections 3.3 and 3.4) is what the API is actually about.

**Non-goals**: decompression filters (they need their own syntax), a
production S3 plugin (examples suffice), a new client protocol, and the
SELECT ... INTO OUTFILE write path (see section 6).

## 2. The pieces: plugins involved {#load_plugins_pieces}

| Plugin type | Decides | Built-ins | Future examples |
|---|---|---|---|
| `MariaDB_LOAD_SOURCE_PLUGIN` (12) | where bytes come from: location string to byte stream | `file`, `local` | s3, http(s) |
| `MariaDB_LOAD_PARSER_PLUGIN` (13) | how bytes become rows: byte stream to fields | `data` (DATA keyword), `xml` (XML keyword) | json, fixed-width |

Not plugins: the dispatcher, the read/add_field callbacks, row
conversion and storage - all stay in `sql_load.cc` (section 3).

The four built-ins are **mandatory, statically linked** plugins,
registered through `sql/sql_builtin.cc.in` like other mandatory
plugins: always present, no INSTALL step, no behavior change. Dynamic
sources are installed with `INSTALL PLUGIN` / `INSTALL SONAME`, appear
in `INFORMATION_SCHEMA.PLUGINS`, persist in `mysql.plugin`, and can be
uninstalled.

## 3. High level {#load_plugins_high_level}

### 3.1 The pipeline

```text
 LOAD statement
      |
      v
 +-----------------------------------------------------------+
 | server (sql_load.cc)                                      |
 |                                                           |
 |   grammar -> dispatcher -> row conversion -> table        |
 |                  |               ^                        |
 |      plugin_lock_by_name()       | add_field(): fields    |
 |                  |               |                        |
 |                  v               |                        |
 |   +--------------+          +----+-------------+          |
 |   | SOURCE       |  bytes   | PARSER           |          |
 |   | file/local/  | -------> | data/xml/json    |          |
 |   | s3/...       |  read()  |                  |          |
 |   | open/read/   |  pulled  | init/next_row/   |          |
 |   | close        |  by the  | deinit           |          |
 |   |              |  parser  |                  |          |
 |   +--------------+          +------------------+          |
 +-----------------------------------------------------------+
```

- The parser **pulls** bytes through a server-provided callback; the
  source never pushes and never sees rows.
- The parser **pushes** fields through a server callback
  (`add_field`); it never sees the table.
- The server is the only component that touches rows, buffers and the
  table.

### 3.2 Life of a statement

`LOAD DATA [source] INFILE 'location' ... INTO t`, step by step:

```text
1.  parse: the grammar puts the optional source name and the location
    into sql_exchange (which gains the source name slot)
2.  resolve_load_source(thd, ex)
      LOCAL keyword           -> built-in local source
      explicit source name    -> plugin_lock_by_name(name, LOAD_SOURCE)
      no name, 'scheme://...' -> plugin_lock_by_name(scheme, LOAD_SOURCE)
      else                    -> built-in file source
    returns a plugin_ref, locked for the whole statement
3.  handle = src->open(thd, location)
      file:  secure_file_priv check, my_open()
      local: ask the client to start the transfer (existing protocol)
      s3:    parse the URL, open the stream
4.  resolve the parser (DATA / XML keywords select the built-ins;
    named parsers arrive with the syntax change)
5.  the server prepares MYSQL_LOAD_PARSER_PARAM:
      read        = server callback, bound to the source handle
      add_field   = server callback, bound to the row buffers
      field_count = table column count (diagnostics only)
6.  parser_handle = parser->init(param)
7.  loop:
      rc = parser->next_row(parser_handle)
           the parser calls param->read(...) -> src->read(handle, buf, ...)
           the parser splits fields, calls param->add_field(ctx, val, len, flags)
      rc == 0: the server converts the charset, applies REPLACE/IGNORE,
               writes the row
      rc == 1: end of input
      rc == 2: error, already reported by the parser or the source
8.  parser->deinit(parser_handle); src->close(handle);
    plugin_unlock(thd, ref)
```

The cleanup in step 8 runs in the same order on every error path:
after a successful `open()`, `close()` is always called exactly once,
even if a `read()` failed; the same holds for `init()`/`deinit()`. This
is the lifecycle guarantee the API gives to plugin authors.

The Galera transaction-splitting hook (`Wsrep_load_data_split` in
`sql_load.cc`) sits above the row loop and is not affected by the
refactoring.

### 3.3 Dispatch: where the scheme-to-plugin mapping lives {#load_plugins_dispatch}

**The mapping lives in the plugin registry. The scheme is the plugin's
name.** There is no separate registry, no mapping table and no new
"dynamic loader":

- **lookup**: `plugin_lock_by_name(thd, &name,
  MariaDB_LOAD_SOURCE_PLUGIN)` - the mechanism that resolves a storage
  engine name in `ha_resolve_by_name()` (`sql/handler.cc`). A plugin of
  the right type with that name is found, or a clean error is
  reported.
- **registration**: `INSTALL PLUGIN s3 SONAME '...'` installs the
  scheme; `UNINSTALL PLUGIN` removes it; `mysql.plugin` persists it
  across restarts.
- **concurrency**: the lookup returns a locked `plugin_ref` held until
  after `close()` - a plugin cannot be uninstalled in the middle of a
  LOAD, exactly like an engine cannot be uninstalled in the middle of a
  statement.

This is the same idea as the MySQL dynamic loader, which selects a
service implementation by its name, implemented on MariaDB's plugin
system, which already provides lookup by name and type, reference
locking, INSTALL/UNINSTALL and persistence. What MariaDB's plugin
system does not have (interface-only services with multiple
implementations and cross-component wiring) is not needed here: one
plugin per scheme is the model, the same as one engine per name.

Resolution order in `resolve_load_source()` (one function at the top of
`mysql_load()`):

1. `LOCAL` keyword - the built-in client source. A keyword always wins
   over a plugin name, the way engine-name parsing treats keywords.
2. an explicit source name - the planned `LOAD {DATA/XML} [source]
   INFILE` syntax slot, an identifier parsed like an engine name.
3. no name given, and the location starts with `scheme://` where
   `scheme` is an installed LOAD SOURCE plugin - that plugin.
   URN-style dispatch: no syntax change is needed to use a new source.
4. otherwise - the built-in file source, with today's semantics,
   including `secure_file_priv`.

Both entry styles coexist: explicit naming (greppable, no magic) and
scheme detection (zero-syntax onboarding). A location with a scheme
that has no installed plugin is a clean "unknown source scheme" error
rather than a silent fallback to the file source, so that a typo cannot
turn into a local file read.

**Deliberately not supported in this interface version: aliasing** -
one plugin claiming several schemes, or a scheme different from the
plugin name. That needs a `schemes` member in the descriptor and a
scheme map maintained at install time (`plugin_foreach` over the
type). It is a pure extension under a new interface version, to be
added when a real plugin needs it rather than by freezing a guess now.

### 3.4 The contracts the server relies on

A summary; the header has the exact wording.

- **lifecycle**: `open()` once before any `read()`; `close()` exactly
  once after a successful `open()`, even if a `read()` failed;
  `init()`/`next_row()`/`deinit()` symmetric.
- **errors**: every method reports its own error with `my_error()` /
  `my_printf_error()` before returning failure; the server then aborts
  the statement. Transient vs permanent failures are plugin-internal -
  a network source may retry before reporting.
- **blocking**: all methods may block. LOAD is a sequential batch
  consumer and every current backend blocks. A non-blocking mode would
  be a new interface version if a source ever needs it.
- **threading**: one statement, one thread, one set of handles. No
  cross-statement sharing; plugin-global state only in the plugin's own
  `init`/`deinit`.

### 3.5 Security model

- What the **server dispatches**, the server checks: the built-in file
  source keeps the `secure_file_priv` check, the local source stays
  gated by `local_infile`, and keyword behavior is unchanged.
- What a **plugin dispatches**, the plugin owns: it parses its own
  location syntax (an s3 source extracts host and bucket from
  `s3://bucket/key`) and enforces its own policy, for example through
  its system variables. Plugins are trusted code running inside the
  server, like storage engines; `secure_file_priv` was never a sandbox
  against them.

### 3.6 What each existing piece becomes

| Today | After the refactoring |
|---|---|
| READ_INFO's buffered I/O (file or NET) | the `file` and `local` source plugins |
| READ_INFO's `read_field()`, `read_fixed_length()`, `unescape()`, terminators | the built-in `data` parser plugin |
| READ_INFO's `read_xml()`, `clear_level()` | the built-in `xml` parser plugin |
| `sql_exchange` options (FIELDS/LINES...) | server-private input to the built-in parsers; **not** part of the public API - a JSON parser would not use any of them |
| LOCAL protocol code | the `local` source plugin, wrapping the existing transfer |
| `mysql_load()` | dispatcher + row conversion, as today |
| `Wsrep_load_data_split` | unchanged |

## 4. Low level {#load_plugins_low_level}

### 4.1 The source interface

`st_mysql_load_source` has `interface_version`, `open`, `read` and
`close`: its purpose is to turn a location into a byte stream. It is the
reading side only; the sending side is designed together with the
SELECT ... INTO OUTFILE work, where the write-path dispatch questions
get the same treatment (section 6).

### 4.2 The read() contract

After read(2): on success, return 0 and store between 1 and `length`
bytes in `*n_read` - a short read is a success, a source does not have
to fill the buffer. `*n_read == 0` means end of input and the server
will not call `read()` again. A nonzero return is an error, already
reported by the plugin. This avoids the ambiguity of `my_read()`
between 0, -1 and MY_NABP.

### 4.3 Opaque, typed handles

```c
typedef struct st_mysql_load_source_handle *MYSQL_LOAD_SOURCE_HANDLE;
typedef struct st_mysql_load_parser_handle *MYSQL_LOAD_PARSER_HANDLE;
```

Incomplete types: the plugin defines the struct behind its handle in
its own translation unit; the server only stores and passes the pointer
back. The struct tags make the two handle types incompatible, so a
source handle cannot reach a parser method - which a plain `void *`
would not give. Private state therefore stays out of the public ABI.

### 4.4 The parser interface and MYSQL_LOAD_PARSER_PARAM

`MYSQL_LOAD_PARSER_PARAM` is a structure rather than a list of
parameters because it carries the two server-provided callbacks - the
same design as `MYSQL_FTPARSER_PARAM` for the fulltext parser, the
closest precedent in the tree. The callbacks are the entire
server-to-parser service surface:

- `read()`: bound by the server to the opened source; the parser pulls
  bytes through it, so any parser works with any source.
- `add_field()`: called by the parser once per field, in order, after
  enclosure and escape handling, so the value is ready to store;
  `flags` carries `MariaDB_LOAD_FIELD_NULL` and friends. The server
  does the conversion, handles short and long rows, and writes the row -
  the parser never touches the table.

`field_count` is for diagnostics only (a parser may emit a more helpful
warning when it knows the column count).

`next_row()` returns 0 (a row was delivered), 1 (end of input) or 2
(error, already reported): one call, one row, no partial rows.

### 4.5 Versioning and ABI

- Interface versions are `(MYSQL_VERSION_ID << 8)`, the handlerton
  pattern; the minimum and current versions are registered per type in
  `sql_plugin.cc`.
- The header is in the ABI check canon (`plugin_load.h.pp`,
  `cmake/abi_check.cmake`), like the other public plugin headers.
- Growth rules: new methods are appended, new semantics mean a new
  interface version; opaque handles keep plugin-private state out of
  the ABI entirely.

### 4.6 Plugin services

What a source or parser plugin uses; all of it exists already, nothing
new is added:

- error reporting: `my_error()` / `my_printf_error()` - the error
  channel for every method;
- allocation: `my_malloc()` / `my_free()`, or the plugin's own
  allocator;
- file I/O: `my_open()` / `my_read()` / `my_close()`, instrumented
  through the existing PSI layer like all server file I/O;
- THD services: `open()` receives `MYSQL_THD`, usable with the existing
  plugin services under `include/mysql/service_*.h`;
- LOAD-specific: the two callbacks of `MYSQL_LOAD_PARSER_PARAM` -
  deliberately the only new "services", living in the param and not in
  a registry.

### 4.7 Registration and locking mechanics

- A plugin library declares itself with `mysql_declare_plugin()` /
  `mysql_declare_plugin_end` exactly like every other plugin type; the
  LOAD SOURCE and LOAD PARSER entries point at their type-specific
  descriptors.
- Built-ins are registered through `sql/sql_builtin.cc.in` - the same
  mechanism as other mandatory plugins (the data type plugins under
  `plugin/`, e.g. `type_inet`, are the precedent). Unlike the default
  fulltext parser, which the server calls directly as a struct and not
  as a plugin, the built-in load plugins go through the plugin system,
  so a loadable source or parser is interchangeable with them.
- The statement holds a `plugin_ref` from `plugin_lock_by_name()` until
  after `close()`, so INSTALL/UNINSTALL cannot pull a plugin out from
  under a running LOAD. The type names shown by the plugin system are
  "LOAD SOURCE" and "LOAD PARSER".

## 5. Alternatives considered {#load_plugins_alternatives}

Why not VIO, `mysql_file.h`, or a generic stream service:

- **VIO** is a post-open wrapper for sockets, pipes and SSL. It has no
  location, no dispatch and no statement lifecycle, and it is
  server-internal (`vio/`): making it plugin-public would be a larger
  ABI commitment than this header. The local source *uses* the
  connection's stream internally; that is composition, not duplication.
- **mysql_file.h** is a MySQL 8 component service, and MariaDB has no
  component framework, so that file does not exist in this tree. The
  similarly named `include/mysql/psi/mysql_file.h` is a different
  thing: the Performance Schema instrumentation wrappers over mysys
  file I/O. Neither of them dispatches - neither knows that
  `s3://bucket/key` exists, let alone which plugin serves it.
  MariaDB's instrumentation (my_sys / PSI) is used inside the built-in
  sources, around the I/O, not in the public contract.
- A **generic stream service** would still not answer the questions
  this API answers: which plugin serves this location, who authorizes
  it, and for which statement. If MariaDB ever grows a component-style
  service framework, source plugins can be reimplemented on top of it;
  the LOAD-facing contract - dispatch plus lifecycle - is what stays.

## 6. Out of scope: the write side {#load_plugins_write_side}

This version of the interface is the reading side only. Plugins for
SELECT ... INTO OUTFILE / DUMPFILE need their own dispatch rules and a
syntax change, and will be designed together under a new interface
version, so that both directions follow the same dispatch rules.

Also reserved, documented but not implemented: descriptor-level scheme
aliases (section 3.3).

## 7. Planned follow-ups (non-binding) {#load_plugins_plan}

This is the intended order of the work, not a commitment: the steps and
their boundaries may be adjusted as the refactoring teaches us more.
Each step keeps the regression suite green and the history bisectable;
user-visible syntax comes last.

| Step | Scope | Guard |
|---|---|---|
| 1 | plugin types, header, registration, ABI canon; no callers | existing suites unchanged |
| 2 | file + LOCAL inputs behind the source API (mechanical: READ_INFO keeps parsing, reads through the source) | main.loaddata*, main.loadxml, local_infile suites, bit-for-bit |
| 3 | DATA/XML parsing behind the parser API (delicate: the field contract) | same suites, bit-for-bit |
| 4 | dispatcher + syntax slot `LOAD {DATA/XML} [source] INFILE` + scheme detection | new suite load_data_plugin: resolution, errors, security, parser boundaries |
| 5 | one dynamic example plugin (an http(s) reader) + mtr test through it | proves the API outside the built-ins |
| 6 | INTO OUTFILE write side, designed with its own dispatch | round-trip test |
