#!/bin/sh
# Deploy StuckStop to the QNX VM, and inject faults by hand.
#   scripts/demo.sh deploy               copy everything; stuckstop and the pump start at every boot
#   scripts/demo.sh status               cat /dev/stuckstop
#   scripts/demo.sh kill <role>          kill -9 pump_<role> (dosing, alarm, display)
#   scripts/demo.sh fault <kind> <role>  kind: stall, crash, or fault (every restart fails)
#   scripts/demo.sh ack                  operator acknowledgement
#   scripts/demo.sh tests                automated tests (test-mode instance, no hardware)
#   scripts/demo.sh locktest             try to switch the locked 6300ESB off
#   scripts/demo.sh runaway              starve every CPU: only the hardware can act
# Uses scripts/vm.sh for ssh/scp (same environment variables).
here=$(dirname "$0")
vm() { sh "$here/vm.sh" "$@" 2>&1 | grep -v "post-quantum\|store now\|upgraded. See"; }
D=/data/stuckstop
B=$here/../build/x86_64

case "$1" in
deploy)
    vm ssh "mkdir -p $D"
    for f in stuckstop pump_dosing pump_alarm pump_display pump_launcher runaway pd_selftest esb_lock_test; do
        vm put "$B/$f" $D/$f.new
    done
    vm put "$here/target/start.sh" $D/start.sh
    vm put "$here/../tests/run_tests.sh" $D/run_tests.sh
    vm ssh "cd $D && for f in *.new; do mv \$f \${f%.new}; done; chmod +x $D/*
        P=/system/etc/startup/post_startup.sh
        if ! grep -q $D/start.sh \$P; then
            cp \$P $D/post_startup.orig
            { grep -v '^exit 0' $D/post_startup.orig; echo $D/start.sh; echo 'exit 0'; } > \$P
        fi
        sync; ls $D"   # commit to disk: a reset right after a deploy must not roll it back
    ;;
status)   vm ssh "cat /dev/stuckstop" ;;
kill)     vm ssh "slay -9 pump_$2; echo killed pump_$2" ;;
fault)    vm ssh "touch /dev/shmem/pd_$2_$3; echo injected $2 into $3" ;;
ack)      vm ssh "echo ack > /dev/stuckstop && echo acknowledged" ;;
tests)    vm ssh "$D/run_tests.sh" ;;
locktest) vm ssh "$D/esb_lock_test" ;;
runaway)  timeout 30 sh "$here/vm.sh" ssh "$D/runaway" ;;
*)
    echo "usage: demo.sh deploy|status|kill <role>|fault <kind> <role>|ack|tests|locktest|runaway" >&2; exit 2
    ;;
esac
