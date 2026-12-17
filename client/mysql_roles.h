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

#ifndef MYSQL_ROLES_INCLUDED
#define MYSQL_ROLES_INCLUDED

#include <my_global.h>
#include <m_ctype.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/*
  MySQL has no is_role column: an account is a user, a role, or both (a login
  account granted to others). Every account is dumped as a MariaDB user (a pure
  role is a locked one). A role is an account granted to another account
  (role_edges.FROM) or a mandatory one. It becomes a MariaDB role of its own,
  named after the account's user part, or user_NNNN if the host is not '%' or
  the name is taken (PUBLIC, NONE and mariadb_dump_import_role are never
  available): a MariaDB role has no host, and two accounts may share a user
  part. The privileges of the account are granted to its role, which its
  members get, and, unless it is locked, to the account itself: the role is not
  its default role, so the roles granted to a login account (a hybrid) stay
  inactive until enabled, as on MySQL.
*/
struct Mysql_role
{
  std::string user, host;       /* the account, as in mysql.user */
  std::string account;          /* 'user'@'host' */
  std::string name;             /* the MariaDB role, quoted */
  bool renamed;                 /* name is not the user part */
  bool mandatory;
  bool locked;                  /* account_locked: nobody logs in as it */
};


/* The MySQL roles of a dump, and the MariaDB role names taken so far */
class Mysql_roles
{
public:
  /* cs: the character set of the names, for quoting */
  explicit Mysql_roles(CHARSET_INFO *cs);

  /* Add the role of an account; it is named by name_roles() */
  void add(const char *user, const char *host, bool mandatory, bool locked);
  /*
    Name the roles. The plain names are taken first, so that a generated
    user_NNNN does not take the plain name of a later role.
  */
  void name_roles();
  const Mysql_role *find(const char *user, const char *host) const;
  uint count() const { return uint(roles.size()); }
  const Mysql_role &operator[](uint i) const { return roles[i]; }

  /*
    A free role name: base if plain_ok and free, else base_NNNN. The name is
    then taken. PUBLIC and NONE, in any letter case, are never used as is.
    MySQL user names have at most 32 characters: a suffixed one always fits.
  */
  std::string unique_name(const std::string &base, bool plain_ok);
  /* The quoted role of the several default roles of user */
  std::string default_roles_name(const char *user);

private:
  bool plain_name_free(const std::string &name) const;

  CHARSET_INFO *cs;
  std::unordered_set<std::string> names;              /* role names taken */
  std::unordered_map<std::string, size_t> accounts;   /* user\0host: index */
  std::vector<Mysql_role> roles;
  uint counter;                 /* the last NNNN of user_NNNN */
};

#endif
