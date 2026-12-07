/* Copyright (c) 2010, Oracle and/or its affiliates. All rights reserved.
   Copyright (c) 2017, 2022, MariaDB corporation.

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

#include "mariadb.h"
#include "datadict.h"
#include "sql_priv.h"
#include "sql_class.h"
#include "sql_table.h"
#include "ha_sequence.h"
#include "discover.h"
#include <my_md5.h>

static int read_string(File file, uchar**to, size_t length)
{
  DBUG_ENTER("read_string");

  /* This can't use MY_THREAD_SPECIFIC as it's used on server start */
  if (!(*to= (uchar*) my_malloc(PSI_INSTRUMENT_ME, length+1,MYF(MY_WME))) ||
      mysql_file_read(file, *to, length, MYF(MY_NABP)))
  {
     my_free(*to);
    *to= 0;
    DBUG_RETURN(1);
  }
  *((char*) *to+length)= '\0'; // C-style safety
  DBUG_RETURN (0);
}


/**
  Check type of .frm if we are not going to parse it.

  @param[in]  thd               The current session.
  @param[in]  path              path to FRM file.
  @param[in/out] engine_name    table engine name (length < NAME_CHAR_LEN)

  engine_name is a LEX_CSTRING, where engine_name->str must point to
  a buffer of at least NAME_CHAR_LEN+1 bytes.
  If engine_name is 0, then the function will only test if the file is a
  view or not

  @retval  TABLE_TYPE_UNKNOWN   error  - file can't be opened
  @retval  TABLE_TYPE_NORMAL    table
  @retval  TABLE_TYPE_SEQUENCE  sequence table
  @retval  TABLE_TYPE_VIEW      view
*/

Table_type dd_frm_type(THD *thd, char *path, LEX_CSTRING *engine_name,
                       LEX_CUSTRING *table_version)
{
  File file;
  uchar header[64+ MY_UUID_SIZE + 2];     // Header and uuid
  size_t error;
  Table_type type= TABLE_TYPE_UNKNOWN;
  uchar dbt;
  DBUG_ENTER("dd_frm_type");

  file= mysql_file_open(key_file_frm, path, O_RDONLY | O_SHARE, MYF(0));
  if (file < 0)
    DBUG_RETURN(TABLE_TYPE_UNKNOWN);

  /*
    We return TABLE_TYPE_NORMAL if we can open the .frm file. This allows us
    to drop a bad .frm file with DROP TABLE
  */
  type= TABLE_TYPE_NORMAL;

  /*
    Initialize engine name in case we are not able to find it out
    The cast is safe, as engine_name->str points to a usable buffer.
   */
  if (engine_name)
  {
    engine_name->length= 0;
    ((char*) (engine_name->str))[0]= 0;
  }
  if (table_version)
  {
    table_version->length= 0;
    table_version->str= 0;                      // Allocated if needed
  }
  if (unlikely((error= mysql_file_read(file, (uchar*) header, sizeof(header),
                                       MYF(MY_NABP)))))
    goto err;

  if (unlikely((!strncmp((char*) header, "TYPE=VIEW\n", 10))))
  {
    type= TABLE_TYPE_VIEW;
    goto err;
  }

  if (!is_binary_frm_header(header))
    goto err;

  dbt= header[3];

  if ((header[39] & 0x30) == (HA_CHOICE_YES << 4))
  {
    DBUG_PRINT("info", ("Sequence found"));
    type= TABLE_TYPE_SEQUENCE;
  }

  if (table_version)
  {
    /* Read the table version (if it is a 'new' frm file) */
    if (header[64] == EXTRA2_TABLEDEF_VERSION && header[65] == MY_UUID_SIZE)
      if ((table_version->str= (uchar*) thd->memdup(header + 66, MY_UUID_SIZE)))
        table_version->length= MY_UUID_SIZE;
  }

  /* cannot use ha_resolve_by_legacy_type without a THD */
  if (thd && dbt < DB_TYPE_FIRST_DYNAMIC)
  {
    handlerton *ht= ha_resolve_by_legacy_type(thd, (legacy_db_type) dbt);
    if (ht)
    {
      if (engine_name)
        *engine_name= hton2plugin[ht->slot]->name;
      goto err;
    }
  }

  /* read the true engine name */
  if (engine_name)
  {
    MY_STAT state;
    uchar *frm_image= 0;
    uint n_length;

    if (mysql_file_fstat(file, &state, MYF(MY_WME)))
      goto err;

    if (mysql_file_seek(file, 0, SEEK_SET, MYF(MY_WME)))
      goto err;

    if (read_string(file, &frm_image, (size_t)state.st_size))
      goto err;

    /* The test for !engine_name->length is only true for partition engine */
    if (!engine_name->length && (n_length= uint4korr(frm_image+55)))
    {
      uint record_offset= uint2korr(frm_image+6)+
                      ((uint2korr(frm_image+14) == 0xffff ?
                        uint4korr(frm_image+47) : uint2korr(frm_image+14)));
      uint reclength= uint2korr(frm_image+16);

      uchar *next_chunk= frm_image + record_offset + reclength;
      uchar *buff_end= next_chunk + n_length;
      uint connect_string_length= uint2korr(next_chunk);
      next_chunk+= connect_string_length + 2;
      if (next_chunk + 2 < buff_end)
      {
        uint len= uint2korr(next_chunk);
        if (len <= NAME_CHAR_LEN)
        {
          /*
            The following cast is safe as the caller has allocated buffer
            and it's up to this function to generate the name.
          */
          strmake((char*) engine_name->str, (char*)next_chunk + 2,
                  engine_name->length= len);
        }
      }
    }

    my_free(frm_image);
  }

  /* Probably a table. */
err:
  mysql_file_close(file, MYF(MY_WME));
  DBUG_RETURN(type);
}


