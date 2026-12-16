#ifndef COMMON_CLI_LONGOPTS_INCLUDED
#define COMMON_CLI_LONGOPTS_INCLUDED

/* Entries of struct my_option for the variables in common-cli-vars.h */

  {"default-auth", 0, "Default authentication client-side plugin to use.",
   &opt_default_auth, &opt_default_auth, 0, GET_STR, REQUIRED_ARG,
   0, 0, 0, 0, 0, 0},
  {"host", 'h', "Connect to host. Defaults to, in the order of preference, "
   "$MARIADB_HOST, $MYSQL_HOST, localhost.",
   &opt_host, &opt_host, 0, GET_STR_ALLOC, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
#ifndef COMMON_CLI_NO_INIT_COMMAND
  {"init-command", 0,
   "SQL Command to execute when connecting to MariaDB server. Will "
   "automatically be re-executed when reconnecting.",
   &opt_init_command, &opt_init_command, 0, GET_STR, REQUIRED_ARG,
   0, 0, 0, 0, 0, 0},
#endif
  {"ipv4", '4', "Resolve the host name to IPv4 addresses only.",
   0, 0, 0, GET_NO_ARG, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"ipv6", '6', "Resolve the host name to IPv6 addresses only.",
   0, 0, 0, GET_NO_ARG, NO_ARG, 0, 0, 0, 0, 0, 0},
  {"plugin-dir", 0, "Directory for client-side plugins. Defaults to, in the "
   "order of preference, $MARIADB_PLUGIN_DIR, built-in default"
#ifdef PLUGINDIR
   " (" PLUGINDIR ")"
#endif
   ".",
   &opt_client_plugin_dir, &opt_client_plugin_dir, 0, GET_STR, REQUIRED_ARG,
   0, 0, 0, 0, 0, 0},
  {"port", 'P', "Port number to use for connection or 0 for default. "
   "Defaults to, in the order of preference, $MYSQL_TCP_PORT, "
#if MYSQL_PORT_DEFAULT == 0
   "/etc/services, "
#endif
   "built-in default (" STRINGIFY_ARG(MYSQL_PORT) ").",
   &opt_mysql_port, &opt_mysql_port, 0, GET_UINT, REQUIRED_ARG,
   0, 0, 0, 0, 0, 0},
  {"protocol", OPT_MYSQL_PROTOCOL,
   "The protocol to use for connection (tcp, socket, pipe).",
   &opt_protocol_type, &opt_protocol_type, 0, GET_STR, REQUIRED_ARG,
   0, 0, 0, 0, 0, 0},
  {"socket", 'S', "The socket file to use for connection."
#ifndef _WIN32
   " Defaults to, in the order of preference, $MYSQL_UNIX_PORT, "
   "$MARIADB_UNIX_PORT, built-in default (" MARIADB_UNIX_ADDR ")."
#endif
   , &opt_mysql_unix_port, &opt_mysql_unix_port, 0, GET_STR_ALLOC,
   REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
#ifndef DONT_ALLOW_USER_CHANGE
  {"user", 'u', "User for login if not current user.",
   &opt_user, &opt_user, 0, GET_STR_ALLOC, REQUIRED_ARG, 0, 0, 0, 0, 0, 0},
#endif

#endif /* COMMON_CLI_LONGOPTS_INCLUDED */
