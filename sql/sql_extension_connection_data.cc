/* Copyright (c) 2026, MariaDB plc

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

/**
  @file
  The SQL extension connection data service
  (include/mysql/service_sql_extension_connection_data.h): data an
  extension plugin keeps on the client's connection between its
  statements, freed when the connection ends or changes user
  (sql_extension_free_connection_data(), called by THD::cleanup()). The
  statement whose plugin sets it is executed by sql_extension.cc; what the
  two share is in sql_extension_internal.h.
*/

#include "mariadb.h"
#include "sql_priv.h"
#include "sql_class.h"
#include "sql_plugin.h"
#include "sql_extension_internal.h"
#include <mysql/plugin_sql_extension.h>

using namespace sql_extension_internal;


/**
  One plugin's data on a connection (sql_extension_set_connection_data()).
  The entry keeps the plugin locked, so its library, and with it free_data,
  stays loaded until the data is freed, even after UNINSTALL PLUGIN, as
  the per-connection data of a storage engine does (THD::ha_data).
*/
struct Sql_ext_connection_data
{
  Sql_ext_connection_data *next;
  plugin_ref plugin;
  void *data;
  void (*free_data)(void *);
};


namespace {

/* The entry of the running plugin, and the link that points to it */
Sql_ext_connection_data **find_connection_data(THD *thd)
{
  Sql_ext_connection_data **link= &thd->sql_extension_data;
  for (; *link; link= &(*link)->next)
  {
    /*
      The same installation of the plugin. The lock the entry holds keeps
      that installation from being freed, so its st_plugin_int cannot be
      reused, and the plugin cannot be installed again, while the entry
      exists.
    */
    if (plugin_ref_to_int((*link)->plugin) == plugin_ref_to_int(running.plugin))
      break;
  }
  return link;
}

void free_entry(Sql_ext_connection_data *entry)
{
  if (entry->free_data)
    entry->free_data(entry->data);
  plugin_unlock(NULL, entry->plugin);
  my_free(entry);
}

} // namespace


void *sql_extension_get_connection_data(MYSQL_THD thd)
{
  if (check_service_call(thd, "sql_extension_get_connection_data", false))
    return NULL;
  Sql_ext_connection_data *entry= *find_connection_data(thd);
  return entry ? entry->data : NULL;
}


int sql_extension_set_connection_data(MYSQL_THD thd, void *data,
                                      void (*free_data)(void *))
{
  if (check_service_call(thd, "sql_extension_set_connection_data", false))
    return 1;
  Sql_ext_connection_data **link= find_connection_data(thd);
  Sql_ext_connection_data *entry= *link;
  if (!data)
  {
    if (entry)
    {
      *link= entry->next;
      free_entry(entry);
    }
    return 0;
  }
  if (entry)
  {
    void *old_data= entry->data;
    void (*old_free)(void *)= entry->free_data;
    entry->data= data;
    entry->free_data= free_data;
    if (old_free && old_data != data)
      old_free(old_data);
    return 0;
  }
  entry= static_cast<Sql_ext_connection_data *>(
           my_malloc(key_memory_sql_extension, sizeof(*entry),
                     MYF(MY_WME)));
  if (!entry)
    return 1;
  /*
    A second lock, held as long as the entry: the statement's ends with it.
    Taking it allocates in debug builds, so it can fail there.
  */
  if (!(entry->plugin= plugin_lock(NULL, running.plugin)))
  {
    my_free(entry);
    my_error(ER_OUT_OF_RESOURCES, MYF(0));
    return 1;
  }
  entry->data= data;
  entry->free_data= free_data;
  entry->next= thd->sql_extension_data;
  thd->sql_extension_data= entry;
  return 0;
}


void sql_extension_free_connection_data(THD *thd)
{
  while (Sql_ext_connection_data *entry= thd->sql_extension_data)
  {
    thd->sql_extension_data= entry->next;
    free_entry(entry);
  }
}