/*
  Regenerate a metadata locked table.

  @param  thd   Thread context.
  @param  db    Name of the database to which the table belongs to.
  @param  name  Table name.

  @retval  FALSE  Success.
  @retval  TRUE   Error.
*/

bool dd_recreate_table(THD *thd, const char *db, const char *table_name)
{
  HA_CREATE_INFO create_info;
  char path_buf[FN_REFLEN + 1];
  DBUG_ENTER("dd_recreate_table");

  /* There should be a exclusive metadata lock on the table. */
  DBUG_ASSERT(thd->mdl_context.is_lock_owner(MDL_key::TABLE, db, table_name,
                                             MDL_EXCLUSIVE));
  create_info.init();
  build_table_filename(path_buf, sizeof(path_buf) - 1,
                       db, table_name, "", 0);
  /* Attempt to reconstruct the table. */
  DBUG_RETURN(ha_create_table(thd, path_buf, db, table_name, &create_info, NULL,
                              false, false));
}


bool Extra2_info::read(const uchar *frm_image, size_t frm_size)
{
  DBUG_ENTER("Extra2_info::read");
  DBUG_ASSERT(frm_size > FRM_HEADER_SIZE);

  reset();
  read_size= uint2korr(frm_image + 4);

  /* The 4-byte forminfo offset follows the segment */
  if (read_size + 4 > frm_size - FRM_HEADER_SIZE)
    DBUG_RETURN(true);

  const uchar *pos= frm_image + FRM_HEADER_SIZE;

  if (*pos == '/')   // old frm had '/' there
    DBUG_RETURN(false);

  const uchar *e2end= pos + read_size;
  while (pos + 3 <= e2end)
  {
    extra2_frm_value_type type= (extra2_frm_value_type)*pos++;
    size_t length= extra2_read_len(&pos, e2end);
    if (!length)
      DBUG_RETURN(true);

    bool fail= false;
    switch (type) {
      case EXTRA2_TABLEDEF_VERSION:
        if (version.str) // repeated, accepted only with the same length
        {
          if (length != version.length)
            DBUG_RETURN(true);
        }
        else
        {
          version.str= pos;
          version.length= length;
        }
        break;
      case EXTRA2_ENGINE_TABLEOPTS:
        fail= read_once(&options, pos, length);
        break;
      case EXTRA2_DEFAULT_PART_ENGINE:
        engine.set((const char*)pos, length);
        break;
      case EXTRA2_GIS:
        fail= read_once(&gis, pos, length);
        break;
      case EXTRA2_PERIOD_FOR_SYSTEM_TIME:
        fail= read_once(&system_period, pos, length)
          || length != 2 * frm_fieldno_size;
        break;
      case EXTRA2_FIELD_FLAGS:
        fail= read_once(&field_flags, pos, length);
        break;
      case EXTRA2_APPLICATION_TIME_PERIOD:
        fail= read_once(&application_period, pos, length);
        break;
      case EXTRA2_FIELD_DATA_TYPE_INFO:
        fail= read_once(&field_data_type_info, pos, length);
        break;
      case EXTRA2_PERIOD_WITHOUT_OVERLAPS:
        fail= read_once(&without_overlaps, pos, length);
        break;
      case EXTRA2_INDEX_FLAGS:
        fail= read_once(&index_flags, pos, length);
        break;
      case EXTRA2_FOREIGN_KEY_INFO:
        fail= read_once(&foreign_key_info, pos, length);
        break;
      default:
        /* abort frm parsing if it's an unknown but important extra2 value */
        if (type >= EXTRA2_ENGINE_IMPORTANT)
          DBUG_RETURN(true);
        /* keep an unknown optional value for write() */
        {
          Unknown_value u= { type, { pos, length } };
          if (unknown.append(u))
            DBUG_RETURN(true);
        }
    }
    if (fail)
      DBUG_RETURN(true);

    pos+= length;
  }
  if (pos != e2end)
    DBUG_RETURN(true);

  // repeated entries are not counted
  DBUG_ASSERT(store_size() <= read_size);
  DBUG_RETURN(false);
}


