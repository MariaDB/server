/*
   Copyright (c) 2026, MariaDB Corporation.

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

#include "mysql_roles.h"
#include "mysql_translate.h"
#include <m_string.h>

/* The role the importer runs as, see dump_all_users_roles_and_grants() */
static const char import_role[]= "mariadb_dump_import_role";


static std::string account_key(const char *user, const char *host)
{
  std::string key(user);
  key+= '\0';
  return key+= host;
}


Mysql_roles::Mysql_roles(CHARSET_INFO *cs_arg) : cs(cs_arg), counter(0)
{
  names.insert(import_role);
}


bool Mysql_roles::plain_name_free(const std::string &name) const
{
  return strcasecmp(name.c_str(), "PUBLIC") &&
         strcasecmp(name.c_str(), "NONE") && !names.count(name);
}


std::string Mysql_roles::unique_name(const std::string &base, bool plain_ok)
{
  std::string name= base;
  if (!plain_ok || !plain_name_free(base))
  {
    char suffix[16];
    do
    {
      snprintf(suffix, sizeof(suffix), "_%04u", ++counter);
      name= base + suffix;
    } while (names.count(name));
  }
  names.insert(name);
  return name;
}


std::string Mysql_roles::default_roles_name(const char *user)
{
  return dump_literal(cs,
    unique_name(std::string(user) + "_default_roles", true).c_str());
}


void Mysql_roles::add(const char *user, const char *host, bool mandatory,
                      bool locked)
{
  accounts.emplace(account_key(user, host), roles.size());
  roles.push_back({user, host, dump_account(cs, user, host), "", false,
                   mandatory, locked});
}


void Mysql_roles::name_roles()
{
  for (Mysql_role &r : roles)
    if (r.host == "%" && plain_name_free(r.user))
    {
      names.insert(r.user);
      r.name= dump_literal(cs, r.user.c_str());
    }
  for (Mysql_role &r : roles)
    if (r.name.empty())
    {
      r.name= dump_literal(cs, unique_name(r.user, false).c_str());
      r.renamed= true;
    }
}


const Mysql_role *Mysql_roles::find(const char *user, const char *host) const
{
  auto it= accounts.find(account_key(user, host));
  return it == accounts.end() ? NULL : &roles[it->second];
}
