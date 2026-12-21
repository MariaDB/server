/* Copyright (c) 2024, MariaDB

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1335 USA */

/**
  @file extra/mariadb_frm.cc
  FRM file parser utility - extracts table structure from .frm files
*/

#include "mariadb.h"

#include "my_sys.h"
#include "mysql_com.h"
#include "m_ctype.h"
#include "field.h"
#include "sql_class.h"
#include "sql_show.h"
#include "table_cache.h"
#include "sql_table.h"
#include "sql_plugin.h"
#include "mysqld.h"
#include "frm_mocks.h"
#ifdef WITH_WSREP
#include "wsrep_server_state.h"
#endif
#include <memory>
#include <functional>

static bool debug_enabled= false;

#define DEBUG(fmt, ...)                                                       \
  do                                                                          \
  {                                                                           \
    if (debug_enabled)                                                        \
    {                                                                         \
      fprintf(stderr, "DEBUG: " fmt, ##__VA_ARGS__);                          \
      fflush(stderr);                                                         \
    }                                                                         \
  } while (0)

static int init_thread_environment()
{
  mysql_mutex_init(key_LOCK_start_thread, &LOCK_start_thread,
                   MY_MUTEX_INIT_FAST);
  mysql_mutex_init(key_LOCK_status, &LOCK_status, MY_MUTEX_INIT_FAST);
  mysql_mutex_init(key_LOCK_global_system_variables,
                   &LOCK_global_system_variables, MY_MUTEX_INIT_FAST);
  mysql_mutex_init(key_LOCK_user_conn, &LOCK_user_conn, MY_MUTEX_INIT_FAST);
  mysql_mutex_init(key_LOCK_thread_id, &LOCK_thread_id, MY_MUTEX_INIT_FAST);
  mysql_cond_init(key_COND_start_thread, &COND_start_thread, nullptr);

  return 0;
}

static int mysql_init_variables()
{
  auto &gv= global_system_variables;
  gv.character_set_client= &my_charset_utf8mb3_general_ci;
  gv.collation_connection= &my_charset_utf8mb3_general_ci;
  gv.collation_database= &my_charset_utf8mb3_general_ci;
  gv.character_set_results= &my_charset_utf8mb3_general_ci;
  gv.character_set_filesystem= &my_charset_bin;
  return 0;
}

static int init_early_variables()
{
  sf_leaking_memory= 1;
  mysqld_server_started= mysqld_server_initialized= 0;
  default_charset_info= &my_charset_utf8mb3_general_ci;
  return 0;
}

static int init_character_sets()
{
  if (!charsets_dir)
    charsets_dir= "";
  CHARSET_INFO *cs= get_charset_by_csname("utf8mb3", MY_CS_PRIMARY, MYF(0));
  if (!cs)
    cs= &my_charset_utf8mb3_general_ci;
  system_charset_info= cs;
  files_charset_info= cs;
  national_charset_info= cs;
  table_alias_charset= &my_charset_bin;
  character_set_filesystem= &my_charset_bin;
  default_charset_info= cs;
  return 0;
}

static int init_plugin_system_complete(char *progname)
{
  plugin_mutex_init();
  my_rnd_init(&sql_rand, static_cast<ulong>(server_start_time),
              static_cast<ulong>(server_start_time) / 2);

  int plugin_argc= 1;
  char *plugin_argv[]= {progname, nullptr};
  if (plugin_init(&plugin_argc, plugin_argv, PLUGIN_INIT_SKIP_PLUGIN_TABLE))
    return 1;

  LEX_CSTRING mock_name= {STRING_WITH_LEN("FRM_MOCK")};
  plugin_ref mock_ref=
      my_plugin_lock_by_name(nullptr, &mock_name, MYSQL_STORAGE_ENGINE_PLUGIN);
  if (!mock_ref)
    return 1;

  global_system_variables.table_plugin= mock_ref;
  global_system_variables.tmp_table_plugin= mock_ref;
  plugins_are_initialized= true;

  return 0;
}
/**
  Initialize THD structure
*/
static THD *create_minimal_thd(char *thread_stack)
{
  THD *thd= new THD(1, false);

  thd->thread_stack= thread_stack;
  thd->set_psi(nullptr);

  thd->push_internal_handler(new Turn_errors_to_warnings_handler());
  LEX *lex= thd->lex;
  lex_start(thd);
  thd->variables.sql_mode= 0;

  thd->variables.sql_mode|= MODE_NO_ENGINE_SUBSTITUTION;
  thd->variables.option_bits|= OPTION_QUOTE_SHOW_CREATE;
  thd->variables.old_behavior= 0;
  thd->variables.collation_server= default_charset_info;

  strncpy(thd->security_ctx->priv_user, "root",
          sizeof(thd->security_ctx->priv_user) - 1);
  thd->security_ctx->priv_user[sizeof(thd->security_ctx->priv_user) - 1]= '\0';
  strncpy(thd->security_ctx->priv_host, "localhost",
          sizeof(thd->security_ctx->priv_host) - 1);
  thd->security_ctx->priv_host[sizeof(thd->security_ctx->priv_host) - 1]= '\0';
  thd->security_ctx->host_or_ip= "localhost";

  thd->stmt_arena= thd;
  thd->set_stmt_da(new Diagnostics_area(false));
  // for geometric types
  bzero(&thd->status_var, sizeof(thd->status_var));
  bzero(&thd->org_status_var, sizeof(thd->org_status_var));
  thd->status_var.flush_status_time= my_time(0);

  lex->sql_command= SQLCOM_SHOW_CREATE;
  lex->create_info.init();

  return thd;
}

static int init_sql_functions()
{
  if (item_create_init())
    return 1;
  return 0;
}

static void cleanup_sql_functions() { item_create_cleanup(); }

/**
  Read FRM file into memory
*/
static uchar *read_frm_file(const char *filename, size_t *length)
{
  File file;
  MY_STAT stat_info{};
  uchar *buffer= nullptr;

  if (my_stat(filename, &stat_info, MYF(0)) == nullptr)
  {
    DEBUG("Error: Cannot stat file '%s': %s\n", filename, strerror(errno));
    return nullptr;
  }

  *length= stat_info.st_size;

  if (!(buffer= static_cast<uchar *>(
            my_malloc(PSI_NOT_INSTRUMENTED, *length, MYF(MY_WME)))))
  {
    DEBUG("Error: Cannot allocate memory for FRM file\n");
    return nullptr;
  }

  if ((file= mysql_file_open(key_file_frm, filename, O_RDONLY | O_SHARE,
                             MYF(0))) < 0)
  {
    DEBUG("Error: Cannot open file '%s': %s\n", filename, strerror(errno));
    my_free(buffer);
    return nullptr;
  }

  if (mysql_file_read(file, buffer, *length, MYF(MY_NABP)))
  {
    DEBUG("Error: Cannot read file '%s': %s\n", filename, strerror(errno));
    my_free(buffer);
    mysql_file_close(file, MYF(0));
    return nullptr;
  }

  mysql_file_close(file, MYF(0));
  return buffer;
}

/**
  Map legacy DB type to engine name
*/
static const char *
get_engine_name_from_legacy_type(enum legacy_db_type db_type)
{
  switch (db_type)
  {
  case DB_TYPE_MYISAM:
    return "MyISAM";
  case DB_TYPE_INNODB:
    return "InnoDB";
  case DB_TYPE_ARIA:
    return "Aria";
  case DB_TYPE_ARCHIVE_DB:
    return "ARCHIVE";
  case DB_TYPE_CSV_DB:
    return "CSV";
  case DB_TYPE_HEAP:
    return "MEMORY";
  case DB_TYPE_BLACKHOLE_DB:
    return "BLACKHOLE";
  case DB_TYPE_FEDERATED_DB:
    return "FEDERATED";
  case DB_TYPE_MRG_MYISAM:
    return "MRG_MyISAM";
  case DB_TYPE_PARTITION_DB:
    return "partition";
  case DB_TYPE_SEQUENCE:
    return "SEQUENCE";
  case DB_TYPE_S3:
    return "S3";
  default:
    return "UNKNOWN";
  }
}

/**
  Extract database and table name from FRM file path
*/
static bool extract_db_table_names(const char *frm_path, LEX_CSTRING *db_name,
                                   LEX_CSTRING *table_name)
{
  char *path_copy, *db_start, *table_start, *frm_ext;

  if (!((path_copy= my_strdup(PSI_NOT_INSTRUMENTED, frm_path, MYF(MY_WME)))))
    return true;

  if (!((frm_ext= strstr(path_copy, ".frm"))))
  {
    my_free(path_copy);
    return true;
  }
  *frm_ext= '\0';

  table_start= strrchr(path_copy, '/');
  if (!table_start)
    table_start= strrchr(path_copy, '\\');

  if (!table_start)
  {
    table_name->str= my_strdup(PSI_NOT_INSTRUMENTED, path_copy, MYF(MY_WME));
    table_name->length= strlen(table_name->str);
    db_name->str= my_strdup(PSI_NOT_INSTRUMENTED, "test", MYF(MY_WME));
    db_name->length= 4;
    my_free(path_copy);
    return false;
  }

  *table_start= '\0';
  table_start++;

  db_start= strrchr(path_copy, '/');
  if (!db_start)
    db_start= strrchr(path_copy, '\\');

  if (!db_start)
    db_start= path_copy;
  else
    db_start++;

  table_name->str= my_strdup(PSI_NOT_INSTRUMENTED, table_start, MYF(MY_WME));
  table_name->length= strlen(table_name->str);
  db_name->str= my_strdup(PSI_NOT_INSTRUMENTED, db_start, MYF(MY_WME));
  db_name->length= strlen(db_name->str);

  my_free(path_copy);
  return false;
}

/**
  Parse FRM file and create TABLE_SHARE and TABLE structures
*/
static int parse_frm_file(THD *fake_thd, const char *frm_path)
{
  DEBUG("Entering parse_frm_file\n");

  // Stack-allocated structures
  TABLE_LIST table_list;
  TABLE_SHARE share{};
  TABLE table{};
  TDC_element tdc{};
  tdc.ref_count= 1;
  size_t frm_length= 0;
  uchar *frm_data_raw;
  LEX_CSTRING db_name{}, table_name{};
  int open_result, show_result;
  legacy_db_type real_engine_type;

  DEBUG("table_list initialized\n");
  DEBUG("About to read FRM file: %s\n", frm_path);

  // Read FRM file with smart pointer
  frm_data_raw= read_frm_file(frm_path, &frm_length);
  if (!frm_data_raw)
  {
    DEBUG("Failed to read FRM file\n");
    return 1;
  }

  // Use unique_ptr with my_free directly as deleter
  std::unique_ptr<uchar, decltype(&my_free)> frm_data(frm_data_raw, my_free);

  if (extract_db_table_names(frm_path, &db_name, &table_name))
  {
    DEBUG("Error: Cannot extract database and table names from path\n");
    return 1;
  }

  std::unique_ptr<char, decltype(&my_free)> db_name_ptr(
      const_cast<char *>(db_name.str), my_free);
  std::unique_ptr<char, decltype(&my_free)> table_name_ptr(
      const_cast<char *>(table_name.str), my_free);
  table_list.init_one_table(&db_name, &table_name, &table_name, TL_READ);

  DEBUG("Names extracted - db: %.*s, table: %.*s\n",
        static_cast<int>(db_name.length), db_name.str, (int) table_name.length,
        table_name.str);

  DEBUG("Initializing stack-allocated TABLE_SHARE\n");

  mysql_mutex_init(0, &share.LOCK_share, MY_MUTEX_INIT_FAST);

  share.db.str= db_name.str;
  share.db.length= db_name.length;
  share.table_name.str= table_name.str;
  share.table_name.length= table_name.length;
  share.tdc= &tdc;

  init_alloc_root(PSI_NOT_INSTRUMENTED, &share.mem_root, 1024, 0, MYF(0));

  fake_thd->lex->sql_command= SQLCOM_SHOW_CREATE;
  strncpy(fake_thd->security_ctx->priv_user, "root",
          sizeof(fake_thd->security_ctx->priv_user) - 1);
  fake_thd->security_ctx
      ->priv_user[sizeof(fake_thd->security_ctx->priv_user) - 1]= '\0';

  DEBUG("About to call init_from_binary_frm_image\n");
  size_t key_length= db_name.length + 1 + table_name.length + 1;
  if (auto key_buff=
          static_cast<char *>(alloc_root(&share.mem_root, key_length)))
  {
    memcpy(key_buff, db_name.str, db_name.length);
    key_buff[db_name.length]= '\0';
    memcpy(key_buff + db_name.length + 1, table_name.str, table_name.length);
    key_buff[db_name.length + 1 + table_name.length]= '\0';

    share.table_cache_key.str= key_buff;
    share.table_cache_key.length= key_length;
  }
  char path_buff[512];
  snprintf(path_buff, sizeof(path_buff), "%s/%s", db_name.str, table_name.str);
  if (auto norm_path= static_cast<char *>(
          alloc_root(&share.mem_root, strlen(path_buff) + 1)))
  {
    strcpy(norm_path, path_buff);
    share.normalized_path.str= norm_path;
    share.normalized_path.length= strlen(norm_path);
  }

  share.path= share.normalized_path;
  share.table_category= TABLE_CATEGORY_USER;
  share.tmp_table= NO_TMP_TABLE;
  share.db_plugin= nullptr;
  share.no_replicate= true;

  share.field= nullptr;
  share.fields= 0;
  THD *saved_current_thd= current_thd;
  set_current_thd(fake_thd);

  auto cleanup_mem_root= [&]() { free_root(&share.mem_root, MYF(0)); };
  std::unique_ptr<void, std::function<void(void *)>> mem_root_cleanup(
      &share.mem_root, [&](void *) { cleanup_mem_root(); });

  int parse_error= share.init_from_binary_frm_image(
      fake_thd, false, frm_data.get(), frm_length, nullptr, 0, true);
  set_current_thd(saved_current_thd);

  if (parse_error != 0)
  {
    DEBUG("Error: Cannot parse FRM file - init_from_binary_frm_image failed "
          "with error %d: %s\n",
          my_errno, strerror(my_errno));
    return 1;
  }

  if (!share.frm_engine_name.str)
  {
    real_engine_type= static_cast<enum legacy_db_type>((uint) frm_data.get()[3]);
    const char *real_engine_name=
        get_engine_name_from_legacy_type(real_engine_type);
    share.frm_engine_name.str=
        strmake_root(&share.mem_root, real_engine_name, strlen(real_engine_name));
    share.frm_engine_name.length= strlen(real_engine_name);
  }

  DEBUG("init_from_binary_frm_image completed successfully\n");

  set_current_thd(fake_thd);
  open_result=
      open_table_from_share(fake_thd, &share, &table_name, 0,
                            EXTRA_RECORD, 0, &table, false, nullptr, true);
  if (open_result)
  {
    DEBUG("Error: open_table_from_share failed with error %d\n", open_result);
    return open_result;
  }

  table.s= &share;
  table.in_use= fake_thd;

  table_list.table_name= Lex_ident_table(table_name);
  table_list.db= Lex_ident_db(db_name);
  table_list.alias= Lex_ident_table(table_name);
  table_list.table= &table;

  String ddl_buffer;
  show_result= show_create_table(fake_thd, &table_list, &ddl_buffer, nullptr,
                                 WITHOUT_DB_NAME);
  if (show_result)
  {
    DEBUG("Error: show_create_table failed with error %d\n", show_result);
    return show_result;
  }
  printf("%s\n", ddl_buffer.c_ptr());

  set_current_thd(saved_current_thd);
  return 0;
}

void cleanup()
{
  /*
    Do not explicitly delete type_handler_data here.  In SAFEMALLOC debug
    builds (SAFEMALLOC + SAFE_MUTEX), the Dynamic_array buffers inside
    Type_handler_data interact with the safemalloc heap-tracking linked
    list in a way that produces heap corruption ("corrupted size vs.
    prev_size") when free() is called on the st_irem metadata block.
    This is a side-effect of the partial initialisation environment of
    mariadb-frm (mocked hooks, no full server plugin/PSI init).
    Since mariadb-frm is a short-lived CLI tool, we leave the object
    alive and rely on the OS to reclaim memory at process exit.
    sf_leaking_memory was set to 1 in init_early_variables(), so
    safemalloc's atexit handler will not report this as a leak.
  */
  type_handler_data= nullptr;
  cleanup_sql_functions();
  my_thread_end();
  mysql_mutex_destroy(&LOCK_start_thread);
  mysql_mutex_destroy(&LOCK_status);
  mysql_mutex_destroy(&LOCK_global_system_variables);
  mysql_mutex_destroy(&LOCK_user_conn);
  mysql_mutex_destroy(&LOCK_thread_id);
  mysql_cond_destroy(&COND_start_thread);
#ifdef WITH_WSREP
  Wsrep_server_state::destroy();
#endif
  my_end(0);
}

enum parse_args_result
{
  ARGS_OK,
  ARGS_HELP,
  ARGS_ERROR
};

/**
  Parse command line arguments
*/
static parse_args_result parse_arguments(int argc, char **argv,
                                         const char **frm_file)
{
  *frm_file= nullptr;

  for (int i= 1; i < argc; i++)
  {
    if (strcmp(argv[i], "--debug") == 0 || strcmp(argv[i], "-d") == 0)
    {
      debug_enabled= true;
    }
    else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0)
    {
      printf("Usage: %s [OPTIONS] <frm_file>\n", argv[0]);
      printf("Extract table structure from .frm files\n\n");
      printf("Options:\n");
      printf("  -d, --debug    Enable debug output\n");
      printf("  -h, --help     Show this help message\n\n");
      printf("Example:\n");
      printf("  %s table.frm\n", argv[0]);
      printf("  %s --debug table.frm\n", argv[0]);
      return ARGS_HELP;
    }
    else if (argv[i][0] == '-')
    {
      fprintf(stderr, "Error: Unknown option '%s'\n", argv[i]);
      fprintf(stderr, "Use --help for usage information\n");
      return ARGS_ERROR;
    }
    else
    {
      if (*frm_file != nullptr)
      {
        fprintf(stderr, "Error: Multiple FRM files specified\n");
        return ARGS_ERROR;
      }
      *frm_file= argv[i];
    }
  }

  if (*frm_file == nullptr)
  {
    fprintf(stderr, "Error: No FRM file specified\n");
    fprintf(stderr, "Usage: %s [OPTIONS] <frm_file>\n", argv[0]);
    fprintf(stderr, "Use --help for more information\n");
    return ARGS_ERROR;
  }

  return ARGS_OK;
}