/*
  Write the extra2 segment at frm_image + FRM_HEADER_SIZE and its size at
  frm_image + 4, where read() takes it from. The caller stores the forminfo
  offset after the segment. The unknown values point into the image read()
  parsed, so frm_image must not overlap it.
*/
uchar *
Extra2_info::write(uchar *frm_image)
{
  DBUG_ASSERT(store_size() <= FRM_EXTRA2_MAX_SIZE);
  uchar *pos= frm_image + FRM_HEADER_SIZE;
  compile_time_assert(EXTRA2_TABLEDEF_VERSION != '/');

  if (version.length)
    pos= extra2_write(pos, EXTRA2_TABLEDEF_VERSION, version);

  if (engine.length)
    pos= extra2_write(pos, EXTRA2_DEFAULT_PART_ENGINE, engine);

  if (options.length)
    pos= extra2_write(pos, EXTRA2_ENGINE_TABLEOPTS, options);

  if (gis.length)
    pos= extra2_write(pos, EXTRA2_GIS, gis);

  if (field_data_type_info.length)
    pos= extra2_write(pos, EXTRA2_FIELD_DATA_TYPE_INFO, field_data_type_info);

  if (application_period.length)
    pos= extra2_write(pos, EXTRA2_APPLICATION_TIME_PERIOD, application_period);

  if (without_overlaps.length)
    pos= extra2_write(pos, EXTRA2_PERIOD_WITHOUT_OVERLAPS, without_overlaps);

  if (system_period.length)
    pos= extra2_write(pos, EXTRA2_PERIOD_FOR_SYSTEM_TIME, system_period);

  if (field_flags.length)
    pos= extra2_write(pos, EXTRA2_FIELD_FLAGS, field_flags);

  if (index_flags.length)
    pos= extra2_write(pos, EXTRA2_INDEX_FLAGS, index_flags);

  if (foreign_key_info.length)
    pos= extra2_write(pos, EXTRA2_FOREIGN_KEY_INFO, foreign_key_info);

  for (size_t i= 0; i < unknown.elements(); i++)
    pos= extra2_write(pos, unknown.at(i).type, unknown.at(i).value);

  write_size= pos - frm_image - FRM_HEADER_SIZE;
  DBUG_ASSERT(write_size == store_size());
  int2store(frm_image + 4, write_size);
  return pos;
}


