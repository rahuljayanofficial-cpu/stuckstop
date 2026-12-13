/*
 * stuckstop: a QNX 8.0 resource manager that feeds the Intel 6300ESB hardware
 * watchdog only while every registered safety process checks in, by pulse, on
 * time and in order.
 *
 *   stuckstop [-n name,name,...] [-g grace_ms] [-r recover_ms] [-f feed_ms] [-t stage_ms]
 *            [-l] [-c cause_file] [-o console] [-K] [-T] [-P path] [-S pump_shm]
 *
 * Each safety process opens /dev/stuckstop, registers a contract (period,
 * deadline, checkpoints per cycle) and sends one pulse per checkpoint, in
 * order, every cycle. One thread makes every decision:
 *   - a process that dies is seen at once: the kernel closes its connection;
 *   - a process that hangs, or passes its checkpoints out of order, misses;
 *     stuckstop terminates it so that its launcher can restart it;
 *   - a required process (-n) that has not registered by the end of the boot
 *     grace (-g) misses too;
 *   - a miss latches the pump's safe state (motor enable off, alarm on) until
 *     an operator acknowledges it (`echo ack > /dev/stuckstop`);
 *   - a failed process must come back and complete a full cycle within the
 *     recovery window (-r), counted from its first miss; otherwise stuckstop
 *     writes the cause to disk and stops feeding, and the 6300ESB resets the
 *     machine;
 *   - if stuckstop itself cannot run (killed, hung, starved of CPU), nobody
 *     feeds, and the 6300ESB resets the machine.
 * After a watchdog reset, stuckstop reports the recorded cause and starts with
 * the pump in its safe state. -l locks the 6300ESB on until the next reset.
 * -T runs the same logic without hardware, for the automated tests.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include "stuckstop.h"
#include "esb6300.h"

#define MAX_CLIENTS     16
#define PD_PULSE_TICK   (_PULSE_CODE_MINAVAIL + 2)
#define TICK_PRIO       60
#define MS              1000000ull
#define NEVENTS         10

enum cstate { C_FREE, C_EXPECTED, C_OK, C_FAILED };
static const char *const state_name[] = { "free", "expected", "ok", "FAILED" };

struct client {
    enum cstate        state;
    int                required;   /* listed with -n: its absence is a failure */
    struct pd_contract c;
    iofunc_ocb_t      *ocb;        /* the open connection the contract lives on */
    int                scoid;      /* its server connection id: identifies its pulses */
    pid_t              pid;
    uint32_t           seq;        /* cycle in progress */
    uint32_t           next_cp;    /* checkpoint expected next, 1..n */
    uint64_t           last_done;  /* last completed cycle (or registration) */
    uint64_t           episode;    /* first miss of a failure not yet recovered; 0 if none */
    uint64_t           cycles;
    unsigned           restarts;
    char               why[112];
};

static struct client clients[MAX_CLIENTS];
static struct esb6300 *esb;            /* NULL in test mode */
static struct pd_pump_io *pump;
static FILE *console;
static const char *path = PD_PATH, *pump_shm = PD_PUMP_SHM, *cause_path = "/data/stuckstop.cause";
static unsigned feed_ms = 200, stage_ms = 2000, recover_ms = 3000, grace_ms = 30000;
static int lock_hw, test_mode, terminate_on_miss = 1, feeding = 1, safe_latched;
static uint64_t t0, feeds, misses, recoveries, last_report;
static char boot_cause[160] = "normal start";
static char events[NEVENTS][176];
static unsigned nevents;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void logev(const char *fmt, ...)
{
    char line[160];
    va_list ap;
    unsigned ms = (unsigned)((now_ns() - t0) / MS);

    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    snprintf(events[nevents++ % NEVENTS], sizeof events[0], "%5u.%03u %s", ms / 1000, ms % 1000, line);
    printf("stuckstop %5u.%03u %s\n", ms / 1000, ms % 1000, line);
    fflush(stdout);
    if (console != NULL) {
        fprintf(console, "stuckstop %5u.%03u %s\r\n", ms / 1000, ms % 1000, line);
        fflush(console);
    }
}