/**
  Main function
*/
int main(int argc, char **argv)
{
  char stack_dummy;
#ifdef WITH_WSREP
  Wsrep_server_state::init_once("mariadb-frm", "", "", "", wsrep::gtid(), 0);
#endif
  int exit_code{};
  const char *frm_file;

  parse_args_result args_res= parse_arguments(argc, argv, &frm_file);
  if (args_res != ARGS_OK)
  {
    return args_res == ARGS_HELP ? 0 : 1;
  }

  DEBUG("Starting frm_parser...\n");
  MY_INIT(argv[0]);
  DEBUG("MY_INIT completed\n");

  DEBUG("Arguments validated, FRM file: %s\n", frm_file);

  init_character_sets();
  init_thread_environment();
  init_early_variables();
  mysql_init_variables();
  init_sql_functions();

  if (!(type_handler_data= new Type_handler_data) || type_handler_data->init())
  {
    DEBUG("Error: Cannot initialize type handler system\n");
    return 1;
  }
  if (init_plugin_system_complete(argv[0]))
  {
    DEBUG("Error: Cannot initialize plugin system\n");
    return 1;
  }
  if (my_thread_init())
  {
    DEBUG("Error: Cannot initialize required thread subsystems\n");
    return 1;
  }

  auto thd_deleter= [](THD *) {};
  std::unique_ptr<THD, decltype(thd_deleter)> fake_thd(
      create_minimal_thd(&stack_dummy), thd_deleter);

  DEBUG("THD initialized successfully, about to parse FRM file...\n");

  exit_code= parse_frm_file(fake_thd.get(), frm_file);

  DEBUG("FRM parsing completed with exit code: %d\n", exit_code);
  cleanup();
  return exit_code;
}
