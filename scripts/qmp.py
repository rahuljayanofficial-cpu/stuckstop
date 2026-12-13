#!/usr/bin/env python3
"""Talk to the QEMU monitor (QMP) of the StuckStop VM.

    python scripts/qmp.py status            # running state of the VM
    python scripts/qmp.py events [seconds]  # print QEMU events (WATCHDOG, RESET, ...) as they happen
    python scripts/qmp.py hmp "info pci"    # run a human monitor command
    python scripts/qmp.py quit              # power the VM off
Port: QMP_PORT (default 9181).
"""
import json
import os
import socket
import sys
import time

PORT = int(os.environ.get("QMP_PORT", "9181"))


def connect():
    s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    f = s.makefile("rw")
    json.loads(f.readline())                      # greeting
    send(f, {"execute": "qmp_capabilities"})
    return s, f


def send(f, cmd):
    f.write(json.dumps(cmd) + "\n")
    f.flush()
    while True:                                   # skip events until the reply
        msg = json.loads(f.readline())
        if "return" in msg or "error" in msg:
            return msg


def main():
    what = sys.argv[1] if len(sys.argv) > 1 else "status"
    s, f = connect()
    if what == "status":
        print(send(f, {"execute": "query-status"}))
    elif what == "hmp":
        print(send(f, {"execute": "human-monitor-command",
                       "arguments": {"command-line": sys.argv[2]}}).get("return", ""))
    elif what == "quit":
        print(send(f, {"execute": "quit"}))
    elif what == "events":
        end = time.time() + float(sys.argv[2] if len(sys.argv) > 2 else 60)
        s.settimeout(1.0)       # raw reads: a buffered reader is unusable after a timeout
        pending = b""
        while time.time() < end:
            try:
                chunk = s.recv(4096)
            except socket.timeout:
                continue
            if not chunk:
                break
            pending += chunk
            while b"\n" in pending:
                line, pending = pending.split(b"\n", 1)
                ev = json.loads(line)
                if "event" in ev:
                    stamp = time.strftime("%H:%M:%S", time.localtime(ev["timestamp"]["seconds"]))
                    print(stamp, ev["event"], json.dumps(ev.get("data", {})), flush=True)
    s.close()


if __name__ == "__main__":
    main()
