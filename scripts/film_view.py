#!/usr/bin/env python3
"""Demo console for StuckStop: one 1920x1080 page on the host showing
  - the pump's status page, served by the pump's display process on QNX,
  - the QNX machine's serial console (stuckstop, launcher and boot lines),
  - QEMU's own record of the watchdog (WATCHDOG and RESET events over QMP),
  - fault-injection buttons (a host-side test harness that runs commands over ssh).

    VM_DIR=... SSH_KEY=... KNOWN_HOSTS=... python scripts/film_view.py   ->  http://127.0.0.1:4180/
Ports: FILM_PORT (4180), WEB_PORT (9182, the pump page), QMP_PORT (9181).
"""
import json
import os
import socket
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse
from urllib.request import urlopen

HERE = os.path.dirname(os.path.abspath(__file__))
SERIAL = os.path.join(os.environ.get("VM_DIR", "vm"), "serial.log")
PORT = int(os.environ.get("FILM_PORT", "4180"))
WEB = int(os.environ.get("WEB_PORT", "9182"))
QMP = int(os.environ.get("QMP_PORT", "9181"))
KEEP = ("stuckstop", "launcher", "start.sh", "Startup complete", "---> Starting", "QNX Boot")
ACTIONS = {
    "crash": "slay -9 pump_dosing",
    "hang": "touch /dev/shmem/pd_stall_dosing",
    "ack": "echo ack > /dev/stuckstop",
    "failrestart": "touch /dev/shmem/pd_fault_dosing; slay -9 pump_dosing",
    "runaway": "/data/stuckstop/runaway",
}
def boot_offset():
    """Show the serial console from the start of the latest boot."""
    try:
        data = open(SERIAL, "rb").read()
    except OSError:
        return 0
    at = data.rfind(b"non UEFI")
    return at if at >= 0 else len(data)


start_offset = boot_offset()
events = []


def serial_tail(n=18):
    try:
        with open(SERIAL, "rb") as f:
            f.seek(start_offset)
            text = f.read().decode("utf-8", "replace")
    except OSError:
        return []
    lines = ["".join(ch for ch in ln if ch >= " ").rstrip() for ln in text.split("\n")]
    keep = [ln for ln in lines if any(k in ln for k in KEEP) and "FEEDING:" not in ln]   # not the 10 s heartbeat
    return [ln.replace("---> ", "") for ln in keep][-n:]


def qmp_events():
    """Collect QEMU's events; reconnect when the connection drops."""
    while True:
        try:
            s = socket.create_connection(("127.0.0.1", QMP), timeout=10)
            s.sendall(b'{"execute": "qmp_capabilities"}\n')
            s.settimeout(None)
            buf = b""
            while True:
                chunk = s.recv(4096)
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    ev = json.loads(line)
                    if ev.get("event") in ("WATCHDOG", "RESET"):
                        data = ev.get("data", {})
                        what = data.get("action") or data.get("reason", "")
                        stamp = time.strftime("%H:%M:%S", time.localtime(ev["timestamp"]["seconds"]))
                        events.append(f"{stamp}  {ev['event']}  {what}")
        except OSError:
            pass
        time.sleep(2)


def display_online():
    try:
        return urlopen(f"http://127.0.0.1:{WEB}/s", timeout=0.4).status == 200
    except OSError:
        return False


def act(what):
    cmd = ["sh", os.path.join(HERE, "vm.sh"), "ssh", ACTIONS[what]]
    if what == "runaway":       # never returns: the machine is starved, then reset
        subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    else:
        subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)


