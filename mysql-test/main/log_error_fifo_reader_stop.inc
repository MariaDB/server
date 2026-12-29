# Stop the process that log_error_fifo_reader_start.inc started, and wait
# until it is gone
--perl
open(my $fh, '<', $ENV{READER_PID_FILE}) or die;
my $pid= <$fh>;
close($fh);
chomp $pid;
kill('KILL', $pid);
for (my $try= 0; $try < 300 && kill(0, $pid); $try++) {
  select(undef, undef, undef, 0.1);
}
EOF
