/*
   Copyright (c) 2000, 2013, Oracle and/or its affiliates.
   Copyright (c) 2010, 2024, MariaDB Corporation.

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

/* mysqldump.c  - Dump a tables contents and format to an ASCII file
**
** The author's original notes follow :-
**
** AUTHOR: Igor Romanenko (igor@frog.kiev.ua)
** DATE:   December 3, 1994
** WARRANTY: None, expressed, impressed, implied
**          or other
** STATUS: Public domain
** Adapted and optimized for MySQL by
** Michael Widenius, Sinisa Milivojevic, Jani Tolonen
** -w --where added 9/10/98 by Jim Faucette
** slave code by David Saez Padros <david@ols.es>
** master/autocommit code by Brian Aker <brian@tangent.org>
** SSL by
** Andrei Errapart <andreie@no.spam.ee>
** Tõnu Samuel  <tonu@please.do.not.remove.this.spam.ee>
** XML by Gary Huntress <ghuntress@mediaone.net> 10/10/01, cleaned up
** and adapted to mysqldump 05/11/01 by Jani Tolonen
** Added --single-transaction option 06/06/2002 by Peter Zaitsev
** 10 Jun 2003: SET NAMES and --no-set-names by Alexander Barkov
*/

/* on merge conflict, bump to a higher version again */
#define VER "10.20"

/**
  First mysql version supporting sequences.
*/
#define FIRST_SEQUENCE_VERSION 100300

#include <my_global.h>
#include <my_sys.h>
#include <m_string.h>
#include <m_ctype.h>
#include <hash.h>
#include <stdarg.h>

#include "client_priv.h"
#include "mysql.h"
#include "mysql_version.h"
#include "mysqld_error.h"

#include <welcome_copyright_notice.h> /* ORACLE_WELCOME_COPYRIGHT_NOTICE */
#include "connection_pool.h"
#include <unordered_map>
#include <unordered_set>
#include "mysql_translate.h"
#include "mysql_roles.h"
/* Exit codes */

#define EX_USAGE 1
#define EX_MYSQLERR 2
#define EX_CONSCHECK 3
#define EX_EOM 4
#define EX_EOF 5 /* ferror for output file was got */
#define EX_ILLEGAL_TABLE 6

/* index into 'show fields from table' */

#define SHOW_FIELDNAME  0
#define SHOW_TYPE  1
#define SHOW_NULL  2
#define SHOW_DEFAULT  4
#define SHOW_EXTRA  5

/* Size of buffer for dump's select query */
#define QUERY_LENGTH 1536

/* Size of comment buffer. */
#define COMMENT_LENGTH 2048

/* ignore table flags */
#define IGNORE_NONE 0x00 /* no ignore */
#define IGNORE_DATA 0x01 /* don't dump data for this table */
#define IGNORE_INSERT_DELAYED 0x02 /* table doesn't support INSERT DELAYED */
#define IGNORE_SEQUENCE_TABLE 0x04 /* catch the SEQUENCE*/
#define IGNORE_S3_TABLE 0x08

/* Chars needed to store LONGLONG, excluding trailing '\0'. */
#define LONGLONG_LEN 20

/* Max length GTID position that we will output. */
#define MAX_GTID_LENGTH 1024

/* Dump sequence/tables control */
#define DUMP_TABLE_ALL -1
#define DUMP_TABLE_TABLE 0
#define DUMP_TABLE_SEQUENCE 1

/* until MDEV-35831 is implemented, we'll have to detect VECTOR by name */
#define MYSQL_TYPE_VECTOR 1
#define MYSQL_TYPE_VERS_COL 2
#define MYSQL_TYPE_GENERATED 4

static my_bool ignore_table_data(const uchar *hash_key, size_t len);
static void add_load_option(DYNAMIC_STRING *str, const char *option,
                             const char *option_value);
static ulong find_set(TYPELIB *, const char *, size_t, char **, uint *);
static void field_escape(DYNAMIC_STRING* in, const char *from);
static my_bool  verbose= 0, opt_no_create_info= 0, opt_no_data= 0, opt_no_data_med= 1,
                quick= 1, extended_insert= 1,
                lock_tables=1,ignore_errors=0,flush_logs=0,flush_privileges=0,
                opt_drop=1,opt_keywords=0,opt_lock=1,opt_compress=0,
                opt_copy_s3_tables=0,
                opt_delayed=0,create_options=1,opt_quoted=0,opt_databases=0,
                opt_alldbs=0,opt_create_db=0,opt_lock_all_tables=0,
                opt_set_charset=0, opt_dump_date=1,
                no_autocommit=0,opt_disable_keys=1,opt_xml=0,
                opt_delete_master_logs=0, tty_password=0,
                opt_single_transaction=0, opt_comments= 0, opt_compact= 0,
                opt_hex_blob=0, opt_order_by_primary=0, opt_order_by_size = 0,
                opt_ignore=0, opt_complete_insert= 0, opt_drop_database= 0,
                opt_replace_into= 0,
                opt_dump_triggers= 0, opt_routines=0, opt_tz_utc=1,
                opt_slave_apply= 0, 
                opt_include_master_host_port= 0,
                opt_events= 0, opt_comments_used= 0,
                opt_alltspcs=0, opt_notspcs= 0, opt_logging,
                opt_header=0, opt_update_history= 0,
                opt_drop_trigger= 0, opt_dump_history= 0, opt_wildcards= 0;
static my_bool opt_galera_info= 0;

#define OPT_SYSTEM_ALL 1
#define OPT_SYSTEM_USERS 2
#define OPT_SYSTEM_PLUGINS 4
#define OPT_SYSTEM_UDFS 8
#define OPT_SYSTEM_SERVERS 16
#define OPT_SYSTEM_STATS 32
#define OPT_SYSTEM_TIMEZONES 64
static const char *opt_system_type_values[]=
  {"all", "users", "plugins",  "udfs", "servers", "stats", "timezones", NullS};
static TYPELIB opt_system_types=CREATE_TYPELIB_FOR(opt_system_type_values);
static ulonglong opt_system= 0ULL;
static my_bool insert_pat_inited= 0, debug_info_flag= 0, debug_check_flag= 0,
               select_field_names_inited= 0;
static ulong opt_max_allowed_packet, opt_net_buffer_length;
static double opt_max_statement_time= 0.0;
static MYSQL *mysql=0;
static DYNAMIC_STRING insert_pat, select_field_names, field_flags,
                      select_field_names_for_header, insert_field_names;
static char  *opt_password=0,*current_user=0,
             *current_host=0,*path=0,*fields_terminated=0,
             *lines_terminated=0, *enclosed=0, *opt_enclosed=0, *escaped=0,
             *where=0, *order_by=0,
             *err_ptr= 0,
             *log_error_file= NULL, *opt_asof_timestamp= NULL;
static const char *opt_compatible_mode_str= 0;
static char **defaults_argv= 0;
static char compatible_mode_normal_str[255];
static ulong opt_compatible_mode= 0;
/*
  Set in main() with --compatible: some SET and ALTER TABLE ... KEYS
  statements are wrapped in an executable comment, which other database
  systems skip.
*/
static const char *comment_40101= "", *comment_end= "";
#define MYSQL_OPT_MASTER_DATA_EFFECTIVE_SQL 1
#define MYSQL_OPT_MASTER_DATA_COMMENTED_SQL 2
#define MYSQL_OPT_SLAVE_DATA_EFFECTIVE_SQL 1
#define MYSQL_OPT_SLAVE_DATA_COMMENTED_SQL 2
static uint opt_mysql_port= 0, opt_master_data;
static uint opt_slave_data;
static uint opt_use_gtid;
static uint my_end_arg;
static char * opt_mysql_unix_port=0;
static int   first_error=0;
static bool have_info_schema_slave_status;
/// @deprecated For pre-10.7 compatibility, all but 10.6-ES are EOL.
static bool have_for_channel= true;
static DYNAMIC_STRING extended_row;
static DYNAMIC_STRING dynamic_where;
static MYSQL_RES *get_table_name_result= NULL;
static MEM_ROOT glob_root;
static MYSQL_RES *routine_res, *routine_list_res, *slave_status_res= NULL;

static struct
{
  ptrdiff_t connection_name, slave_sql_running,
            master_host, master_port,
            relay_master_log_file, exec_master_log_pos;
} slave_status_indices;


#include <sslopt-vars.h>
FILE *md_result_file= 0;
FILE *stderror_file=0;

static uint opt_protocol= 0;
static char *opt_plugin_dir= 0, *opt_default_auth= 0;
static uint opt_parallel= 0;
static char *opt_dir;

/**
 A flag to indicate that backup uses multiple files for output.

 Usual backup outputs backup to stdout, or to a single file.

 However, using  --tab and --dir will produce multiple files per table
 (afile with extension ".sql" containing DDL and file with extension ".txt" containing
 tab-separated data).
*/
static bool multi_file_output;

/*
  Dynamic_string wrapper functions. In this file use these
  wrappers, they will terminate the process if there is
  an allocation failure.
*/
static void init_dynamic_string_checked(DYNAMIC_STRING *str, const char *init_str,
			    size_t init_alloc, size_t alloc_increment);
static void dynstr_append_checked(DYNAMIC_STRING* dest, const char* src);
static void dynstr_set_checked(DYNAMIC_STRING *str, const char *init_str);
static void dynstr_append_mem_checked(DYNAMIC_STRING *str, const char *append,
			  uint length);
static void dynstr_realloc_checked(DYNAMIC_STRING *str, ulong additional_size);

static int do_start_slave_sql(MYSQL *mysql_con);
/*
  Constant for detection of default value of default_charset.
  If default_charset is equal to mysql_universal_client_charset, then
  it is the default value which assigned at the very beginning of main().
*/
static const char *mysql_universal_client_charset=
  MYSQL_UNIVERSAL_CLIENT_CHARSET;
static char *default_charset;
static CHARSET_INFO *charset_info= &my_charset_latin1;
const char *default_dbug_option="d:t:o,/tmp/mariadb-dump.trace";
/* have we seen any VIEWs during table scanning? */
my_bool seen_views= 0;
const char *compatible_mode_names[]=
{
  "MYSQL323", "MYSQL40", "POSTGRESQL", "ORACLE", "MSSQL", "DB2",
  "MAXDB", "NO_KEY_OPTIONS", "NO_TABLE_OPTIONS", "NO_FIELD_OPTIONS",
  "ANSI",
  NullS
};
#define MASK_ANSI_QUOTES \
(\
 (1U<<2)  | /* POSTGRESQL */\
 (1U<<3)  | /* ORACLE     */\
 (1U<<4)  | /* MSSQL      */\
 (1U<<5)  | /* DB2        */\
 (1U<<6)  | /* MAXDB      */\
 (1U<<10)   /* ANSI       */\
)
/* MYSQL323 and MYSQL40 are accepted for compatibility and do nothing */
#define MASK_IGNORED_MODES ((1U<<0) | (1U<<1))
TYPELIB compatible_mode_typelib= CREATE_TYPELIB_FOR(compatible_mode_names);

#define MED_ENGINES "MRG_MyISAM, MRG_ISAM, CONNECT, OQGRAPH, SPIDER, VP, FEDERATED"

static HASH ignore_table, ignore_data;

static HASH ignore_database;

static async_pool::connection_pool connection_pool;

