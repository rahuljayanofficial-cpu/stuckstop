/* Client side of StuckStop: register a contract, check in, leave. */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include "stuckstop.h"

int pd_register(const char *name, unsigned period_ms, unsigned deadline_ms, unsigned checkpoints)
{
    struct pd_contract c;
    int fd, err;

    memset(&c, 0, sizeof c);
    strncpy(c.name, name, PD_NAME_MAX - 1);
    c.period_ms = period_ms;
    c.deadline_ms = deadline_ms;
    c.checkpoints = checkpoints;
    fd = open(getenv("STUCKSTOP_PATH") ? getenv("STUCKSTOP_PATH") : PD_PATH, O_RDWR);
    if (fd < 0)
        return -1;
    err = devctl(fd, DCMD_PD_REGISTER, &c, sizeof c, NULL);
    if (err != EOK) {
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

/* One pulse on the registered connection; it never blocks the caller. */
int pd_checkpoint(int fd, unsigned cycle, unsigned checkpoint)
{
    return MsgSendPulse(fd, -1, PD_PULSE_CHECKIN, PD_VALUE(cycle, checkpoint));
}

int pd_unregister(int fd)
{
    devctl(fd, DCMD_PD_UNREGISTER, NULL, 0, NULL);
    return close(fd);
}

int pd_status(int fd, struct pd_status *st)
{
    return devctl(fd, DCMD_PD_STATUS, st, sizeof *st, NULL);
}

/* The pump's safety outputs; created by stuckstop. */
struct pd_pump_io *pd_pump_io(void)
{
    struct pd_pump_io *io;
    int fd = shm_open(getenv("STUCKSTOP_PUMP") ? getenv("STUCKSTOP_PUMP") : PD_PUMP_SHM, O_RDWR, 0);

    if (fd < 0)
        return NULL;
    io = mmap(NULL, sizeof *io, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return io == MAP_FAILED ? NULL : io;
}