static void write_cause(const char *cause)
{
    int fd = open(cause_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (fd < 0)
        return;
    (void)!write(fd, cause, strlen(cause));
    fsync(fd);
    close(fd);
}

static void pump_safe(const char *reason)
{
    if (pump != NULL) {
        pump->motor_enable = 0;
        pump->alarm = 1;
        snprintf(pump->reason, sizeof pump->reason, "%s", reason);
    }
    if (!safe_latched)
        logev("SAFE STATE: motor enable off, alarm on (%s)", reason);
    safe_latched = 1;
}

/* A broken contract. `terminate`: the process may still be alive (hung or wrong). */
static void miss(struct client *cl, int terminate, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(cl->why, sizeof cl->why, fmt, ap);
    va_end(ap);
    misses++;
    cl->state = C_FAILED;
    if (cl->episode == 0)
        cl->episode = now_ns();
    logev("MISS %s (pid %d): %s", cl->c.name, (int)cl->pid, cl->why);
    pump_safe(cl->c.name);
    if (terminate && terminate_on_miss && cl->pid > 0 && kill(cl->pid, SIGKILL) == 0)
        logev("TERMINATED %s (pid %d) so that it can be restarted", cl->c.name, (int)cl->pid);
}

static void withhold(const struct client *cl)
{
    char cause[176];

    if (!feeding)
        return;
    feeding = 0;
    snprintf(cause, sizeof cause, "%s (pid %d) %s; not recovered within %u ms",
             cl->c.name, (int)cl->pid, cl->why, recover_ms);
    write_cause(cause);
    logev("FEED WITHHELD: %s", cause);
    if (esb != NULL)
        logev("the 6300ESB will reset the machine in about %u ms", 2 * esb_stage_ms(esb));
}

static struct client *by_ocb(const iofunc_ocb_t *ocb)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].state != C_FREE && clients[i].ocb == ocb)
            return &clients[i];
    return NULL;
}

static struct client *by_scoid(int scoid)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].state == C_OK && clients[i].ocb != NULL && clients[i].scoid == scoid)
            return &clients[i];
    return NULL;
}

/* Supervision tick: check every contract, then feed only if none has failed for too long. */
static int on_tick(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    uint64_t now = now_ns();
    unsigned ok = 0, bad = 0;
    (void)ctp; (void)code; (void)flags; (void)handle;

    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *cl = &clients[i];

        if (cl->state == C_EXPECTED && now - t0 > grace_ms * MS)
            miss(cl, 0, "required, but not registered within the %u ms boot grace", grace_ms);
        if (cl->state == C_OK && now - cl->last_done > cl->c.deadline_ms * MS)
            miss(cl, 1, "no completed cycle within its %u ms deadline (stuck before checkpoint %u of %u, cycle %u)",
                 cl->c.deadline_ms, cl->next_cp, cl->c.checkpoints, cl->seq);
        /* fresh clock: miss() above may have opened the episode after `now` was read */
        if (cl->episode != 0 && now_ns() - cl->episode > recover_ms * MS)
            withhold(cl);
        if (cl->state == C_OK && cl->episode == 0)
            ok++;
        else if (cl->state != C_FREE)
            bad++;
    }
    if (feeding) {
        if (esb != NULL)
            esb_feed(esb);
        feeds++;
    }
    if (now - last_report > 10000 * MS) {
        last_report = now;
        logev("%s: fed %llu times; %u process(es) on time, %u failed or missing",
              feeding ? "FEEDING" : "NOT FEEDING", (unsigned long long)feeds, ok, bad);
    }
    return 0;
}

