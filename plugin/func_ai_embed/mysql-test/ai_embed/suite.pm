package My::Suite::AI_EMBED;

use My::SafeProcess;
use My::File::Path;
use mtr_report;
use File::Spec;

@ISA = qw(My::Suite);

return "No AI_EMBED plugin" unless
  $ENV{AI_EMBED_SO} or $::mysqld_variables{'ai-embed'} eq "ON";

return "Not run for embedded server" if $::opt_embedded_server;

my $python= ::mtr_exe_maybe_exists(
  map { File::Spec->catfile($_, 'python3') } File::Spec->path());
return "Python 3 is required for the AI_EMBED mock server" unless $python;

sub is_default { 1 }

sub openai_start {
    my ($openai, $test) = @_;
    return if ($openai->{proc});
    my $args;
    &::mtr_init_args(\$args);
    &::mtr_add_arg($args, "$ENV{MTR_SUITE_DIR}/ai_embed_mock_server.py");
    &::mtr_add_arg($args, "$ENV{AI_EMBED_MOCK_PORT}");
    my $ready_file= "$ENV{MYSQLTEST_VARDIR}/tmp/ai_embed_mock_server.ready";
    unlink($ready_file) or mtr_error("Cannot remove '$ready_file': $!")
      if -e $ready_file;
    $openai->{ready_file}= $ready_file;
    &::mtr_add_arg($args, $ready_file);
    $http_server_log= "$ENV{MYSQLTEST_VARDIR}/log/ai_embed_mock_server.log";

    $openai->{'proc'}= My::SafeProcess->new
    (
     name         => 'ai_embed_mock_server',
     path         => $python,
     args         => \$args,
     output       => $http_server_log,
     error        => $http_server_log,
     append       => 1,
     nocore       => 1,
    );
}

sub openai_wait {
    my ($openai, $test) = @_;
    return 0 if ::sleep_until_file_created($openai->{ready_file}, '',
      $::opt_start_timeout, $openai->{proc}, 60);
    $test->{comment}= "Failed to start AI_EMBED mock server; " .
                      "see $http_server_log\n";
    return 1;
}

sub servers {
  ( qr/^openai$/ => {
    SORT => 400,
    START => \&openai_start,
    WAIT => \&openai_wait,
    }
  )
}

bless { };
