package My::Tee;
use IO::Handle;

# see PerlIO::via

our $copyfh;

sub PUSHED
{
  open($copyfh, '>', "$::opt_vardir/log/stdout.log")
    or die "open(>$::opt_vardir/log/stdout.log): $!"
      unless $copyfh;
  # Workers share the log, but each process has its own output buffer.
  $copyfh->autoflush(1);
  bless { }, shift;
}

sub WRITE
{
 my ($obj, $buf, $fh) = @_;
 print $fh $buf;
 $fh->flush;
 print $copyfh $buf;
 return length($buf);
}

1;
