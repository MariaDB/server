#ifndef COMMON_CLI_CASE_INCLUDED
#define COMMON_CLI_CASE_INCLUDED

/* Cases of get_one_option() for the options in common-cli-longopts.h */

  case '4':
  case '6':
  {
    uint version= opt->id == '4' ? 4 : 6;
    if (opt_ip_version && opt_ip_version != version)
    {
      fprintf(stderr, "%s: --ipv4 and --ipv6 are mutually exclusive\n",
              my_progname);
      sf_leaking_memory= 1; /* no memory leak reports here */
      exit(1);
    }
    opt_ip_version= version;
    break;
  }

#endif /* COMMON_CLI_CASE_INCLUDED */
