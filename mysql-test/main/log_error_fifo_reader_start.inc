# Start a process that copies the named pipe $PIPE_LOG_FILE to the file
# $READER_COPY until it is stopped, write its pid to $READER_PID_FILE, and
# wait until it has the pipe open. It opens the pipe without waiting for
# a writer, and goes on reading when no writer has it open.
--perl
use Fcntl;
my $ready= "$ENV{READER_PID_FILE}.ready";
unlink($ready);
my $pid= fork();
die "fork: $!" unless defined $pid;
if ($pid == 0) {
  open(STDOUT, '>', '/dev/null');
  open(STDERR, '>', '/dev/null');
  sysopen(my $in, $ENV{PIPE_LOG_FILE}, O_RDONLY | O_NONBLOCK) or exit(1);
  sysopen(my $out, $ENV{READER_COPY}, O_WRONLY | O_CREAT | O_TRUNC) or exit(1);
  open(my $r, '>', $ready) and close($r);
  my $buf;
  while (1) {
    my $n= sysread($in, $buf, 65536);
    if ($n) {
      syswrite($out, $buf, $n);
    } else {
      # No data yet, or no writer
      select(undef, undef, undef, 0.05);
    }
  }
}
open(my $fh, '>', $ENV{READER_PID_FILE}) or die;
print $fh "$pid\n";
close($fh);
for (my $try= 0; $try < 300 && ! -e $ready; $try++) {
  select(undef, undef, undef, 0.1);
}
die "the reader of the pipe did not start" unless -e $ready;
EOF
