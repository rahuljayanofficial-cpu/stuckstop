#!/bin/sh
# Boot, reach and stop the QNX 8.0 QEMU target used by StuckStop.
# The VM gets QEMU's emulated Intel 6300ESB watchdog; when it times out,
# QEMU resets the whole machine (-action watchdog=reset).
#
#   QEMU=/path/to/qemu-system-x86_64 VM_DIR=/path/to/vm  scripts/vm.sh start
#   scripts/vm.sh ssh 'pidin ar'        scripts/vm.sh put file /dest
#   scripts/vm.sh stop
#
# VM_DIR holds `disk` (a copy of a mkqnximage --type=qemu disk image);
# the serial console is written to $VM_DIR/serial.log.
QEMU=${QEMU:-qemu-system-x86_64}
VM_DIR=${VM_DIR:-./vm}
SSH_PORT=${SSH_PORT:-9180}
QMP_PORT=${QMP_PORT:-9181}
QMP2_PORT=${QMP2_PORT:-9183}   # a second monitor, for commands while events are recorded on the first
WEB_PORT=${WEB_PORT:-9182}     # the pump display's status page (guest port 8080)
SSH_KEY=${SSH_KEY:-$VM_DIR/key}
KNOWN=${KNOWN_HOSTS:-$VM_DIR/known_hosts}
O="-i $SSH_KEY -o StrictHostKeyChecking=no -o UserKnownHostsFile=$KNOWN -o BatchMode=yes -o ConnectTimeout=10"

case "$1" in
start)
    cd "$VM_DIR" || exit 1
    exec "$QEMU" -accel tcg -cpu max -smp 2 -m 512 -display none \
        -chardev file,id=con0,path=serial.log,append=on -serial chardev:con0 \
        -drive file=disk,format=raw,if=ide \
        -netdev user,id=n0,hostfwd=tcp::$SSH_PORT-:22,hostfwd=tcp::$WEB_PORT-:8080 -device virtio-net-pci,netdev=n0 \
        -object rng-builtin,id=rng0 -device virtio-rng-pci,rng=rng0 \
        -device i6300esb -action watchdog=reset \
        -pidfile vm.pid -qmp tcp:127.0.0.1:$QMP_PORT,server=on,wait=off \
        -qmp tcp:127.0.0.1:$QMP2_PORT,server=on,wait=off
    ;;
ssh)
    shift
    exec ssh $O -p "$SSH_PORT" root@127.0.0.1 "$@"
    ;;
put)
    exec scp -O $O -P "$SSH_PORT" "$2" "root@127.0.0.1:$3"
    ;;
wait)
    # wait until ssh answers (boot under plain TCG emulation is slow)
    for i in $(seq 1 60); do
        ssh $O -p "$SSH_PORT" root@127.0.0.1 true 2>/dev/null && exit 0
        sleep 5
    done
    echo "vm.sh: ssh did not answer" >&2; exit 1
    ;;
stop)
    taskkill //PID "$(cat "$VM_DIR/vm.pid")" //F 2>/dev/null || kill "$(cat "$VM_DIR/vm.pid")"
    ;;
*)
    echo "usage: vm.sh start|ssh <cmd>|put <file> <dest>|wait|stop" >&2; exit 2
    ;;
esac