static struct my_option my_long_options[] =
{
  {"all-databases", 'A',
   "Dump all the databases. This will be same as --databases with all databases selected.",
   &opt_alldbs, &opt_alldbs, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"all-tablespaces", 'Y',
   "Dump all the tablespaces.",
   &opt_alltspcs, &opt_alltspcs, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"no-tablespaces", 'y',
   "Do not dump any tablespace information.",
   &opt_notspcs, &opt_notspcs, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"add-drop-database", 0, "Add a DROP DATABASE before each create.",
   &opt_drop_database, &opt_drop_database, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0,
   0},
  {"add-drop-table", 0, "Add a DROP TABLE before each create.",
   &opt_drop, &opt_drop, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
  {"add-drop-trigger", 0, "Add a DROP TRIGGER before each create.",
   &opt_drop_trigger, &opt_drop_trigger, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0,
   0},
  {"add-locks", 0, "Add locks around INSERT statements.",
   &opt_lock, &opt_lock, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
  {"allow-keywords", 0,
   "Allow creation of column names that are keywords.", &opt_keywords,
   &opt_keywords, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"apply-slave-statements", 0,
   "Adds 'STOP SLAVE' prior to 'CHANGE MASTER' and 'START SLAVE' to bottom of dump.",
   &opt_slave_apply, &opt_slave_apply, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"as-of", 0,
   "Dump system versioned table(s) as of specified timestamp. "
   "Argument is interpreted according to the --tz-utc setting. "
   "Table structures are always dumped as of current timestamp.",
   &opt_asof_timestamp, &opt_asof_timestamp, 0, GET_STR, REQUIRED_ARG,
   0, 0, 0, 0, 0, 0},
  {"character-sets-dir", 0,
   "Directory for character set files.", (char **)&charsets_dir,
   (char **)&charsets_dir, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"comments", 'i', "Write additional information.",
   &opt_comments, &opt_comments, 0, GET_BOOL, NO_ARG,
   1, 0, 0, 0, 0, 0},
  {"compatible", OPT_COMPATIBLE,
   "Change the dump to be compatible with a given mode. By default tables "
   "are dumped in a format optimized for MariaDB. Legal modes are: ansi, "
   "mysql323, mysql40, postgresql, oracle, mssql, db2, maxdb, no_key_options, "
   "no_table_options, no_field_options. mysql323 and mysql40 do nothing. "
   "One can use several modes separated by commas. With any other mode, "
   "some SET and ALTER TABLE ... KEYS statements are written as "
   "/*!40101 ... */ comments, which systems other than MariaDB and MySQL "
   "skip. These modes also imply --skip-set-charset and --quote-names.",
   (char**) &opt_compatible_mode_str, (char**) &opt_compatible_mode_str, 0,
   GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"compact", OPT_COMPACT,
   "Give less verbose output (useful for debugging). Disables structure "
   "comments and header/footer constructs.  Enables options --skip-add-"
   "drop-table --skip-add-locks --skip-comments --skip-disable-keys "
   "--skip-set-charset.",
   &opt_compact, &opt_compact, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"complete-insert", 'c', "Use complete insert statements.",
   &opt_complete_insert, &opt_complete_insert, 0, GET_BOOL,
   NO_ARG, 0, 0, 0, 0, 0, 0},
  {"compress", 'C', "Use compression in server/client protocol.",
   &opt_compress, &opt_compress, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"copy_s3_tables", 0,
   "If 'no' S3 tables will be ignored, otherwise S3 tables will be copied as "
   " Aria tables and then altered to S3",
   &opt_copy_s3_tables, &opt_copy_s3_tables, 0, GET_BOOL, NO_ARG, 0, 0, 0,
   0, 0, 0},
  {"create-options", 'a',
   "Include all MariaDB specific create options.",
   &create_options, &create_options, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
  {"databases", 'B',
   "Dump several databases. Note the difference in usage; in this case no "
   "tables are given. All name arguments are regarded as database names. "
   "'USE db_name;' will be included in the output.",
   &opt_databases, &opt_databases, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
   {"wildcards", 'L', "Usage of wildcards in the table/database name. Without "
    "option \"databases\" wildcards are only recognized in table names. "
    "With the \"databases\" option - in databases names.",
   &opt_wildcards, &opt_wildcards, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
#ifdef DBUG_OFF
  {"debug", '#', "This is a non-debug version. Catch this and exit.",
   0,0, 0, GET_DISABLED, OPT_ARG, 0, 0, 0, 0, 0, 0},
#else
  {"debug", '#', "Output debug log.", (char *)&default_dbug_option,
   (char *)&default_dbug_option, 0, GET_STR, OPT_ARG, 0, 0, 0, 0, 0, 0},
#endif
  {"debug-check", 0, "Check memory and open file usage at exit.",
   &debug_check_flag, &debug_check_flag, 0,
   GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"debug-info", 0, "Print some debug info at exit.", &debug_info_flag,
    &debug_info_flag, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"default-character-set", OPT_DEFAULT_CHARSET,
   "Set the default character set.", &default_charset,
   &default_charset, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"delayed-insert", 0, "Insert rows with INSERT DELAYED.",
   &opt_delayed, &opt_delayed, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"delete-master-logs", 0,
   "Delete logs on master after backup. This automatically enables --master-data.",
   &opt_delete_master_logs, &opt_delete_master_logs, 0,
   GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"dir", 'D',
   "directory to store the backup. Table data is stored in tab-separated file, similar to --tab option,"
   "in a subdirectory with database name.",
   &opt_dir, &opt_dir, 0,
   GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},

  {"disable-keys", 'K',
   "'ALTER TABLE tb_name DISABLE KEYS;' and 'ALTER "
   "TABLE tb_name ENABLE KEYS;' will be put in the output.",
   &opt_disable_keys, &opt_disable_keys, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
  {"dump-date", 0, "Put a dump date to the end of the output.",
   &opt_dump_date, &opt_dump_date, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
  {"dump-history", 'H', "Dump system-versioned tables with history (only for "
    "timestamp based versioning). Use also --update-history if "
   "upgrading to MariaDB 11.5 or newer from a version before 11.5",
   &opt_dump_history, &opt_dump_history, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"update-history", OPT_UPDATE_HISTORY,
   "Update row_end history timestamp to support dates up to year 2106. "
   "This option will also enable tz-utc. "
   "Should be used when upgrading to MariaDB 11.5 or above.",
   &opt_update_history, &opt_update_history,
   0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"dump-slave", OPT_MYSQLDUMP_SLAVE_DATA,
   "This causes the binary log position and filename of the master to be "
   "appended to the dumped data output. Setting the value to 1, will print"
   "it as a CHANGE MASTER command in the dumped data output; if equal"
   " to 2, that command will be prefixed with a comment symbol. "
   "This option will turn --lock-all-tables on, unless "
   "--single-transaction is specified too (in which case a "
   "global read lock is only taken a short time at the beginning of the dump "
   "- don't forget to read about --single-transaction below). In all cases "
   "any action on logs will happen at the exact moment of the dump."
   "Option automatically turns --lock-tables off.",
   &opt_slave_data, &opt_slave_data, 0,
   GET_UINT, OPT_ARG, 0, 0, MYSQL_OPT_SLAVE_DATA_COMMENTED_SQL, 0, 0, 0},
  {"events", 'E', "Dump events.", &opt_events, &opt_events, 0, GET_BOOL,
    NO_ARG, 0, 0, 0, 0, 0, 0},
  {"extended-insert", 'e',
   "Use multiple-row INSERT syntax that include several VALUES lists.",
   &extended_insert, &extended_insert, 0, GET_BOOL, NO_ARG,
   1, 0, 0, 0, 0, 0},
  {"fields-terminated-by", 0,
   "Fields in the output file are terminated by the given string.",
   &fields_terminated, &fields_terminated, 0,
   GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"fields-enclosed-by", 0,
   "Fields in the output file are enclosed by the given character.",
   &enclosed, &enclosed, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0 ,0, 0},
  {"fields-optionally-enclosed-by", 0,
   "Fields in the output file are optionally enclosed by the given character.",
   &opt_enclosed, &opt_enclosed, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0 ,0, 0},
  {"fields-escaped-by", 0,
   "Fields in the output file are escaped by the given character.",
   &escaped, &escaped, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"flush-logs", 'F', "Flush logs file in server before starting dump. "
   "Note that if you dump many databases at once (using the option "
   "--databases= or --all-databases), the logs will be flushed for "
   "each database dumped. The exception is when using --lock-all-tables "
   "or --master-data: "
   "in this case the logs will be flushed only once, corresponding "
   "to the moment all tables are locked. So if you want your dump and "
   "the log flush to happen at the same exact moment you should use "
   "--lock-all-tables or --master-data with --flush-logs.",
   &flush_logs, &flush_logs, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"flush-privileges", 0, "Emit a FLUSH PRIVILEGES statement "
   "after dumping the mysql database.  This option should be used any "
   "time the dump contains the mysql database and any other database "
   "that depends on the data in the mysql database for proper restore. ",
   &flush_privileges, &flush_privileges, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0,
   0, 0},
  {"force", 'f', "Continue even if we get an SQL error.",
   &ignore_errors, &ignore_errors, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"gtid", 0, "Used together with --master-data=1 or --dump-slave=1."
   "When enabled, the output from those options will set the GTID position "
   "instead of the binlog file and offset; the file/offset will appear only as "
   "a comment. When disabled, the GTID position will still appear in the "
   "output, but only commented.",
   &opt_use_gtid, &opt_use_gtid, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"header", 0, "Used together with --tab. When enabled, adds header with column names to the top of output txt files.",
   &opt_header, &opt_header, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"help", '?', "Display this help message and exit.", 0, 0, 0, GET_NO_ARG,
   NO_ARG, 0, 0, 0, 0, 0, 0},
  {"hex-blob", 0, "Dump binary strings (BINARY, "
    "VARBINARY, BLOB) in hexadecimal format.",
   &opt_hex_blob, &opt_hex_blob, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"host", 'h', "Connect to host. Defaults in the following order: "
  "$MARIADB_HOST, and then localhost",
   &current_host, &current_host, 0, GET_STR_ALLOC, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"ignore-database", OPT_IGNORE_DATABASE,
   "Do not dump the specified database. To specify more than one database to ignore, "
   "use the directive multiple times, once for each database. Only takes effect "
   "when used together with --all-databases or --wildcards --databases.",
   0, 0, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"ignore-table-data", OPT_IGNORE_DATA,
   "Do not dump the specified table data. To specify more than one table "
   "to ignore, use the directive multiple times, once for each table. "
   "Each table must be specified with both database and table names, e.g., "
   "--ignore-table-data=database.table.",
   0, 0, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"ignore-table", OPT_IGNORE_TABLE,
   "Do not dump the specified table. To specify more than one table to ignore, "
   "use the directive multiple times, once for each table.  Each table must "
   "be specified with both database and table names, e.g., "
   "--ignore-table=database.table.",
   0, 0, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"include-master-host-port", 0,
   "Adds 'MASTER_HOST=<host>, MASTER_PORT=<port>' to 'CHANGE MASTER TO..' "
   "in dump produced with --dump-slave.", &opt_include_master_host_port,
   &opt_include_master_host_port, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"insert-ignore", 0, "Insert rows with INSERT IGNORE.",
   &opt_ignore, &opt_ignore, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"lines-terminated-by", 0,
   "Lines in the output file are terminated by the given string.",
   &lines_terminated, &lines_terminated, 0, GET_STR,
   REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"lock-all-tables", 'x', "Locks all tables across all databases. This "
   "is achieved by taking a global read lock for the duration of the whole "
   "dump. Automatically turns --single-transaction and --lock-tables off.",
   &opt_lock_all_tables, &opt_lock_all_tables, 0, GET_BOOL, NO_ARG,
   0, 0, 0, 0, 0, 0},
  {"lock-tables", 'l', "Lock all tables for read.", &lock_tables,
   &lock_tables, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
  {"log-error", 0, "Append warnings and errors to given file.",
   &log_error_file, &log_error_file, 0, GET_STR,
   REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"log-queries", 0, "When restoring the dump, the server will, if logging turned on, log the queries to the general and slow query log.",
   &opt_logging, &opt_logging, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
  {"master-data", OPT_MASTER_DATA,
   "This causes the binary log position and filename to be appended to the "
   "output. If equal to 1, will print it as a CHANGE MASTER command; if equal"
   " to 2, that command will be prefixed with a comment symbol. "
   "This option will turn --lock-all-tables on, unless --single-transaction "
   "is specified too (on servers before MariaDB 5.3 this will still take a "
   "global read lock for a short time at the beginning of the dump; "
   "don't forget to read about --single-transaction below). In all cases, "
   "any action on logs will happen at the exact moment of the dump. "
   "Option automatically turns --lock-tables off.",
   &opt_master_data, &opt_master_data, 0,
   GET_UINT, OPT_ARG, 0, 0, MYSQL_OPT_MASTER_DATA_COMMENTED_SQL, 0, 0, 0},
  {"max_allowed_packet", 0,
   "The maximum packet length to send to or receive from server.",
    &opt_max_allowed_packet, &opt_max_allowed_packet, 0,
    GET_ULONG, REQUIRED_ARG, 1024LL*1024*1024, 4096,
   (longlong) 2L*1024L*1024L*1024L, 0, 1024, 0},
  {"max-statement-time", 0,
   "Max statement execution time. If unset, overrides server default with 0.",
   &opt_max_statement_time, &opt_max_statement_time, 0, GET_DOUBLE,
   REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"net_buffer_length", 0,
   "The buffer size for TCP/IP and socket communication.",
    &opt_net_buffer_length, &opt_net_buffer_length, 0, GET_ULONG, REQUIRED_ARG,
    1024*1024L-1025, 4096, 16*1024L*1024L, 0, 1024, 0},
  {"no-autocommit", 0,
   "Wrap tables with autocommit/commit statements.",
   &no_autocommit, &no_autocommit, 0, GET_BOOL, OPT_ARG, 1, 0, 0, 0, 0, 0},
  {"no-create-db", 'n',
   "Suppress the CREATE DATABASE ... IF EXISTS statement that normally is "
   "output for each dumped database if --all-databases or --databases is "
   "given.",
   &opt_create_db, &opt_create_db, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"no-create-info", 't', "Don't write table creation info.",
   &opt_no_create_info, &opt_no_create_info, 0, GET_BOOL,
   NO_ARG, 0, 0, 0, 0, 0, 0},
  {"no-data", 'd', "No row information.", &opt_no_data,
   &opt_no_data, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"no-data-med", 0, "No row information for engines that "
   "Manage External Data (" MED_ENGINES ").", &opt_no_data_med,
   &opt_no_data_med, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
  {"no-set-names", 'N', "Same as --skip-set-charset.",
   0, 0, 0, GET_NO_ARG, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"opt", OPT_OPTIMIZE,
   "Same as --add-drop-table, --add-locks, --create-options, --quick, --extended-insert, --lock-tables, --set-charset, and --disable-keys. Enabled by default, disable with --skip-opt.",
   0, 0, 0, GET_NO_ARG, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"order-by-primary", 0,
   "Sorts each table's rows by primary key, or first unique key, if such a key exists.  Useful when dumping a MyISAM table to be loaded into an InnoDB table, but will make the dump itself take considerably longer.",
   &opt_order_by_primary, &opt_order_by_primary, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"order-by-size", 0,
   "Dump tables in the order of their size, smaller first. Useful when using --single-transaction on tables which get truncated often. "
   "Dumping smaller tables first reduces chances of often truncated tables to get altered before being dumped.",
    &opt_order_by_size, &opt_order_by_size, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"password", 'p',
   "Password to use when connecting to server. If password is not given it's solicited on the tty.",
   0, 0, 0, GET_STR, OPT_ARG, 0, 0, 0, 0, 0, 0},
  {"parallel", 'j', "Number of dump table jobs executed in parallel (only with --tab option)",
   &opt_parallel, &opt_parallel, 0, GET_UINT, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
#ifdef _WIN32
  {"pipe", 'W', "Use named pipes to connect to server.", 0, 0, 0, GET_NO_ARG,
   NO_ARG, 0, 0, 0, 0, 0, 0},
#endif
  {"port", 'P', "Port number to use for connection.", &opt_mysql_port,
   &opt_mysql_port, 0, GET_UINT, REQUIRED_ARG, 0, 0, 0, 0, 0,
   0},
  {"protocol", OPT_MYSQL_PROTOCOL, 
   "The protocol to use for connection (tcp, socket, pipe).",
   0, 0, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"quick", 'q', "Don't buffer query, dump directly to stdout.",
   &quick, &quick, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
  {"quote-names",'Q', "Quote table and column names with backticks (`).",
   &opt_quoted, &opt_quoted, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0,
   0, 0},
  {"replace", 0, "Use REPLACE INTO instead of INSERT INTO.", &opt_replace_into,
    &opt_replace_into, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"result-file", 'r',
   "Direct output to a given file. This option should be used in systems "
   "(e.g., DOS, Windows) that use carriage-return linefeed pairs (\\r\\n) "
   "to separate text lines. This option ensures that only a single newline "
   "is used.", 0, 0, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"routines", 'R', "Dump stored routines (functions and procedures).",
   &opt_routines, &opt_routines, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"set-charset", 0,
   "Add 'SET NAMES default_character_set' to the output.", &opt_set_charset,
   &opt_set_charset, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
  /*
    Note that the combination --single-transaction --master-data
    will give bullet-proof binlog position only if server >=4.1.3. That's the
    old "FLUSH TABLES WITH READ LOCK does not block commit" fixed bug.
  */
  {"single-transaction", 0,
   "Creates a consistent snapshot by dumping all tables in a single "
   "transaction. Works ONLY for tables stored in storage engines which "
   "support multiversioning (currently only InnoDB does); the dump is NOT "
   "guaranteed to be consistent for other storage engines. "
   "While a --single-transaction dump is in process, to ensure a valid "
   "dump file (correct table contents and binary log position), no other "
   "connection should use the following statements: ALTER TABLE, DROP "
   "TABLE, RENAME TABLE, TRUNCATE TABLE, as consistent snapshot is not "
   "isolated from them. Option automatically turns off --lock-tables.",
   &opt_single_transaction, &opt_single_transaction, 0,
   GET_BOOL, NO_ARG,  0, 0, 0, 0, 0, 0},
  {"skip-opt", OPT_SKIP_OPTIMIZATION,
   "Disable --opt. Disables --add-drop-table, --add-locks, --create-options, --quick, --extended-insert, --lock-tables, --set-charset, and --disable-keys.",
   0, 0, 0, GET_NO_ARG, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"socket", 'S', "The socket file to use for connection.",
   &opt_mysql_unix_port, &opt_mysql_unix_port, 0, 
   GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
#include <sslopt-longopts.h>
  {"system", 0, "Dump system tables as portable SQL",
   &opt_system, &opt_system, &opt_system_types, GET_SET, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"tab",'T',
   "Create tab-separated textfile for each table to given path. (Create .sql "
   "and .txt files.) NOTE: This only works if mysqldump is run on the same "
   "machine as the mysqld server.",
   &path, &path, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"tables", OPT_TABLES, "Overrides option --databases (-B).",
   0, 0, 0, GET_NO_ARG, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"triggers", 0, "Dump triggers for each dumped table.",
   &opt_dump_triggers, &opt_dump_triggers, 0, GET_BOOL,
   NO_ARG, 1, 0, 0, 0, 0, 0},
  {"tz-utc", 0,
   "Set connection time zone to UTC before commencing the dump and add "
   "SET TIME_ZONE=´+00:00´ to the top of the dump file.",
    &opt_tz_utc, &opt_tz_utc, 0, GET_BOOL, NO_ARG, 1, 0, 0, 0, 0, 0},
#ifndef DONT_ALLOW_USER_CHANGE
  {"user", 'u', "User for login if not current user.", &current_user,
    &current_user, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
#endif
  {"verbose", 'v', "Print info about the various stages.",
   &verbose, &verbose, 0, GET_BOOL, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"version",'V', "Output version information and exit.", 0, 0, 0,
   GET_NO_ARG, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"where", 'w', "Dump only selected records. Quotes are mandatory.",
   &where, &where, 0, GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"xml", 'X', "Dump a database as well formed XML.", 0, 0, 0, GET_NO_ARG,
   NO_ARG, 0, 0, 0, 0, 0, 0},
  {"plugin_dir", 0, "Directory for client-side plugins.",
   &opt_plugin_dir, &opt_plugin_dir, 0,
   GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"default_auth", 0, "Default authentication client-side plugin to use.",
   &opt_default_auth, &opt_default_auth, 0,
   GET_STR, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
  {"galera-info", 0, "Include galera info at the end of dump.",
   &opt_galera_info, &opt_galera_info, 0, GET_BOOL,
   NO_ARG, 0, 0, 0, 0, 0, 0},
  {0, 0, 0, 0, 0, 0, GET_NO_ARG, NO_ARG, 0, 0, 0, 0, 0, 0}
};

static const char *load_default_groups[]=
{ "mysqldump", "mariadb-dump", "client", "client-server", "client-mariadb",
  0 };
static void ensure_out_dir_exists(const char *db);
static void maybe_exit(int error);
static void maybe_die(int error, const char* reason, ...)
  ATTRIBUTE_FORMAT(printf, 2, 3);
static void write_header(FILE *sql_file, const char *db_name);
static int dump_selected_tables(char *db, char **table_names, int tables);
static int dump_all_tables_in_db(char *db);
static int init_dumping_views(char *);
static int init_dumping_tables(char *);
static int init_dumping(char *, int init_func(char*));
static int dump_databases(char **);
static int dump_all_databases();
static int dump_all_users_roles_and_grants();
static int dump_all_plugins();
static int dump_all_udfs();
static int dump_all_servers();
static int dump_all_stats();
static int dump_all_timezones();
static char *quote_name_sz(const char *, char *, my_bool, size_t);
char check_if_ignore_table(const char *table_name, char *table_type);
static char *primary_key_fields(const char *table_name);
static my_bool get_view_structure(char *table, char* db);
static my_bool dump_all_views_in_db(char *database);
static int dump_all_tablespaces();
static int dump_tablespaces_for_tables(char *db, char **table_names, int tables);
static int dump_tablespaces_for_databases(char** databases);
static int dump_tablespaces(char* ts_where);
static void print_comment(FILE *, my_bool, const char *, ...)
  ATTRIBUTE_FORMAT(printf, 3, 4);


static inline int cmp_database(const char *a, const char *b)
{
  return my_strcasecmp_latin1(a, b);
}


static inline int cmp_table(const char *a, const char *b)
{
  return my_strcasecmp_latin1(a, b);
}

static int dump_galera_info(MYSQL *mysql_con);

#define quote_name(A,B,C)    quote_name_sz(A,type_assert_buf(B),C,sizeof(B))
#define quote_for_equal(A,B) quote_for_equal_sz(A,type_assert_buf(B),sizeof(B))
#define quote_for_like(A,B)  quote_for_like_sz(A,type_assert_buf(B),sizeof(B))

/*
  Print the supplied message if in verbose mode

  SYNOPSIS
    verbose_msg()
    fmt   format specifier
    ...   variable number of parameters
*/

static void verbose_msg(const char *fmt, ...)
{
  va_list args;
  DBUG_ENTER("verbose_msg");

  if (!verbose)
    DBUG_VOID_RETURN;

  va_start(args, fmt);
  vfprintf(stderr, fmt, args);
  va_end(args);

  fflush(stderr);

  DBUG_VOID_RETURN;
}

/*
  exit with message if ferror(file)

  SYNOPSIS
    check_io()
    file        - checked file
*/

void check_io(FILE *file)
{
  if (ferror(file))
    die(EX_EOF, "Got errno %d on write", errno);
}

static void short_usage_sub(FILE *f)
{
  fprintf(f, "Usage: %s [OPTIONS] database [tables]\n", my_progname_short);
  fprintf(f, "OR     %s [OPTIONS] --databases DB1 [DB2 DB3...]\n",
          my_progname_short);
  fprintf(f, "OR     %s [OPTIONS] --all-databases\n", my_progname_short);
  fprintf(f, "OR     %s [OPTIONS] --system=[SYSTEMOPTIONS]]\n", my_progname_short);
}


static void usage(void)
{
  print_version();
  puts(ORACLE_WELCOME_COPYRIGHT_NOTICE("2000"));
  puts("Dumping structure and contents of MariaDB databases and tables.");
  short_usage_sub(stdout);
  print_defaults("my",load_default_groups);
  puts("");
  my_print_help(my_long_options);
  my_print_variables(my_long_options);
} /* usage */


static void short_usage(FILE *f)
{
  short_usage_sub(f);
  fprintf(f, "For more options, use %s --help\n", my_progname_short);
}


/** returns a string fixed to be safely printed inside a -- comment

  that is, any new line in it gets prefixed with --
*/
static const char *fix_for_comment(const char *ident)
{
  static char buf[1024];
  char c, *s= buf;

  while ((c= *s++= *ident++))
  {
    if (s >= buf + sizeof(buf) - 10)
    {
      strmov(s, "...");
      break;
    }
    if (c == '\n')
      s= strmov(s, "-- ");
  }

  return buf;
}


static void write_header(FILE *sql_file, const char *db_name)
{
  if (opt_xml)
  {
    fputs("<?xml version=\"1.0\"?>\n", sql_file);
    /*
      Schema reference.  Allows use of xsi:nil for NULL values and 
      xsi:type to define an element's data type.
    */
    fputs("<mysqldump ", sql_file);
    fputs("xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\"",
          sql_file);
    fputs(">\n", sql_file);
    check_io(sql_file);
  }
  else
  {
    fprintf(sql_file, "/*M!999999\\- enable the sandbox mode */ \n");
    if (!opt_compact)
    {
      print_comment(sql_file, 0, "-- MariaDB dump %s-%s, for %s (%s)\n--\n",
                    VER, MYSQL_SERVER_VERSION, SYSTEM_TYPE, MACHINE_TYPE);
      print_comment(sql_file, 0, "-- Host: %s    ",
                    fix_for_comment(current_host ? current_host : "localhost"));
      print_comment(sql_file, 0, "Database: %s\n",
                    fix_for_comment(db_name ? db_name : ""));
      print_comment(sql_file, 0,
                    "-- ------------------------------------------------------\n"
                   );
      print_comment(sql_file, 0, "-- Server version\t%s\n",
                    mysql_get_server_info(mysql));

      if (!opt_logging)
        fprintf(sql_file,
          "\n/*M!100101 SET LOCAL SQL_LOG_OFF=0, LOCAL LOG_SLOW_QUERY=0 */;");

      if (opt_set_charset)
        fprintf(sql_file,
                "\n%sSET @OLD_CHARACTER_SET_CLIENT=@@CHARACTER_SET_CLIENT%s;\n"
                "%sSET @OLD_CHARACTER_SET_RESULTS=@@CHARACTER_SET_RESULTS%s;\n"
                "%sSET @OLD_COLLATION_CONNECTION=@@COLLATION_CONNECTION%s;\n"
                "%sSET NAMES %s%s;\n",
                comment_40101,
                comment_end,
                comment_40101,
                comment_end,
                comment_40101,
                comment_end,
                comment_40101,
                default_charset,
                comment_end);

      if (opt_tz_utc)
      {
        fprintf(sql_file,
                "%sSET @OLD_TIME_ZONE=@@TIME_ZONE%s;\n",
                comment_40101,
                comment_end);
        fprintf(sql_file,
                "%sSET TIME_ZONE='+00:00'%s;\n",
                comment_40101,
                comment_end);
      }

      if (!multi_file_output)
      {
        /* We don't need unique checks as the table is created just before */
        fprintf(md_result_file,
                "%sSET @OLD_UNIQUE_CHECKS=@@UNIQUE_CHECKS, UNIQUE_CHECKS=0%s;\n",
                comment_40101,
                comment_end);
        fprintf(md_result_file,
                "%sSET @OLD_FOREIGN_KEY_CHECKS=@@FOREIGN_KEY_CHECKS, FOREIGN_KEY_CHECKS=0%s;\n",
                comment_40101,
                comment_end);
      }
      fprintf(sql_file,
              "%sSET @OLD_SQL_MODE=@@SQL_MODE, SQL_MODE='%s%s%s'%s;\n"
              "/*M!100616 SET @OLD_NOTE_VERBOSITY=@@NOTE_VERBOSITY, NOTE_VERBOSITY=0 */;\n",
              comment_40101,
              multi_file_output?"":"NO_AUTO_VALUE_ON_ZERO",
              compatible_mode_normal_str[0]==0?"":",",
              compatible_mode_normal_str,
              comment_end);
    }
    check_io(sql_file);
  }
} /* write_header */


static void write_footer(FILE *sql_file)
{
  if (opt_xml)
  {
    fputs("</mysqldump>\n", sql_file);
    check_io(sql_file);
  }
  else if (!opt_compact)
  {
    if (opt_tz_utc)
      fprintf(sql_file,
              "%sSET TIME_ZONE=@OLD_TIME_ZONE%s;\n",
              comment_40101,
              comment_end);

    fprintf(sql_file,
            "\n%sSET SQL_MODE=@OLD_SQL_MODE%s;\n",
            comment_40101,
            comment_end);
    if (!multi_file_output)
    {
      fprintf(md_result_file,
              "%sSET FOREIGN_KEY_CHECKS=@OLD_FOREIGN_KEY_CHECKS%s;\n",
              comment_40101,
              comment_end);
      if (!opt_no_create_info)
      {
        fprintf(md_result_file,
                "%sSET UNIQUE_CHECKS=@OLD_UNIQUE_CHECKS%s;\n",
                comment_40101,
                comment_end);
      }
    }
    if (opt_set_charset)
      fprintf(sql_file,
              "%sSET CHARACTER_SET_CLIENT=@OLD_CHARACTER_SET_CLIENT%s;\n"
              "%sSET CHARACTER_SET_RESULTS=@OLD_CHARACTER_SET_RESULTS%s;\n"
              "%sSET COLLATION_CONNECTION=@OLD_COLLATION_CONNECTION%s;\n",
              comment_40101,
              comment_end,
              comment_40101,
              comment_end,
              comment_40101,
              comment_end);
    fprintf(sql_file,
            "/*M!100616 SET NOTE_VERBOSITY=@OLD_NOTE_VERBOSITY */;\n");
    fputs("\n", sql_file);

    if (opt_dump_date)
    {
      char time_str[20];
      get_date(time_str, sizeof(time_str), GETDATE_DATE_TIME, 0);
      print_comment(sql_file, 0, "-- Dump completed on %s\n", time_str);
    }
    else
      print_comment(sql_file, 0, "-- Dump completed\n");

    check_io(sql_file);
  }
} /* write_footer */


const uchar *get_table_key(const void *entry, size_t *length, my_bool)
{
  *length= strlen(static_cast<const char*>(entry));
  return static_cast<const uchar*>(entry);
}


static my_bool
get_one_option(const struct my_option *opt,
               const char *argument,
               const char *filename)
{

  switch (opt->id) {
  case 'p':
    if (argument == disabled_my_option)
      argument= (char*) "";                     /* Don't require password */
    if (argument)
    {
      /*
        One should not really change the argument, but we make an
        exception for passwords
      */
      char *start= (char*) argument;
      my_free(opt_password);
      opt_password= my_strdup(PSI_NOT_INSTRUMENTED, argument, MYF(MY_FAE));
      while (*argument)
        *(char*) argument++= 'x';               /* Destroy argument */
      if (*start)
        start[1]=0;                             /* Cut length of argument */
      tty_password= 0;
    }
    else
      tty_password=1;
    break;
  case 'r':
    if (!(md_result_file= my_fopen(argument, O_WRONLY | FILE_BINARY,
                                    MYF(MY_WME))))
      exit(1);
    break;
  case 'W':
#ifdef _WIN32
    opt_protocol= MYSQL_PROTOCOL_PIPE;
#endif
    break;
  case 'N':
    opt_set_charset= 0;
    break;
  case 'T':
    opt_disable_keys=0;

    if (strlen(argument) >= FN_REFLEN)
    {
      /*
        This check is made because the some the file functions below
        have FN_REFLEN sized stack allocated buffers and will cause
        a crash even if the input destination buffer is large enough
        to hold the output.
      */
      die(EX_USAGE, "Input filename too long: %s", argument);
    }

    break;
  case '#':
    DBUG_PUSH(argument ? argument : default_dbug_option);
    debug_check_flag= 1;
    break;
#include <sslopt-case.h>
  case 'V': print_version(); exit(0);
  case 'X':
    opt_xml= 1;
    extended_insert= opt_drop= opt_lock=
      opt_disable_keys= no_autocommit= opt_create_db= 0;
    break;
  case 'i':
    opt_comments_used= 1;
    break;
  case 'I':
  case '?':
    usage();
    exit(0);
  case (int) OPT_MASTER_DATA:
    if (!argument) /* work like in old versions */
      opt_master_data= MYSQL_OPT_MASTER_DATA_EFFECTIVE_SQL;
    break;
  case (int) OPT_MYSQLDUMP_SLAVE_DATA:
    if (!argument) /* work like in old versions */
      opt_slave_data= MYSQL_OPT_SLAVE_DATA_EFFECTIVE_SQL;
    break;
  case (int) OPT_OPTIMIZE:
    extended_insert= opt_drop= opt_lock= quick= create_options=
      opt_disable_keys= lock_tables= opt_set_charset= 1;
    break;
  case (int) OPT_SKIP_OPTIMIZATION:
    extended_insert= opt_drop= opt_lock= quick= create_options=
      opt_disable_keys= lock_tables= opt_set_charset= 0;
    break;
  case (int) OPT_COMPACT:
    if (opt_compact)
    {
       opt_comments= opt_drop= opt_disable_keys= opt_lock= 0;
       opt_set_charset= 0;
    }
    break;
  case (int) OPT_TABLES:
    opt_databases=0;
    break;
  case (int) OPT_IGNORE_DATABASE:
    if (my_hash_insert(&ignore_database,
                   (uchar*) my_strdup(PSI_NOT_INSTRUMENTED, argument, MYF(0))))
      exit(EX_EOM);
    break;
  case (int) OPT_IGNORE_DATA:
  {
    if (!strchr(argument, '.'))
    {
      fprintf(stderr,
              "Illegal use of option --ignore-table-data=<database>.<table>\n");
      exit(1);
    }
    if (my_hash_insert(&ignore_data, (uchar*)my_strdup(PSI_NOT_INSTRUMENTED,
                                                       argument, MYF(0))))
      exit(EX_EOM);
    break;
  }
  case (int) OPT_IGNORE_TABLE:
  {
    if (!strchr(argument, '.'))
    {
      fprintf(stderr, "Illegal use of option --ignore-table=<database>.<table>\n");
      exit(1);
    }
    if (my_hash_insert(&ignore_table,
                    (uchar*)my_strdup(PSI_NOT_INSTRUMENTED, argument, MYF(0))))
      exit(EX_EOM);
    break;
  }
  case (int) OPT_COMPATIBLE:
    {
      char buff[255];
      char *end= compatible_mode_normal_str;
      int i;
      ulong mode;
      uint err_len;

      opt_compatible_mode_str= argument;
      ulong new_mode= find_set(&compatible_mode_typelib,
                               argument, strlen(argument),
                               &err_ptr, &err_len);
      if (err_len)
      {
        strmake(buff, err_ptr, MY_MIN(sizeof(buff) - 1, err_len));
        fprintf(stderr, "Invalid mode to --compatible: %s\n", buff);
        exit(1);
      }
      new_mode&= ~MASK_IGNORED_MODES;
      if (!new_mode)
        break;
      opt_compatible_mode= new_mode;
      opt_quoted= 1;
      opt_set_charset= 0;
#if !defined(DBUG_OFF)
      {
        size_t size_for_sql_mode= 0;
        const char **ptr;
        for (ptr= compatible_mode_names; *ptr; ptr++)
          size_for_sql_mode+= strlen(*ptr);
        size_for_sql_mode+= sizeof(compatible_mode_names)-1;
        DBUG_ASSERT(sizeof(compatible_mode_normal_str)>=size_for_sql_mode);
      }
#endif
      mode= opt_compatible_mode;
      for (i= 0, mode= opt_compatible_mode; mode; mode>>= 1, i++)
      {
        if (mode & 1)
        {
          end= strmov(end, compatible_mode_names[i]);
          end= strmov(end, ",");
        }
      }
      if (end!=compatible_mode_normal_str)
        end[-1]= 0;
      /*
        Set charset to the default compiled value if it hasn't
        been reset yet by --default-character-set=xxx.
      */
      if (default_charset == mysql_universal_client_charset)
        default_charset= (char*) MYSQL_DEFAULT_CHARSET_NAME;
      break;
    }
  case (int) OPT_MYSQL_PROTOCOL:
    if ((opt_protocol= find_type_with_warning(argument, &sql_protocol_typelib,
                                              opt->name)) <= 0)
    {
      sf_leaking_memory= 1; /* no memory leak reports here */
      exit(1);
    }
    break;
  case (int) OPT_DEFAULT_CHARSET:
    if (default_charset == disabled_my_option)
      default_charset= (char *)mysql_universal_client_charset;
    break;
  case 'P':
    if (filename[0] == '\0')
    {
      /* Port given on command line, switch protocol to use TCP */
      opt_protocol= MYSQL_PROTOCOL_TCP;
    }
    break;
  case 'S':
    if (filename[0] == '\0')
    {
      /*
        Socket given on command line, switch protocol to use SOCKETSt
        Except on Windows if 'protocol= pipe' has been provided in
        the config file or command line.
      */
      if (opt_protocol != MYSQL_PROTOCOL_PIPE)
      {
        opt_protocol= MYSQL_PROTOCOL_SOCKET;
      }
    }
    break;
  }
  return 0;
}

static int get_options(int *argc, char ***argv)
{
  char *tmp;
  int ho_error;
  MYSQL_PARAMETERS *mysql_params= mysql_get_parameters();

  tmp= getenv("MARIADB_HOST");
  if (tmp && current_host == NULL)
    current_host= my_strdup(PSI_NOT_INSTRUMENTED, tmp, MYF(MY_WME));

  opt_max_allowed_packet= *mysql_params->p_max_allowed_packet;
  opt_net_buffer_length= *mysql_params->p_net_buffer_length;

  /* We need to know if protocol-related options originate from CLI args */
  my_defaults_mark_files = TRUE;

  md_result_file= stdout;
  load_defaults_or_exit("my", load_default_groups, argc, argv);
  defaults_argv= *argv;

  if (my_hash_init(PSI_NOT_INSTRUMENTED, &ignore_database, charset_info, 16, 0,
                   0, get_table_key, my_free, 0))
    return(EX_EOM);
  if (my_hash_init(PSI_NOT_INSTRUMENTED, &ignore_table, charset_info, 16, 0, 0,
                   get_table_key, my_free, 0))
    return(EX_EOM);
  /* Don't copy internal log tables */
  if (my_hash_insert(&ignore_table, (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
                                        "mysql.apply_status", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table, (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
                                              "mysql.schema", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table, (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
                                         "mysql.general_log", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table, (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
                                            "mysql.slow_log", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table, (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
                                "mysql.transaction_registry", MYF(MY_WME))))
    return(EX_EOM);

  if (my_hash_init(PSI_NOT_INSTRUMENTED, &ignore_data, charset_info, 16, 0, 0,
                   get_table_key, my_free, 0))
    return(EX_EOM);

  if ((ho_error= handle_options(argc, argv, my_long_options, get_one_option)))
    return(ho_error);

  /*
    Dumping under --system=stats with --replace or --insert-ignore is
    safe and will not result into race condition. Otherwise dump only
    structure and ignore data by default while dumping.
  */
  if (!(opt_system & OPT_SYSTEM_STATS) && !(opt_ignore || opt_replace_into))
  {
    if (my_hash_insert(&ignore_data,
                       (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
                                          "mysql.innodb_index_stats", MYF(MY_WME))) ||
        my_hash_insert(&ignore_data,
                       (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
                                          "mysql.innodb_table_stats", MYF(MY_WME))))
      return(EX_EOM);
  }

  if (opt_system & OPT_SYSTEM_ALL)
      opt_system|= ~0;

  if (opt_system & OPT_SYSTEM_USERS &&
      (my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.db", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.global_priv", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.tables_priv", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.columns_priv", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.procs_priv", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.user", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.host", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.proxies_priv", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.roles_mapping", MYF(MY_WME))) ||
      /* and MySQL-8.0 role tables (role_edges and default_roles) as well */
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.role_edges", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.default_roles", MYF(MY_WME)))))
    return(EX_EOM);

  if (opt_system & OPT_SYSTEM_PLUGINS &&
     my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.plugin", MYF(MY_WME))))
    return(EX_EOM);

  if (opt_system & OPT_SYSTEM_UDFS &&
     my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.func", MYF(MY_WME))))
    return(EX_EOM);

  if (opt_system & OPT_SYSTEM_SERVERS &&
     my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.servers", MYF(MY_WME))))
    return(EX_EOM);

  if (opt_system & OPT_SYSTEM_STATS &&
     (my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.column_stats", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.index_stats", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.table_stats", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.innodb_table_stats", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.innodb_index_stats", MYF(MY_WME)))))
    return(EX_EOM);

  if (opt_system & OPT_SYSTEM_TIMEZONES &&
     (my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.time_zone", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.time_zone_leap_second", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.time_zone_name", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.time_zone_transition", MYF(MY_WME))) ||
      my_hash_insert(&ignore_table,
                     (uchar*) my_strdup(PSI_NOT_INSTRUMENTED,
					"mysql.time_zone_transition_type", MYF(MY_WME)))))
    return(EX_EOM);

  *mysql_params->p_max_allowed_packet= opt_max_allowed_packet;
  *mysql_params->p_net_buffer_length= opt_net_buffer_length;
  if (debug_info_flag)
    my_end_arg= MY_CHECK_ERROR | MY_GIVE_INFO;
  if (debug_check_flag)
    my_end_arg= MY_CHECK_ERROR;

  if (opt_delayed)
    opt_lock=0;                         /* Can't have lock with delayed */

  if (path != 0 && opt_dir != 0)
  {
    fprintf(stderr, "%s: Options --tab and --dir are mutually exclusive\n",
      my_progname_short);
    return(EX_USAGE);
  }

  multi_file_output= path != 0 || opt_dir != 0;

  if (multi_file_output)
  {
    const char *outdir= path ? path : opt_dir;
    int stat_err;
    struct stat st;
    if ((stat_err = stat(outdir, &st)) != 0 || (st.st_mode & S_IFDIR) == 0)
    {
      fprintf(stderr,
        "%s: Path '%s' specified by option '%s' %s\n",
        my_progname_short, outdir, path ? "--tab" : "--dir",
        stat_err?"does not exist":"is not a directory");
      return(EX_CONSCHECK);
    }
  }

  if (!multi_file_output && (enclosed || opt_enclosed || escaped || lines_terminated ||
                fields_terminated))
  {
    fprintf(stderr,
            "%s: You must use option --tab or --dir with --fields-...\n", my_progname_short);
    return(EX_USAGE);
  }
  if (!multi_file_output && opt_header)
  {
    fprintf(stderr,
            "%s: You must use option --tab or --dir with --header\n", my_progname_short);
    return(EX_USAGE);
  }

  /* We don't delete master logs if slave data option */
  if (opt_slave_data)
  {
    opt_lock_all_tables= !opt_single_transaction;
    opt_delete_master_logs= 0;
    if (opt_slave_data != MYSQL_OPT_SLAVE_DATA_COMMENTED_SQL)
      opt_master_data= 0;
  }

  /* Ensure consistency of the set of binlog & locking options */
  if (opt_delete_master_logs && !opt_master_data)
    opt_master_data= MYSQL_OPT_MASTER_DATA_COMMENTED_SQL;
  if (opt_single_transaction && opt_lock_all_tables)
  {
    fprintf(stderr, "%s: You can't use --single-transaction and "
            "--lock-all-tables at the same time.\n", my_progname_short);
    return(EX_USAGE);
  }
  if (opt_master_data)
    opt_lock_all_tables= !opt_single_transaction;
  if (opt_single_transaction || opt_lock_all_tables)
    lock_tables= 0;
  if (enclosed && opt_enclosed)
  {
    fprintf(stderr, "%s: You can't use ..enclosed.. and ..optionally-enclosed.. at the same time.\n", my_progname_short);
    return(EX_USAGE);
  }
  if ((opt_databases || opt_alldbs) && path)
  {
    fprintf(stderr,
            "%s: --databases or --all-databases can't be used with --tab.\n",
            my_progname_short);
    return(EX_USAGE);
  }
  if (ignore_database.records && !opt_alldbs && !(opt_wildcards && opt_databases))
  {
    fprintf(stderr, 
            "%s: --ignore-database can only be used together with --all-databases"
            " or --wildcards --databases.\n",
	    my_progname_short);
    return(EX_USAGE);
  }
  if (opt_xml && multi_file_output)
  {
    fprintf(stderr, "%s: --xml can't be used with --tab or --dir.\n", my_progname_short);
    return(EX_USAGE);
  }
  if (opt_dump_history)
  {
    if (opt_update_history)
    {
      /* dump history requires timezone "+00:00" */
      opt_tz_utc= 1;
    }
    if (opt_xml)
    {
      fprintf(stderr, "%s: --xml can't be used with --dump-history.\n",
              my_progname_short);
      return(EX_USAGE);
    }
    if (opt_replace_into)
    {
      fprintf(stderr, "%s: --dump-history can't be used with --replace.\n",
              my_progname_short);
      return(EX_USAGE);
    }
    if (opt_asof_timestamp)
    {
      fprintf(stderr, "%s: --dump-history can't be used with --as-of.\n",
              my_progname_short);
      return(EX_USAGE);
    }
  }
  if (opt_replace_into && opt_ignore)
  {
    /* REPLACE IGNORE and OR REPLACE ... IF NOT EXISTS are not valid SQL. */
    fprintf(stderr, "%s: Warning: --replace is ignored, "
            "--insert-ignore takes precedence.\n", my_progname_short);
    opt_replace_into= 0;
  }
  if (opt_asof_timestamp && strchr(opt_asof_timestamp, '\''))
  {
    fprintf(stderr, "%s: Incorrect DATETIME value: '%s'\n",
            my_progname_short, opt_asof_timestamp);
    return(EX_USAGE);
  }

  if (strcmp(default_charset, MYSQL_AUTODETECT_CHARSET_NAME) &&
      !(charset_info= get_charset_by_csname(default_charset, MY_CS_PRIMARY,
                                            MYF(MY_UTF8_IS_UTF8MB3 | MY_WME))))
    exit(1);
  if (opt_order_by_size && (*argc > 1 && !opt_databases))
  {
    fprintf(stderr, "%s: --order-by-size can't be used when dumping selected tables\n",
              my_progname_short);
    return EX_USAGE;
  }
  if ((*argc < 1 && (!opt_alldbs && !opt_system)) || (*argc > 0 && opt_alldbs))
  {
    short_usage(stderr);
    return EX_USAGE;
  }
  if (tty_password)
    opt_password=my_get_tty_password(NullS);
  return(0);
} /* get_options */


/*
** DB_error -- prints mysql error message and exits the program.
*/
static void DB_error(MYSQL *mysql_arg, const char *when)
{
  DBUG_ENTER("DB_error");
  maybe_die(EX_MYSQLERR, "Got error: %d: \"%s\" %s",
          mysql_errno(mysql_arg), mysql_error(mysql_arg), when);
  DBUG_VOID_RETURN;
}


/*
  Prints out an error message and kills the process.

  SYNOPSIS
    die()
    error_num   - process return value
    fmt_reason  - a format string for use by my_vsnprintf.
    ...         - variable arguments for above fmt_reason string
  
  DESCRIPTION
    This call prints out the formatted error message to stderr and then
    terminates the process.
*/
[[noreturn]] void die(int error_num, const char* fmt_reason, ...)
{
  char buffer[1000];
  va_list args;
  va_start(args,fmt_reason);
  my_vsnprintf(buffer, sizeof(buffer), fmt_reason, args);
  va_end(args);

  fprintf(stderr, "%s: %s\n", my_progname_short, buffer);
  fflush(stderr);

  ignore_errors= 0; /* force the exit */
  maybe_exit(error_num);
  exit(error_num); /* not reached */
}


/*
  Prints out an error message and maybe kills the process.

  SYNOPSIS
    maybe_die()
    error_num   - process return value
    fmt_reason  - a format string for use by my_vsnprintf.
    ...         - variable arguments for above fmt_reason string
  
  DESCRIPTION
    This call prints out the formatted error message to stderr and then
    terminates the process, unless the --force command line option is used.
    
    This call should be used for non-fatal errors (such as database
    errors) that the code may still be able to continue to the next unit
    of work.
    
*/
static void maybe_die(int error_num, const char* fmt_reason, ...)
{
  char buffer[1000];
  va_list args;
  va_start(args,fmt_reason);
  my_vsnprintf(buffer, sizeof(buffer), fmt_reason, args);
  va_end(args);

  fprintf(stderr, "%s: %s\n", my_progname_short, buffer);
  fflush(stderr);

  maybe_exit(error_num);
}


/*
  Sends a query to server, optionally reads result, prints error message if
  some.

  SYNOPSIS
    mysql_query_with_error_report()
    mysql_con       connection to use
    res             if non zero, result will be put there with
                    mysql_store_result()
    query           query to send to server
    no_parse_error  Do not print error message for parse errors

  RETURN VALUES
    0               query sending and (if res!=0) result reading went ok
    1               error
    -1              Syntax/parse or unknown table error (for retry code)
*/

static int mysql_query_with_error_report(MYSQL *mysql_con, MYSQL_RES **res,
                                         const char *query,
                                         bool no_parse_error = false)
{
  DBUG_ASSERT(mysql_con);
  if (mysql_query(mysql_con, query) ||
      (res && !((*res)= mysql_store_result(mysql_con))))
  {
    if (no_parse_error)
      switch (mysql_errno(mysql_con)) {
      case ER_PARSE_ERROR:
      case ER_UNKNOWN_TABLE:
        return -1;
      default: break;
      }
    maybe_die(EX_MYSQLERR, "Couldn't execute '%s': %s (%d)",
              query, mysql_error(mysql_con), mysql_errno(mysql_con));
    return 1;
  }
  return 0;
}


/*
  Sends a query to server. In case of parse error try another syntax
*/

static int mysql_query_with_retry(MYSQL *mysql_con, MYSQL_RES **res,
                                  const char *query1, const char *query2)
{
  int error;
  if ((error= mysql_query_with_error_report(mysql_con, res, query1, 1)) == -1)
    error= mysql_query_with_error_report(mysql_con, res, query2, 0);
  return error;
}


static int fetch_db_collation(const char *db_name,
                              char *db_cl_name,
                              int db_cl_size)
{
  my_bool err_status= FALSE;
  MYSQL_RES *db_cl_res;
  MYSQL_ROW db_cl_row;
  if (mysql_select_db(mysql, db_name))
  {
    DB_error(mysql, "when selecting the database");
    return 1;                   /* If --force */
  }

  if (mysql_query_with_error_report(mysql, &db_cl_res,
                                    "select @@collation_database"))
    return 1;

  do
  {
    if (mysql_num_rows(db_cl_res) != 1)
    {
      err_status= TRUE;
      break;
    }

    if (!(db_cl_row= mysql_fetch_row(db_cl_res)))
    {
      err_status= TRUE;
      break;
    }

    strncpy(db_cl_name, db_cl_row[0], db_cl_size-1);
    db_cl_name[db_cl_size - 1]= 0;

  } while (FALSE);

  mysql_free_result(db_cl_res);

  return err_status ? 1 : 0;
}


/*
  Check if server supports non-blocking binlog position using the
  binlog_snapshot_file and binlog_snapshot_position status variables. If it
  does, also return the position obtained if output pointers are non-NULL.
  Returns 1 if position available, 0 if not.
*/
static int
check_consistent_binlog_pos(char *binlog_pos_file, char *binlog_pos_offset)
{
  MYSQL_RES *res;
  MYSQL_ROW row;
  int found;

  if (mysql_query_with_error_report(mysql, &res,
                                    "SHOW STATUS LIKE 'binlog_snapshot_%'"))
    return 0;

  found= 0;
  while ((row= mysql_fetch_row(res)))
  {
    if (0 == strcmp(row[0], "Binlog_snapshot_file"))
    {
      if (binlog_pos_file)
        strmake(binlog_pos_file, row[1], FN_REFLEN-1);
      found++;
    }
    else if (0 == strcmp(row[0], "Binlog_snapshot_position"))
    {
      if (binlog_pos_offset)
        strmake(binlog_pos_offset, row[1], LONGLONG_LEN);
      found++;
    }
  }
  mysql_free_result(res);

  return (found == 2);
}


/*
  Get the GTID position corresponding to a given old-style binlog position.
  This uses BINLOG_GTID_POS(). The advantage is that the GTID position can
  be obtained completely non-blocking in this way (without the need for
  FLUSH TABLES WITH READ LOCK), as the old-style position can be obtained
  with START TRANSACTION WITH CONSISTENT SNAPSHOT.

  Returns 0 if ok, non-zero if error.
*/
static int
get_binlog_gtid_pos(char *binlog_pos_file, char *binlog_pos_offset,
                    char *out_gtid_pos)
{
  DYNAMIC_STRING query;
  MYSQL_RES *res;
  MYSQL_ROW row;
  int err;
  char file_buf[FN_REFLEN*2+1], offset_buf[LONGLONG_LEN*2+1];
  size_t len_pos_file= strlen(binlog_pos_file);
  size_t len_pos_offset= strlen(binlog_pos_offset);

  if (len_pos_file >= FN_REFLEN || len_pos_offset > LONGLONG_LEN)
    return 0;
  mysql_real_escape_string(mysql, file_buf, binlog_pos_file, (ulong)len_pos_file);
  mysql_real_escape_string(mysql, offset_buf, binlog_pos_offset, (ulong)len_pos_offset);
  init_dynamic_string_checked(&query, "SELECT BINLOG_GTID_POS('", 256, 1024);
  dynstr_append_checked(&query, file_buf);
  dynstr_append_checked(&query, "', '");
  dynstr_append_checked(&query, offset_buf);
  dynstr_append_checked(&query, "')");

  err= mysql_query_with_error_report(mysql, &res, query.str);
  dynstr_free(&query);
  if (err)
    return err;

  err= 1;
  if ((row= mysql_fetch_row(res)))
  {
    strmake(out_gtid_pos, row[0], MAX_GTID_LENGTH-1);
    err= 0;
  }
  mysql_free_result(res);

  return err;
}


/*
  Get the GTID position on a master or slave.
  The parameter MASTER is non-zero to get the position on a master
  (@@gtid_binlog_pos) or zero for a slave (@@gtid_slave_pos).

  This uses the @@gtid_binlog_pos or @@gtid_slave_pos, so requires FLUSH TABLES
  WITH READ LOCK or similar to be consistent.

  Returns 0 if ok, non-zero for error.
*/
static int
get_gtid_pos(char *out_gtid_pos, int master)
{
  MYSQL_RES *res;
  MYSQL_ROW row;
  int found;

  if (mysql_query_with_error_report(mysql, &res,
                                    (master ?
                                     "SELECT @@GLOBAL.gtid_binlog_pos" :
                                     "SELECT @@GLOBAL.gtid_slave_pos")))
    return 1;

  found= 0;
  if ((row= mysql_fetch_row(res)))
  {
    strmake(out_gtid_pos, row[0], MAX_GTID_LENGTH-1);
    found++;
  }
  mysql_free_result(res);

  return (found != 1);
}

static int switch_db_collation(FILE *sql_file,
                               const char *db_name,
                               const char *current_db_cl_name,
                               const char *required_db_cl_name,
                               int *db_cl_altered)
{
  if (strcmp(current_db_cl_name, required_db_cl_name) != 0)
  {
    char quoted_db_buf[NAME_LEN * 2 + 3];
    char *quoted_db_name= quote_name(db_name, quoted_db_buf, FALSE);

    CHARSET_INFO *db_cl= get_charset_by_name(required_db_cl_name, MYF(MY_UTF8_IS_UTF8MB3));

    if (!db_cl)
      return 1;

    fprintf(sql_file,
            "ALTER DATABASE %s CHARACTER SET %s COLLATE %s;\n",
            (const char *) quoted_db_name,
            (const char *) db_cl->cs_name.str,
            (const char *) db_cl->coll_name.str);

    *db_cl_altered= 1;

    return 0;
  }

  *db_cl_altered= 0;

  return 0;
}


static int restore_db_collation(FILE *sql_file,
                                const char *db_name,
                                const char *db_cl_name)
{
  char quoted_db_buf[NAME_LEN * 2 + 3];
  char *quoted_db_name= quote_name(db_name, quoted_db_buf, FALSE);

  CHARSET_INFO *db_cl= get_charset_by_name(db_cl_name, MYF(MY_UTF8_IS_UTF8MB3));

  if (!db_cl)
    return 1;

  fprintf(sql_file,
          "ALTER DATABASE %s CHARACTER SET %s COLLATE %s;\n",
          (const char *) quoted_db_name,
          (const char *) db_cl->cs_name.str,
          (const char *) db_cl->coll_name.str);

  return 0;
}


static void switch_cs_variables(FILE *sql_file,
                                const char *character_set_client,
                                const char *character_set_results,
                                const char *collation_connection)
{
  fprintf(sql_file,
          "%sSET @saved_cs_client      = @@character_set_client%s;\n"
          "%sSET @saved_cs_results     = @@character_set_results%s;\n"
          "%sSET @saved_col_connection = @@collation_connection%s;\n"
          "%sSET character_set_client  = %s%s;\n"
          "%sSET character_set_results = %s%s;\n"
          "%sSET collation_connection  = %s%s;\n",
          comment_40101,
          comment_end,
          comment_40101,
          comment_end,
          comment_40101,
          comment_end,
          comment_40101,
          (const char *) character_set_client,
          comment_end,
          comment_40101,
          (const char *) character_set_results,
          comment_end,
          comment_40101,
          (const char *) collation_connection,
          comment_end);
}


static void restore_cs_variables(FILE *sql_file)
{
  fprintf(sql_file,
          "%sSET character_set_client  = @saved_cs_client%s;\n"
          "%sSET character_set_results = @saved_cs_results%s;\n"
          "%sSET collation_connection  = @saved_col_connection%s;\n",
          comment_40101,
          comment_end,
          comment_40101,
          comment_end,
          comment_40101,
          comment_end);
}


/*
  The dialect of the source. mysql is MySQL (5.x, 8.x, 9.x, 26.x...): the
  output of its SHOW GRANTS and SHOW CREATE USER goes through the translators,
  as MariaDB rejects some of it. To import, a caching_sha2_password account
  needs MariaDB 11.4.9 or 11.8.4, a partial revoke (DENY) 13.1.1. mysql_roles
  (MySQL 8+) and maria_roles (MariaDB 10.0.5+): the source has roles.
*/
struct Source_dialect
{
  bool mysql, mysql_roles, maria_roles;
};

static Source_dialect source_dialect;


static void switch_sql_mode(FILE *sql_file, const char *sql_mode)
{
  std::string mysql_mode;
  /* MySQL has fractional seconds since 5.6.4 */
  if (source_dialect.mysql && mysql_get_server_version(mysql) >= 50604)
  {
    mysql_mode= translate_mysql_sql_mode(sql_mode);
    sql_mode= mysql_mode.c_str();
  }
  fprintf(sql_file,
          "%sSET @saved_sql_mode       = @@sql_mode%s;\n"
          "%sSET sql_mode              = '%s'%s;\n",
          comment_40101,
          comment_end,
          comment_40101,
          sql_mode,
          comment_end);
}


static void restore_sql_mode(FILE *sql_file)
{
  fprintf(sql_file,
          "%sSET sql_mode              = @saved_sql_mode%s;\n",
          comment_40101,
          comment_end);
}


/* Switch ANSI_QUOTES of quote_name() and of the session sql_mode */
static int set_ansi_quotes(ulong mode)
{
  char buff[300];
  if (!((opt_compatible_mode ^ mode) & MASK_ANSI_QUOTES))
    return 0;
  opt_compatible_mode= mode;
  my_snprintf(buff, sizeof(buff), "SET SESSION sql_mode='%s'",
              mode & MASK_ANSI_QUOTES ? compatible_mode_normal_str : "");
  return mysql_query_with_error_report(mysql, 0, buff);
}


/*
  Run dump() with backticks, the DROP statements included. Triggers, events
  and routines run under their own sql_mode, which may lack ANSI_QUOTES, and
  SHOW CREATE TRIGGER and EVENT quote by the session sql_mode.
*/
template <class F> static int with_backticks(F dump)
{
  ulong mode= opt_compatible_mode;
  int err= set_ansi_quotes(mode & ~MASK_ANSI_QUOTES);
  if (!err)
    err= dump();
  return set_ansi_quotes(mode) | err;
}


static void switch_time_zone(FILE *sql_file, const char *time_zone)
{
  fprintf(sql_file,
          "%sSET @saved_time_zone      = @@time_zone%s;\n"
          "%sSET time_zone             = '%s'%s;\n",
          comment_40101,
          comment_end,
          comment_40101,
          (const char *) time_zone,
          comment_end);
}


static void restore_time_zone(FILE *sql_file)
{
  fprintf(sql_file,
          "%sSET time_zone             = @saved_time_zone%s;\n",
          comment_40101,
          comment_end);
}


/**
  Switch charset for results to some specified charset.  If the server does not
  support character_set_results variable, nothing can be done here.  As for
  whether something should be done here, future new callers of this function
  should be aware that the server lacking the facility of switching charsets is
  treated as success.

  @note  If the server lacks support, then nothing is changed and no error
         condition is returned.

  @returns  whether there was an error or not
*/
static int switch_character_set_results(MYSQL *mysql, const char *cs_name)
{
  char query_buffer[QUERY_LENGTH];
  size_t query_length;

  if (!strcmp(cs_name, MYSQL_AUTODETECT_CHARSET_NAME))
    cs_name= (char *)my_default_csname();

  query_length= my_snprintf(query_buffer,
                            sizeof (query_buffer),
                            "SET SESSION character_set_results = '%s'",
                            cs_name);

  return mysql_real_query(mysql, query_buffer, (ulong)query_length);
}



static char *format_fs_safe_filename(const char *from, char *to, size_t to_size)
{
  if (check_if_legal_tablename(from))
    strxnmov(to, to_size - 1, from , "@@@", NULL);
  else
  {
    uint errors, len;
    len= my_convert(to, (uint32)(to_size - 1), &my_charset_filename,
     from, (uint32) strlen(from), charset_info, &errors);
    to[len]= 0;
  }
  return to;
}

static void format_fs_safe_output_dir(const char *db, char *out_dir, size_t out_size)
{
  DBUG_ASSERT(opt_dir);
  char fs_safe_db[FN_REFLEN];
  format_fs_safe_filename(db, fs_safe_db, sizeof(fs_safe_db));
  my_snprintf(out_dir, out_size, "%s/%s", opt_dir, fs_safe_db);
}

static const char* build_path_for_table(char *to, const char *dir,
                                        const char *table, const char *ext)
{
  char filename[FN_REFLEN], tmp_path[FN_REFLEN];
  convert_dirname(tmp_path, dir, NULL);
  my_load_path(tmp_path, tmp_path, NULL);
  format_fs_safe_filename(table, filename, sizeof(filename));
  return fn_format(to, filename, tmp_path, ext, MYF(MY_UNPACK_FILENAME));
}


/*
  Open a new .sql file to dump the table or view into

  SYNOPSIS
    open_sql_file_for_table
    name      name of the table or view
    flags     flags (as per "man 2 open")

  RETURN VALUES
    0        Failed to open file
    > 0      Handle of the open file
*/
static FILE* open_sql_file_for_table(const char *db, const char* table, int flags)
{
  FILE* res;
  char filename[FN_REFLEN];
  char out_dir_buf[FN_REFLEN];

  char *out_dir= path;
  if (opt_dir)
  {
    out_dir= out_dir_buf;
    format_fs_safe_output_dir(db, out_dir_buf, sizeof(out_dir_buf));
  }

  res= my_fopen(build_path_for_table(filename, out_dir, table, ".sql"),
                flags, MYF(MY_WME));
  return res;
}


static void free_resources()
{
  if (md_result_file)
  {
    if (md_result_file != stdout)
      my_fclose(md_result_file, MYF(0));
    else
      fflush(md_result_file);
  }
  if (first_error && mysql)
  {
    connection_pool.for_each_connection(
        [](MYSQL *c) { mysql_kill(mysql,c->thread_id);});
  }
  connection_pool.close();

  if (get_table_name_result)
    mysql_free_result(get_table_name_result);
  if (routine_res)
    mysql_free_result(routine_res);
  if (routine_list_res)
    mysql_free_result(routine_list_res);
  if (slave_status_res)
    mysql_free_result(slave_status_res);
  if (mysql)
  {
    mysql_close(mysql);
    mysql= 0;
  }
  my_free(order_by);
  my_free(opt_password);
  my_free(current_host);
  free_root(&glob_root, MYF(0));
  if (my_hash_inited(&ignore_database))
    my_hash_free(&ignore_database);
  if (my_hash_inited(&ignore_table))
    my_hash_free(&ignore_table);
  if (my_hash_inited(&ignore_data))
    my_hash_free(&ignore_data);
  dynstr_free(&extended_row);
  dynstr_free(&dynamic_where);
  dynstr_free(&insert_pat);
  dynstr_free(&select_field_names);
  dynstr_free(&field_flags);
  dynstr_free(&select_field_names_for_header);
  dynstr_free(&insert_field_names);
  if (defaults_argv)
    free_defaults(defaults_argv);
  mysql_library_end();
  my_end(my_end_arg);
}


static void maybe_exit(int error)
{
  if (!first_error)
    first_error= error;
  if (ignore_errors)
    return;
  ignore_errors= 1; /* don't want to recurse, if something fails below */
  if (opt_slave_data && mysql)
    do_start_slave_sql(mysql);
  free_resources();
  exit(error);
}


/*
  db_connect -- connects to the host and selects DB.
*/

static MYSQL* connect_to_db(char *host, char *user,char *passwd)
{
  char buff[20+FN_REFLEN];
  my_bool reconnect;
  DBUG_ENTER("connect_to_db");

  verbose_msg("-- Connecting to %s...\n", host ? host : "localhost");
  MYSQL* con = mysql_init(NULL);
  if (opt_compress)
    mysql_options(con,MYSQL_OPT_COMPRESS,NullS);
  SET_SSL_OPTS_WITH_CHECK(con);
  if (opt_protocol)
    mysql_options(con,MYSQL_OPT_PROTOCOL,(char*)&opt_protocol);
  mysql_options(con, MYSQL_SET_CHARSET_NAME, default_charset);

  if (opt_plugin_dir && *opt_plugin_dir)
    mysql_options(con, MYSQL_PLUGIN_DIR, opt_plugin_dir);

  if (opt_default_auth && *opt_default_auth)
    mysql_options(con, MYSQL_DEFAULT_AUTH, opt_default_auth);

  mysql_options(con, MYSQL_OPT_CONNECT_ATTR_RESET, 0);
  mysql_options4(con, MYSQL_OPT_CONNECT_ATTR_ADD,
                 "program_name", "mysqldump");
  if (!mysql_real_connect(con,host,user,passwd,
                          NULL,opt_mysql_port,opt_mysql_unix_port, 0))
  {
    DB_error(con, "when trying to connect");
    goto err;
  }

  /*
    As we're going to set SQL_MODE, it would be lost on reconnect, so we
    cannot reconnect.
  */
  reconnect= 0;
  mysql_options(con, MYSQL_OPT_RECONNECT, &reconnect);
  my_snprintf(buff, sizeof(buff), "SET @@SQL_MODE='%s'",
              compatible_mode_normal_str);
  if (mysql_query_with_error_report(con, 0, buff))
    goto err;
  /*
    set time_zone to UTC to allow dumping date types between servers with
    different time zone settings
  */
  if (opt_tz_utc)
  {
    if (mysql_query_with_error_report(con, 0,
                                    "SET TIME_ZONE='+00:00'"))
      goto err;
  }

  /* Set MAX_STATEMENT_TIME to 0 unless set in client */
  my_snprintf(buff, sizeof(buff), "/*M!100100 SET @@MAX_STATEMENT_TIME=%f */",
              opt_max_statement_time);
  if (mysql_query_with_error_report(con, 0, buff))
    goto err;

  /* Set server side timeout between client commands to server compiled-in default */
  if(mysql_query_with_error_report(con,0, "/*M!100100 SET WAIT_TIMEOUT=DEFAULT */"))
    goto err;

  DBUG_RETURN(con);

err:
  if (con)
    mysql_close(con);
  DBUG_RETURN(NULL);
} /* connect_to_db */


/*
  The version number cannot tell (MySQL 26.x reports 260700), nor can the
  version string (--version=8.0.40 drops "MariaDB" from it), so ask in SQL:
  only MariaDB runs the M! comments, and only 10.0.5+ (with roles) the second
  one. The value is 1 for MySQL, 2 for MariaDB without roles and 3 with
  them.

  Call once, when no result set is pending.
*/
static void set_source_dialect()
{
  MYSQL_RES *res;
  MYSQL_ROW row;

  if (mysql_query_with_error_report(mysql, &res,
                                    "SELECT 1 /*M! +1 */ /*M!100005 +1 */"))
    die(EX_MYSQLERR, "Couldn't get the source server dialect");
  row= mysql_fetch_row(res);
  if (!row || !row[0])
    die(EX_MYSQLERR, "Couldn't parse the source server dialect");
  uint kind= atoi(row[0]);
  mysql_free_result(res);

  source_dialect.mysql= kind == 1;
  source_dialect.maria_roles= kind == 3;
  source_dialect.mysql_roles= source_dialect.mysql &&
                              mysql_get_server_version(mysql) >= 80000;

  /*
    MySQL 8.0.17+ may print a hash as 0x..., which MariaDB cannot parse. An
    older server has no such variable, and no hex.
  */
  if (source_dialect.mysql)
    (void) mysql_query(mysql, "SET SESSION print_identified_with_as_hex=0");
}


/* True if a MySQL source reads the coordinates of srid latitude first */
static bool mysql_srid_lat_first(ulong srid)
{
  static std::unordered_map<ulong, bool> cache;
  char query[128];
  MYSQL_RES *res;
  MYSQL_ROW row;
  bool lat= false;

  auto cached= cache.find(srid);
  if (cached != cache.end())
    return cached->second;
  my_snprintf(query, sizeof(query), "SELECT DEFINITION FROM "
              "INFORMATION_SCHEMA.ST_SPATIAL_REFERENCE_SYSTEMS "
              "WHERE SRS_ID=%lu", srid);
  if (mysql_query(mysql, query) || !(res= mysql_store_result(mysql)))
    return false;
  if ((row= mysql_fetch_row(res)) && row[0])
    lat= mysql_srs_lat_first(row[0]);
  mysql_free_result(res);
  return cache[srid]= lat;
}


/* A MariaDB source of this version or later */
static bool mariadb_at_least(ulong version)
{
  return !source_dialect.mysql && mysql_get_server_version(mysql) >= version;
}


/*
** dbDisconnect -- disconnects from the host.
*/
static void dbDisconnect(char *host)
{
  verbose_msg("-- Disconnecting from %s...\n", host ? host : "localhost");
  mysql_close(mysql);
  mysql= 0;
} /* dbDisconnect */


static void unescape(FILE *file,char *pos, size_t length)
{
  char *tmp;
  DBUG_ENTER("unescape");
  if (!(tmp=(char*) my_malloc(PSI_NOT_INSTRUMENTED, length*2+1, MYF(MY_WME))))
    die(EX_MYSQLERR, "Couldn't allocate memory");

  mysql_real_escape_string(mysql, tmp, pos, (ulong)length);
  fputc('\'', file);
  fputs(tmp, file);
  fputc('\'', file);
  check_io(file);
  my_free(tmp);
  DBUG_VOID_RETURN;
} /* unescape */


static my_bool test_if_special_chars(const char *str)
{
  for ( ; *str ; str++)
    if (!my_isvar(charset_info,*str) && *str != '$')
      return 1;
  return 0;
} /* test_if_special_chars */


/*
  quote_name_sz(name, buff, force, buff_size)

  Quotes a string, if it requires quoting. To force quoting regardless
  of the characters within the string, the force flag can be set to true.

  Args

  name                 Unquoted string containing that which will be quoted
  buff                 The buffer that contains the quoted value, also returned
  force                Flag to make it ignore 'test_if_special_chars'
  buff_size            Size of buff

  Returns
     A pointer to the quoted string, or the original string if nothing has
     changed.

*/
static char *quote_name_sz(const char *name, char *buff, my_bool force,
                            size_t buff_size)
{
  char *to= buff;
  char qtype= (opt_compatible_mode & MASK_ANSI_QUOTES) ? '\"' : '`';
  const char *end= buff + buff_size - 4;

  if (!force && !opt_quoted && !test_if_special_chars(name))
    return (char*) name;
  *to++= qtype;
  while (*name && to < end)
  {
    if (*name == qtype)
      *to++= qtype;
    *to++= *name++;
  }
  to[0]= qtype;
  to[1]= 0;
  return buff;
} /* quote_name */


/*
  Quote a table name so it can be used in "SHOW TABLES LIKE <tabname>"

  SYNOPSIS
    quote_for_like_sz()
    name     name of the table
    buff     quoted name of the table
    buff_size size of buff

  DESCRIPTION
    Quote \, _, ' and % characters

    Note: Because MySQL uses the C escape syntax in strings
    (for example, '\n' to represent newline), you must double
    any '\' that you use in your LIKE  strings. For example, to
    search for '\n', specify it as '\\n'. To search for '\', specify
    it as '\\\\' (the backslashes are stripped once by the parser
    and another time when the pattern match is done, leaving a
    single backslash to be matched).

    Example: "t\1" => "t\\\\1"

*/
static char *quote_for_like_sz(const char *name, char *buff, size_t buff_size)
{
  char *to= buff;
  const char *end= buff + buff_size - 6;
  *to++= '\'';
  while (*name && to < end)
  {
    if (*name == '\\')
    {
      *to++='\\';
      *to++='\\';
      *to++='\\';
    }
    else if (*name == '\'' || *name == '_'  || *name == '%')
      *to++= '\\';
    *to++= *name++;
  }
  to[0]= '\'';
  to[1]= 0;
  return buff;
}

static char *quote_for_equal_sz(const char *name, char *buff, size_t buff_size)
{
  char *to= buff;
  const char *end= buff + buff_size - 4;
  *to++= '\'';
  while (*name && to < end)
  {
    if (*name == '\\')
      *to++='\\';
    else if (*name == '\'')
      *to++= '\'';
    *to++= *name++;
  }
  to[0]= '\'';
  to[1]= 0;
  return buff;

}


/**
  Quote and print a string.

  @param xml_file          - Output file.
  @param str               - String to print.
  @param len               - Its length.
  @param is_attribute_name - A check for attribute name or value.

  @description
    Quote '<' '>' '&' '\"' chars and print a string to the xml_file.
*/

static void print_quoted_xml(FILE *xml_file, const char *str, size_t len,
                             my_bool is_attribute_name)
{
  const char *end;

  for (end= str + len; str != end; str++)
  {
    switch (*str) {
    case '<':
      fputs("&lt;", xml_file);
      break;
    case '>':
      fputs("&gt;", xml_file);
      break;
    case '&':
      fputs("&amp;", xml_file);
      break;
    case '\"':
      fputs("&quot;", xml_file);
      break;
    case ' ':
      /* Attribute names cannot contain spaces. */
      if (is_attribute_name)
      {
        fputs("_", xml_file);
        break;
      }
      /* fall through */
    default:
      fputc(*str, xml_file);
      break;
    }
  }
  check_io(xml_file);
}


/*
  Print xml tag. Optionally add attribute(s).

  SYNOPSIS
    print_xml_tag(xml_file, sbeg, send, tag_name, first_attribute_name, 
                    ..., attribute_name_n, attribute_value_n, NullS)
    xml_file              - output file
    sbeg                  - line beginning
    line_end              - line ending
    tag_name              - XML tag name.
    first_attribute_name  - tag and first attribute
    first_attribute_value - (Implied) value of first attribute
    attribute_name_n      - attribute n
    attribute_value_n     - value of attribute n

  DESCRIPTION
    Print XML tag with any number of attribute="value" pairs to the xml_file.

    Format is:
      sbeg<tag_name first_attribute_name="first_attribute_value" ... 
      attribute_name_n="attribute_value_n">send
  NOTE
    Additional arguments must be present in attribute/value pairs.
    The last argument should be the null character pointer.
    All attribute_value arguments MUST be NULL terminated strings.
    All attribute_value arguments will be quoted before output.
*/

static void print_xml_tag(FILE * xml_file, const char* sbeg,
                          const char* line_end, 
                          const char* tag_name, 
                          const char* first_attribute_name, ...)
{
  va_list arg_list;
  const char *attribute_name, *attribute_value;

  fputs(sbeg, xml_file);
  fputc('<', xml_file);
  fputs(tag_name, xml_file);  

  va_start(arg_list, first_attribute_name);
  attribute_name= first_attribute_name;
  while (attribute_name != NullS)
  {
    attribute_value= va_arg(arg_list, char *);
    DBUG_ASSERT(attribute_value != NullS);

    fputc(' ', xml_file);
    fputs(attribute_name, xml_file);    
    fputc('\"', xml_file);
    
    print_quoted_xml(xml_file, attribute_value, strlen(attribute_value), 0);
    fputc('\"', xml_file);

    attribute_name= va_arg(arg_list, char *);
  }
  va_end(arg_list);

  fputc('>', xml_file);
  fputs(line_end, xml_file);
  check_io(xml_file);
}


/*
  Print xml tag with for a field that is null

  SYNOPSIS
    print_xml_null_tag()
    xml_file    - output file
    sbeg        - line beginning
    stag_atr    - tag and attribute
    sval        - value of attribute
    line_end        - line ending

  DESCRIPTION
    Print tag with one attribute to the xml_file. Format is:
      <stag_atr="sval" xsi:nil="true"/>
  NOTE
    sval MUST be a NULL terminated string.
    sval string will be quoted before output.
*/

static void print_xml_null_tag(FILE * xml_file, const char* sbeg,
                               const char* stag_atr, const char* sval,
                               const char* line_end)
{
  fputs(sbeg, xml_file);
  fputs("<", xml_file);
  fputs(stag_atr, xml_file);
  fputs("\"", xml_file);
  print_quoted_xml(xml_file, sval, strlen(sval), 0);
  fputs("\" xsi:nil=\"true\" />", xml_file);
  fputs(line_end, xml_file);
  check_io(xml_file);
}


/**
  Print xml CDATA section.

  @param xml_file    - output file
  @param str         - string to print
  @param len         - length of the string

  @note
    This function also takes care of the presence of '[[>'
    string in the str. If found, the CDATA section is broken
    into two CDATA sections, <![CDATA[]]]]> and <![CDATA[>]].
*/

static void print_xml_cdata(FILE *xml_file, const char *str, ulong len)
{
  const char *end;

  fputs("<![CDATA[\n", xml_file);
  for (end= str + len; str != end; str++)
  {
    switch(*str) {
    case ']':
      if ((*(str + 1) == ']') && (*(str + 2) =='>'))
      {
        fputs("]]]]><![CDATA[>", xml_file);
        str += 2;
        continue;
      }
      /* fall through */
    default:
      fputc(*str, xml_file);
      break;
    }
  }
  fputs("\n]]>\n", xml_file);
  check_io(xml_file);
}


/*
  Print xml tag with many attributes.

  SYNOPSIS
    print_xml_row()
    xml_file    - output file
    row_name    - xml tag name
    tableRes    - query result
    row         - result row
    str_create  - create statement header string

  DESCRIPTION
    Print tag with many attribute to the xml_file. Format is:
      \t\t<row_name Atr1="Val1" Atr2="Val2"... />
  NOTE
    All attributes and values will be quoted before output.
*/

static void print_xml_row(FILE *xml_file, const char *row_name,
                          MYSQL_RES *tableRes, MYSQL_ROW *row,
                          const char *str_create)
{
  uint i;
  my_bool body_found __attribute__((unused)) = 0;
  char *create_stmt_ptr= NULL;
  ulong create_stmt_len= 0;
  MYSQL_FIELD *field;
  ulong *lengths= mysql_fetch_lengths(tableRes);

  fprintf(xml_file, "\t\t<%s", row_name);
  check_io(xml_file);
  mysql_field_seek(tableRes, 0);
  for (i= 0; (field= mysql_fetch_field(tableRes)); i++)
  {
    if ((*row)[i])
    {
      /* For 'create' statements, dump using CDATA. */
      if ((str_create) && (strcmp(str_create, field->name) == 0))
      {
        create_stmt_ptr= (*row)[i];
        create_stmt_len= lengths[i];
#ifdef DBUG_ASSERT_EXISTS
        body_found= 1;
#endif
      }
      else
      {
        fputc(' ', xml_file);
        print_quoted_xml(xml_file, field->name, field->name_length, 1);
        fputs("=\"", xml_file);
        if (opt_copy_s3_tables &&
            !strcmp(field->name, "Engine") &&
            !strcmp((*row)[i], "S3"))
          print_quoted_xml(xml_file, "Aria", sizeof("Aria") - 1, 0);
        else
          print_quoted_xml(xml_file, (*row)[i], lengths[i], 0);
        fputc('"', xml_file);
        check_io(xml_file);
      }
    }
  }

  if (create_stmt_len)
  {
    DBUG_ASSERT(body_found);
    fputs(">\n", xml_file);
    print_xml_cdata(xml_file, create_stmt_ptr, create_stmt_len);
    fprintf(xml_file, "\t\t</%s>\n", row_name);
  }
  else
    fputs(" />\n", xml_file);

  check_io(xml_file);
}


/**
  Print xml comments.

  @param xml_file       - output file
  @param len            - length of comment message
  @param comment_string - comment message

  @description
    Print the comment message in the format:
      "<!-- \n comment string  \n -->\n"

  @note
    Any occurrence of continuous hyphens will be
    squeezed to a single hyphen.
*/

static void print_xml_comment(FILE *xml_file, size_t len,
                              const char *comment_string)
{
  const char* end;

  fputs("<!-- ", xml_file);

  for (end= comment_string + len; comment_string != end; comment_string++)
  {
    /*
      The string "--" (double-hyphen) MUST NOT occur within xml comments.
    */
    switch (*comment_string) {
    case '-':
      if (*(comment_string + 1) == '-')         /* Only one hyphen allowed. */
        break;
      /* fall through */
    default:
      fputc(*comment_string, xml_file);
      break;
    }
  }
  fputs(" -->\n", xml_file);
  check_io(xml_file);
}



/* A common printing function for xml and non-xml modes. */

static void print_comment(FILE *sql_file, my_bool is_error, const char *format,
                          ...)
{
  static char comment_buff[COMMENT_LENGTH];
  va_list args;

  /* If its an error message, print it ignoring opt_comments. */
  if (!is_error && !opt_comments)
    return;

  va_start(args, format);
  my_vsnprintf(comment_buff, COMMENT_LENGTH, format, args);
  va_end(args);

  if (!opt_xml)
  {
    fputs(comment_buff, sql_file);
    check_io(sql_file);
    return;
  }

  print_xml_comment(sql_file, strlen(comment_buff), comment_buff);
}

/*
  dump_events_for_db
  -- retrieves list of events for a given db, and prints out
  the CREATE EVENT statement into the output (the dump).

  RETURN
    0  Success
    1  Error
*/
static uint dump_events_for_db(char *db)
{
  char       query_buff[QUERY_LENGTH];
  char       db_name_buff[NAME_LEN*2+3], name_buff[NAME_LEN*2+3];
  char       *event_name;
  FILE       *sql_file= md_result_file;
  MYSQL_RES  *event_res= NULL, *event_list_res= NULL;
  MYSQL_ROW  row, event_list_row;

  char       db_cl_name[MY_CS_COLLATION_NAME_SIZE];
  int        db_cl_altered= FALSE;

  DBUG_ENTER("dump_events_for_db");
  DBUG_ASSERT(!(opt_compatible_mode & MASK_ANSI_QUOTES)); /* with_backticks() */
  DBUG_PRINT("enter", ("db: '%s'", db));

  mysql_real_escape_string(mysql, db_name_buff, db, (ulong)strlen(db));

  /* nice comments */
  print_comment(sql_file, 0,
                "\n--\n-- Dumping events for database '%s'\n--\n",
                fix_for_comment(db));

  /*
    not using "mysql_query_with_error_report" because we may have not
    enough privileges to lock mysql.events.
  */
  if (lock_tables)
    mysql_query(mysql, "LOCK TABLES mysql.event READ");

  if (mysql_query_with_error_report(mysql, &event_list_res, "show events"))
    DBUG_RETURN(0);

  if (mysql_num_rows(event_list_res) > 0)
  {
    if (opt_xml)
      fputs("\t<events>\n", sql_file);
    else
    {
      fprintf(sql_file,
              "%sSET @save_time_zone= @@TIME_ZONE%s;\n",
              comment_40101,
              comment_end);

      /* Get database collation. */

      if (fetch_db_collation(db_name_buff, db_cl_name, sizeof (db_cl_name)))
        goto err;
    }

    if (switch_character_set_results(mysql, "binary"))
      goto err;

    while ((event_list_row= mysql_fetch_row(event_list_res)) != NULL)
    {
      event_name= quote_name(event_list_row[1], name_buff, 0);
      DBUG_PRINT("info", ("retrieving CREATE EVENT for %s", name_buff));
      my_snprintf(query_buff, sizeof(query_buff), "SHOW CREATE EVENT %s", 
          event_name);

      if (mysql_query_with_error_report(mysql, &event_res, query_buff))
        goto err;

      while ((row= mysql_fetch_row(event_res)) != NULL)
      {
        if (opt_xml)
        {
          print_xml_row(sql_file, "event", event_res, &row,
                        "Create Event");
          continue;
        }

        /*
          if the user has EXECUTE privilege he can see event names, but not the
          event body!
        */
        if (strlen(row[3]) != 0)
        {
          if (opt_drop)
            fprintf(sql_file, "DROP EVENT IF EXISTS %s;\n",
                event_name);

          if (mysql_num_fields(event_res) >= 7)
          {
            if (switch_db_collation(sql_file, db_name_buff,
                                    db_cl_name, row[6], &db_cl_altered))
              goto err;

            switch_cs_variables(sql_file,
                                row[4],   /* character_set_client */
                                row[4],   /* character_set_results */
                                row[5]);  /* collation_connection */
          }
          else
          {
            /*
              mysqldump is being run against the server, that does not
              provide character set information in SHOW CREATE
              statements.

              NOTE: the dump may be incorrect, since character set
              information is required in order to restore event properly.
            */

            fprintf(sql_file,
                    "--\n"
                    "-- WARNING: old server version. "
                      "The following dump may be incomplete.\n"
                    "--\n");
          }

          switch_sql_mode(sql_file, row[1]);

          switch_time_zone(sql_file, row[2]);

          fprintf(sql_file, "DELIMITER ;;\n"
                  "%s\n;;\n"
                  "DELIMITER ;\n",
                  (const char *) row[3]);

          restore_time_zone(sql_file);
          restore_sql_mode(sql_file);

          if (mysql_num_fields(event_res) >= 7)
          {
            restore_cs_variables(sql_file);

            if (db_cl_altered)
            {
              if (restore_db_collation(sql_file, db_name_buff, db_cl_name))
                goto err;
            }
          }
        }
      } /* end of event printing */
      mysql_free_result(event_res);
      event_res= NULL;

    } /* end of list of events */
    if (opt_xml)
    {
      fputs("\t</events>\n", sql_file);
      check_io(sql_file);
    }
    else
    {
      fprintf(sql_file,
              "%sSET TIME_ZONE= @save_time_zone%s;\n",
              comment_40101,
              comment_end);
    }

    if (switch_character_set_results(mysql, default_charset))
      goto err;
  }
  mysql_free_result(event_list_res);

  if (lock_tables)
    (void) mysql_query_with_error_report(mysql, 0, "UNLOCK TABLES");
  DBUG_RETURN(0);

err:
  mysql_free_result(event_res);
  mysql_free_result(event_list_res);
  (void) switch_character_set_results(mysql, default_charset);
  if (lock_tables)
    (void) mysql_query_with_error_report(mysql, 0, "UNLOCK TABLES");
  DBUG_RETURN(1);
}


/*
  Print hex value for blob data.

  SYNOPSIS
    print_blob_as_hex()
    output_file         - output file
    str                 - string to print
    len                 - its length

  DESCRIPTION
    Print hex value for blob data.
*/

static void print_blob_as_hex(FILE *output_file, const char *str, ulong len)
{
    /* sakaik got the idea to to provide blob's in hex notation. */
    const char *ptr= str, *end= ptr + len;
    for (; ptr < end ; ptr++)
      fprintf(output_file, "%02X", *((uchar *)ptr));
    check_io(output_file);
}

/*
  dump_routines_for_db
  -- retrieves list of routines for a given db, and prints out
  the CREATE PROCEDURE definition into the output (the dump).

  This function has logic to print the appropriate syntax depending on whether
  this is a procedure or functions

  RETURN
    0  Success
    1  Error
*/

static uint dump_routines_for_db(char *db)
{
  char       query_buff[QUERY_LENGTH];
  struct routine_dump_param_st
  {
    const char *routine_type;
    const char *create_caption_xml;
    uint version;
  };
  /*
    Package specifications can have public data type definitions.
    So dump specifications first, before any other stored objects.
    Note, before 10.3 packages are not supported.
  */
  const routine_dump_param_st routine_dump_param_array[]=
  {
    {"PACKAGE",      "Create Package",      100300},
    {"FUNCTION",     "Create Function",     0},
    {"PROCEDURE",    "Create Procedure",    0},
    {"PACKAGE BODY", "Create Package Body", 100300}
  };
  char       db_name_buff[NAME_LEN*2+3], name_buff[NAME_LEN*2+3];
  char       *routine_name;
  uint       i;
  FILE       *sql_file= md_result_file;
  MYSQL_ROW  row, routine_list_row;

  char       db_cl_name[MY_CS_COLLATION_NAME_SIZE];
  int        db_cl_altered= FALSE;
  DBUG_ENTER("dump_routines_for_db");
  DBUG_ASSERT(!(opt_compatible_mode & MASK_ANSI_QUOTES)); /* with_backticks() */
  DBUG_PRINT("enter", ("db: '%s'", db));

  mysql_real_escape_string(mysql, db_name_buff, db, (ulong)strlen(db));

  /* nice comments */
  print_comment(sql_file, 0,
                "\n--\n-- Dumping routines for database '%s'\n--\n",
                fix_for_comment(db));

  /*
    not using "mysql_query_with_error_report" because we may have not
    enough privileges to lock mysql.proc.
  */
  if (lock_tables)
    mysql_query(mysql, "LOCK TABLES mysql.proc READ");

  /* Get database collation. */

  if (fetch_db_collation(db, db_cl_name, sizeof (db_cl_name)))
    DBUG_RETURN(1);

  if (switch_character_set_results(mysql, "binary"))
    DBUG_RETURN(1);

  if (opt_xml)
    fputs("\t<routines>\n", sql_file);

  /* 0, retrieve and dump functions, 1, procedures, etc. */
  for (i= 0; i < array_elements(routine_dump_param_array); i++)
  {
    const routine_dump_param_st *param= &routine_dump_param_array[i];
    if (param->version && !mariadb_at_least(param->version))
      continue;
    my_snprintf(query_buff, sizeof(query_buff),
                "SHOW %s STATUS WHERE Db = '%s'",
                param->routine_type, db_name_buff);

    if (mysql_query_with_error_report(mysql, &routine_list_res, query_buff))
      DBUG_RETURN(1);

    if (mysql_num_rows(routine_list_res))
    {

      while ((routine_list_row= mysql_fetch_row(routine_list_res)))
      {
        routine_name= quote_name(routine_list_row[1], name_buff, 0);
        DBUG_PRINT("info", ("retrieving CREATE %s for %s", param->routine_type,
                            name_buff));
        my_snprintf(query_buff, sizeof(query_buff), "SHOW CREATE %s %s",
                    param->routine_type, routine_name);

        if (mysql_query_with_error_report(mysql, &routine_res, query_buff))
          continue;

        while ((row= mysql_fetch_row(routine_res)))
        {
          /*
            if the user has EXECUTE privilege he see routine names, but NOT the
            routine body of other routines that are not the creator of!
          */
          DBUG_PRINT("info",("length of body for %s row[2] '%s' is %zu",
                             routine_name, row[2] ? row[2] : "(null)",
                             row[2] ? strlen(row[2]) : 0));
          if (row[2] == NULL)
          {
            print_comment(sql_file, 1, "\n-- insufficient privileges to %s\n",
                          query_buff);
            print_comment(sql_file, 1,
                          "-- does %s have permissions on mysql.proc?\n\n",
                          fix_for_comment(current_user));
            maybe_die(EX_MYSQLERR,"%s has insufficient privileges to %s!",
                      current_user, query_buff);
          }
          else if (strlen(row[2]))
          {
            if (opt_xml)
            {
              print_xml_row(sql_file, "routine", routine_res, &row,
                            param->create_caption_xml);
              continue;
            }

            switch_sql_mode(sql_file, row[1]);

            if (opt_drop)
              fprintf(sql_file, "DROP %s IF EXISTS %s;\n",
                      param->routine_type, routine_name);

            if (mysql_num_fields(routine_res) >= 6)
            {
              if (switch_db_collation(sql_file, db,
                                      db_cl_name, row[5], &db_cl_altered))
              {
                mysql_free_result(routine_res);
                mysql_free_result(routine_list_res);
                routine_res= routine_list_res= 0;
                DBUG_RETURN(1);
              }

              switch_cs_variables(sql_file,
                                  row[3],   /* character_set_client */
                                  row[3],   /* character_set_results */
                                  row[4]);  /* collation_connection */
            }
            else
            {
              /*
                mysqldump is being run against the server, that does not
                provide character set information in SHOW CREATE
                statements.

                NOTE: the dump may be incorrect, since character set
                information is required in order to restore stored
                procedure/function properly.
              */

              fprintf(sql_file,
                      "--\n"
                      "-- WARNING: old server version. "
                        "The following dump may be incomplete.\n"
                      "--\n");
            }

            fprintf(sql_file,
                    "DELIMITER ;;\n"
                    "%s\n"
                    ";;\n"
                    "DELIMITER ;\n",
                    (const char *) row[2]);

            restore_sql_mode(sql_file);

            if (mysql_num_fields(routine_res) >= 6)
            {
              restore_cs_variables(sql_file);

              if (db_cl_altered)
              {
                if (restore_db_collation(sql_file, db, db_cl_name))
                {
                  mysql_free_result(routine_res);
                  mysql_free_result(routine_list_res);
                  routine_res= routine_list_res= 0;
                  DBUG_RETURN(1);
                }
              }
            }

          }
        } /* end of routine printing */
        mysql_free_result(routine_res);
        routine_res= 0;

      } /* end of list of routines */
    }
    mysql_free_result(routine_list_res);
    routine_list_res= 0;
  } /* end of for i (0 .. 1)  */

  if (opt_xml)
  {
    fputs("\t</routines>\n", sql_file);
    check_io(sql_file);
  }

  if (switch_character_set_results(mysql, default_charset))
    DBUG_RETURN(1);

  if (lock_tables)
    (void) mysql_query_with_error_report(mysql, 0, "UNLOCK TABLES");
  DBUG_RETURN(0);
}


/* general_log or slow_log tables under mysql database */
static inline my_bool general_log_or_slow_log_tables(const char *db,
                                                     const char *table)
{
  return (!cmp_database(db, "mysql")) &&
          (!cmp_table(table, "general_log") ||
           !cmp_table(table, "slow_log") ||
           !cmp_table(table, "transaction_registry"));
}
/*
  get_sequence_structure-- retrieves sequence structure, prints out corresponding
  CREATE statement
  ARGS
    seq         - sequence name
    db          - db name
*/

static void get_sequence_structure(const char *seq, const char *db)
{

  char	     table_buff[NAME_LEN*2+3];
  char       *result_seq;
  FILE       *sql_file= md_result_file;
  MYSQL_RES  *result;
  MYSQL_ROW  row;

  DBUG_ENTER("get_sequence_structure");
  DBUG_PRINT("enter", ("db: %s  sequence: %s", db, seq));

  verbose_msg("-- Retrieving sequence structure for  %s...\n", seq);

  result_seq= quote_name(seq, table_buff, 1);
  // Sequences as tables share same flags
  if (!opt_no_create_info)
  {
    char buff[20+FN_REFLEN];
    my_snprintf(buff, sizeof(buff), "SHOW CREATE SEQUENCE %s", result_seq);
    if (mysql_query_with_error_report(mysql, &result, buff))
    {
      DBUG_VOID_RETURN;
    }

    print_comment(sql_file, 0,
              "\n--\n-- Sequence structure for %s\n--\n\n",
              fix_for_comment(result_seq));
    if (opt_drop)
    {
      fprintf(sql_file, "DROP SEQUENCE IF EXISTS %s;\n", result_seq);
      check_io(sql_file);
    }

    row= mysql_fetch_row(result);
    fprintf(sql_file, "%s;\n", row[1]);
    mysql_free_result(result);

    // Restore next not cached value from sequence
    my_snprintf(buff, sizeof(buff), "SELECT next_not_cached_value FROM %s", result_seq);
    if (mysql_query_with_error_report(mysql, &result, buff))
    {
      DBUG_VOID_RETURN;
    }
    row= mysql_fetch_row(result);
    if (row[0])
    {
      fprintf(sql_file, "DO SETVAL(%s, %s, 0);\n", result_seq, row[0]);
    }
    // Sequences will not use inserts, so no need for REPLACE and LOCKS
    mysql_free_result(result);
  }
  DBUG_VOID_RETURN;
}
/*
  get_table_structure -- retrieves database structure, prints out corresponding
  CREATE statement and fills out insert_pat if the table is the type we will
  be dumping.

  ARGS
    table       - table name
    db          - db name
    table_type  - table type, e.g. "MyISAM" or "InnoDB", but also "VIEW"
    ignore_flag - what we must particularly ignore - see IGNORE_ defines above

  RETURN
    number of fields to dump, -1 if error
*/

static int get_table_structure(const char *table, const char *db, char *table_type,
                                char *ignore_flag, my_bool *versioned)
{
  my_bool    init=0, delayed, write_data, complete_insert;
  my_bool    is_generated=0;
  my_ulonglong num_fields;
  char       *result_table, *opt_quoted_table;
  const char *insert_option;
  char	     name_buff[NAME_LEN*2+3],table_buff[NAME_LEN*2+3];
  char       table_buff2[NAME_LEN*2+3], query_buff[QUERY_LENGTH];
  char       temp_buff[NAME_LEN*2 + 3], temp_buff2[NAME_LEN*2 + 3];
  char       *last_name;
  FILE       *sql_file= md_result_file;
  size_t     len;
  my_bool    is_log_table, dummy_versioned;
  MYSQL_RES  *result;
  MYSQL_ROW  row;
  const char *s3_engine_ptr;
  DYNAMIC_STRING create_table_str;
  static const char s3_engine_token[]= " ENGINE=S3 ";
  static const char aria_engine_token[]= " ENGINE=Aria ";
  DBUG_ENTER("get_table_structure");
  DBUG_PRINT("enter", ("db: %s  table: %s", db, table));

  *ignore_flag= check_if_ignore_table(table, table_type);

  if (!opt_copy_s3_tables && *ignore_flag == IGNORE_S3_TABLE)
    DBUG_RETURN(-1);

  delayed= opt_delayed;
  if (delayed && (*ignore_flag & IGNORE_INSERT_DELAYED))
  {
    delayed= 0;
    verbose_msg("-- Warning: Unable to use delayed inserts for table '%s' "
                "because it's of type %s\n", table, table_type);
  }

  complete_insert= 0;
  if ((write_data= !(*ignore_flag & IGNORE_DATA)))
  {
    complete_insert= opt_complete_insert;
    if (!insert_pat_inited)
    {
      insert_pat_inited= 1;
      init_dynamic_string_checked(&insert_pat, "", 1024, 1024);
    }
    else
      dynstr_set_checked(&insert_pat, "");
  }
  if (!select_field_names_inited)
  {
    select_field_names_inited= 1;
    init_dynamic_string_checked(&select_field_names, "", 1024, 1024);
    init_dynamic_string_checked(&field_flags, "", 1024, 1024);
    init_dynamic_string_checked(&insert_field_names, "", 1024, 1024);
    if (opt_header)
      init_dynamic_string_checked(&select_field_names_for_header, "", 1024, 1024);
  }
  else
  {
    dynstr_set_checked(&select_field_names, "");
    dynstr_set_checked(&field_flags, "");
    dynstr_set_checked(&insert_field_names, "");
    if (opt_header)
      dynstr_set_checked(&select_field_names_for_header, "");
  }

  insert_option= ((delayed && opt_ignore) ? "DELAYED IGNORE " :
                  delayed ? "DELAYED " : opt_ignore ? "IGNORE " : "");

  verbose_msg("-- Retrieving table structure for table %s...\n", table);

  if (versioned)
  {
    if (!opt_asof_timestamp && !opt_dump_history)
      *versioned= 0;
    else
    {
      my_snprintf(query_buff, sizeof(query_buff), "select 1 from"
                  " information_schema.tables where table_schema=database()"
                  " and table_name=%s and table_type='SYSTEM VERSIONED'",
                  quote_for_equal(table, table_buff));
      if (!mysql_query_with_error_report(mysql, &result, query_buff))
      {
        *versioned= result->row_count > 0;
        mysql_free_result(result);
      }
      else
        *versioned= 0;
    }
  }
  else
  {
    versioned= &dummy_versioned;
    dummy_versioned= 0;
  }

  len= my_snprintf(query_buff, sizeof(query_buff),
                   "SET SQL_QUOTE_SHOW_CREATE=%d", opt_quoted || opt_keywords);
  if (!create_options)
    strmov(query_buff+len,
           ",SQL_MODE=concat(@@sql_mode, _utf8 ',NO_KEY_OPTIONS,NO_TABLE_OPTIONS,NO_FIELD_OPTIONS')");

  result_table=     quote_name(table, table_buff, 1);
  opt_quoted_table= quote_name(table, table_buff2, 0);

  if (opt_order_by_primary)
    order_by= primary_key_fields(result_table);

  if (!opt_xml)
  {
    int vers_hidden= opt_dump_history && *versioned;
    if (mysql_query_with_error_report(mysql, 0, query_buff))
      DBUG_RETURN(-1);
    /* using SHOW CREATE statement */
    if (!opt_no_create_info)
    {
      /* Make an sql-file, if path was given iow. option -T was given */
      char buff[20+FN_REFLEN];
      MYSQL_FIELD *field;

      my_snprintf(buff, sizeof(buff), "show create table %s", result_table);

      if (switch_character_set_results(mysql, "binary") ||
          mysql_query_with_error_report(mysql, &result, buff) ||
          switch_character_set_results(mysql, default_charset))
      {
        my_free(order_by);
        order_by= 0;
        DBUG_RETURN(-1);
      }

      if (multi_file_output)
      {
        if (!(sql_file= open_sql_file_for_table(db, table, O_WRONLY)))
        {
          my_free(order_by);
          order_by= 0;
          DBUG_RETURN(-1);
        }
        write_header(sql_file, db);
      }

      if (strcmp (table_type, "VIEW") == 0)         /* view */
        print_comment(sql_file, 0,
                      "\n--\n-- Temporary table structure for view %s\n--\n\n",
                      fix_for_comment(result_table));
      else
        print_comment(sql_file, 0,
                      "\n--\n-- Table structure for table %s\n--\n\n",
                      fix_for_comment(result_table));

      if (opt_drop)
      {
      /*
        Even if the "table" is a view, we do a DROP TABLE here.  The
        view-specific code below fills in the DROP VIEW.
        We will skip the DROP TABLE for general_log and slow_log, since
        those stmts will fail, in case we apply dump by enabling logging.
       */
        if (!general_log_or_slow_log_tables(db, table))
          fprintf(sql_file, "DROP TABLE IF EXISTS %s;\n",
                  opt_quoted_table);
        check_io(sql_file);
      }

      field= mysql_fetch_field_direct(result, 0);
      if (strcmp(field->name, "View") == 0)
      {
        char *scv_buff= NULL;

        verbose_msg("-- It's a view, create dummy view for view\n");

        /* save "show create" statement for later */
        if ((row= mysql_fetch_row(result)) && (scv_buff=row[1]))
          scv_buff= my_strdup(PSI_NOT_INSTRUMENTED, scv_buff, MYF(0));

        mysql_free_result(result);

        /*
          Create a view with the same name as the view and with columns of
          the same name in order to satisfy views that depend on this view.
          The view will be removed when the actual view is created.

          The properties of each column, are not preserved in this temporary
          table, because they are not necessary.

          This will not be necessary once we can determine dependencies
          between views and can simply dump them in the appropriate order.
        */
        my_snprintf(query_buff, sizeof(query_buff),
                    "SHOW FIELDS FROM %s", result_table);
        if (switch_character_set_results(mysql, "binary") ||
            mysql_query_with_error_report(mysql, &result, query_buff) ||
            switch_character_set_results(mysql, default_charset))
        {
          /*
            View references invalid or privileged table/col/fun (err 1356),
            so we cannot create a stand-in table.  Be defensive and dump
            a comment with the view's 'show create' statement. (Bug #17371)
          */

          if (mysql_errno(mysql) == ER_VIEW_INVALID)
            fprintf(sql_file, "\n-- failed on view %s: %s\n\n", result_table, scv_buff ? scv_buff : "");

          my_free(scv_buff);

          if (multi_file_output)
            my_fclose(sql_file, MYF(MY_WME));
          DBUG_RETURN(-1);
        }
        else
          my_free(scv_buff);

        if (mysql_num_rows(result) != 0)
        {

          if (opt_drop)
          {
            /*
              We have already dropped any table of the same name above, so
              here we just drop the view.
            */

            fprintf(sql_file, "DROP VIEW IF EXISTS %s;\n",
                    opt_quoted_table);
            check_io(sql_file);
          }

          fprintf(sql_file,
                  "%sSET @saved_cs_client     = @@character_set_client%s;\n"
                  "%sSET character_set_client = utf8mb4%s;\n",
                  comment_40101,
                  comment_end,
                  comment_40101,
                  comment_end);
          fprintf(sql_file, "CREATE VIEW %s AS SELECT\n", result_table);

          /*
            Get first row, following loop will prepend comma - keeps from
            having to know if the row being printed is last to determine if
            there should be a _trailing_ comma.
          */

          row= mysql_fetch_row(result);

          /*
            The actual column value doesn't matter anyway, since the view will
            be dropped at run time.
          */
          fprintf(sql_file, " NULL AS %s",
                  quote_name(row[0], name_buff, 0));

          while((row= mysql_fetch_row(result)))
          {
            /* col name, col type */
            fprintf(sql_file, ",\n NULL AS %s",
                    quote_name(row[0], name_buff, 0));
          }

          fputs(";\n", sql_file);
          fprintf(sql_file,
                  "%sSET character_set_client = @saved_cs_client%s;\n",
                  comment_40101,
                  comment_end);

          check_io(sql_file);
        }

        mysql_free_result(result);

        if (multi_file_output)
          my_fclose(sql_file, MYF(MY_WME));

        seen_views= 1;
        DBUG_RETURN(-1);
      }

      row= mysql_fetch_row(result);

      is_log_table= general_log_or_slow_log_tables(db, table);
      if (is_log_table)
        row[1]+= 13; /* strlen("CREATE TABLE ")= 13 */
      create_table_str.str= row[1];
      if (opt_copy_s3_tables && (*ignore_flag & IGNORE_S3_TABLE) &&
          (s3_engine_ptr= strstr(row[1], s3_engine_token)))
      {
        init_dynamic_string_checked(&create_table_str, "", 1024, 1024);
        dynstr_append_mem_checked(&create_table_str, row[1],
          (uint)(s3_engine_ptr - row[1]));
        dynstr_append_checked(&create_table_str, aria_engine_token);
        dynstr_append_checked(&create_table_str,
          s3_engine_ptr + sizeof(s3_engine_token) - 1);
      }
      else if (source_dialect.mysql)
      {
        init_dynamic_string_checked(&create_table_str, "", 1024, 1024);
        translate_mysql_create_table(row[1], sql_file, &create_table_str,
                                     mysql_srid_lat_first);
      }
      fprintf(sql_file,
              "%sSET @saved_cs_client     = @@character_set_client%s;\n"
              "%sSET character_set_client = utf8mb4%s;\n",
              comment_40101,
              comment_end,
              comment_40101,
              comment_end);
      fprintf(sql_file, "%s%s;\n",
              is_log_table ? "CREATE TABLE IF NOT EXISTS " : "",
              create_table_str.str);
      fprintf(sql_file,
              "%sSET character_set_client = @saved_cs_client%s;\n",
              comment_40101,
              comment_end);

      check_io(sql_file);
      if (create_table_str.str != row[1])
        dynstr_free(&create_table_str);
      mysql_free_result(result);
    }
    my_snprintf(query_buff, sizeof(query_buff),
                "select column_name, extra, generation_expression, data_type "
                "from information_schema.columns where table_schema=database() "
                "and table_name=%s order by ordinal_position",
                quote_for_equal(table, temp_buff));
    if (mysql_query_with_error_report(mysql, &result, query_buff))
    {
      if (multi_file_output)
        my_fclose(sql_file, MYF(MY_WME));
      DBUG_RETURN(-1);
    }

    while ((row= mysql_fetch_row(result)))
    {
      bool is_row_start= row[2] && strcmp(row[2], "ROW START") == 0;
      bool is_row_end= row[2] && strcmp(row[2], "ROW END") == 0;

      is_generated= 0;
      /* not MySQL's DEFAULT_GENERATED, a column with a DEFAULT expression */
      if ((strstr(row[1], "VIRTUAL GENERATED") ||
           strstr(row[1], "STORED GENERATED")) && !is_row_start && !is_row_end)
        is_generated= 1;
      if (strstr(row[1], "INVISIBLE"))
        complete_insert= 1;

      if (vers_hidden && is_row_start)
      {
        vers_hidden= 0;
        if (row[3] && strcmp(row[3], "bigint") == 0)
        {
          maybe_die(EX_ILLEGAL_TABLE, "Cannot use --dump-history for table %s with transaction-precise history",
                    result_table);
          *versioned= 0;
        }
      }

      /*
        When complete_insert is enabled, skip generated columns entirely.
        Otherwise, include them and mark them so DEFAULT is emitted.
      */
      if (is_generated && !path && !opt_dir && !opt_dump_history &&
          complete_insert)
        continue;

      dynstr_append_mem_checked(&field_flags, "", 1);
      if (is_generated)
        field_flags.str[field_flags.length-1]|= MYSQL_TYPE_GENERATED;
      if (row[3] && strcmp(row[3], "vector") == 0)
        field_flags.str[field_flags.length-1]|= MYSQL_TYPE_VECTOR;
      /* Mark system versioning columns */
      if (is_row_start || is_row_end)
        field_flags.str[field_flags.length-1]|= MYSQL_TYPE_VERS_COL;

      if (init)
      {
        dynstr_append_checked(&select_field_names, ", ");
        dynstr_append_checked(&insert_field_names, ", ");
        if (opt_header)
          dynstr_append_checked(&select_field_names_for_header, ", ");
      }
      init=1;

      last_name= quote_name(row[0], name_buff, 0);
      if (opt_dump_history && *versioned && opt_update_history && is_row_end)
      {
        dynstr_append_checked(&select_field_names, "if(");
        dynstr_append_checked(&select_field_names, last_name);
        dynstr_append_checked(&select_field_names,
                              "= \"2038-01-19 03:14:07.999999\","
                              "\"2106-02-07 06:28:15.999999\", ");
        dynstr_append_checked(&select_field_names, last_name);
        dynstr_append_checked(&select_field_names, ") as ");
        dynstr_append_checked(&select_field_names, last_name);
      }
      else
        dynstr_append_checked(&select_field_names, last_name);
      dynstr_append_checked(&insert_field_names, last_name);
      if (opt_header)
        dynstr_append_checked(&select_field_names_for_header,
                              quote_for_equal(row[0], name_buff));
    }

    if (vers_hidden)
    {
      complete_insert= 1;
      dynstr_append_checked(&select_field_names, ", row_start,");
      dynstr_append_checked(&select_field_names,
                            opt_update_history ?
                            "if(row_end = \"2038-01-19 03:14:07.999999\","
                            "\"2106-02-07 06:28:15.999999\", row_end) as "
                            "row_end" :
                            "row_end");
      dynstr_append_checked(&insert_field_names, ", row_start, row_end");
      /* Mark both row_start and row_end as versioning columns */
      dynstr_append_mem_checked(&field_flags, "", 1);
      field_flags.str[field_flags.length-1]|= MYSQL_TYPE_VERS_COL;
      dynstr_append_mem_checked(&field_flags, "", 1);
      field_flags.str[field_flags.length-1]|= MYSQL_TYPE_VERS_COL;
    }

    /*
      If write_data is true, then we build up insert statements for
      the table's data. Note: in subsequent lines of code, this test
      will have to be performed each time we are appending to
      insert_pat.
    */
    if (write_data)
    {
      if (opt_replace_into)
        dynstr_append_checked(&insert_pat, "REPLACE ");
      else
        dynstr_append_checked(&insert_pat, "INSERT ");
      dynstr_append_checked(&insert_pat, insert_option);
      dynstr_append_checked(&insert_pat, "INTO ");
      dynstr_append_checked(&insert_pat, opt_quoted_table);
      if (complete_insert)
        dynstr_append_checked(&insert_pat, " (");
      else
      {
        if (extended_insert)
          dynstr_append_checked(&insert_pat, " VALUES\n");
        else
          dynstr_append_checked(&insert_pat, " VALUES (");
      }
    }

    if (write_data && complete_insert)
      dynstr_append_checked(&insert_pat, insert_field_names.str);
    num_fields= field_flags.length;
    if (!num_fields)
      dynstr_append_checked(&select_field_names, "0");
    mysql_free_result(result);
  }
  else
  {
    const char *show_fields_stmt= "SELECT `COLUMN_NAME` AS `Field`, "
                                  "`COLUMN_TYPE` AS `Type`, "
                                  "`IS_NULLABLE` AS `Null`, "
                                  "`COLUMN_KEY` AS `Key`, "
                                  "`COLUMN_DEFAULT` AS `Default`, "
                                  "`EXTRA` AS `Extra`, "
                                  "`COLUMN_COMMENT` AS `Comment` "
                                  "FROM `INFORMATION_SCHEMA`.`COLUMNS` WHERE "
                                  "TABLE_SCHEMA = %s AND TABLE_NAME = %s "
                                  "ORDER BY ORDINAL_POSITION";

    my_snprintf(query_buff, sizeof(query_buff), show_fields_stmt,
                quote_for_equal(db, temp_buff),
                quote_for_equal(table, temp_buff2));

    if (mysql_query_with_error_report(mysql, &result, query_buff))
      DBUG_RETURN(-1);

    /* Make an sql-file, if path was given iow. option -T was given */
    if (!opt_no_create_info)
    {
      print_comment(sql_file, 0,
                    "\n--\n-- Table structure for table %s\n--\n\n",
                    fix_for_comment(result_table));
      print_xml_tag(sql_file, "\t", "\n", "table_structure", "name=", table, 
              NullS);
      check_io(sql_file);
    }

    while ((row= mysql_fetch_row(result)))
    {
      dynstr_append_mem_checked(&field_flags, "", 1);
      /* VECTOR doesn't have a type code yet, must be detected by name */
      if (strncmp(row[SHOW_TYPE], STRING_WITH_LEN("vector(")) == 0)
        field_flags.str[field_flags.length-1]|= MYSQL_TYPE_VECTOR;
      if (init)
        dynstr_append_checked(&select_field_names, ", ");
      dynstr_append_checked(&select_field_names,
                            quote_name(row[SHOW_FIELDNAME], name_buff, 0));
      init=1;

      if (!opt_no_create_info)
        print_xml_row(sql_file, "field", result, &row, NullS);
    }
    num_fields= mysql_num_rows(result);
    mysql_free_result(result);
    if (!opt_no_create_info)
    {
      char buff[20+FN_REFLEN];
      my_snprintf(buff, sizeof(buff), "show keys from %s", result_table);
      if (mysql_query_with_error_report(mysql, &result, buff))
      {
        if (mysql_errno(mysql) == ER_WRONG_OBJECT)
        {
          /* it is VIEW */
          fputs("\t\t<options Comment=\"view\" />\n", sql_file);
          goto continue_xml;
        }
        fprintf(stderr, "%s: Can't get keys for table %s (%s)\n",
                my_progname_short, result_table, mysql_error(mysql));
        DBUG_RETURN(-1);
      }

      while ((row= mysql_fetch_row(result)))
        print_xml_row(sql_file, "key", result, &row, NullS);
      mysql_free_result(result);

      /* Get MySQL specific create options */
      if (create_options)
      {
        char show_name_buff[NAME_LEN*2+2+24];

        /* Check memory for quote_for_like() */
        my_snprintf(buff, sizeof(buff), "show table status like %s",
                    quote_for_like(table, show_name_buff));

        if (mysql_query_with_error_report(mysql, &result, buff))
        {
          if (mysql_errno(mysql) != ER_PARSE_ERROR)
          {                                     /* If old MySQL version */
            verbose_msg("-- Warning: Couldn't get status information for " \
                        "table %s (%s)\n", result_table,mysql_error(mysql));
          }
        }
        else if (!(row= mysql_fetch_row(result)))
        {
          fprintf(stderr,
                  "Error: Couldn't read status information for table %s (%s)\n",
                  result_table,mysql_error(mysql));
        }
        else
          print_xml_row(sql_file, "options", result, &row, NullS);
        mysql_free_result(result);              /* Is always safe to free */
      }
continue_xml:
      fputs("\t</table_structure>\n", sql_file);
      check_io(sql_file);
    }
  }
  if (write_data && complete_insert)
  {
    dynstr_append_checked(&insert_pat, ") VALUES ");
    if (!extended_insert)
      dynstr_append_checked(&insert_pat, "(");
  }
  if (sql_file != md_result_file)
  {
    fputs("\n", sql_file);
    write_footer(sql_file);
    my_fclose(sql_file, MYF(MY_WME));
  }
  DBUG_RETURN((uint) num_fields);
} /* get_table_structure */


static int dump_trigger(FILE *sql_file, MYSQL_RES *show_create_trigger_rs,
                        const char *db_name,
                        const char *db_cl_name)
{
  MYSQL_ROW row;
  char name_buff[NAME_LEN*4+3];
  int db_cl_altered= FALSE;

  DBUG_ENTER("dump_trigger");

  while ((row= mysql_fetch_row(show_create_trigger_rs)))
  {
    if (opt_xml)
    {
      print_xml_row(sql_file, "trigger", show_create_trigger_rs, &row,
                    "SQL Original Statement");
      check_io(sql_file);
      continue;
    }

    if (switch_db_collation(sql_file, db_name,
                            db_cl_name, row[5], &db_cl_altered))
      DBUG_RETURN(TRUE);

    switch_cs_variables(sql_file,
                        row[3],   /* character_set_client */
                        row[3],   /* character_set_results */
                        row[4]);  /* collation_connection */

    switch_sql_mode(sql_file, row[1]);

    if (opt_drop_trigger)
      fprintf(sql_file, "DROP TRIGGER IF EXISTS %s;\n",
          quote_name(row[0],name_buff,0));

    fprintf(sql_file,
            "DELIMITER ;;\n"
            "%s\n;;\n"
            "DELIMITER ;\n",
            (const char *) row[2]);

    restore_sql_mode(sql_file);
    restore_cs_variables(sql_file);

    if (db_cl_altered)
    {
      if (restore_db_collation(sql_file, db_name, db_cl_name))
        DBUG_RETURN(TRUE);
    }
  }

  DBUG_RETURN(FALSE);
}

/**
  Dump the triggers for a given table.

  This should be called after the tables have been dumped in case a trigger
  depends on the existence of a table.

  @param[in] table_name
  @param[in] db_name

  @return Error status.
    @retval TRUE error has occurred.
    @retval FALSE operation succeed.
*/

static int dump_triggers_for_table(char *table_name, char *db_name)
{
  char       name_buff[NAME_LEN*4+3];
  char       query_buff[QUERY_LENGTH];
  MYSQL_RES  *show_triggers_rs= NULL;
  MYSQL_ROW  row;
  FILE      *sql_file= md_result_file;

  char       db_cl_name[MY_CS_COLLATION_NAME_SIZE];
  int        ret= TRUE;

  DBUG_ENTER("dump_triggers_for_table");
  DBUG_ASSERT(!(opt_compatible_mode & MASK_ANSI_QUOTES)); /* with_backticks() */
  DBUG_PRINT("enter", ("db: %s, table_name: %s", db_name, table_name));

  if (multi_file_output &&
      !(sql_file= open_sql_file_for_table(db_name, table_name, O_WRONLY | O_APPEND)))
    DBUG_RETURN(1);

  /* Get database collation. */

  if (switch_character_set_results(mysql, "binary"))
    goto done;

  if (fetch_db_collation(db_name, db_cl_name, sizeof (db_cl_name)))
    goto done;

  /* Get list of triggers. */

  my_snprintf(query_buff, sizeof(query_buff),
              "SELECT TRIGGER_NAME FROM INFORMATION_SCHEMA.TRIGGERS "
              "WHERE EVENT_OBJECT_SCHEMA = DATABASE() AND "
              "EVENT_OBJECT_TABLE = %s",
              quote_for_equal(table_name, name_buff));

  if (mysql_query_with_error_report(mysql, &show_triggers_rs, query_buff))
    goto done;

  /* Dump triggers. */

  if (! mysql_num_rows(show_triggers_rs))
    goto skip;

  if (opt_xml)
    print_xml_tag(sql_file, "\t", "\n", "triggers", "name=",
                  table_name, NullS);

  while ((row= mysql_fetch_row(show_triggers_rs)))
  {
    MYSQL_RES *show_create_trigger_rs;

    my_snprintf(query_buff, sizeof (query_buff), "SHOW CREATE TRIGGER %s",
                quote_name(row[0], name_buff, TRUE));

    if (mysql_query_with_error_report(mysql, &show_create_trigger_rs,
                                      query_buff))
      goto done;
    else
    {
      int error= (!show_create_trigger_rs ||
                  dump_trigger(sql_file, show_create_trigger_rs, db_name,
                               db_cl_name));
      mysql_free_result(show_create_trigger_rs);
      if (error)
        goto done;
    }
  }

  if (opt_xml)
  {
    fputs("\t</triggers>\n", sql_file);
    check_io(sql_file);
  }

skip:
  if (switch_character_set_results(mysql, default_charset))
    goto done;

  ret= FALSE;

done:
  if (multi_file_output)
    my_fclose(sql_file, MYF(0));
  mysql_free_result(show_triggers_rs);
  DBUG_RETURN(ret);
}

static void add_load_option(DYNAMIC_STRING *str, const char *option,
                             const char *option_value)
{
  if (!option_value)
  {
    /* Null value means we don't add this option. */
    return;
  }

  dynstr_append_checked(str, option);
  
  if (strncmp(option_value, "0x", sizeof("0x")-1) == 0)
  {
    /* It's a hex constant, don't escape */
    dynstr_append_checked(str, option_value);
  }
  else
  {
    /* char constant; escape */
    field_escape(str, option_value);
  }
}


/*
  Allow the user to specify field terminator strings like:
  "'", "\", "\\" (escaped backslash), "\t" (tab), "\n" (newline)
  This is done by doubling ' and add a end -\ if needed to avoid
  syntax errors from the SQL parser.
*/

static void field_escape(DYNAMIC_STRING* in, const char *from)
{
  uint end_backslashes= 0; 

  dynstr_append_checked(in, "'");

  while (*from)
  {
    dynstr_append_mem_checked(in, from, 1);

    if (*from == '\\')
      end_backslashes^=1;    /* find odd number of backslashes */
    else
    {
      if (*from == '\'' && !end_backslashes)
      {
        /* We want a duplicate of "'" for MySQL */
        dynstr_append_checked(in, "\'");
      }
      end_backslashes=0;
    }
    from++;
  }
  /* Add missing backslashes if user has specified odd number of backs.*/
  if (end_backslashes)
    dynstr_append_checked(in, "\\");
  
  dynstr_append_checked(in, "'");
}

static void vers_append_system_time(DYNAMIC_STRING* query_string)
{
  if (opt_dump_history)
    dynstr_append_checked(query_string, " FOR SYSTEM_TIME ALL");
  else
  {
    DBUG_ASSERT(opt_asof_timestamp);
    dynstr_append_checked(query_string, " FOR SYSTEM_TIME AS OF TIMESTAMP '");
    dynstr_append_checked(query_string, opt_asof_timestamp);
    dynstr_append_checked(query_string, "'");
  }
}

/**
  Completion handler for async queries in the pool.
  Dies in case query produced an error.

  @param mysql    The connection that executed the query.
  @param query    The query that was executed.
  @param success  Whether the query was successful.
*/
static void send_query_completion_func(MYSQL* mysql, const char* query,
    bool success, void*)
{
  if (!success)
    maybe_die(EX_MYSQLERR, "Couldn't execute async query '%s' (%s)", query,
      mysql_error(mysql));
}

/*

 SYNOPSIS
  dump_table()

  dump_table saves database contents as a series of INSERT statements.

  ARGS
   table - table name
   db    - db name

   RETURNS
    void
*/


static void dump_table(const char *table, const char *db, const uchar *hash_key, size_t len)
{
  char ignore_flag;
  char buf[200], table_buff[NAME_LEN+3];
  DYNAMIC_STRING query_string;
  char table_type[NAME_LEN];
  char *result_table, table_buff2[NAME_LEN*2+3], *opt_quoted_table;
  int error= 0;
  ulong rownr, row_break;
  int num_fields;
  size_t total_length, init_length;
  my_bool versioned= 0;
  MYSQL_RES     *res= NULL;
  MYSQL_FIELD   *field;
  MYSQL_ROW     row;
  DBUG_ENTER("dump_table");

  /*
    Make sure you get the create table info before the following check for
    --no-data flag below. Otherwise, the create table info won't be printed.
  */
  num_fields= get_table_structure(table, db, table_type, &ignore_flag, &versioned);

  if (num_fields < 0)
    DBUG_VOID_RETURN;

  /*
    The "table" could be a view.  If so, we don't do anything here.
  */
  if (strcmp(table_type, "VIEW") == 0)
    DBUG_VOID_RETURN;

  if (!opt_copy_s3_tables && (ignore_flag & IGNORE_S3_TABLE))
  {
    verbose_msg("-- Skipping dump data for table '%s', "
                " this is S3 table and --copy-s3-tables=0\n",
                table);
    DBUG_VOID_RETURN;
  }

  /* Check --no-data flag */
  if (opt_no_data || (hash_key && ignore_table_data(hash_key, len)))
  {
    verbose_msg("-- Skipping dump data for table '%s', --no-data was used\n",
                table);
    DBUG_VOID_RETURN;
  }

  DBUG_PRINT("info", ("ignore_flag: %x  num_fields: %d", (int) ignore_flag,
              num_fields));
  /*
    If the table type is a merge table or any type that has to be
     _completely_ ignored and no data dumped
  */
  if (ignore_flag & IGNORE_DATA)
  {
    verbose_msg("-- Warning: Skipping data for table '%s' because " \
                "it's of type %s\n", table, table_type);
    DBUG_VOID_RETURN;
  }

  /*
     Check --skip-events flag: it is not enough to skip creation of events
     discarding SHOW CREATE EVENT statements generation. The mysql.event
     table data should be skipped too.
  */
  if (!opt_events && !cmp_database(db, "mysql") &&
      !cmp_table(table, "event"))
  {
    verbose_msg("-- Skipping data table mysql.event, --skip-events was used\n");
    DBUG_VOID_RETURN;
  }

  result_table= quote_name(table,table_buff, 1);
  opt_quoted_table= quote_name(table, table_buff2, 0);

  verbose_msg("-- Sending SELECT query...\n");

  init_dynamic_string_checked(&query_string, "", 1024, 1024);

  if (multi_file_output)
  {
    char filename[FN_REFLEN];
    char out_dir_buf[FN_REFLEN];
    char *out_dir= path;
    if (!out_dir)
    {
      format_fs_safe_output_dir(db, out_dir_buf, sizeof(out_dir_buf));
      out_dir= out_dir_buf;
    }

    /*
      Convert the path to native os format
      and resolve to the full filepath.
    */
    build_path_for_table(filename, out_dir, table, ".txt");

    /* Must delete the file that 'INTO OUTFILE' will write to */
    my_delete(filename, MYF(0));

    /* convert to a unix path name to stick into the query */
    to_unix_path(filename);

    /* now build the query string */
    dynstr_append_checked(&query_string, "SELECT SQL_NO_CACHE ");
    dynstr_append_checked(&query_string, select_field_names.str);
    dynstr_append_checked(&query_string, " INTO OUTFILE '");
    dynstr_append_checked(&query_string, filename);
    dynstr_append_checked(&query_string, "'");

    dynstr_append_checked(&query_string, " CHARACTER SET ");
    dynstr_append_checked(&query_string, default_charset == mysql_universal_client_charset ?
                                         my_charset_bin.coll_name.str : /* backward compatibility */
                                         default_charset);

    if (fields_terminated || enclosed || opt_enclosed || escaped)
      dynstr_append_checked(&query_string, " FIELDS");

    add_load_option(&query_string, " TERMINATED BY ", fields_terminated);
    add_load_option(&query_string, " ENCLOSED BY ", enclosed);
    add_load_option(&query_string, " OPTIONALLY ENCLOSED BY ", opt_enclosed);
    add_load_option(&query_string, " ESCAPED BY ", escaped);
    add_load_option(&query_string, " LINES TERMINATED BY ", lines_terminated);

    if (opt_header)
    {
      dynstr_append_checked(&query_string, " FROM ( SELECT ");
      if (order_by)
        dynstr_append_checked(&query_string, " 0 AS `_$is_data_row$_`,");
      dynstr_append_checked(&query_string, select_field_names_for_header.str);
      dynstr_append_checked(&query_string, " UNION ALL SELECT ");
      if (order_by)
        dynstr_append_checked(&query_string, "1 AS `_$is_data_row$_`,");
      dynstr_append_checked(&query_string, select_field_names.str);
    }
    dynstr_append_checked(&query_string, " FROM ");
    char quoted_db_buf[NAME_LEN * 2 + 3];
    char *qdatabase= quote_name(db, quoted_db_buf, opt_quoted);
    dynstr_append_checked(&query_string, qdatabase);
    dynstr_append_checked(&query_string, ".");
    dynstr_append_checked(&query_string, result_table);

    if (versioned)
      vers_append_system_time(&query_string);

    if (where)
    {
      dynstr_append_checked(&query_string, " WHERE ");
      dynstr_append_checked(&query_string, where);
    }
    if (opt_header)
      dynstr_append_checked(&query_string, ") s");

    if (order_by)
    {
      if (opt_header)
        dynstr_append_checked(&query_string, " ORDER BY `_$is_data_row$_`,");
      else
        dynstr_append_checked(&query_string, " ORDER BY ");
      dynstr_append_checked(&query_string, order_by);
      my_free(order_by);
      order_by= 0;
    }
    if (opt_parallel)
    {
      if (connection_pool.execute_async(query_string.str,send_query_completion_func,nullptr,true))
      {
        dynstr_free(&query_string);
        DB_error(mysql, "when executing send_query 'SELECT INTO OUTFILE'");
        DBUG_VOID_RETURN;
      }
    }
    else if (mysql_real_query(mysql, query_string.str, (ulong)query_string.length))
    {
      dynstr_free(&query_string);
      DB_error(mysql, "when executing 'SELECT INTO OUTFILE'");
      DBUG_VOID_RETURN;
    }
  }
  else
  {
    print_comment(md_result_file, 0,
                  "\n--\n-- Dumping data for table %s\n--\n",
                  fix_for_comment(result_table));
    
    dynstr_append_checked(&query_string, "SELECT SQL_NO_CACHE ");
    dynstr_append_checked(&query_string, select_field_names.str);
    dynstr_append_checked(&query_string, " FROM ");
    dynstr_append_checked(&query_string, result_table);
    if (versioned)
      vers_append_system_time(&query_string);

    if (where)
    {
      print_comment(md_result_file, 0, "-- WHERE:  %s\n", fix_for_comment(where));

      dynstr_append_checked(&query_string, " WHERE ");
      dynstr_append_checked(&query_string, where);
    }
    if (order_by)
    {
      print_comment(md_result_file, 0, "-- ORDER BY:  %s\n", fix_for_comment(order_by));

      dynstr_append_checked(&query_string, " ORDER BY ");
      dynstr_append_checked(&query_string, order_by);
      my_free(order_by);
      order_by= 0;
    }

    if (!opt_xml && !opt_compact)
    {
      fputs("\n", md_result_file);
      check_io(md_result_file);
    }
    if (mysql_query_with_error_report(mysql, 0, query_string.str))
    {
      dynstr_free(&query_string);
      DB_error(mysql, "when retrieving data from server");
      goto err;
    }
    if (quick)
      res=mysql_use_result(mysql);
    else
      res=mysql_store_result(mysql);
    if (!res)
    {
      dynstr_free(&query_string);
      DB_error(mysql, "when retrieving data from server");
      goto err;
    }

    verbose_msg("-- Retrieving rows...\n");
    if (num_fields && mysql_num_fields(res) != (uint)num_fields)
    {
      fprintf(stderr,"%s: Error in field count for table: %s !  Aborting.\n",
              my_progname_short, result_table);
      error= EX_CONSCHECK;
      if (!quick)
        mysql_free_result(res);
      goto err;
    }

    if (versioned && !opt_xml && opt_dump_history)
    {
      fprintf(md_result_file,"/*M!101100 SET @old_system_versioning_insert_history=@@session.system_versioning_insert_history, @@session.system_versioning_insert_history=1 */;\n");
      check_io(md_result_file);
    }
    if (no_autocommit)
    {
      fprintf(md_result_file, "SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;\n");
      check_io(md_result_file);
    }
    if (opt_lock)
    {
      fprintf(md_result_file,"LOCK TABLES %s WRITE;\n", opt_quoted_table);
      check_io(md_result_file);
    }
    /* Moved disable keys to after lock per bug 15977 */
    if (opt_disable_keys)
    {
      fprintf(md_result_file,
              "%sALTER TABLE %s DISABLE KEYS%s;\n",
              comment_40101,
              opt_quoted_table,
              comment_end);
      check_io(md_result_file);
    }

    total_length= opt_net_buffer_length;                /* Force row break */
    row_break=0;
    rownr=0;
    init_length=(uint) insert_pat.length+4;
    if (opt_xml)
      print_xml_tag(md_result_file, "\t", "\n", "table_data", "name=", table,
              NullS);

    while ((row= mysql_fetch_row(res)))
    {
      uint i;
      ulong *lengths= mysql_fetch_lengths(res);
      rownr++;
      if (!extended_insert && !opt_xml)
      {
        fputs(insert_pat.str,md_result_file);
        check_io(md_result_file);
      }
      mysql_field_seek(res,0);

      if (opt_xml)
      {
        fputs("\t<row>\n", md_result_file);
        check_io(md_result_file);
      }
      else if (extended_insert)
        dynstr_set_checked(&extended_row,"(");

      for (i= 0; i < (uint)num_fields; i++)
      {
        int is_blob;
        ulong length= lengths[i];

        if (!(field= mysql_fetch_field(res)))
          die(EX_CONSCHECK,
                      "Not enough fields from table %s! Aborting.\n",
                      result_table);

        DBUG_ASSERT(field_flags.length > i);
        /*
           63 is my_charset_bin. If charsetnr is not 63,
           we have not a BLOB but a TEXT column.
           we'll dump in hex only BLOB columns.
        */
        is_blob= field->type == MYSQL_TYPE_GEOMETRY ||
                 field->type == MYSQL_TYPE_BIT ||
                 field_flags.str[i] & MYSQL_TYPE_VECTOR ||
                 (opt_hex_blob && field->charsetnr == 63 &&
                   (field->type == MYSQL_TYPE_STRING ||
                    field->type == MYSQL_TYPE_VAR_STRING ||
                    field->type == MYSQL_TYPE_VARCHAR ||
                    field->type == MYSQL_TYPE_BLOB ||
                    field->type == MYSQL_TYPE_LONG_BLOB ||
                    field->type == MYSQL_TYPE_MEDIUM_BLOB ||
                    field->type == MYSQL_TYPE_TINY_BLOB));
        if (extended_insert && !opt_xml)
        {
          if (i != 0)
            dynstr_append_checked(&extended_row,",");

          if (field_flags.str[i] & MYSQL_TYPE_GENERATED)
            dynstr_append_checked(&extended_row, "DEFAULT");
          else if (row[i])
          {
            if (length)
            {
              if (!(field->flags & NUM_FLAG))
              {
                /*
                  "length * 2 + 2" is OK for both HEX and non-HEX modes:
                  - In HEX mode we need exactly 2 bytes per character
                  plus 2 bytes for '0x' prefix.
                  - In non-HEX mode we need up to 2 bytes per character,
                  plus 2 bytes for leading and trailing '\'' characters.
                  Also we need to reserve 1 byte for terminating '\0'.
                */
                dynstr_realloc_checked(&extended_row,length * 2 + 2 + 1);
                if (is_blob)
                {
                  dynstr_append_checked(&extended_row, "0x");
                  extended_row.length+= mysql_hex_string(extended_row.str +
                                                         extended_row.length,
                                                         row[i], length);
                  DBUG_ASSERT(extended_row.length+1 <= extended_row.max_length);
                  /* mysql_hex_string() already terminated string by '\0' */
                  DBUG_ASSERT(extended_row.str[extended_row.length] == '\0');
                }
                else
                {
                  dynstr_append_checked(&extended_row,"'");
                  extended_row.length +=
                  mysql_real_escape_string(mysql,
                                           &extended_row.str[extended_row.length],
                                           row[i],length);
                  extended_row.str[extended_row.length]='\0';
                  dynstr_append_checked(&extended_row,"'");
                }
              }
              else
              {
                /* change any strings ("inf", "-inf", "nan") into NULL */
                char *ptr= row[i];
                if (my_isalpha(charset_info, *ptr) || (*ptr == '-' &&
                    my_isalpha(charset_info, ptr[1])))
                  dynstr_append_checked(&extended_row, "NULL");
                else
                {
                  if (field->type == MYSQL_TYPE_DECIMAL)
                  {
                    /* add " signs around */
                    dynstr_append_checked(&extended_row, "'");
                    dynstr_append_checked(&extended_row, ptr);
                    dynstr_append_checked(&extended_row, "'");
                  }
                  else
                    dynstr_append_checked(&extended_row, ptr);
                }
              }
            }
            else
              dynstr_append_checked(&extended_row,"''");
          }
          else
            dynstr_append_checked(&extended_row,"NULL");
        }
        else
        {
          if (i && !opt_xml)
          {
            fputc(',', md_result_file);
            check_io(md_result_file);
          }
          if (field_flags.str[i] & MYSQL_TYPE_GENERATED)
          {
            if (opt_xml)
            {
              print_xml_tag(md_result_file, "\t\t", "", "field", "name=",
                            field->name, NullS);
              fputs("DEFAULT</field>\n", md_result_file);
            }
            else
              fputs("DEFAULT", md_result_file);
          }
          else if (row[i])
          {
            if (!(field->flags & NUM_FLAG))
            {
              if (opt_xml)
              {
                if (is_blob && length)
                {
                  /* Define xsi:type="xs:hexBinary" for hex encoded data */
                  print_xml_tag(md_result_file, "\t\t", "", "field", "name=",
                                field->name, "xsi:type=", "xs:hexBinary", NullS);
                  print_blob_as_hex(md_result_file, row[i], length);
                }
                else
                {
                  print_xml_tag(md_result_file, "\t\t", "", "field", "name=", 
                                field->name, NullS);
                  print_quoted_xml(md_result_file, row[i], length, 0);
                }
                fputs("</field>\n", md_result_file);
              }
              else if (is_blob && length)
              {
                fputs("0x", md_result_file);
                print_blob_as_hex(md_result_file, row[i], length);
              }
              else
                unescape(md_result_file, row[i], length);
            }
            else
            {
              /* change any strings ("inf", "-inf", "nan") into NULL */
              char *ptr= row[i];
              if (opt_xml)
              {
                print_xml_tag(md_result_file, "\t\t", "", "field", "name=",
                        field->name, NullS);
                fputs(!my_isalpha(charset_info, *ptr) ? ptr: "NULL",
                      md_result_file);
                fputs("</field>\n", md_result_file);
              }
              else if (my_isalpha(charset_info, *ptr) ||
                       (*ptr == '-' && my_isalpha(charset_info, ptr[1])))
                fputs("NULL", md_result_file);
              else if (field->type == MYSQL_TYPE_DECIMAL)
              {
                /* add " signs around */
                fputc('\'', md_result_file);
                fputs(ptr, md_result_file);
                fputc('\'', md_result_file);
              }
              else
                fputs(ptr, md_result_file);
            }
          }
          else
          {
            /* The field value is NULL */
            if (!opt_xml)
              fputs("NULL", md_result_file);
            else
              print_xml_null_tag(md_result_file, "\t\t", "field name=",
                                 field->name, "\n");
          }
          check_io(md_result_file);
        }
      }

      if (opt_xml)
      {
        fputs("\t</row>\n", md_result_file);
        check_io(md_result_file);
      }

      if (extended_insert)
      {
        size_t row_length;
        dynstr_append_checked(&extended_row,")");
        row_length= 2 + extended_row.length;
        if (total_length + row_length < opt_net_buffer_length)
        {
          total_length+= row_length;
          fputs(",\n",md_result_file);           /* Always row break */
          fputs(extended_row.str,md_result_file);
        }
        else
        {
          if (row_break)
            fputs(";\n", md_result_file);
          row_break=1;                          /* This is first row */

          fputs(insert_pat.str,md_result_file);
          fputs(extended_row.str,md_result_file);
          total_length= row_length+init_length;
        }
        check_io(md_result_file);
      }
      else if (!opt_xml)
      {
        fputs(");\n", md_result_file);
        check_io(md_result_file);
      }
    }

    /* XML - close table tag and suppress regular output */
    if (opt_xml)
        fputs("\t</table_data>\n", md_result_file);
    else if (extended_insert && row_break)
      fputs(";\n", md_result_file);             /* If not empty table */
    if (!opt_xml && opt_copy_s3_tables && (ignore_flag & IGNORE_S3_TABLE))
    {
      DYNAMIC_STRING alter_string;
      init_dynamic_string_checked(&alter_string, "ALTER TABLE ", 1024, 1024);
      dynstr_append_checked(&alter_string, opt_quoted_table);
      dynstr_append_checked(&alter_string, " ENGINE=S3;\n");
      fputs(alter_string.str, md_result_file);
      dynstr_free(&alter_string);
    }
    fflush(md_result_file);
    check_io(md_result_file);
    if (mysql_errno(mysql))
    {
      my_snprintf(buf, sizeof(buf),
                  "%s: Error %d: %s when dumping table %s at row: %ld\n",
                  my_progname_short,
                  mysql_errno(mysql),
                  mysql_error(mysql),
                  result_table,
                  rownr);
      fputs(buf,stderr);
      error= EX_CONSCHECK;
      goto err;
    }

    /* Moved enable keys to before unlock per bug 15977 */
    if (opt_disable_keys)
    {
      fprintf(md_result_file,
              "%sALTER TABLE %s ENABLE KEYS%s;\n",
              comment_40101,
              opt_quoted_table,
              comment_end);
      check_io(md_result_file);
    }
    if (opt_lock)
    {
      fputs("UNLOCK TABLES;\n", md_result_file);
      check_io(md_result_file);
    }
    if (no_autocommit)
    {
      fprintf(md_result_file, "COMMIT;\nSET AUTOCOMMIT=@OLD_AUTOCOMMIT;\n");
      check_io(md_result_file);
    }
    if (versioned && !opt_xml && opt_dump_history)
    {
      fprintf(md_result_file,"/*M!101100 SET system_versioning_insert_history=@old_system_versioning_insert_history */;\n");
      check_io(md_result_file);
    }
    mysql_free_result(res);
  }
  dynstr_free(&query_string);
  DBUG_VOID_RETURN;

err:
  dynstr_free(&query_string);
  maybe_exit(error);
  mysql_free_result(res);
  DBUG_VOID_RETURN;
} /* dump_table */


static char *getTableName(int reset, int want_sequences)
{
  MYSQL_ROW row;
  const char *query;

  if (!get_table_name_result)
  {
    if (opt_order_by_size || mysql_get_server_version(mysql) >= FIRST_SEQUENCE_VERSION)
    {
      if (opt_order_by_size) {
        query= "SELECT table_name, table_type FROM INFORMATION_SCHEMA.TABLES "
               "WHERE table_schema = DATABASE() ORDER BY data_length, table_name";
      } else {
        query = "SHOW FULL TABLES";
      }
      if (mysql_query_with_error_report(mysql, 0, query))
        return (NULL);

      if (!(get_table_name_result= mysql_store_result(mysql)))
        return (NULL);
    }
    else
    {
      if (!(get_table_name_result= mysql_list_tables(mysql,NullS)))
        return(NULL);
    }
  }
  if ((row= mysql_fetch_row(get_table_name_result)))
  {
    if (want_sequences != DUMP_TABLE_ALL)
    {
      /* mysql_list_tables() has no table type column: all are tables */
      bool typed= mysql_num_fields(get_table_name_result) > 1;
      while (row && (!typed || strcmp(row[1], "SEQUENCE")) == want_sequences)
        row= mysql_fetch_row(get_table_name_result);
    }

    if (row)
      return((char*) row[0]);
  }
  if (reset)
    mysql_data_seek(get_table_name_result,0);      /* We want to read again */
  else
  {
    mysql_free_result(get_table_name_result);
    get_table_name_result= NULL;
  }
  return(NULL);
} /* getTableName */


/* A name, or user@host, as a '' literal safe in a version comment */
static std::string quoted(const char *name, const char *host= NULL)
{
  return host ? dump_account(charset_info, name, host) :
                dump_literal(charset_info, name);
}


/* The accounts of MySQL's own components: they mean nothing on MariaDB */
static bool is_mysql_internal_account(const char *user, const char *host)
{
  return source_dialect.mysql && !strcmp(host, "localhost") &&
         (!strcmp(user, "mysql.sys") || !strcmp(user, "mysql.session") ||
          !strcmp(user, "mysql.infoschema"));
}


/*
  CREATE a role administered by the import role, so the importer can grant it.
*/
static void emit_create_role(const char *quoted_role)
{
  fprintf(md_result_file,
    "%sCREATE %sROLE %s%s WITH ADMIN mariadb_dump_import_role */;\n",
    opt_replace_into ? "/*M!100103 " : "/*M!100005 ",
    opt_replace_into ? "OR REPLACE " : "",
    opt_ignore ? "IF NOT EXISTS " : "", quoted_role);
}

/* GRANT role TO grantee; admin is " WITH ADMIN OPTION" or empty */
static void emit_role_grant(const char *role, const char *grantee,
                            const char *admin= "")
{
  fprintf(md_result_file, "/*M!100005 GRANT %s TO %s%s */;\n",
          role, grantee, admin);
}

/* SET DEFAULT ROLE: the role is already granted to the account */
static void emit_set_default_role(const char *role, const char *account)
{
  fprintf(md_result_file, "/*M!100005 SET DEFAULT ROLE %s FOR %s */;\n",
          role, account);
}


/* Skip a quoted or plain identifier as SHOW GRANTS prints it */
static const char *skip_grantee_part(const char *p)
{
  if (*p == '`' || *p == '"')
  {
    char q= *p++;
    for (; *p; p++)
      if (*p == q && *++p != q)
        return p;
    return NULL;
  }
  while (*p && *p != '@' && *p != ' ')
    p++;
  return p;
}


/* Skip a string literal as append_unescaped() writes it */
static const char *skip_literal(const char *p)
{
  if (*p++ != '\'')
    return NULL;
  for (; *p; p++)
  {
    if (*p == '\\')
    {
      if (!*++p)
        return NULL;
    }
    else if (*p == '\'' && *++p != '\'')
      return p;
  }
  return NULL;
}


/*
  Print a SHOW GRANTS row of a MariaDB account. The global row repeats the
  authentication of CREATE USER: setting it again would clear PASSWORD EXPIRE.
*/
static void print_grant_without_auth(const char *row)
{
  static const char on_global[]= " ON *.* TO ";
  const char *auth= strstr(row, on_global), *end;
  if (!auth ||
      !(auth= skip_grantee_part(auth + sizeof(on_global) - 1)) ||
      *auth != '@' ||
      !(auth= skip_grantee_part(auth + 1)) ||
      strncmp(auth, STRING_WITH_LEN(" IDENTIFIED ")))
    goto as_is;
  end= auth + sizeof(" IDENTIFIED ") - 1;
  if (!strncmp(end, STRING_WITH_LEN("BY PASSWORD ")))
    end= skip_literal(end + sizeof("BY PASSWORD ") - 1);
  else if (!strncmp(end, STRING_WITH_LEN("VIA ")))
  {
    end+= sizeof("VIA ") - 1;
    for (;;)
    {
      while (*end && *end != ' ')
        end++;
      if (!strncmp(end, STRING_WITH_LEN(" USING ")) &&
          !(end= skip_literal(end + sizeof(" USING ") - 1)))
        break;
      if (strncmp(end, STRING_WITH_LEN(" OR ")))
        break;
      end+= sizeof(" OR ") - 1;
    }
  }
  else
    end= NULL;
  if (end)
  {
    fprintf(md_result_file, "%.*s%s;\n", (int) (auth - row), row, end);
    return;
  }
as_is:
  fprintf(md_result_file, "%s;\n", row);
}


/*
  Dump grants for a user or role. For a MySQL role account, role_name is the
  quoted name of its MariaDB role, used as the grantee instead of the account.
  seen: if not NULL, the statements printed so far, to skip a repeat: SHOW
  GRANTS of a MariaDB role also lists the grants of the roles it includes.
*/
static int dump_grants(const char *user_role, const char *role_name,
                       std::unordered_set<std::string> *seen= NULL)
{
  DYNAMIC_STRING sqlbuf;
  MYSQL_ROW row;
  MYSQL_RES *tableres;
  int result= 0;

  init_dynamic_string_checked(&sqlbuf, "SHOW GRANTS FOR ", 256, 1024);
  dynstr_append_checked(&sqlbuf, user_role);

  if (mysql_query_with_error_report(mysql, &tableres, sqlbuf.str))
  {
    dynstr_free(&sqlbuf);
    return 1;
  }

  if (source_dialect.mysql)
  {
    /* All rows first: the global grant option depends on all of them */
    size_t n= size_t(mysql_num_rows(tableres));
    Mysql_grant *grants= static_cast<Mysql_grant*>(
      my_malloc(PSI_NOT_INSTRUMENTED, (n + 1) * sizeof(Mysql_grant),
                MYF(MY_WME)));
    if (!grants)
      die(EX_EOM, "Couldn't allocate memory");
    for (size_t i= 0; i < n && (row= mysql_fetch_row(tableres)); i++)
    {
      DBUG_ASSERT(row[0]);
      parse_mysql_grant(row[0], &grants[i]);
    }
    bool drop_global_option= mysql_drop_global_option(grants, n);
    for (size_t i= 0; i < n; i++)
    {
      if (!emit_mysql_grant(&grants[i], md_result_file, role_name,
                            drop_global_option))
      {
        fprintf(stderr, "%s: Unexpected SHOW GRANTS output: %s\n",
                my_progname_short, grants[i].text);
        result= 1;
      }
      free_mysql_grant(&grants[i]);
    }
    my_free(grants);
  }
  else
    while ((row= mysql_fetch_row(tableres)))
    {
      DBUG_ASSERT(row[0]);
      if (strncmp(row[0], STRING_WITH_LEN("SET DEFAULT ROLE")) == 0)
        continue;
      if (seen && !seen->insert(row[0]).second)
        continue;
      print_grant_without_auth(row[0]);
    }
  check_io(md_result_file);
  mysql_free_result(tableres);
  dynstr_free(&sqlbuf);
  return result;
}


/*
  dump CREATE USER, translating MySQL 5.7+ syntax when needed. With --replace
  the account is dropped and created again, unless it is the importer's own.
  user_row: the user, the host and, for a MySQL source, the REQUIRE values.
*/
static int dump_create_user(const char *account, MYSQL_ROW user_row)
{
  DYNAMIC_STRING sqlbuf, stmt;
  MYSQL_ROW row;
  MYSQL_RES *tableres;
  int result= 0;

  init_dynamic_string_checked(&sqlbuf, "SHOW CREATE USER ", 256, 1024);
  dynstr_append_checked(&sqlbuf, account);

  if (mysql_query_with_error_report(mysql, &tableres, sqlbuf.str))
  {
    dynstr_free(&sqlbuf);
    return 1;
  }
  init_dynamic_string_checked(&stmt, "", 256, 1024);
  while ((row= mysql_fetch_row(tableres)))
  {
    DBUG_ASSERT(row[0]);

    /* An expired account with PASSWORD EXPIRE INTERVAL has an ALTER USER row */
    if (strncmp(row[0], STRING_WITH_LEN("ALTER USER ")) == 0)
    {
      fprintf(md_result_file, "%s;\n", row[0]);
      continue;
    }
    if (strncmp(row[0], STRING_WITH_LEN("CREATE USER ")) != 0)
    {
      fprintf(stderr, "%s: Unexpected SHOW CREATE USER output: %s\n",
              my_progname_short, row[0]);
      result= 1;
      continue;
    }
    /* The account and its clauses, from the space after CREATE USER */
    const char *user_str= row[0] + sizeof("CREATE USER") - 1;
    dynstr_set_checked(&stmt, "");
    if (source_dialect.mysql)
    {
      std::string quoted_str= quote_mysql_require(charset_info, user_str,
                                                  user_row + 2, md_result_file);
      translate_mysql_create_user(quoted_str.c_str(), md_result_file, &stmt);
    }
    else
      dynstr_append_checked(&stmt, user_str);

    if (opt_replace_into)
    {
      /* CURRENT_USER() is user@host, unquoted; user names are case-sensitive */
      std::string current= quoted((std::string(user_row[0]) + "@" +
                                   user_row[1]).c_str());
      fprintf(md_result_file,
              "DELIMITER |\n"
              "IF CAST(CURRENT_USER() AS BINARY)=%s THEN\n"
              "  SELECT CONCAT('The current user ', CURRENT_USER(),"
              " ' is not dropped') AS Note;\n"
              "ELSE\n"
              "  CREATE OR REPLACE USER%s;\n"
              "END IF|\n"
              "DELIMITER ;\n", current.c_str(), stmt.str);
    }
    else
      fprintf(md_result_file, "CREATE USER%s%s;\n",
              opt_ignore ? " IF NOT EXISTS" : "", stmt.str);
    check_io(md_result_file);
  }
  mysql_free_result(tableres);
  dynstr_free(&stmt);
  dynstr_free(&sqlbuf);
  return result;
}


/*
  Roles of a MariaDB source: every role is created, then each membership
  granted. The roles are created WITH ADMIN mariadb_dump_import_role, so the
  order of CREATE ROLE does not matter. PUBLIC is not created: it exists
  already. The roles are returned in *roles, for dump_role_grants_maria().
*/
static int dump_roles_maria(MYSQL_RES **roles)
{
  MYSQL_ROW row;
  MYSQL_RES *tableres;
  int result= 0;

  if (mysql_query_with_error_report(mysql, roles,
      "SELECT user FROM mysql.user WHERE is_role='Y' ORDER BY user"))
    return 1;
  while ((row= mysql_fetch_row(*roles)))
  {
    DBUG_ASSERT(row[0]);
    if (strcmp(row[0], "PUBLIC"))
      emit_create_role(quoted(row[0]).c_str());
  }
  check_io(md_result_file);

  if (mysql_query_with_error_report(mysql, &tableres,
      "SELECT role, user, host, Admin_option FROM mysql.roles_mapping "
      "ORDER BY role, user, host"))
    result= 1;
  else
  {
    while ((row= mysql_fetch_row(tableres)))
    {
      DBUG_ASSERT(row[0] && row[1] && row[2] && row[3]);
      /* A role grantee has no host */
      emit_role_grant(quoted(row[0]).c_str(),
                      quoted(row[1], row[2][0] ? row[2] : NULL).c_str(),
                      (row[3][0] == 'Y') ? " WITH ADMIN OPTION" : "");
    }
    check_io(md_result_file);
    mysql_free_result(tableres);
  }
  return result;
}


/* The grants of the roles of a MariaDB source, PUBLIC included; frees roles */
static int dump_role_grants_maria(MYSQL_RES *roles)
{
  MYSQL_ROW row;
  int result= 0;

  if (!roles)
    return 1;
  std::unordered_set<std::string> seen;
  mysql_data_seek(roles, 0);
  while ((row= mysql_fetch_row(roles)))
  {
    DBUG_ASSERT(row[0]);
    if (dump_grants(quoted(row[0]).c_str(), NULL, &seen))
      result= 1;
  }
  mysql_free_result(roles);
  return result;
}


/* MariaDB users: the default role */
static int dump_default_roles_maria()
{
  MYSQL_ROW row;
  MYSQL_RES *tableres;

  if (mysql_query_with_error_report(mysql, &tableres,
      "SELECT default_role, User, Host FROM mysql.user "
      "/*M!100005 WHERE is_role='N' */"))
    return 1;

  while ((row= mysql_fetch_row(tableres)))
  {
    DBUG_ASSERT(row[0] && row[1] && row[2]);
    emit_set_default_role(row[0][0] ? quoted(row[0]).c_str() : "NONE",
                          quoted(row[1], row[2]).c_str());
  }
  check_io(md_result_file);
  mysql_free_result(tableres);
  return 0;
}


/*
  Load the roles of a MySQL 8+ source (see Mysql_role): the accounts granted
  to another (role_edges) and the mandatory ones. Returns 1 if a query failed
  (--force).
*/
static int load_mysql_roles(Mysql_roles &roles)
{
  MYSQL_ROW row;
  MYSQL_RES *tableres;
  std::vector<std::pair<std::string, std::string>> mandatory;

  /* The mandatory roles apply to the dumper too, those that exist */
  if (mysql_get_server_version(mysql) < 80019)
    dump_warning(md_result_file, "WARNING: mandatory roles, if any, are not "
                 "dumped: they need MySQL 8.0.19+");
  else if (mysql_query_with_error_report(mysql, &tableres,
             "SELECT ROLE_NAME, ROLE_HOST "
             "FROM information_schema.APPLICABLE_ROLES "
             "WHERE IS_MANDATORY='YES'"))
    return 1;
  else
  {
    while ((row= mysql_fetch_row(tableres)))
      if (row[0] && row[1])
        mandatory.emplace_back(row[0], row[1]);
    mysql_free_result(tableres);
  }

  if (mysql_query_with_error_report(mysql, &tableres,
      "SELECT u.User, u.Host,"
      "       EXISTS (SELECT 1 FROM mysql.role_edges re"
      "               WHERE re.FROM_USER=u.User AND re.FROM_HOST=u.Host),"
      "       u.account_locked='Y' "
      "FROM mysql.user u ORDER BY u.User, u.Host"))
    return 1;

  while ((row= mysql_fetch_row(tableres)))
  {
    DBUG_ASSERT(row[0] && row[1] && row[2] && row[3]);
    if (is_mysql_internal_account(row[0], row[1]))
      continue;
    bool is_mandatory= false;
    for (const auto &m : mandatory)
      is_mandatory|= m.first == row[0] && m.second == row[1];
    if (row[2][0] != '1' && !is_mandatory)
      continue;
    roles.add(row[0], row[1], is_mandatory, row[3][0] == '1');
  }
  mysql_free_result(tableres);
  roles.name_roles();
  return 0;
}


/*
  CREATE ROLE for every MySQL role, then GRANT it where role_edges says. A role
  granted to a role account is granted to that account's role, and to the
  account unless it is locked. A mandatory role is granted to every account
  but a locked role account: users is the mysql.user result of the dump.
*/
static int dump_create_and_grant_mysql(Mysql_roles &roles, MYSQL_RES *users)
{
  MYSQL_ROW row;
  MYSQL_RES *tableres;
  int result= 0;

  for (uint i= 0; i < roles.count(); i++)
  {
    const Mysql_role &r= roles[i];
    emit_create_role(r.name.c_str());
    if (r.renamed)
      dump_warning(md_result_file, "NOTE: MySQL role %s is the MariaDB role %s",
                   r.account.c_str(), r.name.c_str());
  }
  check_io(md_result_file);

  if (mysql_query_with_error_report(mysql, &tableres,
      "SELECT re.FROM_USER, re.FROM_HOST, re.TO_USER, re.TO_HOST,"
      "       re.WITH_ADMIN_OPTION, tu.User IS NOT NULL "
      "FROM mysql.role_edges re "
      "LEFT JOIN mysql.user tu ON tu.User=re.TO_USER AND tu.Host=re.TO_HOST "
      "ORDER BY re.FROM_USER, re.FROM_HOST, re.TO_USER, re.TO_HOST"))
    result= 1;
  else
  {
    while ((row= mysql_fetch_row(tableres)))
    {
      DBUG_ASSERT(row[0] && row[1] && row[2] && row[3] && row[4] && row[5]);
      if (is_mysql_internal_account(row[2], row[3]))
        continue;
      const Mysql_role *from= roles.find(row[0], row[1]);
      if (!from || row[5][0] != '1')
      {
        dump_warning(md_result_file, "WARNING: role %s is granted to %s, and "
                     "one of them is not in mysql.user; the grant is skipped",
                     quoted(row[0], row[1]).c_str(),
                     quoted(row[2], row[3]).c_str());
        continue;
      }
      const char *admin= (row[4][0] == 'Y') ? " WITH ADMIN OPTION" : "";
      const Mysql_role *to= roles.find(row[2], row[3]);
      /* The role of a role account, or else a plain user */
      emit_role_grant(from->name.c_str(),
                      to ? to->name.c_str() : quoted(row[2], row[3]).c_str(),
                      admin);
      if (to && !to->locked)
        emit_role_grant(from->name.c_str(), to->account.c_str(), admin);
    }
    check_io(md_result_file);
    mysql_free_result(tableres);
  }

  /*
    Mandatory roles have no role_edges row. Granted, not default, they are
    inactive until enabled, as on MySQL without activate_all_roles_on_login.
  */
  for (uint i= 0; i < roles.count(); i++)
  {
    const Mysql_role &m= roles[i];
    if (!m.mandatory)
      continue;
    dump_warning(md_result_file, "NOTE: mandatory role %s is granted to every "
                 "account; an account created later does not get it",
                 m.account.c_str());
    mysql_data_seek(users, 0);
    while ((row= mysql_fetch_row(users)))
    {
      const Mysql_role *as_role= roles.find(row[0], row[1]);
      if (is_mysql_internal_account(row[0], row[1]) || as_role == &m ||
          (as_role && as_role->locked))
        continue;
      emit_role_grant(m.name.c_str(), quoted(row[0], row[1]).c_str());
    }
  }
  check_io(md_result_file);
  return result;
}


/*
  The default roles of a MySQL account, those of default_roles. MariaDB allows
  one default role, so several are granted to a role of their own.
*/
static void emit_default_roles_mysql(Mysql_roles &roles, const char *user,
                                     const char *account,
                                     const std::vector<const Mysql_role*> &defaults)
{
  if (defaults.empty())
    return;

  std::string role;
  if (defaults.size() == 1)
    role= defaults[0]->name;
  else
  {
    role= roles.default_roles_name(user);
    emit_create_role(role.c_str());
    for (const Mysql_role *d : defaults)
      emit_role_grant(d->name.c_str(), role.c_str());
    emit_role_grant(role.c_str(), account);
  }
  emit_set_default_role(role.c_str(), account);
}


/*
  Set the default roles of the MySQL accounts. A user with several default
  roles has several rows, ORDER BY groups them.
*/
static int dump_default_roles_mysql(Mysql_roles &roles)
{
  MYSQL_ROW row;
  MYSQL_RES *tableres;
  std::vector<const Mysql_role*> defaults;

  if (mysql_query_with_error_report(mysql, &tableres,
      "SELECT mu.User, mu.Host, dr.DEFAULT_ROLE_USER, dr.DEFAULT_ROLE_HOST "
      "FROM mysql.user mu "
      "LEFT JOIN mysql.default_roles dr ON dr.USER=mu.User AND dr.HOST=mu.Host "
      "ORDER BY mu.User, mu.Host, dr.DEFAULT_ROLE_USER, dr.DEFAULT_ROLE_HOST"))
    return 1;

  /* The rows of a stored result stay valid, so keep the previous account's. */
  const char *last_user= NULL, *last_host= NULL;
  std::string account;
  const Mysql_role *as_role= NULL;
  /*
    A locked role account is granted no role (see
    dump_create_and_grant_mysql()), so it can have no default role.
  */
  auto flush= [&]()
  {
    if (!last_user)
      return;
    if (as_role && as_role->locked)
    {
      if (!defaults.empty())
        dump_warning(md_result_file, "NOTE: the default roles of the locked "
                     "role %s are not dumped", account.c_str());
    }
    else
      emit_default_roles_mysql(roles, last_user, account.c_str(), defaults);
  };
  while ((row= mysql_fetch_row(tableres)))
  {
    DBUG_ASSERT(row[0] && row[1]);
    if (is_mysql_internal_account(row[0], row[1]))
      continue;
    if (!last_user || strcmp(row[0], last_user) || strcmp(row[1], last_host))
    {
      flush();
      defaults.clear();
      last_user= row[0];
      last_host= row[1];
      as_role= roles.find(last_user, last_host);
      account= quoted(last_user, last_host);
    }
    if (row[2])
    {
      DBUG_ASSERT(row[3]);
      const Mysql_role *role= roles.find(row[2], row[3]);
      if (!role)
        dump_warning(md_result_file, "WARNING: default role %s of %s is not "
                     "a role (not granted, not mandatory); dropped",
                     quoted(row[2], row[3]).c_str(), account.c_str());
      else
        defaults.push_back(role);
    }
  }
  flush();
  check_io(md_result_file);
  mysql_free_result(tableres);
  return 0;
}


/* The privileges of the MySQL role accounts, granted to their roles */
static int dump_role_grants_mysql(Mysql_roles &roles)
{
  int result= 0;
  for (uint i= 0; i < roles.count(); i++)
    if (dump_grants(roles[i].account.c_str(), roles[i].name.c_str()))
      result= 1;
  return result;
}


/* dump all users, roles, and their grants */
static int dump_all_users_roles_and_grants()
{
  MYSQL_ROW row;
  MYSQL_RES *tableres;
  MYSQL_RES *maria_role_rows= NULL;
  int result= 0;

  Mysql_roles roles(charset_info);
  bool roles_exist= source_dialect.maria_roles || source_dialect.mysql_roles;

  /* For the MySQL columns see quote_mysql_require() */
  const char *query= source_dialect.mysql ?
    "SELECT user, host, CONVERT(x509_subject USING utf8mb4),"
    " CONVERT(x509_issuer USING utf8mb4), CONVERT(ssl_cipher USING utf8mb4)"
    " FROM mysql.user ORDER BY user, host" :
    "SELECT u.user, u.Host FROM mysql.user u "
    " /*M!100005 WHERE is_role='N' */"
    " ORDER BY u.user, u.Host";
  if (mysql_query_with_error_report(mysql, &tableres, query))
    return 1;
  while ((row= mysql_fetch_row(tableres)))
  {
    std::string account= quoted(row[0], row[1]);
    if (is_mysql_internal_account(row[0], row[1]))
    {
      dump_warning(md_result_file, "NOTE: MySQL internal account %s skipped",
                   account.c_str());
      continue;
    }
    if (dump_create_user(account.c_str(), row))
      result= 1;
  }

  /*
     Preserve the current active role, in case this dump is imported
     in the same connection that assumes the active role at the beginning
     is the same as at the end of the connection. This is so:

     #!/bin/sh
     (
      echo "set role special_role; ";
      cat mysqldump.sql;
      echo "$dosomethingspecial"
     ) | mysql -h $host

     doesn't end up with a surprise that the $dosomethingspecial cannot
     be done because `special_role` isn't active.

     We create a new role for importing that becomes the default admin for new
     roles. This is because without being a admin on new roles we don't
     have the necessary privileges to grant users to a created role or to
     create new admins for the created role.

     At the end of the import the mariadb_dump_import_role is dropped,
     which implicitly drops all its admin grants on the new roles.
     This is significantly easier than revoking the ADMIN of each role
     from the current user.
  */
  if (roles_exist)
    fputs("SELECT COALESCE(CURRENT_ROLE(),'NONE') into @current_role;\n"
          "CREATE ROLE IF NOT EXISTS mariadb_dump_import_role;\n"
          "GRANT mariadb_dump_import_role TO CURRENT_USER();\n"
          "SET ROLE mariadb_dump_import_role;\n"
          , md_result_file);
  /*
    Fail a GRANT to an account that was not created (its CREATE was refused),
    instead of creating a passwordless login.
  */
  fputs("/*M!100005 SET @mariadb_dump_saved_sql_mode=@@sql_mode,\n"
        "  sql_mode=CONCAT_WS(',', NULLIF(@@sql_mode, ''),"
        " 'NO_AUTO_CREATE_USER') */;\n", md_result_file);

  /* No show create role yet, MDEV-22311. SET DEFAULT ROLE needs the grants. */
  if (source_dialect.maria_roles)
  {
    result|= dump_roles_maria(&maria_role_rows);
    result|= dump_default_roles_maria();
  }
  else if (source_dialect.mysql_roles)
  {
    if (load_mysql_roles(roles))
      result= 1;
    else
    {
      result|= dump_create_and_grant_mysql(roles, tableres);
      result|= dump_default_roles_mysql(roles);
    }
  }

  /* Grants come last: every account and role exists, and roles are granted */
  mysql_data_seek(tableres, 0);
  while ((row= mysql_fetch_row(tableres)))
  {
    /* A locked MySQL role account has its privileges on its role only */
    const Mysql_role *as_role= roles.find(row[0], row[1]);
    if (is_mysql_internal_account(row[0], row[1]) ||
        (as_role && as_role->locked))
      continue;
    if (dump_grants(quoted(row[0], row[1]).c_str(), NULL))
      result= 1;
  }
  mysql_free_result(tableres);
  if (source_dialect.maria_roles)
    result|= dump_role_grants_maria(maria_role_rows);
  else if (source_dialect.mysql_roles)
    result|= dump_role_grants_mysql(roles);

  fputs("/*M!100005 SET sql_mode=@mariadb_dump_saved_sql_mode */;\n",
        md_result_file);
  if (roles_exist)
    fputs("SET ROLE NONE;\n"
          "DROP ROLE mariadb_dump_import_role;\n"
          "/*M!100203 EXECUTE IMMEDIATE CONCAT('SET ROLE ', @current_role) */;\n",
          md_result_file);

  return result;
}


/*
  Dump the accounts of a MySQL source in utf8mb4: mysql_translate.cc looks for
  quotes byte by byte, and in sjis or gbk a character can end in ` or \.
*/
static int dump_accounts()
{
  if (!source_dialect.mysql || !strcmp(charset_info->cs_name.str, "utf8mb4"))
    return dump_all_users_roles_and_grants();

  CHARSET_INFO *saved_cs= charset_info;
  const char *saved_name= mysql_character_set_name(mysql);
  if (mysql_set_character_set(mysql, "utf8mb4"))
  {
    DB_error(mysql, "when setting the character set");
    return 1;
  }
  charset_info= &my_charset_utf8mb4_general_ci;
  fprintf(md_result_file,
          "%sSET @saved_cs_client     = @@character_set_client%s;\n"
          "%sSET character_set_client = utf8mb4%s;\n",
          comment_40101, comment_end, comment_40101, comment_end);

  int result= dump_all_users_roles_and_grants();

  fprintf(md_result_file, "%sSET character_set_client = @saved_cs_client%s;\n",
          comment_40101, comment_end);
  charset_info= saved_cs;
  if (mysql_set_character_set(mysql, saved_name))
  {
    DB_error(mysql, "when restoring the character set");
    return 1;
  }
  return result;
}


/*
  dump all plugins
*/

static int dump_all_plugins()
{
  MYSQL_ROW row;
  MYSQL_RES *tableres;

  if (mysql_query_with_error_report(mysql, &tableres, "SHOW PLUGINS"))
    return 1;
  /* Name, Status, Type, Library, License */
  while ((row= mysql_fetch_row(tableres)))
  {
    char name_buff[NAME_LEN*2+3];
    if (strcmp("ACTIVE", row[1]) != 0)
      continue;
    /* Should we be skipping builtins? */
    if (row[3] == NULL)
      continue;
    if (opt_replace_into)
    {
      fprintf(md_result_file, "/*M!100401 UNINSTALL PLUGIN IF EXIST %s */;\n",
              quote_name(row[0], name_buff, 0));
    }
    fprintf(md_result_file, "INSTALL PLUGIN %s %s SONAME ",
       quote_name(row[0], name_buff, 0),
       opt_ignore ? "/*M!100401 IF NOT EXISTS */" : "");
    unescape(md_result_file, row[3], strlen(row[3]));
    fputs(";\n", md_result_file);
    check_io(md_result_file);
  }
  mysql_free_result(tableres);

  return 0;
}


/*
  dump all udfs
*/

static int dump_all_udfs()
{
  /* we don't support all these types yet, but get prepared if we do */
  static const char *udf_types[] = {"STRING", "REAL", "INT", "ROW", "DECIMAL", "TIME" };
  MYSQL_ROW row;
  MYSQL_RES *tableres;
  int retresult, result= 0;

  if (mysql_query_with_error_report(mysql, &tableres, "SELECT * FROM mysql.func"))
    return 1;
  /* Name, ret, dl, type*/
  while ((row= mysql_fetch_row(tableres)))
  {
    char name_buff[NAME_LEN*2+3];
    retresult= atoi(row[1]);
    if (retresult < 0 || array_elements(udf_types) <= (size_t) retresult)
    {
      fprintf(stderr, "%s: Error: invalid return type on udf function '%s'\n",
              my_progname_short, row[0]);
      result= 1;
      continue;
    }
    if (opt_replace_into)
    {
      fprintf(md_result_file, "/*!50701 DROP FUNCTION IF EXISTS %s */;\n",
              quote_name(row[0], name_buff, 0));
    }
    fprintf(md_result_file,
            "CREATE %s%sFUNCTION %s%s RETURNS %s SONAME ",
            opt_replace_into ? "/*M!100103 OR REPLACE */ ": "",
            (strcmp("aggregate", row[3])==0 ? "AGGREGATE " : ""),
            opt_ignore ? "IF NOT EXISTS " : "",
            quote_name(row[0], name_buff, 0), udf_types[retresult]);
    unescape(md_result_file, row[2], strlen(row[2]));
    fputs(";\n", md_result_file);
    check_io(md_result_file);
  }
  mysql_free_result(tableres);

  return result;
}


/*
  dump all servers
*/

static int dump_all_servers()
{
  MYSQL_ROW row;
  MYSQL_RES *tableres, *serverres;

  if (mysql_query_with_error_report(mysql, &tableres,
                                    "SELECT Server_name FROM mysql.servers"))
    return 1;
  while ((row= mysql_fetch_row(tableres)))
  {
    /* row[0] is the server name */
    char buff[20+FN_REFLEN];
    char name_buff[NAME_LEN*2+3];
    my_snprintf(buff, sizeof(buff), "show create server %s",
               quote_name(row[0], name_buff, 0));
    if (mysql_query_with_error_report(mysql, &serverres, buff))
    {
      mysql_free_result(tableres);
      return 1;
    }
    if (!(row= mysql_fetch_row(serverres)) || mysql_num_fields(serverres) < 2)
    {
      mysql_free_result(serverres);
      mysql_free_result(tableres);
      return 1;
    }
    row[1]+= 14;                /* strlen("CREATE SERVER ") == 14 */
    fprintf(md_result_file, "CREATE %sSERVER %s%s\n",
            opt_replace_into ? "/*M!100103 OR REPLACE */ ": "",
            opt_ignore ? "/*M!100103 IF NOT EXISTS */ " : "", row[1]);
    mysql_free_result(serverres);
  }
  mysql_free_result(tableres);

  return 0;
}


/*
  dump all system statistical tables
*/

static int dump_all_stats()
{
  my_bool prev_no_create_info, prev_opt_replace_into;

  if (mysql_select_db(mysql, "mysql"))
  {
    DB_error(mysql, "when selecting the database");
    return 1;                   /* If --force */
  }
  fprintf(md_result_file,"\nUSE mysql;\n");
  prev_opt_replace_into= opt_replace_into;
  opt_replace_into|= !opt_ignore;
  prev_no_create_info= opt_no_create_info;
  opt_no_create_info= 1; /* don't overwrite recreate tables */
  /* EITS added in 10.0.1 */
  if (mariadb_at_least(100001))
  {
    dump_table("column_stats", "mysql", NULL, 0);
    dump_table("index_stats", "mysql", NULL, 0);
    dump_table("table_stats", "mysql", NULL, 0);
  }
  /* Innodb may be disabled */
  if (!mysql_query(mysql, "show fields from innodb_index_stats"))
  {
    MYSQL_RES *tableres= mysql_store_result(mysql);
    mysql_free_result(tableres);
    dump_table("innodb_index_stats", "mysql", NULL, 0);
    dump_table("innodb_table_stats", "mysql", NULL, 0);
  }
  opt_no_create_info= prev_no_create_info;
  opt_replace_into= prev_opt_replace_into;
  return 0;
}


/*
  dump all system timezones
*/

static int dump_all_timezones()
{
  my_bool opt_prev_no_create_info, opt_prev_replace_into;
  if (mysql_select_db(mysql, "mysql"))
  {
    DB_error(mysql, "when selecting the database");
    return 1;                   /* If --force */
  }
  opt_prev_replace_into= opt_replace_into;
  opt_replace_into|= !opt_ignore;
  opt_prev_no_create_info= opt_no_create_info;
  opt_no_create_info= 1;
  fprintf(md_result_file,"\nUSE mysql;\n");
  dump_table("time_zone", "mysql", NULL, 0);
  dump_table("time_zone_name", "mysql", NULL, 0);
  dump_table("time_zone_leap_second", "mysql", NULL, 0);
  dump_table("time_zone_transition", "mysql", NULL, 0);
  dump_table("time_zone_transition_type", "mysql", NULL, 0);
  opt_no_create_info= opt_prev_no_create_info;
  opt_replace_into= opt_prev_replace_into;
  return 0;
}


/*
  dump all logfile groups and tablespaces
*/

static int dump_all_tablespaces()
{
  return dump_tablespaces(NULL);
}

static int dump_tablespaces_for_tables(char *db, char **table_names, int tables)
{
  int r;
  int i;
  char name_buff[NAME_LEN*2+3];

  mysql_real_escape_string(mysql, name_buff, db, (ulong)strlen(db));

  init_dynamic_string_checked(&dynamic_where, " AND TABLESPACE_NAME IN ("
                      "SELECT DISTINCT TABLESPACE_NAME FROM"
                      " INFORMATION_SCHEMA.PARTITIONS"
                      " WHERE"
                      " TABLE_SCHEMA='", 256, 1024);
  dynstr_append_checked(&dynamic_where, name_buff);
  dynstr_append_checked(&dynamic_where, "' AND TABLE_NAME IN (");

  for (i=0 ; i<tables ; i++)
  {
    mysql_real_escape_string(mysql, name_buff,
                             table_names[i], (ulong)strlen(table_names[i]));

    dynstr_append_checked(&dynamic_where, "'");
    dynstr_append_checked(&dynamic_where, name_buff);
    dynstr_append_checked(&dynamic_where, "',");
  }
  dynstr_trunc(&dynamic_where, 1);
  dynstr_append_checked(&dynamic_where,"))");

  DBUG_PRINT("info",("Dump TS for Tables where: %s",dynamic_where.str));
  r= dump_tablespaces(dynamic_where.str);
  dynstr_free(&dynamic_where);
  return r;
}


static int dump_tablespaces_for_databases(char** databases)
{
  int r;
  int i;

  init_dynamic_string_checked(&dynamic_where, " AND TABLESPACE_NAME IN ("
                      "SELECT DISTINCT TABLESPACE_NAME FROM"
                      " INFORMATION_SCHEMA.PARTITIONS"
                      " WHERE"
                      " TABLE_SCHEMA IN (", 256, 1024);

  for (i=0 ; databases[i]!=NULL ; i++)
  {
    char db_name_buff[NAME_LEN*2+3];
    mysql_real_escape_string(mysql, db_name_buff,
                             databases[i], (ulong)strlen(databases[i]));
    dynstr_append_checked(&dynamic_where, "'");
    dynstr_append_checked(&dynamic_where, db_name_buff);
    dynstr_append_checked(&dynamic_where, "',");
  }
  dynstr_trunc(&dynamic_where, 1);
  dynstr_append_checked(&dynamic_where,"))");

  DBUG_PRINT("info",("Dump TS for DBs where: %s",dynamic_where.str));
  r= dump_tablespaces(dynamic_where.str);
  dynstr_free(&dynamic_where);
  return r;
}


static int dump_tablespaces(char* ts_where)
{
  MYSQL_ROW row;
  MYSQL_RES *tableres;
  char buf[FN_REFLEN];
  DYNAMIC_STRING sqlbuf;
  int first= 0;
  /*
    The following are used for parsing the EXTRA field
  */
  char extra_format[]= "UNDO_BUFFER_SIZE=";
  char *ubs;
  char *endsemi;
  DBUG_ENTER("dump_tablespaces");
  
  /*
    Try to turn off semi-join optimization (if that fails, this is a
    pre-optimizer_switch server, and the old query plan is ok for us.
  */
  mysql_query(mysql, "set optimizer_switch='semijoin=off'");
 
  init_dynamic_string_checked(&sqlbuf,
                      "SELECT LOGFILE_GROUP_NAME,"
                      " FILE_NAME,"
                      " TOTAL_EXTENTS,"
                      " INITIAL_SIZE,"
                      " ENGINE,"
                      " EXTRA"
                      " FROM INFORMATION_SCHEMA.FILES"
                      " WHERE FILE_TYPE = 'UNDO LOG'"
                      " AND FILE_NAME IS NOT NULL"
                      " AND LOGFILE_GROUP_NAME IS NOT NULL",
                      256, 1024);
  if(ts_where)
  {
    dynstr_append_checked(&sqlbuf,
                  " AND LOGFILE_GROUP_NAME IN ("
                  "SELECT DISTINCT LOGFILE_GROUP_NAME"
                  " FROM INFORMATION_SCHEMA.FILES"
                  " WHERE FILE_TYPE = 'DATAFILE'"
                  );
    dynstr_append_checked(&sqlbuf, ts_where);
    dynstr_append_checked(&sqlbuf, ")");
  }
  dynstr_append_checked(&sqlbuf,
                " GROUP BY LOGFILE_GROUP_NAME, FILE_NAME"
                ", ENGINE, TOTAL_EXTENTS, INITIAL_SIZE"
                " ORDER BY LOGFILE_GROUP_NAME");

  if (mysql_query(mysql, sqlbuf.str) ||
      !(tableres = mysql_store_result(mysql)))
  {
    dynstr_free(&sqlbuf);
    if (mysql_errno(mysql) == ER_BAD_TABLE_ERROR ||
        mysql_errno(mysql) == ER_BAD_DB_ERROR ||
        mysql_errno(mysql) == ER_UNKNOWN_TABLE)
    {
      fprintf(md_result_file,
              "\n--\n-- Not dumping tablespaces as no INFORMATION_SCHEMA.FILES"
              " table on this server\n--\n");
      check_io(md_result_file);
      DBUG_RETURN(0);
    }

    fprintf(stderr, "%s: Error: '%s' when trying to dump tablespaces\n",
                    my_progname_short, mysql_error(mysql));
    DBUG_RETURN(1);
  }

  buf[0]= 0;
  while ((row= mysql_fetch_row(tableres)))
  {
    if (strcmp(buf, row[0]) != 0)
      first= 1;
    if (first)
    {
      print_comment(md_result_file, 0, "\n--\n-- Logfile group: %s\n--\n",
                    fix_for_comment(row[0]));

      fprintf(md_result_file, "\nCREATE");
    }
    else
    {
      fprintf(md_result_file, "\nALTER");
    }
    fprintf(md_result_file,
            " LOGFILE GROUP %s\n"
            "  ADD UNDOFILE '%s'\n",
            row[0],
            row[1]);
    if (first)
    {
      ubs= strstr(row[5],extra_format);
      if(!ubs)
        break;
      ubs+= strlen(extra_format);
      endsemi= strstr(ubs,";");
      if(endsemi)
        endsemi[0]= '\0';
      fprintf(md_result_file,
              "  UNDO_BUFFER_SIZE %s\n",
              ubs);
    }
    fprintf(md_result_file,
            "  INITIAL_SIZE %s\n"
            "  ENGINE=%s;\n",
            row[3],
            row[4]);
    check_io(md_result_file);
    if (first)
    {
      first= 0;
      strmake_buf(buf, row[0]);
    }
  }
  dynstr_free(&sqlbuf);
  mysql_free_result(tableres);
  init_dynamic_string_checked(&sqlbuf,
                      "SELECT DISTINCT TABLESPACE_NAME,"
                      " FILE_NAME,"
                      " LOGFILE_GROUP_NAME,"
                      " EXTENT_SIZE,"
                      " INITIAL_SIZE,"
                      " ENGINE"
                      " FROM INFORMATION_SCHEMA.FILES"
                      " WHERE FILE_TYPE = 'DATAFILE'",
                      256, 1024);

  if(ts_where)
    dynstr_append_checked(&sqlbuf, ts_where);

  dynstr_append_checked(&sqlbuf, " ORDER BY TABLESPACE_NAME, LOGFILE_GROUP_NAME");

  if (mysql_query_with_error_report(mysql, &tableres, sqlbuf.str))
  {
    dynstr_free(&sqlbuf);
    DBUG_RETURN(1);
  }

  buf[0]= 0;
  while ((row= mysql_fetch_row(tableres)))
  {
    if (strcmp(buf, row[0]) != 0)
      first= 1;
    if (first)
    {
      print_comment(md_result_file, 0, "\n--\n-- Tablespace: %s\n--\n",
                    fix_for_comment(row[0]));
      fprintf(md_result_file, "\nCREATE");
    }
    else
    {
      fprintf(md_result_file, "\nALTER");
    }
    fprintf(md_result_file,
            " TABLESPACE %s\n"
            "  ADD DATAFILE '%s'\n",
            row[0],
            row[1]);
    if (first)
    {
      fprintf(md_result_file,
              "  USE LOGFILE GROUP %s\n"
              "  EXTENT_SIZE %s\n",
              row[2],
              row[3]);
    }
    fprintf(md_result_file,
            "  INITIAL_SIZE %s\n"
            "  ENGINE=%s;\n",
            row[4],
            row[5]);
    check_io(md_result_file);
    if (first)
    {
      first= 0;
      strmake_buf(buf, row[0]);
    }
  }

  mysql_free_result(tableres);
  dynstr_free(&sqlbuf);
  mysql_query(mysql, "set optimizer_switch=default");

  DBUG_RETURN(0);
}


/* Return 1 if we should copy the database */
static my_bool include_database(const char *hash_key)
{
  return !my_hash_search(&ignore_database, (uchar*) hash_key, strlen(hash_key));
}


/* check database name if it's INFORMATION_SCHEMA or PERFORMANCE_SCHEMA. */
static bool is_IS_or_PS(const char *schema_name)
{
  return !cmp_database(schema_name, INFORMATION_SCHEMA_DB_NAME) ||
         !cmp_database(schema_name, PERFORMANCE_SCHEMA_DB_NAME);
}


/* check database name if it's SYS_SCHEMA. */
static bool is_SyS(const char *schema_name)
{
  /* The sys of MySQL does not load on MariaDB */
  return ((source_dialect.mysql ||
           mysql_get_server_version(mysql) >= FIRST_SYS_SCHEMA_VERSION) &&
          !cmp_database(schema_name, SYS_SCHEMA_DB_NAME));
}


/* The mysql database of MySQL would replace the privilege tables */
static bool is_mysql_of_mysql(const char *schema_name)
{
  return source_dialect.mysql && !strcmp(schema_name, "mysql");
}


static int dump_all_databases()
{
  MYSQL_ROW row;
  MYSQL_RES *tableres;
  int result=0;

  if (mysql_query_with_error_report(mysql, &tableres, "SHOW DATABASES"))
    return 1;
  while ((row= mysql_fetch_row(tableres)))
  {
    if (is_IS_or_PS(row[0]) || is_SyS(row[0]))
      continue;
    if (is_mysql_of_mysql(row[0]))
    {
      if (include_database(row[0]))
      {
        static const char msg[]= "the mysql database of a MySQL server is not "
          "dumped; --system dumps its users, time zones and statistics";
        fprintf(stderr, "%s: Warning: %s\n", my_progname_short, msg);
        if (!multi_file_output)
          print_comment(md_result_file, 0, "\n--\n-- WARNING: %s\n--\n", msg);
      }
      continue;
    }

    if (include_database(row[0]))
      if (dump_all_tables_in_db(row[0]))
        result=1;
  }
  mysql_free_result(tableres);
  if (seen_views)
  {
    if (mysql_query(mysql, "SHOW DATABASES") ||
        !(tableres= mysql_store_result(mysql)))
    {
      fprintf(stderr, "%s: Error: Couldn't execute 'SHOW DATABASES': %s\n",
                      my_progname_short, mysql_error(mysql));
      return 1;
    }
    while ((row= mysql_fetch_row(tableres)))
    {
      if (is_IS_or_PS(row[0]) || is_SyS(row[0]) || is_mysql_of_mysql(row[0]))
        continue;

      if (include_database(row[0]))
        if (dump_all_views_in_db(row[0]))
          result=1;
    }
    mysql_free_result(tableres);
  }
  return result;
}
/* dump_all_databases */


static int dump_databases(char **db_names)
{
  int result=0;
  char **db;
  DBUG_ENTER("dump_databases");

  for (db= db_names ; *db ; db++)
  {
    if (dump_all_tables_in_db(*db))
      result=1;
  }
  if (!result && seen_views)
  {
    for (db= db_names ; *db ; db++)
    {
      if (dump_all_views_in_db(*db))
        result=1;
    }
  }
  DBUG_RETURN(result);
} /* dump_databases */


/*
View Specific database initialization.

SYNOPSIS
  init_dumping_views
  qdatabase      quoted name of the database

RETURN VALUES
  0        Success.
  1        Failure.
*/
int init_dumping_views(char *qdatabase __attribute__((unused)))
{
    return 0;
} /* init_dumping_views */


/*
mysql specific database initialization.

SYNOPSIS
  init_dumping_mysql_tables

  protections around dumping general/slow query log
  qdatabase      quoted name of the "mysql" database

RETURN VALUES
  0        Success.
  1        Failure.
*/
static int init_dumping_mysql_tables(char *qdatabase)
{
  DBUG_ENTER("init_dumping_mysql_tables");

  if (opt_drop_database)
    fprintf(md_result_file,
            "\n%sSET @save_log_output=@@LOG_OUTPUT%s;\n"
            "/*M!100203 EXECUTE IMMEDIATE IF(@@LOG_OUTPUT='TABLE' AND (@@LOG_SLOW_QUERY=1 OR @@GENERAL_LOG=1),\"SET GLOBAL LOG_OUTPUT='NONE'\", \"DO 0\") */;\n",
            comment_40101,
            comment_end);

  DBUG_RETURN(init_dumping_tables(qdatabase));
}


static void dump_first_mysql_tables(char *database)
{
  char table_type[NAME_LEN];
  char ignore_flag;
  DBUG_ENTER("dump_first_mysql_tables");

  if (get_table_structure("general_log",
                          database, table_type, &ignore_flag, NULL) <= 0)
    verbose_msg("-- Warning: get_table_structure() failed with some internal "
                "error for 'general_log' table\n");
  if (get_table_structure("slow_log",
                          database, table_type, &ignore_flag, NULL) <= 0)
    verbose_msg("-- Warning: get_table_structure() failed with some internal "
                "error for 'slow_log' table\n");
  /* general and slow query logs exist now */
  if (opt_drop_database)
    fprintf(md_result_file,
            "\n%sSET GLOBAL LOG_OUTPUT=@save_log_output%s;\n"
            "\n",
            comment_40101,
            comment_end);
  DBUG_VOID_RETURN;
}


/*
Table Specific database initialization.

SYNOPSIS
  init_dumping_tables
  qdatabase      quoted name of the database

RETURN VALUES
  0        Success.
  1        Failure.
*/

int init_dumping_tables(char *qdatabase)
{
  DBUG_ENTER("init_dumping_tables");

  if (!opt_create_db)
  {
    char qbuf[256];
    MYSQL_ROW row;
    MYSQL_RES *dbinfo;

    my_snprintf(qbuf, sizeof(qbuf),
                "SHOW CREATE DATABASE IF NOT EXISTS %s",
                qdatabase);

    dbinfo= NULL;
    if (mysql_query(mysql, qbuf) || !(dbinfo= mysql_store_result(mysql)))
    {
      fprintf(stderr, "%s: Warning: SHOW CREATE DATABASE failed for %s: %s; "
              "dumping CREATE DATABASE without charset and collation\n",
              my_progname_short, qdatabase, mysql_error(mysql));
    }
    if (opt_drop_database)
      fprintf(md_result_file, "\nDROP DATABASE IF EXISTS %s;\n", qdatabase);
    if (dbinfo)
    {
      if ((row= mysql_fetch_row(dbinfo)) && row[1])
        fprintf(md_result_file, "\n%s;\n", row[1]);
      mysql_free_result(dbinfo);
    }
    else
      fprintf(md_result_file, "\nCREATE DATABASE IF NOT EXISTS %s;\n",
              qdatabase);
  }
  DBUG_RETURN(0);
} /* init_dumping_tables */


static int init_dumping(char *database, int init_func(char*))
{
  if (mysql_select_db(mysql, database))
  {
    DB_error(mysql, "when selecting the database");
    return 1;                   /* If --force */
  }
  if (!multi_file_output && !opt_xml)
  {
    if (opt_databases || opt_alldbs)
    {
      /*
        length of table name * 2 (if name contains quotes), 2 quotes and 0
      */
      char quoted_database_buf[NAME_LEN*2+3];
      char *qdatabase= quote_name(database,quoted_database_buf,opt_quoted);

      print_comment(md_result_file, 0,
                    "\n--\n-- Current Database: %s\n--\n",
                    fix_for_comment(qdatabase));

      /* Call the view or table specific function */
      init_func(qdatabase);

      fprintf(md_result_file,"\nUSE %s;\n", qdatabase);
      check_io(md_result_file);
    }
  }
  return 0;
} /* init_dumping */


/* Return 1 if we should copy the table */

static my_bool include_table(const uchar *hash_key, size_t len)
{
  return ! my_hash_search(&ignore_table, hash_key, len);
}
static my_bool ignore_table_data(const uchar *hash_key, size_t len)
{
  return my_hash_search(&ignore_data, hash_key, len) != NULL;
}


static int dump_all_tables_in_db(char *database)
{
  char *table;
  uint numrows;
  char table_buff[NAME_LEN*2+3];
  char hash_key[2*NAME_LEN+2];  /* "db.tablename" */
  char *afterdot;
  my_bool transaction_registry_table_exists= 0;
  int using_mysql_db= !cmp_database(database, "mysql");
  DBUG_ENTER("dump_all_tables_in_db");

  afterdot= strnmov(hash_key, database, NAME_LEN);
  *afterdot++= '.';

  if (opt_dir)
    ensure_out_dir_exists(database);

  if (init_dumping(database, using_mysql_db ? init_dumping_mysql_tables
                   : init_dumping_tables))
    DBUG_RETURN(1);
  if (opt_xml)
    print_xml_tag(md_result_file, "", "\n", "database", "name=", database, NullS);

  if (using_mysql_db)
    dump_first_mysql_tables(database);

  if (lock_tables)
  {
    DYNAMIC_STRING query;
    init_dynamic_string_checked(&query, "LOCK TABLES ", 256, 1024);
    for (numrows= 0 ; (table= getTableName(1, DUMP_TABLE_ALL)) ; )
    {
      char *end= strnmov(afterdot, table, NAME_LEN);
      if (include_table((uchar*) hash_key,end - hash_key))
      {
        numrows++;
        dynstr_append_checked(&query, quote_name(table, table_buff, 1));
        dynstr_append_checked(&query, " READ LOCAL,");
      }
    }
    if (numrows && mysql_real_query(mysql, query.str, (ulong)query.length-1))
    {
      dynstr_free(&query);
      DB_error(mysql, "when using LOCK TABLES");
      /* We shall continue here, if --force was given */
    }
    dynstr_free(&query);                        /* Safe to call twice */
  }
  if (flush_logs)
  {
    if (mysql_refresh(mysql, REFRESH_LOG))
      DB_error(mysql, "when doing refresh");
           /* We shall continue here, if --force was given */
    else
      verbose_msg("-- dump_all_tables_in_db : logs flushed successfully!\n");
  }
  if (opt_single_transaction)
  {
    verbose_msg("-- Setting savepoint...\n");
    if (mysql_query_with_error_report(mysql, 0, "SAVEPOINT sp"))
    {
      DBUG_RETURN(1);
    }
  }

  if (mysql_get_server_version(mysql) >= FIRST_SEQUENCE_VERSION &&
      !opt_no_create_info)
  {
    // First process sequences
    while ((table= getTableName(1, DUMP_TABLE_SEQUENCE)))
    {
      char *end= strnmov(afterdot, table, NAME_LEN);
      if (include_table((uchar*) hash_key, end - hash_key))
        get_sequence_structure(table, database);
    }
  }
  while ((table= getTableName(0, DUMP_TABLE_TABLE)))
  {
    char *end= strnmov(afterdot, table, NAME_LEN);
    if (include_table((uchar*) hash_key, end - hash_key))
    {
      dump_table(table, database, (uchar*) hash_key, end - hash_key);
      my_free(order_by);
      order_by= 0;
      if (opt_dump_triggers)
      {
        if (with_backticks([&] {
              return dump_triggers_for_table(table, database); }))
        {
          if (multi_file_output)
            my_fclose(md_result_file, MYF(MY_WME));
          maybe_exit(EX_MYSQLERR);
        }
      }

      /**
        ROLLBACK TO SAVEPOINT in --single-transaction mode to release metadata
        lock on table which was already dumped. This allows to avoid blocking
        concurrent DDL on this table without sacrificing correctness, as we
        won't access table second time and dumps created by --single-transaction
        mode have validity point at the start of transaction anyway.
        Note that this doesn't make --single-transaction mode with concurrent
        DDL safe in general case. It just improves situation for people for whom
        it might be working.
      */
      if (opt_single_transaction)
      {
        verbose_msg("-- Rolling back to savepoint sp...\n");
        if (mysql_query_with_error_report(mysql, 0, "ROLLBACK TO SAVEPOINT sp"))
          maybe_exit(EX_MYSQLERR);
      }
    }
    else
    {
      /*
        If transaction_registry exists in the 'mysql' database,
         we should dump the table structure. But we cannot
         call get_table_structure() here as 'LOCK TABLES' query got executed
         above on the session and that 'LOCK TABLES' query does not contain
         'transaction_registry'. Hence mark the existence of the table here and
         after 'UNLOCK TABLES' query is executed on the session, get the table
         structure from server and dump it in the file.
      */
      if (using_mysql_db && !cmp_table(table, "transaction_registry"))
        transaction_registry_table_exists= 1;
    }
  }

  if (opt_single_transaction)
  {
    verbose_msg("-- Releasing savepoint...\n");
    if (mysql_query_with_error_report(mysql, 0, "RELEASE SAVEPOINT sp"))
      DBUG_RETURN(1);
  }

  if (opt_events)
  {
    DBUG_PRINT("info", ("Dumping events for database %s", database));
    with_backticks([&] { return dump_events_for_db(database); });
  }
  if (opt_routines)
  {
    DBUG_PRINT("info", ("Dumping routines for database %s", database));
    with_backticks([&] { return dump_routines_for_db(database); });
  }
  if (lock_tables)
    (void) mysql_query_with_error_report(mysql, 0, "UNLOCK TABLES");
  if (using_mysql_db)
  {
    if (transaction_registry_table_exists)
    {
       char table_type[NAME_LEN];
       char ignore_flag;
      if (get_table_structure("transaction_registry",
                              database, table_type, &ignore_flag, NULL) <= 0)
        verbose_msg("-- Warning: get_table_structure() failed with some internal "
                    "error for 'transaction_registry' table\n");
    }
  }
  if (opt_xml)
  {
    fputs("</database>\n", md_result_file);
    check_io(md_result_file);
  }
  if (flush_privileges && using_mysql_db)
  {
    fprintf(md_result_file,"\n--\n-- Flush Grant Tables \n--\n");
    fprintf(md_result_file,"\nFLUSH PRIVILEGES;\n");
  }
  DBUG_RETURN(0);
} /* dump_all_tables_in_db */


/*
   dump structure of views of database

   SYNOPSIS
     dump_all_views_in_db()
     database  database name

  RETURN
    0 OK
    1 ERROR
*/

static my_bool dump_all_views_in_db(char *database)
{
  char *table;
  uint numrows;
  char table_buff[NAME_LEN*2+3];
  char hash_key[2*NAME_LEN+2];  /* "db.tablename" */
  char *afterdot;

  afterdot= strnmov(hash_key, database, NAME_LEN);
  *afterdot++= '.';

  if (init_dumping(database, init_dumping_views))
    return 1;
  if (opt_xml)
    print_xml_tag(md_result_file, "", "\n", "database", "name=", database, NullS);
  if (lock_tables)
  {
    DYNAMIC_STRING query;
    init_dynamic_string_checked(&query, "LOCK TABLES ", 256, 1024);
    for (numrows= 0 ; (table= getTableName(1, DUMP_TABLE_TABLE)); )
    {
      char *end= strnmov(afterdot, table, NAME_LEN);
      if (include_table((uchar*) hash_key,end - hash_key))
      {
        numrows++;
        dynstr_append_checked(&query, quote_name(table, table_buff, 1));
        dynstr_append_checked(&query, " READ LOCAL,");
      }
    }
    if (numrows && mysql_real_query(mysql, query.str, (ulong)query.length-1))
      DB_error(mysql, "when using LOCK TABLES");
            /* We shall continue here, if --force was given */
    dynstr_free(&query);
  }
  if (flush_logs)
  {
    if (mysql_refresh(mysql, REFRESH_LOG))
      DB_error(mysql, "when doing refresh");
           /* We shall continue here, if --force was given */
    else
      verbose_msg("-- dump_all_views_in_db : logs flushed successfully!\n");
  }
  while ((table= getTableName(0, DUMP_TABLE_TABLE)))
  {
    char *end= strnmov(afterdot, table, NAME_LEN);
    if (include_table((uchar*) hash_key, end - hash_key))
      get_view_structure(table, database);
  }
  if (opt_xml)
  {
    fputs("</database>\n", md_result_file);
    check_io(md_result_file);
  }
  if (lock_tables)
    (void) mysql_query_with_error_report(mysql, 0, "UNLOCK TABLES");
  return 0;
} /* dump_all_tables_in_db */


/*
  See get_actual_table_name. Used to retrieve the correct table name
  from the database schema.
*/
static char *get_actual_table_name_helper(const char *old_table_name,
                                          my_bool case_sensitive,
                                          MEM_ROOT *root)
{
  char *name= 0;
  MYSQL_RES  *table_res;
  MYSQL_ROW  row;
  char query[50 + 2*NAME_LEN];
  char show_name_buff[FN_REFLEN];
  DBUG_ENTER("get_actual_table_name_helper");

  /* Check memory for quote_for_like() */
  DBUG_ASSERT(2*sizeof(old_table_name) < sizeof(show_name_buff));

  if (case_sensitive)
  {
    DBUG_PRINT("info", ("case sensitive search"));
    my_snprintf(query, sizeof(query),
                "SELECT table_name FROM INFORMATION_SCHEMA.TABLES "
                "WHERE table_schema = DATABASE() AND table_name = %s",
                quote_for_equal(old_table_name, show_name_buff));
  }
  else
  {
    DBUG_PRINT("info", ("case insensitive search"));
    my_snprintf(query, sizeof(query), "SHOW TABLES LIKE %s",
                quote_for_like(old_table_name, show_name_buff));
  }

  if (mysql_query_with_error_report(mysql, 0, query))
    return NullS;

  if ((table_res= mysql_store_result(mysql)))
  {
    my_ulonglong num_rows= mysql_num_rows(table_res);
    if (num_rows > 0)
    {
      ulong *lengths;
      /*
        Return first row
        TODO: Return all matching rows
      */
      row= mysql_fetch_row(table_res);
      lengths= mysql_fetch_lengths(table_res);
      name= strmake_root(root, row[0], lengths[0]);
    }
    mysql_free_result(table_res);
  }
  DBUG_PRINT("exit", ("new_table_name: %s", name));
  DBUG_RETURN(name);
}

/*
  get_actual_table_name -- executes a SELECT .. FROM I_S.tables to check
  if the table name given on the command line matches the one in the database.
  If the table is not found, it falls back to a slower SHOW TABLES LIKE '%s' to
  get the actual table name from the server.

  We do this because the table name given on the command line may be a
  different case (e.g.  T1 vs t1), but checking this takes a long time
  when there are many tables present.

  RETURN
    pointer to the table name
    0 if error
*/

static char *get_actual_table_name(const char *old_table_name,
                                   int lower_case_table_names,
                                   MEM_ROOT *root)
{
  char *name= 0;
  DBUG_ENTER("get_actual_table_name");

  name= get_actual_table_name_helper(old_table_name, TRUE, root);
  if (!name && !lower_case_table_names)
    name= get_actual_table_name_helper(old_table_name, FALSE, root);
  DBUG_RETURN(name);
}

/*
  Retrieve the value for the server system variable lower_case_table_names.

  RETURN
    0 case sensitive.
    > 0 case insensitive
*/
static int get_sys_var_lower_case_table_names()
{
  int lower_case_table_names = 0;
  MYSQL_RES  *table_res;
  MYSQL_ROW  row;
  const char *show_var_query = "SHOW VARIABLES LIKE 'lower_case_table_names'";
  if (mysql_query_with_error_report(mysql, &table_res, show_var_query))
    return 0; /* In case of error, assume default value of 0 */

  if ((row= mysql_fetch_row(table_res)))
  {
    lower_case_table_names= atoi(row[1]);
    mysql_free_result(table_res);
  }
  if (!row)
    mysql_free_result(table_res);
  return lower_case_table_names;
}



static int dump_selected_tables(char *db, char **table_names, int tables)
{
  char table_buff[NAME_LEN*2+3], table_type[NAME_LEN];
  DYNAMIC_STRING lock_tables_query;
  char **dump_tables, **pos, **end;
  int lower_case_table_names;
  DBUG_ENTER("dump_selected_tables");

  if (init_dumping(db, init_dumping_tables))
    DBUG_RETURN(1);

  if (opt_dir)
    ensure_out_dir_exists(db);

  init_alloc_root(PSI_NOT_INSTRUMENTED, &glob_root, 8192, 0, MYF(0));
  if (!(dump_tables= pos= (char**) alloc_root(&glob_root,
                                              tables * sizeof(char *))))
     die(EX_EOM, "alloc_root failure.");

  /* Figure out how to compare table names. */
  lower_case_table_names = get_sys_var_lower_case_table_names();

  init_dynamic_string_checked(&lock_tables_query, "LOCK TABLES ", 256, 1024);
  for (; tables > 0 ; tables-- , table_names++)
  {
    /* the table name passed on commandline may be wrong case */
    if ((*pos= get_actual_table_name(*table_names, lower_case_table_names,
                                     &glob_root)))
    {
      /* Add found table name to lock_tables_query */
      if (lock_tables)
      {
        dynstr_append_checked(&lock_tables_query, quote_name(*pos, table_buff, 1));
        dynstr_append_checked(&lock_tables_query, " READ LOCAL,");
      }
      pos++;
    }
    else
    {
      if (!ignore_errors)
      {
        dynstr_free(&lock_tables_query);
        free_root(&glob_root, MYF(0));
      }
      maybe_die(EX_ILLEGAL_TABLE, "Couldn't find table: \"%s\"", *table_names);
      /* We shall continue here, if --force was given */
    }
  }
  end= pos;

  /* Can't LOCK TABLES in I_S / P_S, so don't try. */
  if (lock_tables && !is_IS_or_PS(db))
  {
    if (mysql_real_query(mysql, lock_tables_query.str,
                         (ulong)lock_tables_query.length-1))
    {
      if (!ignore_errors)
      {
        dynstr_free(&lock_tables_query);
        free_root(&glob_root, MYF(0));
      }
      DB_error(mysql, "when doing LOCK TABLES");
       /* We shall continue here, if --force was given */
    }
  }
  dynstr_free(&lock_tables_query);
  if (flush_logs)
  {
    if (mysql_refresh(mysql, REFRESH_LOG))
    {
      if (!ignore_errors)
        free_root(&glob_root, MYF(0));
      DB_error(mysql, "when doing refresh");
    }
     /* We shall continue here, if --force was given */
    else
      verbose_msg("-- dump_selected_tables : logs flushed successfully!\n");
  }
  if (opt_xml)
    print_xml_tag(md_result_file, "", "\n", "database", "name=", db, NullS);


  /* obtain dump of routines (procs/functions) */
  if (opt_routines)
  {
    DBUG_PRINT("info", ("Dumping routines for database %s", db));
    with_backticks([&] { return dump_routines_for_db(db); });
  }

  if (opt_single_transaction)
  {
    verbose_msg("-- Setting savepoint...\n");
    if (mysql_query_with_error_report(mysql, 0, "SAVEPOINT sp"))
    {
      free_root(&glob_root, MYF(0));
      DBUG_RETURN(1);
    }
  }

  if (mysql_get_server_version(mysql) >= FIRST_SEQUENCE_VERSION)
  {
    /* Dump Sequence first */
    for (pos= dump_tables; pos < end; pos++)
    {
      DBUG_PRINT("info",("Dumping sequence(?) %s", *pos));
      if (check_if_ignore_table(*pos, table_type) & IGNORE_SEQUENCE_TABLE)
        get_sequence_structure(*pos, db);
    }
  }
  /* Dump each selected table */
  for (pos= dump_tables; pos < end; pos++)
  {
    if (check_if_ignore_table(*pos, table_type) & IGNORE_SEQUENCE_TABLE)
      continue;
    DBUG_PRINT("info",("Dumping table %s", *pos));
    dump_table(*pos, db, NULL, 0);
    if (opt_dump_triggers)
    {
      if (with_backticks([&] { return dump_triggers_for_table(*pos, db); }))
      {
        if (multi_file_output)
          my_fclose(md_result_file, MYF(MY_WME));
        if (!ignore_errors)
          free_root(&glob_root, MYF(0));
        maybe_exit(EX_MYSQLERR);
      }
    }

    /**
      ROLLBACK TO SAVEPOINT in --single-transaction mode to release metadata
      lock on table which was already dumped. This allows to avoid blocking
      concurrent DDL on this table without sacrificing correctness, as we
      won't access table second time and dumps created by --single-transaction
      mode have validity point at the start of transaction anyway.
      Note that this doesn't make --single-transaction mode with concurrent
      DDL safe in general case. It just improves situation for people for whom
      it might be working.
    */
    if (opt_single_transaction)
    {
      verbose_msg("-- Rolling back to savepoint sp...\n");
      if (mysql_query_with_error_report(mysql, 0, "ROLLBACK TO SAVEPOINT sp"))
      {
        if (!ignore_errors)
          free_root(&glob_root, MYF(0));
        maybe_exit(EX_MYSQLERR);
      }
    }
  }

  if (opt_single_transaction)
  {
    verbose_msg("-- Releasing savepoint...\n");
    if (mysql_query_with_error_report(mysql, 0, "RELEASE SAVEPOINT sp"))
    {
      free_root(&glob_root, MYF(0));
      DBUG_RETURN(1);
    }
  }

  /* Dump each selected view */
  if (seen_views)
  {
    for (pos= dump_tables; pos < end; pos++)
      get_view_structure(*pos, db);
  }
  if (opt_events)
  {
    DBUG_PRINT("info", ("Dumping events for database %s", db));
    with_backticks([&] { return dump_events_for_db(db); });
  }
  free_root(&glob_root, MYF(0));
  if (opt_xml)
  {
    fputs("</database>\n", md_result_file);
    check_io(md_result_file);
  }
  if (lock_tables)
    (void) mysql_query_with_error_report(mysql, 0, "UNLOCK TABLES");
  DBUG_RETURN(0);
} /* dump_selected_tables */


const char fmt_gtid_pos[]= "%sSET GLOBAL gtid_slave_pos='%s';\n";

static int do_show_master_status(MYSQL *mysql_con, int consistent_binlog_pos,
                                 int have_mariadb_gtid, int use_gtid,
                                 char *set_gtid_pos,
                                 size_t set_gtid_pos_size)
{
  MYSQL_ROW row;
  MYSQL_RES *UNINIT_VAR(master);
  char binlog_pos_file[FN_REFLEN];
  char binlog_pos_offset[LONGLONG_LEN+1];
  char gtid_pos[MAX_GTID_LENGTH];
  char *file, *offset;
  const char *comment_prefix=
    (opt_master_data == MYSQL_OPT_MASTER_DATA_COMMENTED_SQL) ? "-- " : "";

  if (consistent_binlog_pos)
  {
    if(!check_consistent_binlog_pos(binlog_pos_file, binlog_pos_offset))
      return 1;
    file= binlog_pos_file;
    offset= binlog_pos_offset;
    if (have_mariadb_gtid &&
        get_binlog_gtid_pos(binlog_pos_file, binlog_pos_offset, gtid_pos))
      return 1;
  }
  else
  {
    if (mysql_query_with_retry(mysql_con, &master,
                               "SHOW MASTER STATUS",
                               "SHOW BINARY LOG STATUS"))
      return 1;

    row= mysql_fetch_row(master);
    if (row && row[0] && row[1])
    {
      file= row[0];
      offset= row[1];
    }
    else
    {
      mysql_free_result(master);
      if (!ignore_errors)
      {
        /* SHOW MASTER STATUS reports nothing and --force is not enabled */
        fprintf(stderr, "%s: Error: Binlogging on server not active\n",
                my_progname_short);
        maybe_exit(EX_MYSQLERR);
        return 1;
      }
      else
      {
        return 0;
      }
    }

    if (have_mariadb_gtid && get_gtid_pos(gtid_pos, 1))
    {
      mysql_free_result(master);
      return 1;
    }

  }

  /* gtid */
  if (have_mariadb_gtid)
  {
    if (use_gtid)
    {
      fprintf(md_result_file,
              "%sCHANGE MASTER TO MASTER_USE_GTID=slave_pos;\n",
              comment_prefix);
      /*
        When --gtid is specified defer print of SET gtid_slave_pos until
        after its placeholder table is guaranteed to have been dumped.
      */
      print_comment(md_result_file, 0,
                    "\n-- A corresponding to the above master-data "
                    "CHANGE-MASTER settings to the slave gtid state is printed "
                    "later in the file.\n");
    }
    snprintf(set_gtid_pos, set_gtid_pos_size, fmt_gtid_pos,
             (!use_gtid ? "-- " : comment_prefix), gtid_pos);
  }

  /* SHOW MASTER STATUS reports file and position */
  print_comment(md_result_file, 0,
                "\n--\n-- Alternately, following is the position of the binary "
                "logging from SHOW MASTER STATUS at point of backup."
                "\n-- Use this when creating a slave of the master server "
                "where the backup was made."
                "\n-- The new server will be connecting to the master server "
                "where the backup was taken."
                "\n--\n\n");
  fprintf(md_result_file,
          "%sCHANGE MASTER TO MASTER_LOG_FILE='%s', MASTER_LOG_POS=%s;\n",
          (use_gtid ? "-- " : comment_prefix), file, offset);
  if (have_mariadb_gtid && !use_gtid)
    print_comment(md_result_file, 0,
                  "\n-- A corresponding to the above master-data CHANGE-MASTER "
                  "settings to the slave gtid state is printed as comments "
                  "later in the file.\n");
  check_io(md_result_file);

  if (!consistent_binlog_pos)
    mysql_free_result(master);

  return 0;
}

static int do_stop_slave_sql(MYSQL *mysql_con)
{
  MYSQL_ROW row;
  // do_stop_slave_sql() should only be called once
  DBUG_ASSERT(!slave_status_res);

  // 11.6 and above
  switch (mysql_query_with_error_report(mysql_con, &slave_status_res,
      "SELECT Connection_name FROM information_schema.SLAVE_STATUS"
      // If the slave's SQL thread is not running, we don't stop (or start) it.
      " WHERE Slave_SQL_Running <> 'No'", true
  )) {
  default: // placing `default` at top and `-1` at bottom for readable chaining
    return 1;
  case 0:
    have_info_schema_slave_status= true;
    slave_status_indices= {0, /* unused */ -1,
      // these are actually for the separate query in do_show_slave_status()
      1, 2, 3, 4};
    break;
  case -1:
    have_info_schema_slave_status= false;
    // Between 10.0 and 11.5 inclusive
    switch (mysql_query_with_error_report(mysql_con, &slave_status_res,
      "SHOW ALL SLAVES STATUS", true
    )) {
    default:
      return 1;
    case 0:
      slave_status_indices= {0, 13, 3, 5, 11, 23};
      break;
    case -1:
      // MySQL 8.0.22 and above
      if (mysql_query_with_error_report(mysql_con, &slave_status_res,
      "SHOW REPLICA STATUS"
      ))
        return 1;
      slave_status_indices= {55, 11, 1, 3, 9, 21};
    }
  }

  // Loop over all slaves
  while ((row= mysql_fetch_row(slave_status_res)))
  {
    if ((have_info_schema_slave_status ||
        strcmp(row[slave_status_indices.slave_sql_running], "No")))
    {
      char query[39 + NAME_CHAR_LEN]; // sizeof(snprintf)
      if (likely(have_for_channel))
      {
        // 10.7+ or MySQL
        snprintf(query, sizeof(query),
          "STOP REPLICA SQL_THREAD FOR CHANNEL '%.*s'",
          NAME_CHAR_LEN, row[slave_status_indices.connection_name]);
        switch (mysql_query_with_error_report(mysql_con, nullptr, query, true)) {
        default:
          return 1;
        case 0:
          continue;
        case -1:; // fall-through to `!have_for_channel`
        }
      }
      // Between 10.0 and 10.6 inclusive
      have_for_channel= false;
      snprintf(query, sizeof(query), "STOP SLAVE '%.*s' SQL_THREAD",
        NAME_CHAR_LEN, row[slave_status_indices.connection_name]);
      if (mysql_query_with_error_report(mysql_con, nullptr, query))
        return 1;
    }
  }
  return(0);
}

static int add_stop_slave(void)
{
  if (opt_comments)
    fprintf(md_result_file,
            "\n--\n-- stop slave statement to make a recovery dump)\n--\n\n");
  fprintf(md_result_file, "STOP ALL SLAVES;\n");
  return(0);
}

static int add_slave_statements(void)
{
  if (opt_comments)
    fprintf(md_result_file,
            "\n--\n-- start slave statement to make a recovery dump)\n--\n\n");
  fprintf(md_result_file, "START ALL SLAVES;\n");
  return(0);
}

static int do_show_slave_status(MYSQL *mysql_con, int have_mariadb_gtid,
                                int use_gtid, char *set_gtid_pos,
                                size_t set_gtid_pos_size)
{
  MYSQL_RES *slave;
  MYSQL_ROW row;
  const char *comment_prefix=
    (opt_slave_data == MYSQL_OPT_SLAVE_DATA_COMMENTED_SQL) ? "-- " : "";
  const char *gtid_comment_prefix= (use_gtid ? comment_prefix : "-- ");
  const char *nogtid_comment_prefix= (!use_gtid ? comment_prefix : "-- ");
  char name_buff[FN_REFLEN*2+3];

  if (have_info_schema_slave_status)
  {
    if (mysql_query_with_error_report(mysql_con, &slave,
      "SELECT Connection_name, Master_Host, Master_Port, Relay_Master_Log_File,"
      " Exec_Master_Log_Pos FROM information_schema.SLAVE_STATUS"
    ))
    {
      if (!ignore_errors)
        // Query fails and --force is not enabled
        fprintf(stderr, "%s: Error: Slave not set up\n", my_progname_short);
      mysql_free_result(slave);
      return 1;
    }
  }
  else
  {
    // Reuse the SHOW ALL SLAVES STATUS results from do_stop_slave_sql()
    mysql_data_seek(slave_status_res, 0);
    slave= slave_status_res;
  }

  if (have_mariadb_gtid)
  {
    char gtid_pos[MAX_GTID_LENGTH];
    if (get_gtid_pos(gtid_pos, false))
    {
      if (have_info_schema_slave_status)
        mysql_free_result(slave);
      return 1;
    }
    snprintf(set_gtid_pos, set_gtid_pos_size,
             fmt_gtid_pos, gtid_comment_prefix, gtid_pos);
  }

  print_comment(md_result_file, 0,
    "\n-- The following is the replication SQL position "
      "taken from SHOW SLAVE STATUS at the time of backup.\n"
    "-- Use this position when creating a clone or replacement "
      "server from where the backup was taken."
    "\n-- This new server will connects to the same master server(s).\n--\n"
    // defer print similarly to do_show_master_status()
      "-- The slave GTID position corresponding to the below "
        "CHANGE-MASTER settings is printed later in the file.\n"
  );
  if (use_gtid)
    print_comment(md_result_file, 0,
                  "-- Use only the MASTER_USE_GTID=slave_pos or "
                  "MASTER_LOG_FILE/MASTER_LOG_POS in the statements below."
                  "\n\n");

  while ((row= mysql_fetch_row(slave)))
  {
    if (use_gtid)
      fprintf(md_result_file,
        "%sCHANGE MASTER %s TO MASTER_USE_GTID=slave_pos;\n",
        gtid_comment_prefix,
        quote_for_equal(row[slave_status_indices.connection_name], name_buff));
    fprintf(md_result_file, "%sCHANGE MASTER %s TO ",
      nogtid_comment_prefix,
      quote_for_equal(row[slave_status_indices.connection_name], name_buff));
    if (opt_include_master_host_port)
      fprintf(md_result_file, "MASTER_HOST=%s, MASTER_PORT=%llu, ",
        quote_for_equal(row[slave_status_indices.master_host], name_buff),
        atoll(row[slave_status_indices.master_port]));
    fprintf(md_result_file, "MASTER_LOG_FILE=%s, MASTER_LOG_POS=%llu;\n",
      quote_for_equal(row[slave_status_indices.relay_master_log_file],
                      name_buff),
      atoll(row[slave_status_indices.exec_master_log_pos]));
    check_io(md_result_file);
  }

  if (have_info_schema_slave_status)
    mysql_free_result(slave);
  fprintf(md_result_file, "\n");
  return 0;
}

static int do_start_slave_sql(MYSQL *mysql_con)
{
  MYSQL_ROW row;
  int error= 0;
  DBUG_ENTER("do_start_slave_sql");

  /*
    do_start_slave_sql() should normally be called
    sometime after do_stop_slave_sql() succeeds
  */
  if (!slave_status_res)
    DBUG_RETURN(error);
  mysql_data_seek(slave_status_res, 0);
  /*
    If SLAVE_SQL was not running but is now,
    we start it anyway to warn the unexpected state change.
  */
  while ((row= mysql_fetch_row(slave_status_res)))
  {
    char query[40 + NAME_CHAR_LEN]; // sizeof(snprintf)
    snprintf(query, sizeof(query),
    likely(have_for_channel) ? "START REPLICA SQL_THREAD FOR CHANNEL '%.*s'" :
        "START SLAVE '%.*s' SQL_THREAD",
      NAME_CHAR_LEN, row[slave_status_indices.connection_name]);
    if ((have_info_schema_slave_status ||
         strcmp(row[slave_status_indices.slave_sql_running], "No")
        ) && mysql_query_with_error_report(mysql_con, nullptr, query))
    {
      fprintf(stderr, "%s: Error: Unable to start slave '%s'\n",
              my_progname_short, row[0]);
      error= 1;
    }
  }
  DBUG_RETURN(error);
}



static int do_flush_tables_read_lock(MYSQL *mysql_con)
{
  /*
    We do first a FLUSH TABLES. If a long update is running, the FLUSH TABLES
    will wait but will not stall the whole mysqld, and when the long update is
    done the FLUSH TABLES WITH READ LOCK will start and succeed quickly. So,
    FLUSH TABLES is to lower the probability of a stage where both mysqldump
    and most client connections are stalled. Of course, if a second long
    update starts between the two FLUSHes, we have that bad stall.

    We use the LOCAL option, as we do not want the FLUSH TABLES replicated to
    other servers.
  */
  return
    ( mysql_query_with_error_report(mysql_con, 0,
                                    "FLUSH LOCAL TABLES") ||
      mysql_query_with_error_report(mysql_con, 0,
                                    "FLUSH TABLES WITH READ LOCK") );
}


static int do_unlock_tables(MYSQL *mysql_con)
{
  return mysql_query_with_error_report(mysql_con, 0, "UNLOCK TABLES");
}

static int get_bin_log_name(MYSQL *mysql_con,
                            char* buff_log_name, uint buff_len)
{
  MYSQL_RES *res;
  MYSQL_ROW row;

  if (mysql_query_with_retry(mysql_con, &res,
                             "SHOW MASTER STATUS",
                             "SHOW BINARY LOG STATUS"))
    return 1;

  if (!(row= mysql_fetch_row(res)))
  {
    mysql_free_result(res);
    return 1;
  }
  /*
    Only one row is returned, and the first column is the name of the
    active log.
  */
  strmake(buff_log_name, row[0], buff_len - 1);

  mysql_free_result(res);
  return 0;
}

static int purge_bin_logs_to(MYSQL *mysql_con, char* log_name)
{
  DYNAMIC_STRING str;
  int err;
  init_dynamic_string_checked(&str, "PURGE BINARY LOGS TO '", 1024, 1024);
  dynstr_append_checked(&str, log_name);
  dynstr_append_checked(&str, "'");
  err = mysql_query_with_error_report(mysql_con, 0, str.str);
  dynstr_free(&str);
  return err;
}


static int start_transaction(MYSQL *mysql_con)
{
  verbose_msg("-- Starting transaction...\n");
  /*
    We want the first consistent read to be used for all tables to dump so we
    need the REPEATABLE READ level (not anything lower, for example READ
    COMMITTED would give one new consistent read per dumped table).
  */
  return (mysql_query_with_error_report(mysql_con, 0,
                                        "SET SESSION TRANSACTION ISOLATION "
                                        "LEVEL REPEATABLE READ") ||
          mysql_query_with_error_report(mysql_con, 0,
                                        "START TRANSACTION "
                                        "WITH CONSISTENT SNAPSHOT"));
}


static ulong find_set(TYPELIB *lib, const char *x, size_t length,
                      char **err_pos, uint *err_len)
{
  const char *end= x + length;
  ulong found= 0;
  int find;
  char buff[255];

  *err_pos= 0;                  /* No error yet */
  while (end > x && my_isspace(charset_info, end[-1]))
    end--;

  *err_len= 0;
  if (x != end)
  {
    const char *start= x;
    for (;;)
    {
      const char *pos= start;
      uint var_len;

      for (; pos != end && *pos != ','; pos++) ;
      var_len= (uint) (pos - start);
      strmake(buff, start, MY_MIN(sizeof(buff) - 1, var_len));
      find= find_type(buff, lib, FIND_TYPE_BASIC);
      if (find <= 0)
      {
        *err_pos= (char*) start;
        *err_len= var_len;
      }
      else
        found|= 1UL << (find - 1);
      if (pos == end)
        break;
      start= pos + 1;
    }
  }
  return found;
}


/*
  SYNOPSIS

  Check if we the table is one of the table types that should be ignored:
  MRG_ISAM, MRG_MYISAM, if opt_delayed, if that table supports delayed inserts.
  If the table should be altogether ignored, it returns a TRUE, FALSE if it
  should not be ignored. If the user has selected to use INSERT DELAYED, it
  sets the value of the bool pointer supports_delayed_inserts to 0 if not
  supported, 1 if it is supported.

  ARGS

    check_if_ignore_table()
    table_name                  Table name to check
    table_type                  Type of table

  GLOBAL VARIABLES
    mysql                       MySQL connection
    verbose                     Write warning messages

  RETURN
    char (bit value)            See IGNORE_ values at top
*/

char check_if_ignore_table(const char *table_name, char *table_type)
{
  char result= IGNORE_NONE;
  char buff[FN_REFLEN+80], show_name_buff[FN_REFLEN];
  MYSQL_RES *res= NULL;
  MYSQL_ROW row;
  DBUG_ENTER("check_if_ignore_table");

  /* Check memory for quote_for_like() */
  DBUG_ASSERT(2*sizeof(table_name) < sizeof(show_name_buff));
  my_snprintf(buff, sizeof(buff),
              "SELECT engine, table_type FROM INFORMATION_SCHEMA.TABLES "
              "WHERE table_schema = DATABASE() AND table_name = %s",
              quote_for_equal(table_name, show_name_buff));
  if (mysql_query_with_error_report(mysql, &res, buff))
  {
    if (mysql_errno(mysql) != ER_PARSE_ERROR)
    {                                   /* If old MySQL version */
      verbose_msg("-- Warning: Couldn't get status information for "
                  "table %s (%s)\n", table_name, mysql_error(mysql));
      DBUG_RETURN(result);                       /* assume table is ok */
    }
  }
  if (!(row= mysql_fetch_row(res)))
  {
    fprintf(stderr,
            "Error: Couldn't read status information for table %s (%s)\n",
            table_name, mysql_error(mysql));
    mysql_free_result(res);
    DBUG_RETURN(result);                         /* assume table is ok */
  }
  if (!(row[0]))
    strmake(table_type, "VIEW", NAME_LEN-1);
  else
  {
    /*
      If the table type matches any of these, we do support delayed inserts.
      Note: we do not want to skip dumping this table if if is not one of
      these types, but we do want to use delayed inserts in the dump if
      the table type is _NOT_ one of these types
    */
    strmake(table_type, row[0], NAME_LEN-1);
    if (opt_delayed)
    {
      if (strcmp(table_type,"MyISAM") &&
          strcmp(table_type,"ISAM") &&
          strcmp(table_type,"ARCHIVE") &&
          strcmp(table_type,"HEAP") &&
          strcmp(table_type,"MEMORY"))
        result= IGNORE_INSERT_DELAYED;
    }
    if (!strcmp(row[1],"SEQUENCE"))
      result|= IGNORE_SEQUENCE_TABLE;

    if (!strcmp(table_type, "S3"))
       result|= IGNORE_S3_TABLE;

    /*
      If these two types, we do want to skip dumping the table
    */
    if (!opt_no_data && opt_no_data_med)
    {
      /* MySQL reports MRG_MYISAM */
      char med[]= " " MED_ENGINES ",", type[NAME_LEN];
      strmake_buf(type, table_type);
      my_caseup_str_8bit(&my_charset_latin1, med);
      my_caseup_str_8bit(&my_charset_latin1, type);
      const char *found= strstr(med, type);
      if (found && found[-1] == ' ' && found[strlen(type)] == ',')
        result= IGNORE_DATA;
    }
  }
  mysql_free_result(res);
  DBUG_RETURN(result);
}


/*
  Get string of comma-separated primary key field names

  SYNOPSIS
    char *primary_key_fields(const char *table_name)
    RETURNS     pointer to allocated buffer (must be freed by caller)
    table_name  quoted table name

  DESCRIPTION
    Use SHOW KEYS FROM table_name, allocate a buffer to hold the
    field names, and then build that string and return the pointer
    to that buffer.

    Returns NULL if there is no PRIMARY or UNIQUE key on the table,
    or if there is some failure.  It is better to continue to dump
    the table unsorted, rather than exit without dumping the data.
*/

static char *primary_key_fields(const char *table_name)
{
  MYSQL_RES  *res= NULL;
  MYSQL_ROW  row;
  /* SHOW KEYS FROM + table name * 2 (escaped) + 2 quotes + \0 */
  char show_keys_buff[15 + NAME_LEN * 2 + 3];
  size_t result_length= 0;
  char *result= 0;
  char buff[NAME_LEN * 2 + 3];
  char *quoted_field;

  my_snprintf(show_keys_buff, sizeof(show_keys_buff),
              "SHOW KEYS FROM %s", table_name);
  if (mysql_query(mysql, show_keys_buff) ||
      !(res= mysql_store_result(mysql)))
  {
    fprintf(stderr, "Warning: Couldn't read keys from table %s;"
            " records are NOT sorted (%s)\n",
            table_name, mysql_error(mysql));
    /* Don't exit, because it's better to print out unsorted records */
    goto cleanup;
  }

  /*
   * Figure out the length of the ORDER BY clause result.
   * Note that SHOW KEYS is ordered:  a PRIMARY key is always the first
   * row, and UNIQUE keys come before others.  So we only need to check
   * the first key, not all keys.
   */
  if ((row= mysql_fetch_row(res)) && atoi(row[1]) == 0)
  {
    /* Key is unique */
    do
    {
      quoted_field= quote_name(row[4], buff, 0);
      result_length+= strlen(quoted_field) + 1; /* + 1 for ',' or \0 */
    } while ((row= mysql_fetch_row(res)) && atoi(row[3]) > 1);
  }

  /* Build the ORDER BY clause result */
  if (result_length)
  {
    char *end;
    /* result (terminating \0 is already in result_length) */
    result= (char *)my_malloc(PSI_NOT_INSTRUMENTED, result_length + 10, MYF(MY_WME));
    if (!result)
    {
      fprintf(stderr, "Error: Not enough memory to store ORDER BY clause\n");
      goto cleanup;
    }
    mysql_data_seek(res, 0);
    row= mysql_fetch_row(res);
    quoted_field= quote_name(row[4], buff, 0);
    end= strmov(result, quoted_field);
    while ((row= mysql_fetch_row(res)) && atoi(row[3]) > 1)
    {
      quoted_field= quote_name(row[4], buff, 0);
      end= strxmov(end, ",", quoted_field, NullS);
    }
  }

cleanup:
  if (res)
    mysql_free_result(res);

  return result;
}


/*
  Getting VIEW structure

  SYNOPSIS
    get_view_structure()
    table   view name
    db      db name

  RETURN
    0 OK
    1 ERROR
*/

static my_bool get_view_structure(char *table, char* db)
{
  MYSQL_RES  *table_res;
  MYSQL_ROW  row;
  MYSQL_FIELD *field;
  char       *result_table, *opt_quoted_table;
  char       table_buff[NAME_LEN*2+3];
  char       table_buff2[NAME_LEN*2+3];
  char       temp_buff[NAME_LEN*2 + 3], temp_buff2[NAME_LEN*2 + 3];
  char       query[QUERY_LENGTH];
  FILE       *sql_file= md_result_file;
  DBUG_ENTER("get_view_structure");

  if (opt_no_create_info) /* Don't write table creation info */
    DBUG_RETURN(0);

  verbose_msg("-- Retrieving view structure for table %s...\n", table);

#ifdef NOT_REALLY_USED_YET
  dynstr_append_checked(&insert_pat, "SET SQL_QUOTE_SHOW_CREATE=");
  dynstr_append_checked(&insert_pat, (opt_quoted || opt_keywords)? "1":"0");
#endif

  result_table=     quote_name(table, table_buff, 1);
  opt_quoted_table= quote_name(table, table_buff2, 0);

  if (switch_character_set_results(mysql, "binary"))
    DBUG_RETURN(1);

  my_snprintf(query, sizeof(query), "SHOW CREATE TABLE %s", result_table);

  if (mysql_query_with_error_report(mysql, &table_res, query))
  {
    switch_character_set_results(mysql, default_charset);
    DBUG_RETURN(0);
  }

  /* Check if this is a view */
  field= mysql_fetch_field_direct(table_res, 0);
  if (strcmp(field->name, "View") != 0)
  {
    mysql_free_result(table_res);
    switch_character_set_results(mysql, default_charset);
    verbose_msg("-- It's base table, skipped\n");
    DBUG_RETURN(0);
  }

  /* If requested, open separate .sql file for this view */
  if (multi_file_output)
  {
    if (!(sql_file= open_sql_file_for_table(db, table, O_WRONLY)))
    {
      mysql_free_result(table_res);
      DBUG_RETURN(1);
    }
    write_header(sql_file, db);
  }

  print_comment(sql_file, 0,
                "\n--\n-- Final view structure for view %s\n--\n\n",
                fix_for_comment(result_table));

  /* View might not exist if this view was dumped with --tab. */
  fprintf(sql_file, "DROP VIEW IF EXISTS %s;\n", opt_quoted_table);

  my_snprintf(query, sizeof(query),
              "SELECT CHARACTER_SET_CLIENT, COLLATION_CONNECTION "
              "FROM information_schema.views "
              "WHERE table_name=%s AND table_schema=%s",
              quote_for_equal(table, temp_buff2),
              quote_for_equal(db, temp_buff));

  if (mysql_query(mysql, query))
  {
    /*
      Use the raw output from SHOW CREATE TABLE if
       information_schema query fails.
     */
    row= mysql_fetch_row(table_res);
    fprintf(sql_file, "%s;\n", row[1]);
    check_io(sql_file);
    mysql_free_result(table_res);
  }
  else
  {
    ulong *lengths;
    DYNAMIC_STRING ds_view;

    /* Save the result of SHOW CREATE TABLE in ds_view */
    row= mysql_fetch_row(table_res);
    lengths= mysql_fetch_lengths(table_res);
    init_dynamic_string_checked(&ds_view, row[1], lengths[1] + 1, 1024);
    mysql_free_result(table_res);

    /* Get the result from "select ... information_schema" */
    if (!(table_res= mysql_store_result(mysql)) ||
        !(row= mysql_fetch_row(table_res)))
    {
      if (table_res)
        mysql_free_result(table_res);
      dynstr_free(&ds_view);
      DB_error(mysql, "when trying to save the result of SHOW CREATE TABLE in ds_view.");
      DBUG_RETURN(1);
    }

    /* Dump view structure to file */

    fprintf(sql_file,
            "%sSET @saved_cs_client          = @@character_set_client%s;\n"
            "%sSET @saved_cs_results         = @@character_set_results%s;\n"
            "%sSET @saved_col_connection     = @@collation_connection%s;\n"
            "%sSET character_set_client      = %s%s;\n"
            "%sSET character_set_results     = %s%s;\n"
            "%sSET collation_connection      = %s%s;\n",
            comment_40101,
            comment_end,
            comment_40101,
            comment_end,
            comment_40101,
            comment_end,
            comment_40101,
            (const char *) row[0],
            comment_end,
            comment_40101,
            (const char *) row[0],
            comment_end,
            comment_40101,
            (const char *) row[1],
            comment_end);
    fprintf(sql_file, "%s;\n", (const char *) ds_view.str);
    fprintf(sql_file,
            "%sSET character_set_client      = @saved_cs_client%s;\n"
            "%sSET character_set_results     = @saved_cs_results%s;\n"
            "%sSET collation_connection      = @saved_col_connection%s;\n",
            comment_40101,
            comment_end,
            comment_40101,
            comment_end,
            comment_40101,
            comment_end);

    check_io(sql_file);
    mysql_free_result(table_res);
    dynstr_free(&ds_view);
  }

  switch_character_set_results(mysql, default_charset);

  /* If a separate .sql file was opened, close it now */
  if (sql_file != md_result_file)
  {
    fputs("\n", sql_file);
    write_footer(sql_file);
    my_fclose(sql_file, MYF(MY_WME));
  }
  DBUG_RETURN(0);
}

/*
  The following functions are wrappers for the dynamic string functions
  and if they fail, the wrappers will terminate the current process.
*/

#define DYNAMIC_STR_ERROR_MSG "Couldn't perform DYNAMIC_STRING operation"

static void init_dynamic_string_checked(DYNAMIC_STRING *str, const char *init_str,
			    size_t init_alloc, size_t alloc_increment)
{
  if (init_dynamic_string(str, init_str, init_alloc, alloc_increment))
    die(EX_MYSQLERR, DYNAMIC_STR_ERROR_MSG);
}

static void dynstr_append_checked(DYNAMIC_STRING* dest, const char* src)
{
  if (dynstr_append(dest, src))
    die(EX_MYSQLERR, DYNAMIC_STR_ERROR_MSG);
}

static void dynstr_set_checked(DYNAMIC_STRING *str, const char *init_str)
{
  if (dynstr_set(str, init_str))
    die(EX_MYSQLERR, DYNAMIC_STR_ERROR_MSG);
}

static void dynstr_append_mem_checked(DYNAMIC_STRING *str, const char *append,
			  uint length)
{
  if (dynstr_append_mem(str, append, length))
    die(EX_MYSQLERR, DYNAMIC_STR_ERROR_MSG);
}

static void dynstr_realloc_checked(DYNAMIC_STRING *str, ulong additional_size)
{
  if (dynstr_realloc(str, additional_size))
    die(EX_MYSQLERR, DYNAMIC_STR_ERROR_MSG);
}

#define MAX_POOL_CONNECTIONS 256
static void init_connection_pool(uint n_connections)
{
  MYSQL *conn[MAX_POOL_CONNECTIONS];

  if (n_connections > array_elements(conn))
    die(EX_USAGE, "Too many connections");

  for (uint i= 0; i < n_connections; i++)
  {
    MYSQL *c= connect_to_db(current_host, current_user, opt_password);
    if (!c)
    {
      for (uint j= 0; j < i; j++)
        mysql_close(conn[j]);
      die(EX_MYSQLERR, "Error during connection to DB");
    }
    conn[i]= c;
  }
  connection_pool.init(conn, n_connections);
}

/*
  Fix permissions and ownership of given directory to be the same
  as the root output directory.

  The function is used for newly created database directories,
  together with --dir option

  This function is not thread-safe, nor does it need to be, because
  it is called from the main thread only.

  chmod/chown errors are ignored after the first one, with a warning printed,
  so it is really the best effort attempt. We might see an error later
  if the server can't write into the directory, and this will be the
  real error.

  On Windows, this function does nothing, because the permissions are
  inherited from the parent directory anyway.

  @param dirpath  Directory path
*/
static void fix_permissions_and_owner(const char *dirpath)
{
#ifndef _WIN32
  // Permissions and ownership of output directory (--dir)
  static struct stat  st_out_dir;

  static bool fix_perms= true; // Try fixing permission bits
  static bool fix_ownership_uid= true; // Try fixing user+group ownership
  static bool fix_ownership_gid= false; // Try fixing group ownership only

  static bool first_time= true;
  if (first_time)
  {
    /* Find out permissions and ownership of output directory */
    first_time= false;
    if (stat(opt_dir, &st_out_dir) != 0)
    {
      die(EX_CONSCHECK, "Error: cannot stat output directory %s, errno %d",
          opt_dir, errno);
    }
  }

  /* Change permissions to be the same as for the output directory*/
  if (fix_perms &&
      chmod(dirpath, st_out_dir.st_mode & (S_IRWXU|S_IRWXG|S_IRWXO)))
  {
    fprintf(stderr,
        "Warning: cannot set permissions on directory %s, errno %d\n",
        dirpath, errno);
    fix_perms= false;
  }

  /*
    Change ownership to be the same as backup root dir.
    If user can't be changed, try changing owner group only.
  */
  if (fix_ownership_uid &&
          chown(dirpath, st_out_dir.st_uid, st_out_dir.st_gid))
  {
    // No warning, error is expected, unless current user is root.
    fix_ownership_uid= false;
    fix_ownership_gid= true;
  }

  if (fix_ownership_gid && chown(dirpath, -1, st_out_dir.st_gid))
  {
    if (!(st_out_dir.st_mode & S_IWOTH))
    {
      /* Only warn if directory is not world-writable (group ownership
         matters more in this case), to avoid spamming stderr.*/
      fprintf(stderr,
              "Warning: cannot set group ownership on directory %s, errno %d\n",
              dirpath, errno);
    }
    fix_ownership_gid= false;
  }
#endif
}

/*
  If --dir option is in use, ensure that output directory for given db
  exists.
*/
static void ensure_out_dir_exists(const char *db)
{
  DBUG_ASSERT(opt_dir);
  char outdir[FN_REFLEN];
  format_fs_safe_output_dir(db, outdir, sizeof(outdir));
  struct stat st;
  if (stat(outdir, &st) == 0)
  {
    if (st.st_mode & S_IFDIR)
      return;
    die(EX_CONSCHECK, "Error: path '%s' exists, but it is not a directory",
        outdir);
  }
  if (my_mkdir(outdir, 0777, MYF(MY_WME)))
    die(EX_MYSQLERR, "Error creating directory %s", outdir);
  fix_permissions_and_owner(outdir);
}


/**
  Print earlier prepared SET @@global.gtid_slave_pos.

  @param set_gtid_pos[in]  formatted sql set statement
**/
static void do_print_set_gtid_slave_pos(const char *set_gtid_pos,
                                        my_bool is_master_data)
{
  DBUG_ASSERT(opt_master_data || opt_slave_data);
  if (is_master_data)
  {
    print_comment(md_result_file, 0,
                  "\n-- The deferred gtid setting for slave corresponding to "
                  "the master-data CHANGE-MASTER follows\n");
    print_comment(md_result_file, 0,
                  "\n-- Preferably use GTID to start replication from GTID "
                  "position:\n\n");
  }
  else
  {
    print_comment(md_result_file, 0,
                  "\n-- The deferred gtid setting for slave corresponding to "
                  "the dump-slave CHANGE-MASTER follows\n");
    print_comment(md_result_file, 0,
                  "-- GTID position to start replication:\n");
  }
  fprintf(md_result_file, "%s", set_gtid_pos);
}

void dump_tables_for_database_wild(const char *db,
                                   int n_patterns, char **patterns)
{
  int num;
  int number_of_tables= 0;
  MYSQL_ROW row;
  char *buff, quoted_buf[NAME_LEN*2+3];
  MYSQL_RES *dbinfo;
  char **tables_to_dump;
  /* dbcopy - unquoted db; */
  char dbcopy[2 * NAME_LEN + 30];
  char hash_key[2*NAME_LEN+2];  /* "db.tablename" */
  char *afterdot;
  size_t len;
  size_t buff_size= 108 + (NAME_LEN + 30)*n_patterns;

  DBUG_ENTER("dump_tables_for_database_wild");
  DBUG_ASSERT(n_patterns > 0);


  if (*db == '`')
  {
    len= strlen(db);
    memcpy(dbcopy, db + 1, len - 2);
    dbcopy[len - 2] = 0;
  }
  else
  {
    strncpy(dbcopy, db, NAME_LEN + 1);
  }

  afterdot= strmov(hash_key, dbcopy);
  *afterdot++= '.';

  if (!(buff=(char*) my_malloc(PSI_NOT_INSTRUMENTED, buff_size, MYF(MY_WME))))
    die(EX_MYSQLERR, "Couldn't allocate memory");

  len= my_snprintf(buff, buff_size,
              "SELECT table_name FROM INFORMATION_SCHEMA.TABLES"
              " WHERE table_schema=%s", quote_for_equal(dbcopy, quoted_buf));

  mysql_real_escape_string(mysql, quoted_buf,
                           patterns[0], (ulong)strlen(patterns[0]));

  len+= my_snprintf(buff+len, buff_size,
              " AND (table_name LIKE '%s'", quoted_buf);

  for (num=1; num<n_patterns; num++)
  {
    mysql_real_escape_string(mysql, quoted_buf,
                             patterns[num], (ulong)strlen(patterns[num]));
    len+= my_snprintf(buff+len, buff_size-len,
                      " OR table_name LIKE '%s'", quoted_buf);
  }

  my_snprintf(buff+len, buff_size-len, ") ORDER BY table_name");

  if(mysql_query_with_error_report(mysql, &dbinfo, buff))
  {
    fprintf(stderr,
            "%s: Error: '%s' when trying to find tables satisfying pattern\n",
            my_progname_short, mysql_error(mysql));
    goto free_buf_and_exit;
  }
  if (!(tables_to_dump= (char **) my_malloc(
            PSI_NOT_INSTRUMENTED,
            (dbinfo->row_count + (int) 1) * sizeof(char *), MYF(MY_WME))))
    die(EX_MYSQLERR, "Couldn't allocate memory");
  while ((row= mysql_fetch_row(dbinfo)))
  {
    char *end= strmov(afterdot, row[0]);
    if (include_table((uchar*) hash_key,end - hash_key))
    {
      tables_to_dump[number_of_tables++]= row[0];
    }
  }
  tables_to_dump[number_of_tables]= NULL;
  if (number_of_tables > 0)
  {
    if (!opt_alltspcs && !opt_notspcs)
      dump_tablespaces_for_tables(dbcopy, tables_to_dump, number_of_tables);
    dump_selected_tables(dbcopy, tables_to_dump, number_of_tables);
  }
  mysql_free_result(dbinfo);
  my_free(tables_to_dump);

free_buf_and_exit:
  my_free(buff);
  DBUG_VOID_RETURN;
}


/* pattern should be unquoted */
void dump_databases_wild(int n_patterns, char **db_patterns)
{
  MYSQL_RES *dbinfo;
  char *qwe_buff;
  size_t qwe_buff_size= (NAME_LEN + 30)*n_patterns + 40;
  size_t qwe_len;
  MYSQL_ROW row;
  int i;
  char **databases_to_dump;
  DBUG_ENTER("dump_databases_wild");
  DBUG_ASSERT(n_patterns > 0);

  if (!(qwe_buff= (char *) my_malloc(PSI_NOT_INSTRUMENTED,
                                     qwe_buff_size, MYF(MY_WME))))
    die(EX_MYSQLERR, "Couldn't allocate memory");


  qwe_len= my_snprintf(qwe_buff, qwe_buff_size,
                       "SHOW DATABASES WHERE Database LIKE '%s'", db_patterns[0]);
  for (i=1; i<n_patterns; i++)
    qwe_len+= my_snprintf(qwe_buff + qwe_len, qwe_buff_size-qwe_len,
                          " OR Database LIKE '%s'", db_patterns[i]);
  if (mysql_query_with_error_report(mysql, &dbinfo, qwe_buff))
  {
    fprintf(stderr,
       "%s: Error: '%s' when trying to find databases satisfying pattern\n",
       my_progname_short, mysql_error(mysql));
    goto free_buf_and_exit;
  }

  if (!(databases_to_dump= (char **) my_malloc(
            PSI_NOT_INSTRUMENTED,
            (dbinfo->row_count + (int) 1) * sizeof(char *), MYF(MY_WME))))
    die(EX_MYSQLERR, "Couldn't allocate memory");

  i= 0;
  while ((row= mysql_fetch_row(dbinfo)))
  {
    if (is_IS_or_PS(row[0]) || is_SyS(row[0]) || !include_database(row[0]))
      continue;

    databases_to_dump[i++]= row[0];
  }

  if (i == 0)  /* No database found to dump. */
  {
    fprintf(stderr, "%s: Error: no databases matching the ", my_progname_short);

    if (n_patterns > 1)
    {
      fprintf(stderr, "patterns ['%s'", db_patterns[0]);
      for (i=1; i<n_patterns-1; i++)
        fprintf(stderr, ", '%s'", db_patterns[i]);
      fprintf(stderr, ", '%s']", db_patterns[i]);
    }
    else
      fprintf(stderr, "pattern '%s'", db_patterns[0]);

    fprintf(stderr, " found.\n");
    goto free_result_and_exit;
  }

  databases_to_dump[i]= NULL;
  if (!opt_alltspcs && !opt_notspcs)
    dump_tablespaces_for_databases(databases_to_dump);
  dump_databases(databases_to_dump);

free_result_and_exit:
  my_free(databases_to_dump);
  mysql_free_result(dbinfo);
free_buf_and_exit:
  my_free(qwe_buff);
  DBUG_VOID_RETURN;
}


int main(int argc, char **argv)
{
  char bin_log_name[FN_REFLEN];
  int exit_code;
  int consistent_binlog_pos= 0;
  int have_mariadb_gtid= 0;
  /*
    to hold SET @@global.gtid_slave_pos which is deferred to print
    until the function epilogue.
  */
  char master_set_gtid_pos[3 + sizeof(fmt_gtid_pos) + MAX_GTID_LENGTH]= {0};
  char slave_set_gtid_pos[3 + sizeof(fmt_gtid_pos) + MAX_GTID_LENGTH]= {0};
  MY_INIT(argv[0]);

  sf_leaking_memory=1; /* don't report memory leaks on early exits */
  compatible_mode_normal_str[0]= 0;
  default_charset= (char *)mysql_universal_client_charset;

  exit_code= get_options(&argc, &argv);
  if (exit_code)
  {
    free_resources();
    exit(exit_code);
  }
  sf_leaking_memory=0; /* from now on we cleanup properly */

  if (opt_compatible_mode)
  {
    comment_40101= "/*!40101 ";
    comment_end= " */";
  }

  /*
    Disable comments in xml mode if 'comments' option is not explicitly used.
  */
  if (opt_xml && !opt_comments_used)
    opt_comments= 0;

  if (log_error_file)
  {
    if(!(stderror_file= freopen(log_error_file, "a+", stderr)))
    {
      free_resources();
      exit(EX_MYSQLERR);
    }
  }

  mysql= connect_to_db(current_host, current_user, opt_password);
  if (!mysql)
  {
    free_resources();
    exit(EX_MYSQLERR);
  }
  set_source_dialect();
  if (!multi_file_output)
  {
    write_header(md_result_file, *argv);
    if (opt_parallel)
    {
      verbose_msg("-- Warning: ignoring --parallel setting, it currently only "
                  "works together with --tab\n");
      opt_parallel= 0;
    }
  }
  else if (opt_parallel)
    init_connection_pool(opt_parallel);

  /* Check if the server support multi source */
  have_mariadb_gtid= mariadb_at_least(100000);

  if (opt_slave_data && do_stop_slave_sql(mysql))
    goto err;

  if (opt_single_transaction && opt_master_data)
  {
    /* See if we can avoid FLUSH TABLES WITH READ LOCK (MariaDB 5.3+). */
    consistent_binlog_pos= check_consistent_binlog_pos(NULL, NULL);
  }

  if ((opt_lock_all_tables || (opt_master_data && !consistent_binlog_pos) ||
       (opt_single_transaction && flush_logs)) &&
      do_flush_tables_read_lock(mysql))
    goto err;

  /*
    Flush logs before starting transaction since
    this causes implicit commit starting mysql-5.5.
  */
  if (opt_lock_all_tables || opt_master_data ||
      (opt_single_transaction && flush_logs) ||
      opt_delete_master_logs)
  {
    if (flush_logs || opt_delete_master_logs)
    {
      if (mysql_refresh(mysql, REFRESH_LOG))
      {
        fprintf(stderr,
                "Flush logs or delete master logs failure in server \n");
        first_error= EX_MYSQLERR;
        goto err;
      }
      verbose_msg("-- main : logs flushed successfully!\n");
    }

    /* Not anymore! That would not be sensible. */
    flush_logs= 0;
  }

  if (opt_delete_master_logs)
  {
    if (get_bin_log_name(mysql, bin_log_name, sizeof(bin_log_name)))
      goto err;
  }

  if (opt_single_transaction)
  {
    if (start_transaction(mysql))
      goto err;
    connection_pool.for_each_connection([](MYSQL *c) {
      if (start_transaction(c))
        maybe_die(EX_MYSQLERR, "Failed to start transaction on connection ID %lu", mysql->thread_id);
    });
  }

  /* Add 'STOP SLAVE to beginning of dump */
  if (opt_slave_apply && add_stop_slave())
    goto err;

  if (opt_master_data && do_show_master_status(mysql, consistent_binlog_pos,
                                               have_mariadb_gtid,
                                               opt_use_gtid,
                                               master_set_gtid_pos,
                                               sizeof(master_set_gtid_pos)))
    goto err;
  if (opt_slave_data && do_show_slave_status(mysql,
                                             have_mariadb_gtid,
                                             opt_use_gtid,
                                             slave_set_gtid_pos,
                                             sizeof(slave_set_gtid_pos)))
    goto err;
  if (opt_single_transaction && do_unlock_tables(mysql)) /* unlock but no commit! */
    goto err;

  if (opt_alltspcs)
    dump_all_tablespaces();

  if (extended_insert)
    init_dynamic_string_checked(&extended_row, "", 1024, 1024);

  if (opt_alldbs)
  {
    if (!opt_alltspcs && !opt_notspcs)
      dump_all_tablespaces();
    dump_all_databases();
  }
  else
  {
    // Check all arguments meet length condition. Currently database and table
    // names are limited to NAME_LEN bytes and stack-based buffers assumes
    // that escaped name will be not longer than NAME_LEN*2 + 2 bytes long.
    int argument;
    for (argument= 0; argument < argc; argument++)
    {
      size_t argument_length= strlen(argv[argument]);
      if (argument_length > NAME_LEN)
      {
        die(EX_CONSCHECK, "[ERROR] Argument '%s' is too long, it cannot be "
          "name for any table or database.\n", argv[argument]);
      }
    }

    if (opt_wildcards &&(opt_databases || argc > 1))
    {
      if (argc > 1 && !opt_databases)
        /* One database, tables matching the wildcard. */
        dump_tables_for_database_wild(argv[0], argc-1, argv+1);
      else if (argc > 0)
        /* Databases matching the wildcards. */
        dump_databases_wild(argc, argv);
      else
        die(EX_CONSCHECK,
            "Incorrect usage of patterns \n");
    }
    else
    {
      if (argc > 1 && !opt_databases)
      {
        /* Only one database and selected table(s) */
        if (!opt_alltspcs && !opt_notspcs)
          dump_tablespaces_for_tables(*argv, (argv + 1), (argc - 1));
        dump_selected_tables(*argv, (argv + 1), (argc - 1));
      }
      else if (argc > 0)
      {
        /* One or more databases, all tables */
        if (!opt_alltspcs && !opt_notspcs)
          dump_tablespaces_for_databases(argv);
        dump_databases(argv);
      }
    }
  }

  if ((opt_system & OPT_SYSTEM_PLUGINS) && dump_all_plugins() && !first_error)
    first_error= EX_MYSQLERR;

  if ((opt_system & OPT_SYSTEM_USERS) &&
      dump_accounts() && !first_error)
    first_error= EX_MYSQLERR;

  if ((opt_system & OPT_SYSTEM_UDFS) && dump_all_udfs() && !first_error)
    first_error= EX_MYSQLERR;

  if ((opt_system & OPT_SYSTEM_SERVERS) && dump_all_servers() && !first_error)
    first_error= EX_MYSQLERR;

  /* These must be last as they explicitly change the current database to mysql */
  if ((opt_system & OPT_SYSTEM_STATS) && dump_all_stats() && !first_error)
    first_error= EX_MYSQLERR;

  if ((opt_system & OPT_SYSTEM_TIMEZONES) && dump_all_timezones() && !first_error)
    first_error= EX_MYSQLERR;

  if (opt_master_data && master_set_gtid_pos[0])
    do_print_set_gtid_slave_pos(master_set_gtid_pos, TRUE);
  if (opt_slave_data && slave_set_gtid_pos[0])
    do_print_set_gtid_slave_pos(slave_set_gtid_pos, FALSE);

  if (opt_galera_info && dump_galera_info(mysql)) goto err;

  /* add 'START SLAVE' to end of dump */
  if (opt_slave_apply && add_slave_statements())
    goto err;

  /* ensure dumped data flushed */
  if (md_result_file && fflush(md_result_file))
  {
    if (!first_error)
      first_error= EX_MYSQLERR;
    goto err;
  }
  /* everything successful, purge the old logs files */
  if (opt_delete_master_logs && purge_bin_logs_to(mysql, bin_log_name))
    goto err;

  /* wait for outstanding asynchronous queries */
  connection_pool.wait_all();

  /*
    No reason to explicitly COMMIT the transaction, neither to explicitly
    UNLOCK TABLES: these will be automatically be done by the server when we
    disconnect now. Saves some code here, some network trips, adds nothing to
    server.
  */
err:
  /* if --dump-slave , start the slave sql thread */
  if (opt_slave_data)
    do_start_slave_sql(mysql);

  dbDisconnect(current_host);
  if (!multi_file_output)
    write_footer(md_result_file);
  free_resources();

  if (stderror_file)
    fclose(stderror_file);

  return(first_error);
} /* main */

static int dump_galera_info(MYSQL *mysql_con)
{
  MYSQL_RES *wsrep_on_res;
  MYSQL_ROW wsrep_on_row;
  my_bool wsrep_on = FALSE;
  char *wsrep_on_val = NULL;

  // Galera information exists only if this node is part of cluster
  if (mysql_query_with_error_report(mysql_con, &wsrep_on_res,
                                    "SHOW VARIABLES LIKE 'wsrep_on'"))
    return 1;

  wsrep_on_row = mysql_fetch_row(wsrep_on_res);
  wsrep_on_val = wsrep_on_row ? (char *)wsrep_on_row[1] : NULL;
  wsrep_on = (wsrep_on_val && strcmp(wsrep_on_val, "OFF")) ? TRUE : FALSE;
  mysql_free_result(wsrep_on_res);

  if (wsrep_on)
  {
    MYSQL_RES *wsrep_checkpoint_res;
    MYSQL_ROW wsrep_checkpoint_row;
    char *wsrep_checkpoint_val = NULL;

    if (mysql_query_with_error_report(mysql_con, &wsrep_checkpoint_res,
                                      "SHOW STATUS LIKE 'wsrep_checkpoint_position'"))
      return 1;

    wsrep_checkpoint_row = mysql_fetch_row(wsrep_checkpoint_res);
    wsrep_checkpoint_val = wsrep_checkpoint_row ? (char *)wsrep_checkpoint_row[1] : NULL;

    if (wsrep_checkpoint_val)
    {
      fprintf(md_result_file,
              "SET GLOBAL wsrep_start_position = '%s';\n",
              wsrep_checkpoint_val);

    }
    mysql_free_result(wsrep_checkpoint_res);
  }

  return 0;
}
