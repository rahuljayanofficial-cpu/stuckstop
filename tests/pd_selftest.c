/*
 * pd_selftest: automated tests of stuckstop's rules, run on the target against
 * a test-mode instance (stuckstop -T: the same logic, no hardware). One case per
 * fresh instance; tests/run_tests.sh starts them.
 *
 *   STUCKSTOP_PATH=/dev/stuckstop-test pd_selftest <case>
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#include "stuckstop.h"

static const char *name;

#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL %s: %s\n", name, msg); return 1; } } while (0)

static void ms(unsigned n)
{
    struct timespec ts = { n / 1000, (long)(n % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static struct pd_status status(void)
{
    struct pd_status s;
    int f = open(getenv("STUCKSTOP_PATH"), O_RDONLY);

    memset(&s, 0, sizeof s);
    pd_status(f, &s);
    close(f);
    return s;
}

static void cycles(int fd, unsigned from, unsigned n, unsigned cps)
{
    for (unsigned c = from; c < from + n; c++) {
        for (unsigned cp = 1; cp <= cps; cp++)
            pd_checkpoint(fd, c, cp);
        ms(50);
    }
}

/* A child that registers, completes n cycles, then ends without unregistering. */
static pid_t crashing_child(unsigned n)
{
    pid_t pid = fork();

    if (pid == 0) {
        int fd = pd_register("t", 50, 300, 2);
        cycles(fd, 1, n, 2);
        _exit(0);
    }
    return pid;
}

static int ack(void)
{
    int f = open(getenv("STUCKSTOP_PATH"), O_WRONLY);
    int ok = write(f, "ack", 3) == 3;
    close(f);
    return ok;
}

int main(int argc, char *argv[])
{
    struct pd_status s;
    int fd, st;
    pid_t pid;

    name = argc > 1 ? argv[1] : "";
    if (strcmp(name, "good") == 0) {            /* a process that keeps its contract */
        fd = pd_register("t", 50, 300, 3);
        CHECK(fd >= 0, "register failed");
        cycles(fd, 1, 20, 3);
        s = status();
        CHECK(s.misses == 0 && s.feeding && s.ok == 1, "a good process caused a miss");
        pd_unregister(fd);
        ms(100);
        s = status();
        CHECK(s.misses == 0 && s.ok == 0, "a clean unregister counted as a miss");
    } else if (strcmp(name, "order") == 0) {    /* checkpoint 3 right after 1 */
        fd = pd_register("t", 50, 300, 3);
        pd_checkpoint(fd, 1, 1);
        pd_checkpoint(fd, 1, 3);
        ms(100);
        s = status();
        CHECK(s.misses == 1 && s.safe, "out-of-order checkpoint not caught");
    } else if (strcmp(name, "deadline") == 0) { /* one cycle, then silence */
        fd = pd_register("t", 50, 300, 2);
        cycles(fd, 1, 1, 2);
        ms(600);
        s = status();
        CHECK(s.misses == 1, "missed deadline not caught");
    } else if (strcmp(name, "crash") == 0) {    /* the process ends without unregistering */
        pid = crashing_child(3);
        waitpid(pid, &st, 0);
        ms(100);
        s = status();
        CHECK(s.misses == 1 && s.safe, "a dead process was not caught");
    } else if (strcmp(name, "recover") == 0) {  /* a restart that recovers in time: no reset */
        pid = crashing_child(2);
        waitpid(pid, &st, 0);
        ms(100);
        fd = pd_register("t", 50, 300, 2);
        CHECK(fd >= 0, "re-register failed");
        cycles(fd, 1, 40, 2);    /* keeps checking in, past the end of the recovery window */
        s = status();
        CHECK(s.recoveries == 1, "the restart was not counted as a recovery");
        CHECK(s.feeding, "feeding stopped although the process recovered in time");
    } else if (strcmp(name, "deadline_recover") == 0) { /* a hang, then a restart in time: no reset */
        fd = pd_register("t", 50, 300, 2);
        cycles(fd, 1, 1, 2);
        ms(500);                        /* misses its deadline */
        close(fd);
        fd = pd_register("t", 50, 300, 2);
        CHECK(fd >= 0, "re-register failed");
        cycles(fd, 1, 40, 2);           /* checks in on time, past the end of the recovery window */
        s = status();
        CHECK(s.misses == 1 && s.recoveries == 1, "the hang and its recovery were not both counted");
        CHECK(s.feeding, "a hang that recovered in time still stopped the feeding");
    } else if (strcmp(name, "norecover") == 0) { /* nobody comes back: stop feeding */
        pid = crashing_child(2);
        waitpid(pid, &st, 0);
        ms(1900);
        s = status();
        CHECK(!s.feeding, "still feeding after the recovery window ran out");
    } else if (strcmp(name, "ack") == 0) {      /* the safe state stays until acknowledged */
        pid = crashing_child(2);
        waitpid(pid, &st, 0);
        ms(100);
        CHECK(!ack(), "acknowledged while a process was still failed");
        fd = pd_register("t", 50, 300, 2);
        cycles(fd, 1, 3, 2);
        s = status();
        CHECK(s.safe, "the safe state cleared itself without an acknowledgement");
        CHECK(ack(), "acknowledgement refused after recovery");
        s = status();
        CHECK(!s.safe, "the safe state did not clear on acknowledgement");
    } else if (strcmp(name, "duplicate") == 0) { /* a second process cannot take a live name */
        fd = pd_register("t", 50, 300, 2);
        cycles(fd, 1, 1, 2);
        CHECK(pd_register("t", 50, 300, 2) < 0 && errno == EEXIST, "a live name was registered twice");
    } else if (strcmp(name, "required") == 0) { /* stuckstop -n req -g 800: req never comes */
        ms(300);
        s = status();
        CHECK(s.misses == 1 && s.failed == 1, "a required process missing after the boot grace was not caught");
        ms(1900);
        s = status();
        CHECK(!s.feeding, "still feeding although a required process never came");
    } else if (strcmp(name, "terminate") == 0) { /* a hung process is terminated so it can restart */
        pid = fork();
        if (pid == 0) {
            int f = pd_register("t", 50, 300, 2);
            cycles(f, 1, 2, 2);
            for (;;)
                pause();
        }
        waitpid(pid, &st, 0);
        CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "the hung process was not terminated");
    } else {
        printf("usage: pd_selftest good|order|deadline|deadline_recover|crash|recover|norecover|ack|duplicate|required|terminate\n");
        return 2;
    }
    printf("PASS %s\n", name);
    return 0;
}
