#ifndef COMMON_CLI_VARS_INCLUDED
#define COMMON_CLI_VARS_INCLUDED

/*
  Connection options shared by the client programs.

  Include this file where the option variables are declared,
  common-cli-longopts.h in the my_option array, common-cli-case.h in
  the switch of get_one_option(), and call set_common_cli_vars() and
  set_common_cli_init_command() on every MYSQL handle before connecting.
  Define COMMON_CLI_NO_INIT_COMMAND before including
  common-cli-longopts.h to leave out --init-command.
*/

static char *opt_host, *opt_user, *opt_mysql_unix_port;
static uint opt_mysql_port;
static uint opt_protocol;
static const char *opt_protocol_type= "";
static char *opt_client_plugin_dir, *opt_default_auth;
static char *opt_init_command;
static uint opt_ip_version;                     /* 4, 6 or 0 for any */

/* $MARIADB_HOST is preferred over $MYSQL_HOST */
static inline void set_common_cli_host_from_env(void)
{
  if (!opt_host)
  {
    const char *tmp= getenv("MARIADB_HOST");
    if (!tmp)
      tmp= getenv("MYSQL_HOST");
    if (tmp)
      opt_host= my_strdup(PSI_NOT_INSTRUMENTED, tmp, MYF(MY_WME));
  }
}

/* The embedded library has no network connections */
static inline void set_common_cli_net_addr_type(MYSQL *mysql)
{
#ifndef EMBEDDED_LIBRARY
  if (opt_ip_version)
  {
    int type= opt_ip_version == 4 ? MARIADB_NET_ADDR_IPV4
                                  : MARIADB_NET_ADDR_IPV6;
    mysql_options(mysql, MARIADB_OPT_NET_ADDR_TYPE, (char*) &type);
  }
#endif
}

static inline void set_common_cli_vars(MYSQL *mysql)
{
  if (opt_protocol)
    mysql_options(mysql, MYSQL_OPT_PROTOCOL, (char*) &opt_protocol);
  if (opt_client_plugin_dir && *opt_client_plugin_dir)
    mysql_options(mysql, MYSQL_PLUGIN_DIR, opt_client_plugin_dir);
  if (opt_default_auth && *opt_default_auth)
    mysql_options(mysql, MYSQL_DEFAULT_AUTH, opt_default_auth);
  set_common_cli_net_addr_type(mysql);
}

/*
  MYSQL_INIT_COMMAND adds to a list, so call this once per MYSQL handle.
  The command is run again on every reconnect.
*/
static inline void set_common_cli_init_command(MYSQL *mysql)
{
  if (opt_init_command)
    mysql_options(mysql, MYSQL_INIT_COMMAND, opt_init_command);
}

static inline void free_common_cli_vars(void)
{
  my_free(opt_host);
  my_free(opt_user);
  my_free(opt_mysql_unix_port);
}

#endif /* COMMON_CLI_VARS_INCLUDED */
