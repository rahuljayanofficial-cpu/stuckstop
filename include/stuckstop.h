/*
 * StuckStop: the contract between safety processes and the
 * stuckstop driver (/dev/stuckstop).
 *
 * A safety process opens /dev/stuckstop, registers a contract (period,
 * deadline, number of checkpoints per cycle) with a devctl, then checks in
 * every cycle by sending one pulse per checkpoint, in order, on the same file descriptor. The driver feeds the
 * hardware watchdog only while every registered contract holds.
 */
#ifndef STUCKSTOP_H
#define STUCKSTOP_H

#include <stdint.h>
#include <devctl.h>
#include <sys/neutrino.h>

#define PD_PATH             "/dev/stuckstop"     /* clients: overridden by $STUCKSTOP_PATH */
#define PD_NAME_MAX         16
#define PD_MAX_CHECKPOINTS  8
#define PD_PUMP_SHM         "/stuckstop_pump"   /* simulated motor-enable line and alarm; $STUCKSTOP_PUMP */
#define PD_WEB_PORT         8080               /* the display process serves the status page here */

struct pd_contract {
    char     name[PD_NAME_MAX]; /* e.g. "dosing" */
    uint32_t period_ms;         /* how often the process completes a cycle */
    uint32_t deadline_ms;       /* longest allowed gap between two completed cycles */
    uint32_t checkpoints;       /* checkpoints per cycle, passed in order 1..n */
    int32_t  slot;              /* out: slot the driver assigned */
};

#define DCMD_PD_REGISTER    __DIOTF(_DCMD_MISC, 0x70, struct pd_contract)
#define DCMD_PD_UNREGISTER  __DION(_DCMD_MISC, 0x71)
#define DCMD_PD_ACK_SAFE    __DION(_DCMD_MISC, 0x72)  /* operator clears a latched safe state */

struct pd_status {
    uint32_t feeding;       /* 1 while stuckstop still feeds the hardware */
    uint32_t safe;          /* 1 while the pump's safe state is latched */
    uint32_t ok, failed;    /* processes on time / failed or missing */
    uint64_t feeds, misses, recoveries;
};
#define DCMD_PD_STATUS      __DIOF(_DCMD_MISC, 0x73, struct pd_status)

/* Check-in pulse: value = (cycle & 0xffffff) << 8 | checkpoint (1..n). */
#define PD_PULSE_CHECKIN    (_PULSE_CODE_MINAVAIL + 1)
#define PD_VALUE(cycle, cp) ((int)((((uint32_t)(cycle) & 0xffffffu) << 8) | ((uint32_t)(cp) & 0xffu)))

/*
 * The pump's safety outputs, shared memory standing in for real lines:
 * the driver alone clears motor_enable and raises alarm; the dosing loop
 * may run the motor only while motor_enable is set.
 */
struct pd_pump_io {
    volatile uint32_t motor_enable;  /* written by stuckstop only */
    volatile uint32_t alarm;         /* written by stuckstop only */
    volatile uint32_t motor_on;      /* written by the dosing loop */
    volatile uint32_t delivered_ul;  /* written by the dosing loop: volume delivered, microlitres */
    char reason[64];                 /* why the pump is in its safe state */
};

/* Client library (src/libstuckstop.c). */
int pd_register(const char *name, unsigned period_ms, unsigned deadline_ms, unsigned checkpoints);
int pd_checkpoint(int fd, unsigned cycle, unsigned checkpoint);
int pd_unregister(int fd);
int pd_status(int fd, struct pd_status *st);
struct pd_pump_io *pd_pump_io(void);

#endif