/* Check-in pulse: one checkpoint of one cycle, from one registered connection. */
static int on_checkin(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    struct client *cl = by_scoid(ctp->msg->pulse.scoid);
    uint32_t v = (uint32_t)ctp->msg->pulse.value.sival_int;
    uint32_t cp = v & 0xff, seq = v >> 8;
    (void)code; (void)flags; (void)handle;

    if (cl == NULL)
        return 0;   /* unknown, or failed: a failed process must re-register to be trusted again */
    if (cp == cl->next_cp && (cp == 1 || seq == cl->seq)) {
        if (cp == 1)
            cl->seq = seq;
        if (cp < cl->c.checkpoints) {
            cl->next_cp = cp + 1;
            return 0;
        }
        cl->cycles++;
        cl->last_done = now_ns();
        cl->next_cp = 1;
        if (cl->episode != 0) {
            logev("RECOVERED %s (pid %d): restarted and completed a full cycle %llu ms after the miss",
                  cl->c.name, (int)cl->pid, (unsigned long long)((cl->last_done - cl->episode) / MS));
            cl->episode = 0;
            recoveries++;
        }
        return 0;
    }
    miss(cl, 1, "checkpoint %u of cycle %u arrived while checkpoint %u of cycle %u was due",
         cp, seq, cl->next_cp, cl->seq);
    return 0;
}

static int do_register(resmgr_context_t *ctp, iofunc_ocb_t *ocb, struct pd_contract *c)
{
    struct client *cl = NULL;

    c->name[PD_NAME_MAX - 1] = '\0';
    if (c->name[0] == '\0' || c->checkpoints < 1 || c->checkpoints > PD_MAX_CHECKPOINTS ||
        c->period_ms == 0 || c->deadline_ms < c->period_ms)
        return EINVAL;
    if (by_ocb(ocb) != NULL)
        return EBUSY;
    for (int i = 0; i < MAX_CLIENTS && cl == NULL; i++)
        if (clients[i].state != C_FREE && strcmp(clients[i].c.name, c->name) == 0)
            cl = &clients[i];
    if (cl != NULL && cl->state == C_OK)
        return EEXIST;
    if (cl != NULL && cl->state == C_FAILED) {
        cl->restarts++;
        logev("RESTART %s: new pid %d registered %llu ms after the miss", c->name, ctp->info.pid,
              (unsigned long long)((now_ns() - cl->episode) / MS));
    } else {
        for (int i = 0; i < MAX_CLIENTS && cl == NULL; i++)
            if (clients[i].state == C_FREE)
                cl = &clients[i];
        if (cl == NULL)
            return ENOSPC;
        logev("REGISTER %s (pid %d): period %u ms, deadline %u ms, %u checkpoints per cycle%s",
              c->name, ctp->info.pid, c->period_ms, c->deadline_ms, c->checkpoints,
              cl->required ? ", required" : "");
    }
    c->slot = (int32_t)(cl - clients);
    cl->c = *c;
    cl->ocb = ocb;
    cl->scoid = ctp->info.scoid;
    cl->pid = ctp->info.pid;
    cl->seq = 0;
    cl->next_cp = 1;
    cl->last_done = now_ns();    /* the first deadline counts from registration */
    cl->cycles = 0;
    cl->state = C_OK;
    return EOK;
}