PAGE = """<!doctype html><html><head><meta charset="utf-8"><title>StuckStop demo</title><style>
*{box-sizing:border-box}body{margin:0;width:1920px;height:1080px;overflow:hidden;background:#080c11;color:#e6edf3;
font:18px/1.35 'Segoe UI',system-ui,sans-serif}
header{height:76px;display:flex;align-items:center;justify-content:space-between;padding:0 28px;border-bottom:1px solid #1d2733}
header b{font-size:26px}header span{color:#8b98a5;font-size:18px}
.left{position:absolute;left:20px;top:92px;width:1100px;height:972px}
.right{position:absolute;left:1140px;top:92px;width:760px}
h2{margin:0 0 8px;font-size:15px;color:#8b98a5;text-transform:uppercase;letter-spacing:.06em;font-weight:600}
.frame{width:1100px;height:940px;overflow:hidden;border-radius:12px;border:1px solid #1d2733;background:#0e141b}
iframe{width:917px;height:784px;border:0;transform:scale(1.2);transform-origin:0 0}
.btns{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-bottom:18px}
button{height:52px;border-radius:10px;border:1px solid #33465a;background:#16212d;color:#e6edf3;font:600 18px 'Segoe UI';cursor:pointer}
button.ack{border-color:#2f6f45}button.hard{border-color:#7a3a3a}
pre{margin:0 0 18px;border-radius:12px;border:1px solid #1d2733;background:#0a1016;padding:12px 14px;
font:14px/1.45 Consolas,monospace;white-space:pre-wrap;overflow:hidden}
#serial{height:452px}#events{height:118px}
.w{color:#ff7b72;font-weight:700}.p{color:#e3b341}.r{color:#3fb950}
</style></head><body>
<header><b>StuckStop &middot; live</b><span>QNX 8.0 on QEMU x86_64 &middot; emulated Intel 6300ESB hardware watchdog</span></header>
<div class="left"><h2>The pump &middot; page served by its display process on QNX</h2>
<div class="frame"><iframe src="http://127.0.0.1:WEBPORT/"></iframe></div></div>
<div class="right"><h2>Fault injector &middot; host test harness, over ssh</h2><div class="btns">
<button id="crash" onclick="act('crash')">Crash dosing</button>
<button id="hang" onclick="act('hang')">Hang dosing</button>
<button id="failrestart" class="hard" onclick="act('failrestart')">Crash dosing, restarts fail</button>
<button id="runaway" class="hard" onclick="act('runaway')">Starve every CPU</button>
<button id="ack" class="ack" onclick="act('ack')">Acknowledge alarm</button></div>
<h2 id="disp">Pump display process: ...</h2><h2>Serial console of the QNX machine</h2><pre id="serial"></pre>
<h2>QEMU's own record &middot; watchdog events over QMP</h2><pre id="events"></pre></div>
<script>
function act(w){fetch('/act?do='+w)}
function esc(t){return t.replace(/&/g,'&amp;').replace(/</g,'&lt;')}
function paint(l){var c=/WITHHELD|MISS|PREVIOUS RESET|SAFE STATE|TERMINATED|WATCHDOG/.test(l)?'w':/RESTART|RECOVERED|ACK:/.test(l)?'r':/REGISTER|ARMED|Startup/.test(l)?'p':'';
return c?'<span class="'+c+'">'+esc(l)+'</span>':esc(l)}
async function tick(){try{var s=await (await fetch('/state')).json();
document.getElementById('serial').innerHTML=s.serial.map(paint).join('\\n');
document.getElementById('disp').textContent='Pump display process: '+(s.display?'online':'offline');
document.getElementById('events').innerHTML=s.events.length?s.events.slice(-4).map(paint).join('\\n'):'(no watchdog event yet)';}catch(e){}}
setInterval(tick,500);tick();
</script></body></html>"""


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def send(self, body, ctype):
        b = body.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        u = urlparse(self.path)
        if u.path == "/state":
            self.send(json.dumps({"serial": serial_tail(), "events": events, "display": display_online()}), "application/json")
        elif u.path == "/act":
            what = parse_qs(u.query).get("do", [""])[0]
            if what in ACTIONS:
                threading.Thread(target=act, args=(what,), daemon=True).start()
            self.send('{"ok": true}', "application/json")
        else:
            self.send(PAGE.replace("WEBPORT", str(WEB)), "text/html; charset=utf-8")


if __name__ == "__main__":
    threading.Thread(target=qmp_events, daemon=True).start()
    print(f"demo console on http://127.0.0.1:{PORT}/ (serial from byte {start_offset})", flush=True)
    ThreadingHTTPServer(("127.0.0.1", PORT), H).serve_forever()
