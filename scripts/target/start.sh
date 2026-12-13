#!/bin/sh
# Boot sequence on the target (called from /system/etc/startup/post_startup.sh):
# stuckstop arms the 6300ESB, locked on, and expects the three safety processes;
# then the launcher starts them and restarts any that fails.
D=/data/stuckstop
$D/stuckstop -l -n dosing,alarm,display -g 30000 -o /dev/ser1 > $D/stuckstop.out 2>&1 &
if [ -e $D/skip_launcher_once ]; then
    rm $D/skip_launcher_once
    sync
    echo "start.sh: launcher skipped for this boot (required-process test)" > /dev/ser1
    exit 0
fi
sleep 1
$D/pump_launcher -o /dev/ser1 $D/pump_dosing $D/pump_alarm $D/pump_display > $D/launcher.out 2>&1 &
