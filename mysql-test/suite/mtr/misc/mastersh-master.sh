# Fails, see mastersh.test; with $MASTERSH_SIGNAL it is killed by a signal
# (and succeeds if the kill does not work, so the test of that case fails)
[ -z "$MASTERSH_SIGNAL" ] || { kill -KILL $$; exit 0; }
exit 1