static int ack(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].state == C_FAILED || clients[i].state == C_EXPECTED || clients[i].episode != 0)
            return EBUSY;   /* nothing to acknowledge while a process is failed, missing or not yet recovered */
    if (pump != NULL) {
        pump->alarm = 0;
        pump->reason[0] = '\0';
        pump->motor_enable = 1;
    }
    if (safe_latched)
        logev("ACK: operator cleared the safe state; motor enable on, alarm off");
    safe_latched = 0;
    return EOK;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    struct client *cl;
    struct pd_status *st;
    unsigned nbytes = 0;

    if (status != _RESMGR_DEFAULT)
        return status;
    switch (msg->i.dcmd) {
    case DCMD_PD_REGISTER:
        if (msg->i.nbytes < sizeof(struct pd_contract))
            return EINVAL;
        status = do_register(ctp, ocb, _DEVCTL_DATA(msg->i));
        if (status != EOK)
            return status;
        nbytes = sizeof(struct pd_contract);
        break;
    case DCMD_PD_UNREGISTER:
        cl = by_ocb(ocb);
        if (cl == NULL)
            return ENOENT;
        cl->ocb = NULL;
        if (cl->state != C_OK)
            break;
        if (cl->required) {
            miss(cl, 0, "required, but unregistered");
        } else {
            logev("UNREGISTER %s (pid %d): left cleanly after %llu cycles",
                  cl->c.name, (int)cl->pid, (unsigned long long)cl->cycles);
            memset(cl, 0, sizeof *cl);
        }
        break;
    case DCMD_PD_ACK_SAFE:
        status = ack();
        if (status != EOK)
            return status;
        break;
    case DCMD_PD_STATUS:
        st = _DEVCTL_DATA(msg->o);
        memset(st, 0, sizeof *st);
        st->feeding = (uint32_t)feeding;
        st->safe = (uint32_t)safe_latched;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].state == C_OK && clients[i].episode == 0)
                st->ok++;
            else if (clients[i].state != C_FREE)
                st->failed++;
        }
        st->feeds = feeds;
        st->misses = misses;
        st->recoveries = recoveries;
        nbytes = sizeof *st;
        break;
    default:
        return ENOSYS;
    }
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.ret_val = EOK;
    msg->o.nbytes = nbytes;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + nbytes);
}

/* `echo ack > /dev/stuckstop`: operator acknowledgement. */
static int io_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *ocb)
{
    char buf[8] = "";
    size_t n = _IO_WRITE_GET_NBYTES(msg);
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);

    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    resmgr_msgread(ctp, buf, n < sizeof buf - 1 ? n : sizeof buf - 1, sizeof msg->i);
    if (strncmp(buf, "ack", 3) != 0)
        return EINVAL;
    status = ack();
    if (status != EOK)
        return status;
    _IO_SET_WRITE_NBYTES(ctp, n);
    return EOK;
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, iofunc_ocb_t *ocb)
{
    struct client *cl = by_ocb(ocb);

    if (cl != NULL) {
        if (cl->state == C_OK)
            miss(cl, 0, "connection closed without unregistering: the process ended");
        cl->ocb = NULL;
        cl->scoid = -1;
    }
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

/* `cat /dev/stuckstop` prints the current state and the latest events. */
static int status_text(char *b, size_t n)
{
    uint64_t now = now_ns();
    int len = snprintf(b, n,
        "stuckstop: %s, feed every %u ms, %s, fed %llu times\n"
        "pump: motor enable %s, alarm %s%s%s\n"
        "misses %llu, recoveries %llu, last boot: %s\n"
        "%-9s %-8s %-9s %-8s %-9s %-12s %s\n",
        esb == NULL ? "TEST MODE (no hardware)" : lock_hw ? "6300ESB armed and locked" : "6300ESB armed",
        feed_ms, feeding ? "FEEDING" : "NOT FEEDING", (unsigned long long)feeds,
        pump && pump->motor_enable ? "on" : "off", pump && pump->alarm ? "ON" : "off",
        pump && pump->reason[0] ? ": " : "", pump ? pump->reason : "",
        (unsigned long long)misses, (unsigned long long)recoveries, boot_cause,
        "name", "pid", "state", "restarts", "cycles", "since-cycle", "why");
    for (int i = 0; i < MAX_CLIENTS && len < (int)n; i++) {
        const struct client *cl = &clients[i];

        if (cl->state == C_FREE)
            continue;
        len += snprintf(b + len, n - (size_t)len, "%-9s %-8d %-9s %-8u %-9llu %-12llu %s\n",
                        cl->c.name, (int)cl->pid,
                        cl->state == C_OK && cl->episode ? "recovering" : state_name[cl->state],
                        cl->restarts, (unsigned long long)cl->cycles,
                        cl->state == C_EXPECTED ? 0ull : (unsigned long long)((now - cl->last_done) / MS),
                        cl->state == C_FAILED || cl->episode ? cl->why : "");
    }
    if (len < (int)n)
        len += snprintf(b + len, n - (size_t)len, "recent events:\n");
    for (unsigned k = nevents > NEVENTS ? nevents - NEVENTS : 0; k < nevents && len < (int)n; k++)
        len += snprintf(b + len, n - (size_t)len, "  %s\n", events[k % NEVENTS]);
    return len < (int)n ? len : (int)n - 1;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    static char buf[6144];  /* one dispatch thread: replied before the next request */
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    int len;
    size_t n;

    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    len = status_text(buf, sizeof buf);
    if (ocb->offset >= len) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }
    n = (size_t)(len - ocb->offset);
    if (n > msg->i.nbytes)
        n = msg->i.nbytes;
    SETIOV(ctp->iov, buf + ocb->offset, n);
    ocb->offset += (off_t)n;
    _IO_SET_READ_NBYTES(ctp, n);
    return _RESMGR_NPARTS(1);
}

