#!/bin/sh
# Automated tests of stuckstop's rules, on the QNX target. Each case gets a fresh
# test-mode instance (stuckstop -T: same logic, no hardware) at /dev/stuckstop-test.
D=$(dirname "$0")
export STUCKSTOP_PATH=/dev/stuckstop-test STUCKSTOP_PUMP=/stuckstop_pump_test
pass=0
n=0
run() {
    c=$1
    shift
    $D/stuckstop -T -P $STUCKSTOP_PATH -S $STUCKSTOP_PUMP -c /dev/shmem/pd_test.cause -r 1500 "$@" > /dev/shmem/pd_test_$c.log 2>&1 &
    p=$!
    sleep 1
    n=$((n + 1))
    if $D/pd_selftest $c; then pass=$((pass + 1)); fi
    kill $p
    wait $p 2>/dev/null
}
run good -K
run order -K
run deadline -K
run deadline_recover -K
run crash -K
run recover -K
run norecover -K
run ack -K
run duplicate -K
run required -K -n req -g 800
run terminate
echo "$pass of $n tests passed"
