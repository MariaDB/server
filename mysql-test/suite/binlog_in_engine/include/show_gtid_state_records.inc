# ==== Purpose ====
#
# Read through an InnoDB binlog file and output the page number of all GTID
# state records. To facilitate testing the correct functioning of the
# --innodb-binlog-state-interval option.
#
#
# ==== Usage ====
#
# --let $binlog_file= binlog-000001.ibb
# --source include/show_gtid_state_records.inc
#
# Parameters:
#   $binlog_file
#     The file name of the InnoDB binlog file to process

--let $include_filename= show_gtid_state_records.inc
--source include/begin_include_file.inc

--let INPUT_FILE= $binlog_file
--let PAGESIZE= 16384
--let MYSQLD_DATADIR= `select @@datadir`

perl;
use strict;
use warnings;

my $FSP_BINLOG_FLAG_LAST= 0x40;
my $FSP_BINLOG_TYPE_GTID_STATE= 2;

chdir $ENV{MYSQLD_DATADIR};
my $file= $ENV{'INPUT_FILE'};
open F, "<", $file
  or die "Unable to open file '$file': $!\n";
my $page_size= $ENV{'PAGESIZE'};
my $i= 1;
for (;;) {
  sysseek F, $i*$page_size, 0
    or last;
  my $buf;
  sysread F, $buf, 1
    or last;
  if ((ord($buf) & ~$FSP_BINLOG_FLAG_LAST) == $FSP_BINLOG_TYPE_GTID_STATE) {
    print "GTID state record in $file page_no=$i\n";
  }
  ++$i;
}
print "End-of-file in $file page_no=", sysseek(F, 0, 1) / $page_size, "\n";
EOF

--let $include_filename= show_gtid_state_records.inc
--source include/end_include_file.inc
