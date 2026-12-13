#!/bin/sh
# One run of every fault scenario on the QNX VM, with QEMU's own events recorded
# over QMP as an independent record. Needs the VM running (scripts/vm.sh start) and
# the environment of vm.sh. Writes $LOG (the run) and $EVENTS (QEMU's events).
here=$(cd "$(dirname "$0")" && pwd)
LOG=${LOG:-campaign.log}
EVENTS=${EVENTS:-qmp_events.log}
SER=$VM_DIR/serial.log
vm() { sh "$here/vm.sh" "$@" 2>&1 | grep -v "post-quantum\|store now\|upgraded. See"; }
say() { echo "=== $(date +%T) $*" | tee -a "$LOG"; }
run() { say "\$ $*"; vm ssh "$*" | tee -a "$LOG"; }
wait_for() {    # wait_for <text>: the next serial-console line holding <text>, then ssh
    timeout 300 tail -n 0 -f "$SER" | grep -m1 "$1" | tee -a "$LOG"
    sh "$here/vm.sh" wait
}
reset_vm() { QMP_PORT=${QMP2_PORT:-9183} python "$here/qmp.py" hmp system_reset > /dev/null; }

: > "$LOG"
first=$(wc -l < "$SER")
python "$here/qmp.py" events 3000 > "$EVENTS" 2>&1 &
evpid=$!

say "1. deploy, then a normal reset: stuckstop arms the locked 6300ESB, the launcher starts dosing, alarm, display"
sh "$here/demo.sh" deploy >> "$LOG"
run "sync; sleep 5; ls /data/stuckstop | wc -l"
reset_vm
wait_for "ARMED"
run "sleep 40; cat /dev/stuckstop"
say "status page (display process, via port ${WEB_PORT:-9182})"
curl -s -m 5 "http://127.0.0.1:${WEB_PORT:-9182}/s" | head -c 240 | tee -a "$LOG"; echo | tee -a "$LOG"

say "2. automated tests (test-mode instance, no hardware)"
run "/data/stuckstop/run_tests.sh"
say "3. lock test: another process tries to switch the locked 6300ESB off"
run "/data/stuckstop/esb_lock_test"

say "4. crash: dosing killed; the launcher restarts it within the recovery window, so no reset"
run "slay -9 pump_dosing; sleep 8; cat /dev/stuckstop | head -9"
say "5. operator acknowledgement"
run "echo ack > /dev/stuckstop && echo acknowledged; cat /dev/stuckstop | head -2"

say "6. stall: dosing hangs while its heartbeat thread runs; stuckstop terminates it, the launcher restarts it"
run "touch /dev/shmem/pd_stall_dosing; sleep 8; cat /dev/stuckstop | head -9; echo ack > /dev/stuckstop && echo acknowledged"

say "7. failed restart: dosing killed, and every restart fails, so the 6300ESB resets the machine"
run "touch /dev/shmem/pd_fault_dosing; slay -9 pump_dosing; echo injected"
wait_for "PREVIOUS RESET"
run "sleep 40; cat /dev/stuckstop | head -9; echo ack > /dev/stuckstop && echo acknowledged"

say "8. required list: a boot without the launcher; nobody registers, so the 6300ESB resets the machine after the grace"
run "touch /data/stuckstop/skip_launcher_once; sync; sleep 5; echo armed the test"
reset_vm
wait_for "PREVIOUS RESET"
run "sleep 40; cat /dev/stuckstop | head -9; echo ack > /dev/stuckstop && echo acknowledged"

say "9. runaway: top-priority threads starve every CPU; stuckstop cannot run, the 6300ESB resets the machine"
(timeout 20 sh "$here/vm.sh" ssh "/data/stuckstop/runaway" 2>&1 | grep runaway >> "$LOG") &
wait_for "PREVIOUS RESET"
run "sleep 40; cat /dev/stuckstop | head -9"

kill $evpid 2>/dev/null
say "counts from serial.log (this run only) and from QEMU's events"
tail -n +"$((first + 1))" "$SER" > "$LOG.serial"
for k in "MISS " "TERMINATED " "RESTART " "RECOVERED " "FEED WITHHELD" "PREVIOUS RESET" "ACK:" "restarting"; do
    printf '%-16s %s\n' "$k" "$(grep -c "$k" "$LOG.serial")" | tee -a "$LOG"
done
printf '%-16s %s\n' "QMP WATCHDOG" "$(grep -c ' WATCHDOG ' "$EVENTS")" | tee -a "$LOG"
printf '%-16s %s\n' "QMP RESET" "$(grep -c ' RESET ' "$EVENTS")" | tee -a "$LOG"
say "done"
