# MDEV-30281 - common part of the tests that run a child mariadb-test-run.pl
# and check its output
#
# The child's output is full of volatile data (pids, timestamps, addresses, an
# unbounded backtrace, ...).  Each run is written to a scratch file, reduced to
# its deterministic evidence lines with include/grep.inc, and the volatile
# parts that remain are normalized with --replace_regex ($NORM).

# the crash report has Linux-only parts (core pattern, kernel version)
--source include/linux.inc
# spawns several child mtr runs (each starts/crashes a server) - slow
--source include/big_test.inc

# Run the child mtr in a sanitized environment: inheriting the parent's
# per-run MTR_*/MYSQL* variables breaks path/port resolution (safe_process
# fails to exec, ports collide).  env -i keeps only what the child needs and
# lets it recompute the rest; MTR_BUILD_THREAD=auto picks its own free ports.
--let $CHILD_ENV= env -i PATH="$PATH" MTR_BINDIR="$MTR_BINDIR" MTR_BUILD_THREAD=auto
# $CHILD_NOCORE is without --print-core, for the cases of its default format
# and of the options of the [mtr] group, print-core among them
--let $CHILD_NOCORE= perl $MYSQL_TEST_DIR/mariadb-test-run.pl --vardir=$MYSQLTEST_VARDIR/tmp/tail_child --force --max-test-fail=0
--let $CHILD_CMD= $CHILD_NOCORE --print-core=no
# $CHILD_CONF is for the cases that read option files; all the other ones use
# $CHILD, which reads none, so the result does not depend on the [mtr] options
# of the host
--let $CHILD_CONF= $CHILD_ENV HOME="$HOME" $CHILD_CMD
--let $CHILD= $CHILD_CONF --no-defaults
--let $TAIL_OUT= $MYSQLTEST_VARDIR/tmp/tail_out.txt
# option files of the config file cases
--let $CONF_DIR= $MYSQLTEST_VARDIR/tmp/mtrconf

# include/grep.inc inputs, constant across cases
--let grep_file= $TAIL_OUT
--let grep_regex= misc[.](crash|warn) +[[]|Server log from this test|crashed while running|failed during test run|SERVER LOG (START|END)|< snip [0-9]+ lines >|got signal|Attempting backtrace|Thread pointer|stack_bottom|my_print_stacktrace|handle_fatal_signal|mariadbd[(]main|Writing a core|Resource Limits|Soft Limit|Max |Core pattern|Kernel version|Warnings generated in error logs|out of LIMIT|Combinations for|misc[.]empty,|Using suites:|No tests to run|combination-select=[-0-9]+ is out|ERROR: (All suites|--exit-line|--terminal|--exec-gdb|--user-args|--stress|--combination-select|mtr-config-only|Terminal template|Malformed terminal|Config file|[^ ]*mtrconf)|WARNING: (Suite exclusion|World-writable config file '[^']*mtrconf)|mtrconf.*; ignoring |Invalid (config file|command-line) option|Wrong value|Config file option .* takes no value|was not read as an option file|is not read as an option file|WARNING: --defaults-extra-file|A value-less option|Invalid parallel value|^--[a-z]|mtr[.]single +[[]|No queries executed|test stopped at line
# normalize the volatile parts (numbers, paths, stack lines) of the child's output
--let $NORM= /pid: [0-9]+, winpid: [0-9]+/pid: PID, winpid: PID/ /The server \[/Server [/ /crashed while running '[^']*'/crashed/ /failed during test run/crashed/ /< snip [0-9]+ lines >/< snip N lines >/ /[0-9]{4}-[0-9]{2}-[0-9]{2} +[0-9:]+ +[0-9]+ \[Warning\]/[Warning]/ /[0-9]+ +[0-9:]+ \[ERROR\] [^ ]+ got signal/[ERROR] got signal/ /[^\n]*mariadbd[(]my_print_stacktrace[^\n]*/mariadbd(my_print_stacktrace <...cut...>/ /[^\n]*handle_fatal_signal[^\n]*/<...cut...>/ /[^\n]*mariadbd[(]main[^\n]*/mariadbd(main <...cut...>/ /Thread pointer:[^\n]*/Thread pointer: <...cut...>/ /stack_bottom =[^\n]*/stack_bottom = <...cut...>/ /(Max [a-zA-Z ]+?)  +[^\n]*/\1 <...cut...>/ /Core pattern:[^\n]*/Core pattern: <...cut...>/ /Kernel version:[^\n]*/Kernel version: <...cut...>/ /[^ ']*mtrconf/CONFDIR/ /\[ pass \][ 0-9]*/[ pass ]/

# every line of the hint paragraphs that --omit-hints removes
--let $HINT_LINES= ^(Sorry, we probably made a mistake|Your assistance in bug reporting|To report this bug|a bug on https|Please include the information|information below|The information page at|contains instructions to obtain|Following these instructions|The log files in var/log may give you|If you want to report this error|https://jira.mariadb.org|Attempting backtrace|.note: Retrieving this information may fail)

# an option file that several of the tests use
--mkdir $CONF_DIR
--write_file $CONF_DIR/suites.cnf
[mtr]
suite=main,mtr
EOF
