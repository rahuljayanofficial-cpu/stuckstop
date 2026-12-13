# StuckStop

**A frozen infusion pump stops itself and calls for help.**

An infusion pump whose software freezes can keep pushing a drug, because the
motor keeps running. It can also quietly stop a critical one, and its screen
can look normal all the while. From 2005 to 2009 the FDA received about 56,000
adverse-event reports associated with infusion pumps and counted 87 recalls,
with software defects among the most common problems
([FDA white paper](https://www.fda.gov/medical-devices/infusion-pumps/white-paper-infusion-pump-improvement-initiative)).
Every pump has a hardware watchdog for this. But it is usually fed by a timer,
or by one thread of the program, so it keeps getting fed while the dosing loop
is stuck.

**The rule: QNX's hardware watchdog fires when any safety process stops doing
its job, not merely when a timer stops.**

StuckStop is a QNX 8.0 resource-manager driver (`/dev/stuckstop`). It feeds the
hardware watchdog only while every registered safety process checks in on time,
in order, every cycle. When one stops doing its job, the pump stops dosing and
sounds its alarm at once, and the process is restarted. If the restart fails,
the hardware watchdog resets the pump, which comes back in its safe state and
reports why.

## How it works

```
 pump_dosing  ─┐  pulses: checkpoint 1,2,3 of cycle n            ┌─ watchdog chip ─► machine reset
 pump_alarm   ─┼────────────────────────────────► stuckstop ─feed─┤   (only while every process is on time)
 pump_display ─┘  (open /dev/stuckstop, devctl REGISTER)     │    └─ locked on (-l): nobody can switch it off
       ▲                                                     ├─ safe state: motor enable off, alarm on
       └── pump_launcher restarts any that ends               └─ cause on disk before a reset; reported after it
```

1. Each safety process opens `/dev/stuckstop` and registers a **contract**:
   its period, its deadline, and how many checkpoints it passes per cycle.
   - dosing: every 250 ms, 3 checkpoints, deadline 1 s;
   - alarm: every 100 ms, 2 checkpoints, deadline 0.5 s;
   - display: every 500 ms, 2 checkpoints, deadline 2 s.
2. Every cycle it **checks in with one pulse per checkpoint**, in order, on the
   same file descriptor (`pd_checkpoint()` calls `MsgSendPulse()`). A pulse
   never blocks the safety loop.
3. `stuckstop` checks every contract on a periodic timer pulse. It **feeds the
   watchdog only if no process has failed for longer than the recovery window**.
4. A process can stop doing its job in four ways, and each is caught:
   - **It dies.** The kernel closes its connection, and the resource manager
     hears it at once (`io_close_ocb()`).
   - **It hangs.** No completed cycle within its deadline.
   - **It runs but is wrong.** Checkpoints arrive out of order. An example is
     a heartbeat thread that still says "alive" while the loop is stuck.
   - **It never comes.** Every process listed with `-n` must register within
     the boot grace `-g`, so "nobody registered" can't keep the watchdog fed.
5. The moment a process fails, the pump's **safe state** latches: motor enable
   off, alarm on. If the process is still running (hung or wrong), stuckstop
   **terminates it** so that the launcher can restart it.
6. **Recovery:** the failed process must come back and complete a full cycle
   within the recovery window (`-r`, 3 s), counted from its first miss. A
   crash loop cannot reset the window. If it recovers in time, feeding never
   stops. The alarm stays on until an operator acknowledges it
   (`echo ack > /dev/stuckstop`). The acknowledgement is refused while any
   process is failed, missing or not yet recovered.
7. **No recovery:** stuckstop writes the cause to disk and stops feeding, and
   within about 4 s the watchdog chip resets the machine. If stuckstop itself is
   killed, hangs or is starved of CPU, nobody feeds, and the result is the same.
   This is the case software watchdogs miss.
8. **After the reset,** stuckstop reads the chip's "last reset was a watchdog
   timeout" flag. It reports the recorded cause, or "no cause recorded:
   stuckstop could not run", and starts with the pump in its safe state.

The pump's display process serves a live status page at
`http://<target>:8080/`, which `scripts/vm.sh` forwards to the host's port 9182.

## The watchdog backend: emulated here, real on a board

The demo uses **QEMU's emulated Intel 6300ESB watchdog chip** as its backend, so
anyone can run it without hardware. Everything chip-specific lives in one file,
**`src/esb6300.c`**, behind the interface in `src/esb6300.h`:
- `esb_open()`;
- `esb_arm()`;
- `esb_feed()`;
- `esb_previous_timeout()` and `esb_clear_previous_timeout()`.

A real board's watchdog, such as an SoC watchdog from a QNX BSP, plugs in by
replacing that file with one that drives its registers. The supervision logic in
`src/stuckstop.c` does not change.

## QNX technology used, and where

| What | Where |
|---|---|
| Resource manager at `/dev/stuckstop` (`resmgr_attach`, `iofunc_*`, `dispatch_*`). `devctl` registers contracts and reads status, `read` gives the live state (`cat /dev/stuckstop`), `write` takes the operator's `ack` | `src/stuckstop.c`: `main()`, `io_devctl()`, `io_read()`, `io_write()` |
| Crash detection through the kernel closing a dead client's connection | `src/stuckstop.c`: `io_close_ocb()` |
| Pulses for check-ins (`MsgSendPulse`, `pulse_attach`, sender identified by `scoid`) and for the supervision tick (`timer_create` with `SIGEV_PULSE_INIT`) | `src/libstuckstop.c`: `pd_checkpoint()`; `src/stuckstop.c`: `on_checkin()`, `on_tick()` |
| One `SCHED_FIFO` thread at priority 60 makes every decision. The fault injector `runaway` spins one top-priority thread per CPU (`_syspage_ptr->num_cpu`) to show what only hardware can handle | `src/stuckstop.c`: `main()`; `demo/runaway.c` |
| PCI server API (`pci_device_find`, `pci_device_attach`, `pci_device_read_ba`) and `mmap_device_memory` for the chip's registers | `src/esb6300.c`: `esb_open()` |
| I/O privilege (`ThreadCtl(_NTO_TCTL_IO_LEVEL)`), `InterruptDisable`, and `out8`/`out16`/`in8` on the PCI configuration ports for the chip's configuration and lock registers | `src/esb6300.c`: `cfg_wr8()`, `cfg_wr16()`, `cfg_rd8()` |
| Process restart with `posix_spawn` and `wait` (the role SLM plays in a product), and SIGKILL of a process that stopped doing its job | `demo/pump_launcher.c`; `src/stuckstop.c`: `miss()` |

A low-level detail worth knowing: the 6300ESB acts on its two watchdog
configuration registers (word at 0x60, byte at 0x68) only when they are
accessed at their own width. `pci_device_cfg_wr8/16` reached the device here as
32-bit cycles, which only fill plain configuration storage. The enable bit then
reads back as set while the timer never starts. So `esb6300.c` writes those two
registers through the PCI configuration ports itself, at the right width, with
interrupts disabled for the address/data pair.

## Build

Needs QNX SDP 8.0 (qcc 12.2.0, variant `gcc_ntox86_64`).

```sh
source ~/qnx800/qnxsdp-env.sh && make          # Linux or macOS host
```
```bat
set QNX_SDP=C:\path\to\qnx800 && build.cmd      # Windows host
```

Everything goes to `build/x86_64/`:
- `stuckstop`, the driver;
- `pump_dosing`, `pump_alarm` and `pump_display`, one program in three roles;
- `pump_launcher`;
- `runaway`;
- `pd_selftest` and `esb_lock_test`, the tests.

## Run (QNX 8.0 on QEMU x86_64)

The target is a `mkqnximage --type=qemu --arch=x86_64` disk image, booted with
QEMU's emulated 6300ESB and the action "reset the machine" on timeout. The
environment for the scripts:
- `QEMU`: path to `qemu-system-x86_64`;
- `VM_DIR`: holds `disk`;
- `SSH_KEY`, `KNOWN_HOSTS`: for ssh to the target.

```sh
scripts/vm.sh start &          # -device i6300esb -action watchdog=reset; ssh 9180, QMP 9181/9183, page 9182
scripts/vm.sh wait
scripts/demo.sh deploy         # stuckstop, the launcher and the pump then start at every boot (scripts/target/start.sh)
python scripts/qmp.py hmp system_reset
scripts/demo.sh status         # cat /dev/stuckstop
scripts/demo.sh kill dosing          # crash: restarted in time, no reset
scripts/demo.sh fault stall dosing   # hang behind a live heartbeat thread: terminated, restarted
scripts/demo.sh ack                  # operator acknowledgement
scripts/demo.sh fault fault dosing; scripts/demo.sh kill dosing   # restart fails: hardware reset
scripts/demo.sh runaway              # CPU starved: hardware reset
scripts/demo.sh tests                # automated tests
scripts/campaign.sh                  # all of the above, once, with QEMU's events recorded over QMP
python scripts/film_view.py          # the demo console used for the video, on port 4180
```

The demo console is a page on the host. It shows the pump's status page, the
QNX machine's serial console and QEMU's own watchdog events side by side, with
one button per fault. The buttons are a test harness that runs the commands
above over ssh.

## Tests

- `tests/run_tests.sh` runs on the target. It starts a fresh test-mode
  `stuckstop -T` for each case: the same logic, with no hardware, at
  `/dev/stuckstop-test`. It then runs `pd_selftest <case>` against it. The
  cases are:
  - `good`: a process that keeps its contract, then leaves cleanly;
  - `order`, `deadline`, `crash`: the three ways a running process fails;
  - `recover` and `norecover`: a restart in time, and one that doesn't come;
  - `deadline_recover`: a hang, then a restart in time, and no reset;
  - `ack`;
  - `duplicate`: a live name taken twice;
  - `required`: a listed process that never comes;
  - `terminate`: a hung process is killed so that it can restart.
- `tests/esb_lock_test.c`: with `stuckstop -l` running, another process writes
  0 to the 6300ESB's lock register. The test passes if the watchdog stays
  enabled.

## How this differs from what exists

- **QNX `wdtkick`** is a board-specific kicker delivered in BSPs. It writes the
  watchdog registers periodically, so the board stays alive as long as
  `wdtkick` itself runs. Here the kick happens only while every safety process
  checks in on time.
- **HAM heartbeats and SLM restarts** detect and restart failed processes.
  Here that detection also gates the *hardware* watchdog: a restart must
  complete a full cycle within a bounded window, and the hardware takes over
  when recovery fails or when the supervisor itself cannot run.
- **AUTOSAR's Watchdog Manager** (alive, deadline and logical supervision
  feeding a watchdog driver) is the pattern. This is a QNX-native form of it:
  - contracts on a resource manager;
  - pulses as checkpoints;
  - the kernel's connection cleanup as instant crash detection;
  - a separate, restartable driver process, while the hardware covers what
    no process can.
- **No existing QNX 8 driver for the Intel 6300ESB watchdog was found** in
  three places:
  - the SDP 8.0 target tree (`target/qnx/x86_64`). There is no watchdog or
    6300ESB driver; the only "6300" string is in `devb-ahci`, the SATA driver
    for the same chipset;
  - the QNX 8.0 Utilities Reference for `wdtkick`, which says watchdog
    modules are board-specific and come in BSPs;
  - the QNX 8.0.1 driver release notes. Their QEMU drivers are block,
    console and random only.

## Evidence

This comes from one run of `scripts/campaign.sh` on the final build on 13 Dec 2026:
QNX 8.0 in QEMU 11.1 with two vCPUs, with `-device i6300esb -action watchdog=reset`.
The counts come from that run's serial console and from QEMU's own QMP event stream.
The video is a second run of the same faults on the same build.

| Scenario | What happened | Hardware reset |
|---|---|---|
| Boot | stuckstop armed the watchdog chip, locked on. Dosing, alarm and display registered within the 30 s grace | no |
| Rule tests, test mode | 11 of 11 passed | n/a |
| Lock test | lock register `0x03` before and after another process wrote `0x00`: PASS | no |
| Dosing killed | MISS (connection closed), safe state, launcher restart, RECOVERED 30 ms after the miss; feeding never stopped | no |
| Dosing hung behind a live heartbeat thread | MISS ("checkpoint 1 of cycle 40 arrived while checkpoint 3 of cycle 39 was due"), TERMINATED, restart, RECOVERED | no |
| Operator acknowledgement | after each recovery and each reboot: motor enable on, alarm off | n/a |
| Dosing killed, every restart fails | MISS, FEED WITHHELD 3.06 s later, QEMU `WATCHDOG` event, cause reported after the reboot | yes |
| Boot without the launcher | dosing, alarm and display "required, but not registered within the 30000 ms boot grace", FEED WITHHELD 3.2 s later, QEMU `WATCHDOG` event, cause reported after the reboot | yes |
| `runaway`: a priority-255 thread spinning on each CPU | stuckstop could not run, so nothing fed the watchdog: QEMU `WATCHDOG` event, reboot reports "no cause recorded: stuckstop could not run (killed, hung or starved of CPU)" | yes |

Totals from that run:
- misses: 6;
- hung processes terminated: 1;
- launcher restarts: 10 (8 of them in the failed-restart case, where none came up);
- recoveries without a reset: 2;
- feeds withheld: 2;
- hardware resets: 3 (QEMU's QMP stream shows 3 `WATCHDOG` events, all with action `reset`);
- causes reported after the reboot: 3 of 3;
- operator acknowledgements: 4.

These lines come from the serial console during the hung-loop scenario and the
runaway scenario:

```
stuckstop    85.226 MISS dosing (pid 1196058): checkpoint 1 of cycle 40 arrived while checkpoint 3 of cycle 39 was due
stuckstop    85.229 TERMINATED dosing (pid 1196058) so that it can be restarted
stuckstop    85.250 RECOVERED dosing (pid 1310746): restarted and completed a full cycle 24 ms after the miss
   ... later, runaway: no stuckstop line at all until the watchdog chip resets the machine ...
stuckstop     0.048 PREVIOUS RESET: the 6300ESB watchdog reset this machine. Cause: no cause recorded: stuckstop could not run (killed, hung or starved of CPU)
```

QEMU here is plain TCG emulation. The times in these logs are those of our own
program, not measurements of QNX.

## Licence

MIT, see `LICENSE`.
