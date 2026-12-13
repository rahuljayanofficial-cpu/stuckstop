/*
 * pump_launcher: starts the pump's safety processes and restarts any that
 * exits, crashes or is terminated by stuckstop. (In a product this is the job
 * of the platform's launcher, such as SLM; the demo image runs none.)
 *
 *   pump_launcher [-o console] program...
 */
#include <errno.h>
#include <libgen.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

extern char **environ;

#define MAXP 8
static char *progs[MAXP];
static pid_t pids[MAXP];
static time_t started[MAXP];
static FILE *console;

static void say(const char *fmt, ...)
{
    char line[200];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("launcher %s\n", line);
    fflush(stdout);
    if (console != NULL) {
        fprintf(console, "launcher %s\r\n", line);
        fflush(console);
    }
}

static void start(int i)
{
    char *argv[] = { progs[i], NULL };

    started[i] = time(NULL);
    if (posix_spawn(&pids[i], progs[i], NULL, NULL, argv, environ) != 0) {
        pids[i] = -1;
        say("could not start %s: %s", progs[i], strerror(errno));
    }
}

int main(int argc, char *argv[])
{
    int n = 0, opt;
    unsigned restarts = 0;

    while ((opt = getopt(argc, argv, "o:")) != -1)
        if (opt == 'o')
            console = fopen(optarg, "w");
    for (int i = optind; i < argc && n < MAXP; i++)
        progs[n++] = argv[i];
    for (int i = 0; i < n; i++) {
        start(i);
        say("started %s (pid %d)", basename(progs[i]), (int)pids[i]);
    }
    for (;;) {
        int st, i;
        pid_t pid = wait(&st);

        if (pid < 0) {
            sleep(1);
            continue;
        }
        for (i = 0; i < n && pids[i] != pid; i++)
            ;
        if (i == n)
            continue;
        if (WIFSIGNALED(st))
            say("%s (pid %d) was killed by signal %d; restarting", basename(progs[i]), (int)pid, WTERMSIG(st));
        else
            say("%s (pid %d) exited with status %d; restarting", basename(progs[i]), (int)pid, WEXITSTATUS(st));
        if (time(NULL) - started[i] < 1)
            sleep(1);       /* do not spin on a process that fails at once */
        start(i);
        say("restarted %s as pid %d (restart %u)", basename(progs[i]), (int)pids[i], ++restarts);
    }
}
