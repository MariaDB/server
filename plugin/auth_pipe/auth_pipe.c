/* Copyright (C) 2015 Vladislav Vaintroub, Georg Richter and Monty Program Ab
    
    This program is free software; you can redistribute it and/or
    modify it under the terms of the GNU General Public License as
    published by the Free Software Foundation; version 2 of the
    License.
    
    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
    GNU General Public License for more details.
    
    You should have received a copy of the GNU General Public License
    along with this program; if not, write to the Free Software
    Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA */

/**
  @file

  auth_pipe authentication plugin.

  Authentication is successful if the connection is done via a named pipe 
  pipe peer name matches mysql user name.

  If the account has an authentication string, it is the Windows account
  to match, as user, DOMAIN\user or user@domain. The name is resolved to a
  SID, and compared with the SID of the pipe client.
*/

#include <windows.h>
#include <windns.h>
#include <mysql/plugin_auth.h>
#include <mysqld_error.h>
#include <string.h>
#include <lmcons.h>

/*
  Check that the impersonated thread runs as the user with the given SID.

  @return TRUE if the thread runs as this user, FALSE if not, or on error.
*/
static BOOL is_current_user(PSID sid)
{
  union
  {
    TOKEN_USER user;
    char buf[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
  } token_user;
  DWORD size;
  HANDLE token;
  BOOL ret= FALSE;

  /* Impersonation is active, so open the thread token as the process. */
  if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token))
    return FALSE;
  if (GetTokenInformation(token, TokenUser, &token_user, sizeof(token_user),
                          &size))
    ret= EqualSid(token_user.user.User.Sid, sid);
  CloseHandle(token);
  return ret;
}


/**
  This authentication callback obtains user name using named pipe impersonation
*/
static int pipe_auth(MYSQL_PLUGIN_VIO *vio, MYSQL_SERVER_AUTH_INFO *info)
{
  unsigned char *pkt;
  MYSQL_PLUGIN_VIO_INFO vio_info;
  char username[UNLEN + 1];
  DWORD username_length;
  union
  {
    SID sid;
    char buf[SECURITY_MAX_SID_SIZE];
  } sid;
  int ret;

  /* no user name yet ? read the client handshake packet with the user name */
  if (info->user_name == 0)
  {
    if (vio->read_packet(vio, &pkt) < 0)
      return CR_ERROR;
  }
  info->password_used= PASSWORD_USED_NO_MENTION;
  vio->info(vio, &vio_info);
  if (vio_info.protocol != MYSQL_VIO_PIPE)
    return CR_ERROR;

  if (info->auth_string_length > 0)
  {
    /*
      Resolve the account name to a SID. Do it before impersonating, as
      the lookup can need the network, which the client token does not have.
    */
    char domain[DNS_MAX_NAME_BUFFER_LENGTH];
    DWORD sid_size= sizeof(sid.buf);
    DWORD domain_size= sizeof(domain);
    SID_NAME_USE sid_name_use;
    if (!LookupAccountName(0, info->auth_string, &sid.sid, &sid_size, domain,
                           &domain_size, &sid_name_use))
    {
      /* To the error log only, the client gets "access denied". */
      my_printf_error(ER_UNKNOWN_ERROR,
                      "named_pipe: LookupAccountName('%s') failed, error %u",
                      ME_ERROR_LOG_ONLY, info->auth_string,
                      (unsigned int) GetLastError());
      return CR_ERROR;
    }
  }

  /* Impersonate the named pipe peer, and retrieve the user name */
  if (!ImpersonateNamedPipeClient(vio_info.handle))
    return CR_ERROR;

  ret= CR_ERROR;
  if (info->auth_string_length > 0)
  {
    if (is_current_user(&sid.sid))
      ret= CR_OK;
  }
  else
  {
    username_length= UNLEN;
    if (GetUserName(username, &username_length))
    {
      /* Always compare names case-insensitive on Windows.*/
      if (_stricmp(username, info->user_name) == 0)
        ret= CR_OK;
    }
  }
  RevertToSelf();

  return ret;
}

static struct st_mysql_auth pipe_auth_handler=
{
  MYSQL_AUTHENTICATION_INTERFACE_VERSION,
  0,
  pipe_auth
};

maria_declare_plugin(auth_named_pipe)
{
  MYSQL_AUTHENTICATION_PLUGIN,
  &pipe_auth_handler,
  "named_pipe",
  "Vladislav Vaintroub, Georg Richter",
  "Windows named pipe based authentication",
  PLUGIN_LICENSE_GPL,
  NULL,
  NULL,
  0x0100,
  NULL,
  NULL,
  "1.0",
  MariaDB_PLUGIN_MATURITY_STABLE
}
maria_declare_plugin_end;

