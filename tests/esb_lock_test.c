/*
 * esb_lock_test: with stuckstop -l running, try to switch the 6300ESB off from
 * another process. PASS if the watchdog stays enabled.
 */
#include <stdint.h>
#include <stdio.h>
#include <sys/neutrino.h>
#include "../src/esb6300.h"

int main(void)
{
    int r;

    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(uintptr_t)(_NTO_IO_LEVEL_2 | _NTO_TCTL_IO_LEVEL_INHERIT)) == -1) {
        perror("esb_lock_test: ThreadCtl");
        return 1;
    }
    r = esb_disable_attempt();
    if (r == 1) {
        printf("PASS lock: the 6300ESB stayed enabled after another process wrote 0 to its lock register\n");
        return 0;
    }
    printf(r == 0 ? "FAIL lock: the write switched the 6300ESB off (switched back on)\n"
                  : "FAIL lock: no 6300ESB found\n");
    return 1;
}
