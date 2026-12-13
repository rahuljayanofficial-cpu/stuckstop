/*
 * Intel 6300ESB watchdog timer, as emulated by QEMU's "i6300esb" PCI device.
 * Two stages count down from the preload values; when stage 2 expires the
 * chip resets the machine, and the reload register then reports that the
 * last reset came from the watchdog.
 */
#ifndef ESB6300_H
#define ESB6300_H

struct esb6300;

struct esb6300 *esb_open(void);                 /* find on PCI, attach, map BAR0 */
int  esb_previous_timeout(struct esb6300 *e);   /* 1: the last reset came from this watchdog */
void esb_clear_previous_timeout(struct esb6300 *e);
int  esb_arm(struct esb6300 *e, unsigned stage_ms, int lock); /* program, reload, enable */
void esb_feed(struct esb6300 *e);
unsigned esb_stage_ms(const struct esb6300 *e); /* actual length of one stage */
const char *esb_where(const struct esb6300 *e); /* PCI location and register address */
int  esb_disable_attempt(void);                  /* lock test: 1 = stayed enabled */

#endif