static void open_pump(int boot_safe)
{
    int fd = shm_open(pump_shm, O_RDWR | O_CREAT, 0644);

    if (fd < 0 || ftruncate(fd, sizeof *pump) != 0) {
        perror("stuckstop: pump outputs");
        exit(1);
    }
    pump = mmap(NULL, sizeof *pump, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (pump == MAP_FAILED) {
        perror("stuckstop: pump outputs");
        exit(1);
    }
    if (boot_safe) {
        pump_safe("the machine was reset by the watchdog");
    } else {
        pump->alarm = 0;
        pump->reason[0] = '\0';
        pump->motor_enable = 1;
    }
}

static void check_boot(void)
{
    char cause[160] = "";
    int fd;

    if (esb == NULL || !esb_previous_timeout(esb)) {
        if (esb != NULL)
            logev("previous reset: not caused by the watchdog");
        unlink(cause_path);
        open_pump(0);
        return;
    }
    fd = open(cause_path, O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, cause, sizeof cause - 1);
        cause[n > 0 ? n : 0] = '\0';
        close(fd);
    }
    if (cause[0] == '\0')
        snprintf(cause, sizeof cause, "no cause recorded: stuckstop could not run (killed, hung or starved of CPU)");
    snprintf(boot_cause, sizeof boot_cause, "reset by the 6300ESB watchdog: %s", cause);
    logev("PREVIOUS RESET: the 6300ESB watchdog reset this machine. Cause: %s", cause);
    esb_clear_previous_timeout(esb);
    unlink(cause_path);
    sync();     /* a cause must not come back from disk after the next reset */
    open_pump(1);
}

/* Pre-register the required names: each must register before the boot grace ends. */
static void expect(const char *list)
{
    char names[128];

    snprintf(names, sizeof names, "%s", list);
    for (char *s = strtok(names, ","); s != NULL; s = strtok(NULL, ",")) {
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].state == C_FREE) {
                clients[i].state = C_EXPECTED;
                clients[i].required = 1;
                snprintf(clients[i].c.name, sizeof clients[i].c.name, "%s", s);
                clients[i].pid = -1;
                break;
            }
        }
    }
}

