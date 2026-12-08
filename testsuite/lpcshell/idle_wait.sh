#!/bin/sh
# Feeds lpcshell two inputs with a pause between them that is longer than
# the eval budget the first one sets (1s). Run from testsuite/ by the ctest
# case lpcshell-idle-wait: usage  idle_wait.sh <path-to-lpcshell>
(
  echo 'set_eval_limit(1000000)'
  echo 'set_eval_limit(0)'
  sleep 2
  echo '"AFTER_WAIT"'
) | "$1" etc/config.test