#ifndef DBUG_OFF
template <class S>
static bool extra2_value_differs(const S &a, const S &b)
{
  return a.length != b.length ||
         (a.length && memcmp(a.str, b.str, a.length));
}


/*
  Test write() (the extra2_rewrite debug keyword): write the values into a
  new image, read them back and compare
*/
bool Extra2_info::check_rewrite()
{
  size_t size= FRM_HEADER_SIZE + store_size() + 4;
  uchar *image= (uchar*) my_malloc(PSI_INSTRUMENT_ME, size, MYF(MY_WME));
  if (!image)
    return true;
  /* write() must not rely on a zeroed buffer */
  memset(image, 0xa5, size);
  write(image);

  Extra2_info copy;
  bool fail= copy.read(image, size) ||
    copy.read_size != write_size ||
    extra2_value_differs(copy.version, version) ||
    extra2_value_differs(copy.options, options) ||
    extra2_value_differs(copy.engine, engine) ||
    extra2_value_differs(copy.gis, gis) ||
    extra2_value_differs(copy.field_flags, field_flags) ||
    extra2_value_differs(copy.system_period, system_period) ||
    extra2_value_differs(copy.application_period, application_period) ||
    extra2_value_differs(copy.field_data_type_info, field_data_type_info) ||
    extra2_value_differs(copy.without_overlaps, without_overlaps) ||
    extra2_value_differs(copy.foreign_key_info, foreign_key_info) ||
    extra2_value_differs(copy.index_flags, index_flags) ||
    copy.unknown.elements() != unknown.elements();
  for (size_t i= 0; !fail && i < unknown.elements(); i++)
    fail= copy.unknown.at(i).type != unknown.at(i).type ||
          extra2_value_differs(copy.unknown.at(i).value, unknown.at(i).value);

  my_free(image);
  return fail;
}
#endif


/*
  The longest encoded table name the name of a shadow frm file can have:
  the file name also has the prefix, the thread id, the '-' after it and
  the extension, and it must not exceed FN_LEN - 1. The terminating zeros
  that sizeof() counts leave room for the '-'.
*/
static const size_t FK_SHADOW_NAME_MAX=
  FN_LEN - 1 - sizeof("#sql-shadow-") - 2 * sizeof(ulong) - sizeof(".frm");

/*
  Build the name of the shadow frm file of the table. The table name is
  encoded like in the name of the frm file, so it may have any character.
  A name that looks like a temporary one (#sql...) is encoded as well: the
  shadow name has its own prefix. An encoded name that is too long for the
  shadow name is replaced by its MD5 after '#'. The encoding turns '#' into
  @0023, so only a #mysql50# name, which is not encoded, can have '#'.
*/
static void fk_shadow_frm_name(THD *thd, char *buff, size_t bufflen,
                               const Table_name &table)
{
  char name[FN_REFLEN];
  char shadow_path[FN_REFLEN + 1];
  size_t length= tablename_to_filename_internal(table.name.str, name,
                                                sizeof(name));
  if (length > FK_SHADOW_NAME_MAX)
  {
    uchar digest[MD5_HASH_SIZE];
    my_md5(digest, name, length);
    name[0]= '#';
    array_to_hex(name + 1, digest, sizeof(digest));
    name[1 + 2 * sizeof(digest)]= 0;
  }
  build_table_shadow_filename(thd, shadow_path, sizeof(shadow_path) - 1,
                              table.db.str, name);
  strxnmov(buff, bufflen, shadow_path, reg_ext, NullS);
}


