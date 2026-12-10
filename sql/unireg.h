#ifndef UNIREG_INCLUDED
#define UNIREG_INCLUDED

/*
   Copyright (c) 2000, 2011, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335  USA */


#include <mysql_version.h>                      /* FRM_VER */

/*  Extra functions used by unireg library */

#ifndef NO_ALARM_LOOP
#define NO_ALARM_LOOP		/* lib5 and popen can't use alarm */
#endif

/* These paths are converted to other systems (WIN95) before use */

#define LANGUAGE	"english/"
#define ERRMSG_FILE	"errmsg.sys"
#define TEMP_PREFIX	"MY"
#define LOG_PREFIX	"ML"
#define PROGDIR		"bin/"

#define MAX_ERROR_RANGES 4  /* 1000-2000, 2000-3000, 3000-4000, 4000-5000 */
#define ERRORS_PER_RANGE 1000

#define DEFAULT_ERRMSGS           my_default_lc_messages->errmsgs->errmsgs
#define CURRENT_THD_ERRMSGS       (current_thd)->variables.errmsgs

#ifndef mysqld_error_find_printf_error_used
#define ER_DEFAULT(X) DEFAULT_ERRMSGS[((X)-ER_ERROR_FIRST) / ERRORS_PER_RANGE][(X)% ERRORS_PER_RANGE]
#define ER_THD(thd,X) ((thd)->variables.errmsgs[((X)-ER_ERROR_FIRST) / ERRORS_PER_RANGE][(X) % ERRORS_PER_RANGE])
#define ER(X)         ER_THD(current_thd, (X))
#endif
#define ER_THD_OR_DEFAULT(thd,X) ((thd) ? ER_THD(thd, (X)) : ER_DEFAULT(X))

#define SPECIAL_USE_LOCKS	1		/* Lock used databases */
#define SPECIAL_NO_NEW_FUNC	2		/* Skip new functions */
#define SPECIAL_SKIP_SHOW_DB    4               /* Don't allow 'show db' */
#define SPECIAL_WAIT_IF_LOCKED	8		/* Wait if locked database */
#define SPECIAL_SAME_DB_NAME   16		/* form name = file name */
#define SPECIAL_ENGLISH        32		/* English error messages */
#define SPECIAL_NO_RESOLVE     64		/* Obsolete */
#define SPECIAL_NO_PRIOR	128		/* Obsolete */
#define SPECIAL_BIG_SELECTS	256		/* Don't use heap tables */
#define SPECIAL_NO_HOST_CACHE	512		/* Don't cache hosts */
#define SPECIAL_SHORT_LOG_FORMAT 1024
#define SPECIAL_SAFE_MODE	2048
#define SPECIAL_LOG_QUERIES_NOT_USING_INDEXES 4096 /* Obsolete */

	/* Extern defines */
#define store_record(A,B) memcpy((A)->B,(A)->record[0],(size_t) (A)->s->reclength)
#define restore_record(A,B) memcpy((A)->record[0],(A)->B,(size_t) (A)->s->reclength)
#define cmp_record(A,B) memcmp((A)->record[0],(A)->B,(size_t) (A)->s->reclength)
#define empty_record(A) { \
                          restore_record((A),s->default_values); \
                          if ((A)->s->null_bytes) \
                            bfill((A)->null_flags,(A)->s->null_bytes,255); \
                        }

	/* Defines for use with openfrm, openprt and openfrd */

#define READ_ALL               (1 <<  0) /* openfrm: Read all parameters */
#define EXTRA_RECORD           (1 <<  3) /* Reserve space for an extra record */
#define DELAYED_OPEN           (1 << 12) /* Open table later */
#define OPEN_VIEW_NO_PARSE     (1 << 14) /* Open frm only if it's a view,
                                            but do not parse view itself */
/**
  This flag is used in function get_all_tables() which fills
  I_S tables with data which are retrieved from frm files and storage engine
  The flag means that we need to open FRM file only to get necessary data.
*/
#define OPEN_FRM_FILE_ONLY     (1 << 15)
/**
  This flag is used in function get_all_tables() which fills
  I_S tables with data which are retrieved from frm files and storage engine
  The flag means that we need to process tables only to get necessary data.
  Views are not processed.
*/
#define OPEN_TABLE_ONLY        (1 << 16)
/**
  This flag is used in function get_all_tables() which fills
  I_S tables with data which are retrieved from frm files and storage engine
  The flag means that we need to process views only to get necessary data.
  Tables are not processed.
*/
#define OPEN_VIEW_ONLY         (1 << 17)
/**
  This flag is used in function get_all_tables() which fills
  I_S tables with data which are retrieved from frm files and storage engine.
  The flag means that we need to open a view using
  open_normal_and_derived_tables() function.
*/
#define OPEN_VIEW_FULL         (1 << 18)
/**
  This flag is used in function get_all_tables() which fills
  I_S tables with data which are retrieved from frm files and storage engine.
  The flag means that I_S table uses optimization algorithm.
*/
#define OPTIMIZE_I_S_TABLE     (1 << 19)
/**
  This flag is used to instruct tdc_open_view() to check metadata version.
*/
#define CHECK_METADATA_VERSION (1 << 20)

/*
  The flag means that we need to process trigger files only.
*/
#define OPEN_TRIGGER_ONLY      (1 << 21)

