/*
 * Intel 6300ESB watchdog timer driver core for QNX 8.0.
 * Written from the chip's register description; no other driver's code used.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <hw/inout.h>
#include <pci/pci.h>
#include "esb6300.h"

#define ESB_VID          0x8086
#define ESB_DID          0x25ab

/* PCI configuration space */
#define CFG_COMMAND      0x04
#define CFG_WDT_CONFIG   0x60   /* 16 bit: bit 5 set = reset output off; bit 2 = clock scale; bits 1:0 = stage-1 interrupt */
#define CFG_WDT_LOCK     0x68   /* 8 bit: bit 2 free running; bit 1 enable; bit 0 lock until reset */

/* Memory-mapped registers (BAR0) */
#define REG_PRELOAD1     0x00   /* 32 bit, 20 significant bits */
#define REG_PRELOAD2     0x04
#define REG_RELOAD       0x0c   /* 16 bit */

#define WDT_CONFIG_RESET_NO_IRQ  0x0003  /* reset output on, 1 kHz scale, no stage-1 interrupt */
#define WDT_LOCK_ENABLE  0x02
#define WDT_LOCK_LOCK    0x01
#define RELOAD_KICK      0x0100
#define RELOAD_TIMEOUT   0x0200          /* read: last reset was a watchdog timeout; write 1: clear */
#define UNLOCK_1         0x80
#define UNLOCK_2         0x86

/* 1 kHz scale: one preload unit is 2^15 clocks of the 33 MHz PCI bus (30 ns): 983,040 ns. */
#define UNIT_NS          983040ull
#define PRELOAD_MAX      0xfffffu
#define PAGE_BYTES       4096u
/* PCI configuration mechanism #1 */
#define PCI_CFG_ADDR     0xcf8
#define PCI_CFG_DATA     0xcfc
#define DBG(s)           do { if (getenv("ESB_DEBUG")) fprintf(stderr, "esb6300: %s\n", s); } while (0)

struct esb6300 {
    pci_bdf_t          bdf;
    pci_devhdl_t       hdl;
    volatile uint8_t  *regs;
    unsigned           stage_ms;
    char               where[64];
};

/*
 * The chip acts on its two watchdog configuration registers only when they
 * are accessed at their own width (byte at 0x68, word at 0x60); a 32-bit
 * cycle just lands in plain configuration storage. pci_device_cfg_wr8/16
 * are carried as 32-bit cycles here, so these two registers are reached
 * directly through the configuration ports, interrupts off for the
 * address/data pair, as the PCI library itself does. Needs I/O privilege.
 */
static uintptr_t port_addr, port_data;

static uint32_t cfg_address(const struct esb6300 *e, unsigned off)
{
    return 0x80000000u | ((uint32_t)PCI_BUS(e->bdf) << 16) | ((uint32_t)PCI_DEV(e->bdf) << 11) |
           ((uint32_t)PCI_FUNC(e->bdf) << 8) | (off & 0xfcu);
}

static void cfg_wr8(const struct esb6300 *e, unsigned off, uint8_t v)
{
    InterruptDisable();
    out32(port_addr, cfg_address(e, off));
    out8(port_data + (off & 3), v);
    InterruptEnable();
}

static void cfg_wr16(const struct esb6300 *e, unsigned off, uint16_t v)
{
    InterruptDisable();
    out32(port_addr, cfg_address(e, off));
    out16(port_data + (off & 2), v);
    InterruptEnable();
}

static uint8_t cfg_rd8(const struct esb6300 *e, unsigned off)
{
    uint8_t v;

    InterruptDisable();
    out32(port_addr, cfg_address(e, off));
    v = in8(port_data + (off & 3));
    InterruptEnable();
    return v;
}

static void w16(struct esb6300 *e, unsigned off, uint16_t v) { *(volatile uint16_t *)(e->regs + off) = v; }
static void w32(struct esb6300 *e, unsigned off, uint32_t v) { *(volatile uint32_t *)(e->regs + off) = v; }
static uint16_t r16(struct esb6300 *e, unsigned off) { return *(volatile uint16_t *)(e->regs + off); }

/* Each write to a preload or the reload register must follow this two-step unlock. */
static void unlock(struct esb6300 *e)
{
    w16(e, REG_RELOAD, UNLOCK_1);
    w16(e, REG_RELOAD, UNLOCK_2);
}

struct esb6300 *esb_open(void)
{
    struct esb6300 *e = calloc(1, sizeof *e);
    pci_ba_t ba[7];          /* six BARs and the expansion ROM */
    int_t nba = 7;
    pci_err_t err = PCI_ERR_OK;
    uint16_t cmd = 0;