int TABLE_SHARE::fk_write_shadow_frm(THD *thd)
{
  /* The hints are written from the referenced keys */
  DBUG_ASSERT(!fk_is_unresolved());
  const uchar * frm_src;
  uchar * frm_dst;
  uchar * pos;
  size_t frm_size;
  Extra2_info extra2;
  Foreign_key_io foreign_key_io(this);

  int err= read_frm_image(&frm_src, &frm_size);
  if (err)
  {
    char path[FN_REFLEN + 1];
    strxmov(path, normalized_path.str, reg_ext, NullS);
    switch (err)
    {
    case 1:
      my_error(ER_CANT_OPEN_FILE, MYF(0), path, my_errno);
      break;
    case 2:
      my_error(ER_FILE_NOT_FOUND, MYF(0), path, my_errno);
      break;
    default:
      my_error(ER_OUT_OF_RESOURCES, MYF(0));
      break;
    }
    return err;
  }

  Scope_malloc frm_src_freer(frm_src); // read_frm_image() passed ownership to us

  if (frm_size < FRM_HEADER_SIZE + FRM_FORMINFO_SIZE)
  {
frm_err:
    char path[FN_REFLEN + 1];
    strxmov(path, normalized_path.str, reg_ext, NullS);
    my_error(ER_NOT_FORM_FILE, MYF(0), path);
    return 10;
  }

  if (!is_binary_frm_header(frm_src))
    goto frm_err;

  if (extra2.read(frm_src, frm_size))
  {
    my_printf_error(ER_CANT_CREATE_TABLE,
                    "Cannot create table %sQ: "
                    "Read of extra2 section failed.",
                    MYF(0), table_name.str);
    return 10;
  }

  const uchar * const rest_src= frm_src + FRM_HEADER_SIZE + extra2.read_size;
  const size_t rest_size= frm_size - FRM_HEADER_SIZE - extra2.read_size;
  size_t forminfo_off= uint4korr(rest_src);

  if (foreign_key_io.store(thd, foreign_keys, referenced_keys,
                           &fk_missing_hints))
  {
frm_err2:
    my_printf_error(ER_CANT_CREATE_TABLE,
                    "Cannot create table %sQ: "
                    "Building the foreign key info image failed.",
                    MYF(0), table_name.str);
    return 10;
  }
  extra2.foreign_key_info= foreign_key_io.lex_custring();
  if (!extra2.foreign_key_info.length)
    extra2.foreign_key_info.str= NULL;
  else if (extra2.foreign_key_info.length > 0xffff - FRM_HEADER_SIZE - 8)
    goto frm_err2;

  const longlong extra2_delta= extra2.store_size() - extra2.read_size;
  frm_size+= extra2_delta;

  if (extra2.store_size() > FRM_EXTRA2_MAX_SIZE || frm_size > FRM_MAX_SIZE)
  {
    my_error(ER_TABLE_DEFINITION_TOO_BIG, MYF(0), table_name.str);
    return 10;
  }

  Scope_malloc frm_dst_freer(frm_dst, frm_size, MY_WME);
  if (!frm_dst)
    return 10;

  memcpy((void *)frm_dst, (void *)frm_src, FRM_HEADER_SIZE);

  if (!(pos= extra2.write(frm_dst)))
  {
    my_printf_error(ER_CANT_CREATE_TABLE,
                    "Cannot create table %sQ: "
                    "Write of extra2 section failed.",
                    MYF(0), table_name.str);
    return 10;
  }

  forminfo_off+= extra2_delta;
  int4store(pos, forminfo_off);
  pos+= 4;
  int2store(frm_dst + 6, FRM_HEADER_SIZE + extra2.write_size + 4); // Position to key information
  int4store(frm_dst + 10, frm_size);
  memcpy((void *)pos, rest_src + 4, rest_size - 4);

  char shadow_frm_name[FN_REFLEN + 1];
  fk_shadow_frm_name(thd, shadow_frm_name, sizeof(shadow_frm_name),
                     {db, table_name});
  if (writefile(shadow_frm_name, db.str, table_name.str, false, frm_dst, frm_size))
    return 10;

  return 0;
}

