/*
 * runaway: fault injector. One thread per CPU spins forever at the highest
 * priority, so nothing below it runs again: not stuckstop, not the shell.
 * A software-only watchdog dies with everything else; the 6300ESB does not.
 */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

static void *spin(void *arg)
{
    volatile unsigned long n = 0;

    (void)arg;
    for (;;)
        n++;
    return NULL;
}

int main(void)
{
    int ncpu = _syspage_ptr->num_cpu;
    pthread_attr_t at;
    struct sched_param sp;

    sp.sched_priority = sched_get_priority_max(SCHED_FIFO);
    printf("runaway: %d thread(s) spinning at priority %d, one per CPU\n", ncpu, sp.sched_priority);
    fflush(stdout);
    pthread_attr_init(&at);
    pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&at, SCHED_FIFO);
    pthread_attr_setschedparam(&at, &sp);
    for (int i = 0; i < ncpu; i++) {
        pthread_t t;
        if (pthread_create(&t, &at, spin, NULL) != 0)
            perror("runaway: pthread_create");
    }
    for (;;)
        pause();
}