int main(int argc, char *argv[])
{
    resmgr_connect_funcs_t cfuncs;
    resmgr_io_funcs_t iofuncs;
    resmgr_attr_t rattr;
    static iofunc_attr_t attr;
    dispatch_t *dpp;
    dispatch_context_t *ctp;
    struct sigevent ev;
    struct itimerspec its;
    struct sched_param sp = { .sched_priority = TICK_PRIO };
    timer_t tid;
    const char *required = NULL;
    int opt;

    t0 = last_report = now_ns();
    while ((opt = getopt(argc, argv, "f:t:r:c:o:ln:g:KTP:S:")) != -1) {
        switch (opt) {
        case 'f': feed_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 't': stage_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'r': recover_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'c': cause_path = optarg; break;
        case 'o': console = fopen(optarg, "w"); break;
        case 'l': lock_hw = 1; break;
        case 'n': required = optarg; break;
        case 'g': grace_ms = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'K': terminate_on_miss = 0; break;
        case 'T': test_mode = 1; break;
        case 'P': path = optarg; break;
        case 'S': pump_shm = optarg; break;
        default:
            fprintf(stderr, "usage: stuckstop [-n name,name,...] [-g grace_ms] [-r recover_ms] [-f feed_ms] [-t stage_ms]\n"
                            "                [-l] [-c cause_file] [-o console] [-K] [-T] [-P path] [-S pump_shm]\n");
            return 2;
        }
    }
    if (feed_ms == 0 || feed_ms * 2 >= stage_ms) {
        fprintf(stderr, "stuckstop: feed period must be well under one stage (%u ms)\n", stage_ms);
        return 2;
    }
    if (required != NULL)
        expect(required);
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    if (!test_mode) {
        /* libpci reads PCI configuration space through I/O ports with interrupts off */
        if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(uintptr_t)(_NTO_IO_LEVEL_2 | _NTO_TCTL_IO_LEVEL_INHERIT)) == -1) {
            perror("stuckstop: ThreadCtl(_NTO_TCTL_IO_LEVEL)");
            return 1;
        }
        esb = esb_open();
        if (esb == NULL)
            return 1;
        logev("found the Intel 6300ESB watchdog: %s", esb_where(esb));
    }
    check_boot();

    dpp = dispatch_create();
    if (dpp == NULL) {
        perror("stuckstop: dispatch_create");
        return 1;
    }
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    iofuncs.devctl = io_devctl;
    iofuncs.close_ocb = io_close_ocb;
    iofuncs.read = io_read;
    iofuncs.write = io_write;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &attr) == -1) {
        perror("stuckstop: resmgr_attach");
        return 1;
    }
    if (pulse_attach(dpp, 0, PD_PULSE_CHECKIN, on_checkin, NULL) == -1 ||
        pulse_attach(dpp, 0, PD_PULSE_TICK, on_tick, NULL) == -1) {
        perror("stuckstop: pulse_attach");
        return 1;
    }
    SIGEV_PULSE_INIT(&ev, message_connect(dpp, MSG_FLAG_SIDE_CHANNEL), TICK_PRIO, PD_PULSE_TICK, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        perror("stuckstop: timer_create");
        return 1;
    }
    its.it_value.tv_sec = its.it_interval.tv_sec = feed_ms / 1000;
    its.it_value.tv_nsec = its.it_interval.tv_nsec = (long)(feed_ms % 1000) * 1000000L;

    if (esb != NULL) {
        if (esb_arm(esb, stage_ms, lock_hw) != 0) {
            fprintf(stderr, "stuckstop: the 6300ESB did not accept the enable bit\n");
            return 1;
        }
        logev("ARMED: 6300ESB with two stages of %u ms%s; fed every %u ms only while every registered safety process checks in on time",
              esb_stage_ms(esb), lock_hw ? ", locked on until reset" : "", feed_ms);
    } else {
        logev("TEST MODE at %s: no hardware watchdog", path);
    }
    if (required != NULL)
        logev("REQUIRED: %s, each within a boot grace of %u ms", required, grace_ms);
    timer_settime(tid, 0, &its, NULL);

    ctp = dispatch_context_alloc(dpp);
    for (;;) {
        dispatch_context_t *got = dispatch_block(ctp);

        if (got == NULL)
            continue;
        ctp = got;
        dispatch_handler(ctp);
    }
}