    if (e == NULL)
        return NULL;
    DBG("find");
    e->bdf = pci_device_find(0, ESB_VID, ESB_DID, PCI_CCODE_ANY);
    if (e->bdf == PCI_BDF_NONE) {
        fprintf(stderr, "esb6300: no Intel 6300ESB watchdog (8086:25ab) on the PCI bus\n");
        goto fail;
    }
    DBG("attach");
    e->hdl = pci_device_attach(e->bdf, pci_attachFlags_EXCLUSIVE_OWNER, &err);
    if (e->hdl == NULL) {
        fprintf(stderr, "esb6300: attach failed: pci error %d\n", (int)err);
        goto fail;
    }
    DBG("read_ba");
    err = pci_device_read_ba(e->hdl, &nba, ba, pci_reqType_e_UNSPECIFIED);
    if (err != PCI_ERR_OK || nba < 1 || ba[0].type != pci_asType_e_MEM) {
        fprintf(stderr, "esb6300: no memory BAR: pci error %d, %d entries", (int)err, (int)nba);
        for (int i = 0; i < nba && i < 7; i++)
            fprintf(stderr, ", [%d] bar %d type %d addr 0x%llx size %llu", i, (int)ba[i].bar_num,
                    (int)ba[i].type, (unsigned long long)ba[i].addr, (unsigned long long)ba[i].size);
        fprintf(stderr, "\n");
        goto fail;
    }
    DBG("cmd");
    port_addr = mmap_device_io(4, PCI_CFG_ADDR);
    port_data = mmap_device_io(4, PCI_CFG_DATA);
    if (port_addr == MAP_DEVICE_FAILED || port_data == MAP_DEVICE_FAILED) {
        perror("esb6300: mmap_device_io");
        goto fail;
    }
    if (pci_device_cfg_rd16(e->bdf, CFG_COMMAND, &cmd) == PCI_ERR_OK && !(cmd & 0x2))
        pci_device_cfg_wr16(e->hdl, CFG_COMMAND, cmd | 0x2, NULL);   /* memory decoding on */
    {   /* the 16-byte register window need not start on a page boundary */
        uint64_t page = ba[0].addr & ~(uint64_t)(PAGE_BYTES - 1);
        size_t off = (size_t)(ba[0].addr - page);
        DBG("map");
        void *m = mmap_device_memory(NULL, off + 16, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, page);

        if (m == MAP_FAILED) {
            perror("esb6300: mmap_device_memory");
            goto fail;
        }
        e->regs = (volatile uint8_t *)m + off;
    }
    snprintf(e->where, sizeof e->where, "PCI %x:%x.%x, registers at 0x%llx",
             (unsigned)PCI_BUS(e->bdf), (unsigned)PCI_DEV(e->bdf), (unsigned)PCI_FUNC(e->bdf),
             (unsigned long long)ba[0].addr);
    return e;
fail:
    if (e->hdl != NULL)
        pci_device_detach(e->hdl);
    free(e);
    return NULL;
}

int esb_previous_timeout(struct esb6300 *e)
{
    return (r16(e, REG_RELOAD) & RELOAD_TIMEOUT) != 0;
}

void esb_clear_previous_timeout(struct esb6300 *e)
{
    unlock(e);
    w16(e, REG_RELOAD, RELOAD_TIMEOUT);
}

int esb_arm(struct esb6300 *e, unsigned stage_ms, int lock)
{
    uint64_t units = ((uint64_t)stage_ms * 1000000ull + UNIT_NS - 1) / UNIT_NS;

    if (units < 1)
        units = 1;
    if (units > PRELOAD_MAX)
        units = PRELOAD_MAX;
    e->stage_ms = (unsigned)(units * UNIT_NS / 1000000ull);

    cfg_wr16(e, CFG_WDT_CONFIG, WDT_CONFIG_RESET_NO_IRQ);
    unlock(e);
    w32(e, REG_PRELOAD1, (uint32_t)units);
    unlock(e);
    w32(e, REG_PRELOAD2, (uint32_t)units);
    esb_feed(e);
    cfg_wr8(e, CFG_WDT_LOCK, WDT_LOCK_ENABLE | (lock ? WDT_LOCK_LOCK : 0));
    return (cfg_rd8(e, CFG_WDT_LOCK) & WDT_LOCK_ENABLE) ? 0 : -1;
}

void esb_feed(struct esb6300 *e)
{
    unlock(e);
    w16(e, REG_RELOAD, RELOAD_KICK);
}

const char *esb_where(const struct esb6300 *e)
{
    return e->where;
}

unsigned esb_stage_ms(const struct esb6300 *e)
{
    return e->stage_ms;
}

/*
 * For the lock test: try to switch the watchdog off through its lock register
 * while another process (stuckstop) owns the device. Returns 1 if it stayed
 * enabled, 0 if it went off (it is switched back on), -1 if not found.
 */
int esb_disable_attempt(void)
{
    struct esb6300 t;
    uint8_t before, after;

    memset(&t, 0, sizeof t);
    t.bdf = pci_device_find(0, ESB_VID, ESB_DID, PCI_CCODE_ANY);
    port_addr = mmap_device_io(4, PCI_CFG_ADDR);
    port_data = mmap_device_io(4, PCI_CFG_DATA);
    if (t.bdf == PCI_BDF_NONE || port_addr == MAP_DEVICE_FAILED || port_data == MAP_DEVICE_FAILED)
        return -1;
    before = cfg_rd8(&t, CFG_WDT_LOCK);
    cfg_wr8(&t, CFG_WDT_LOCK, 0);
    after = cfg_rd8(&t, CFG_WDT_LOCK);
    printf("6300ESB lock register: 0x%02x before, 0x%02x after writing 0x00\n", before, after);
    if (!(after & WDT_LOCK_ENABLE)) {
        cfg_wr8(&t, CFG_WDT_LOCK, before);
        return 0;
    }
    return 1;
}
