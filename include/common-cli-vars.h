#ifndef COMMON_CLI_VARS_INCLUDED
#define COMMON_CLI_VARS_INCLUDED

/*
  Connection options shared by the client programs.

  Include this file where the option variables are declared,
  common-cli-longopts.h in the my_option array, and call
  set_common_cli_vars() on every MYSQL handle before connecting.
*/

static char *opt_host, *opt_user, *opt_mysql_unix_port;
static uint opt_mysql_port;
static uint opt_protocol;
static const char *opt_protocol_type= "";
static char *opt_client_plugin_dir, *opt_default_auth;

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

static inline void set_common_cli_vars(MYSQL *mysql)
{
  if (opt_protocol)
    mysql_options(mysql, MYSQL_OPT_PROTOCOL, (char*) &opt_protocol);
  if (opt_client_plugin_dir && *opt_client_plugin_dir)
    mysql_options(mysql, MYSQL_PLUGIN_DIR, opt_client_plugin_dir);
  if (opt_default_auth && *opt_default_auth)
    mysql_options(mysql, MYSQL_DEFAULT_AUTH, opt_default_auth);
}

static inline void free_common_cli_vars(void)
{
  my_free(opt_host);
  my_free(opt_user);
  my_free(opt_mysql_unix_port);
}

#endif /* COMMON_CLI_VARS_INCLUDED */