bool fk_install_shadow_frm(THD *thd, Table_name table)
{
  char path[FN_REFLEN];
  char shadow_frm_name[FN_REFLEN + 1];
  char frm_name[FN_REFLEN + 1];
  MY_STAT stat_info;
  fk_shadow_frm_name(thd, shadow_frm_name, sizeof(shadow_frm_name), table);
  build_table_filename(path, sizeof(path), table.db.str, table.name.str, "",
                       0);
  strxnmov(frm_name, sizeof(frm_name), path, reg_ext, NullS);
  if (!mysql_file_stat(key_file_frm, shadow_frm_name, &stat_info, MYF(MY_WME)))
    return true;
  // TODO: MDEV-21053 Crash safety of foreign key DDL
  if (mysql_file_delete(key_file_frm, frm_name, MYF(MY_WME)))
    return true;
  if (mysql_file_rename(key_file_frm, shadow_frm_name, frm_name, MYF(MY_WME)))
    return true;
  return false;
}

bool TABLE_SHARE::fk_install_shadow_frm(THD *thd)
{
  if (::fk_install_shadow_frm(thd, {db, table_name}))
    return true;
  /*
    A table that was missing exists again when it has a referenced key. It
    must not be kept as missing, or its hint would stay after the table is
    dropped. This is done only now: if the statement had failed, the
    referenced key would have been removed again.
  */
  List_iterator<Table_name> hint_it(fk_missing_hints);
  while (Table_name *hint= hint_it++)
  {
    for (const FK_info &rk: referenced_keys)
    {
      if (0 == cmp_table(rk.foreign_db, hint->db) &&
          0 == cmp_table(rk.foreign_table, hint->name))
      {
        hint_it.remove();
        break;
      }
    }
  }
  return false;
}

void fk_drop_shadow_frm(THD *thd, Table_name table)
{
  char shadow_frm_name[FN_REFLEN+1];
  fk_shadow_frm_name(thd, shadow_frm_name, sizeof(shadow_frm_name), table);
  mysql_file_delete(key_file_frm, shadow_frm_name, MYF(0));
}

void TABLE_SHARE::fk_drop_shadow_frm(THD *thd)
{
  ::fk_drop_shadow_frm(thd, {db, table_name});
}

/*
  The table is about to be renamed: its shadow frm follows it, so that the
  old name is free for the shadow frm of another table. A failure is
  reported as a failed rename of the table: the user does not know the
  shadow files.
*/
bool fk_rename_shadow_frm(THD *thd, Table_name old_name, Table_name new_name)
{
  char old_frm_name[FN_REFLEN + 1];
  char new_frm_name[FN_REFLEN + 1];
  fk_shadow_frm_name(thd, old_frm_name, sizeof(old_frm_name), old_name);
  fk_shadow_frm_name(thd, new_frm_name, sizeof(new_frm_name), new_name);
  if (mysql_file_rename(key_file_frm, old_frm_name, new_frm_name, MYF(0)))
  {
    char old_path[FN_REFLEN];
    char new_path[FN_REFLEN];
    build_table_filename(old_path, sizeof(old_path), old_name.db.str,
                         old_name.name.str, "", 0);
    build_table_filename(new_path, sizeof(new_path), new_name.db.str,
                         new_name.name.str, "", 0);
    my_error(ER_ERROR_ON_RENAME, MYF(0), old_path, new_path, my_errno);
    return true;
  }
  return false;
}