/**
  This flag is used in information schema to determine if handling function
  can treat open result extensively and provide some user output even if
  table open fails.
*/
#define I_S_EXTENDED_ERROR_HANDLING (1 << 22)

/*
  Minimum length pattern before Turbo Boyer-Moore is used
  for SELECT "text" LIKE "%pattern%", excluding the two
  wildcards in class Item_func_like.
*/
#define MIN_TURBOBM_PATTERN_LEN 3

#define DEFAULT_KEY_CACHE_NAME "default"


/* Include prototypes for unireg */

#include "mysqld_error.h"
#include "structs.h"				/* All structs we need */
#include "sql_list.h"                           /* List<> */
#include "field.h"                              /* Create_field */


class Table_name;
LEX_CUSTRING build_frm_image(THD *thd, const LEX_CSTRING &table,
                             HA_CREATE_INFO *create_info,
                             List<Create_field> &create_fields,
                             uint keys, KEY *key_info, FK_list &foreign_keys,
                             FK_list &referenced_keys,
                             List<Table_name> *fk_missing_hints,
                             handler *db_file);

static inline bool is_binary_frm_header(const uchar *head)
{
  return head[0] == 254
      && head[1] == 1
      && head[2] >= FRM_VER
      && head[2] <= FRM_VER_CURRENT;
}


class Key;
class Foreign_key;
class Foreign_key_io: public BinaryStringBuffer<512>
{
  TABLE_SHARE *share;
  KEY *key_info;

public:
  /*
    Version 1 added a byte of flags after each reference hint
    (see FK_hint).
  */
  static const ulonglong fk_io_version= 1;

  struct Pos
  {
    uchar *pos;
    const uchar *end;
    Pos(LEX_CUSTRING& image)
    {
      pos= const_cast<uchar *>(image.str);
      end= pos + image.length;
    }
  };

  /* read */
private:
  static bool read_length(size_t &out, Pos &p)
  {
    ulonglong num= safe_net_field_length_ll(&p.pos, p.end - p.pos);
    if (!p.pos || num > UINT_MAX32)
      return true;
    out= (uint32_t) num;
    return false;
  }
  static bool read_ll(longlong &out, Pos &p)
  {
    longlong num= (longlong) safe_net_field_length_ll(&p.pos, p.end - p.pos);
    if (!p.pos || num > INT_MAX32 || num < INT_MIN32)
      return true;
    out= (int32_t) num;
    return false;
  }
  /*
    Read a name. A name that is longer than a name can be or is not well
    formed utf8mb3 is an error: the names are compared lowercased, and
    lowercasing stops at the end of its buffer and at a malformed character.
  */
  static bool read_string(Lex_cstring &to, MEM_ROOT *mem_root, Pos &p)
  {
    /* The length is compared with the rest: pos + length could wrap */
    if (read_length(to.length, p) || to.length > (size_t) (p.end - p.pos))
      return true; // Not enough data
    if (!to.length)
      return false;
    if (to.length > SAFE_NAME_LEN ||
        Well_formed_prefix(system_charset_info, (const char *) p.pos,
                           to.length).length() != to.length)
      return true;
    to.str= strmake_root(mem_root, (char *) p.pos, to.length);
    if (!to.str)
    {
      my_error(ER_OUT_OF_RESOURCES, MYF(0));
      return true;
    }
    p.pos+= to.length;
    DBUG_ASSERT(p.pos <= p.end);
    return false;
  }
  static bool read_uuid(uchar *to, Pos &p)
  {
    if (MY_UUID_SIZE > p.end - p.pos)
      return true; // Not enough data
    memcpy(to, p.pos, MY_UUID_SIZE);
    p.pos+= MY_UUID_SIZE;
    return false;
  }
public:
  Foreign_key_io(TABLE_SHARE *share) :
    share{share}, key_info{share->key_info} {}
  bool parse(THD *thd, LEX_CUSTRING &image);

  /* write */
private:
  static uchar *store_length(uchar *pos, ulonglong length)
  {
    return net_store_length(pos, length);
  }
  static uchar *store_ll(uchar *pos, longlong data)
  {
    return net_store_length(pos, (ulonglong) data);
  }
  static uchar *store_string(uchar *pos, const LEX_CSTRING &str, bool nullable= false)
  {
    DBUG_ASSERT(nullable || str.length);
    /* read_string() refuses a longer one */
    DBUG_ASSERT(str.length <= SAFE_NAME_LEN);
    pos= store_length(pos, str.length);
    if (str.length)
      memcpy(pos, str.str, str.length);
    return pos + str.length;
  }
  static uchar *store_uuid(uchar *pos, uchar *uuid)
  {
    memcpy(pos, uuid, MY_UUID_SIZE);
    return pos + MY_UUID_SIZE;
  }
  static ulonglong string_size(Lex_cstring str)
  {
    return net_length_size(str.length) + str.length;
  }
  static ulonglong ll_size(longlong num)
  {
    return net_length_size((ulonglong) num);
  }
public:
  Foreign_key_io(KEY *key_info) :
    share{NULL}, key_info{key_info} {}
  ulonglong fk_size(FK_info &fk);
  /* The number of the key of the foreign key, -1 for no key */
  longlong fk_key_num(const FK_info &fk) const;
  ulonglong hint_size(FK_info &rk);
  void store_fk(FK_info &fk, uchar *&pos);
  bool store(THD *thd, FK_list &foreign_keys, FK_list &referenced_keys,
             List<Table_name> *missing_hints);
};

#endif
