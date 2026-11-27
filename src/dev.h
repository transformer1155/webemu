/* ==========================================================================
 *  !! NOT BUILT - THIS FILE IS NOT PART OF ANY TARGET !!
 * --------------------------------------------------------------------------
 *  No build in this tree compiles src/dev.h.
 *    tools/build.sh      -> clang ... src/cpu_min.c -o emu.wasm
 *    tools/build_emu.sh  -> clang ... src/cpu_min.c -o emu.wasm
 *  The running emulator is src/cpu_min.c alone (self-contained: CPU + BIOS +
 *  memory + devices).  Editing this file therefore changes NOTHING that ships
 *  -- a fix applied here is unobservable, which is worse than useless because
 *  it looks like progress.
 *
 *  Every subsystem implemented here also exists in cpu_min.c, which is a
 *  STRICT SUPERSET (it additionally has ATA write, BIOS INT 10h, a real IRQ
 *  model and an NE2000 NIC).  Keeping this file around is only justified as a
 *  historical record of the abandoned modular split.
 *
 *  Status, evidence and the (b) verdict:  webemu/DEV_C_STATUS.md
 *  If module boundaries are ever wanted again, the correct direction is to
 *  EXTRACT translation units out of cpu_min.c -- not to revive this file.
 * ==========================================================================*/
/* ==========================================================================
 *  dev.h - WebEmu device model (port I/O + MMIO shadow)
 * --------------------------------------------------------------------------
 *  Pure freestanding C, wasm32 target.  All ports return 0xFF on unknown
 *  addresses so NexOS degrades gracefully instead of crashing.
 *
 *  Memory model (ARCHITECTURE.md):
 *    guest physical X in wasm linear memory = phys_ptr(X) + X
 *    guest RAM:      [0, GUEST_RAM_SIZE)
 *    LFB shadow:     [LFB_BASE, LFB_BASE + LFB_SIZE)  -- independent array
 *    MMIO catch-all: 0xFF for unknown
 * =========================================================================*/
#ifndef WEBEMU_DEV_H
#define WEBEMU_DEV_H

#include <stdint.h>
#include <stddef.h>

/* ---- memory map ---- */
#define GUEST_RAM_SIZE   (32u * 1024u * 1024u)   /* 32 MB               */
#define LFB_BASE         0xFD000000u              /* VBE LFB physical    */
#define LFB_SIZE         (4u * 1024u * 1024u)     /* 4 MB shadow         */

/* ---- BOCHS VBE registers (gui.cpp L425-455) ---- */
#define VBE_IOPORT_INDEX     0x01CE
#define VBE_IOPORT_DATA      0x01CF
#define VBE_DISPI_INDEX_ID        0   /* returns 0xB0C0..0xB0C6        */
#define VBE_DISPI_INDEX_XRES      1
#define VBE_DISPI_INDEX_YRES      2
#define VBE_DISPI_INDEX_BPP       3
#define VBE_DISPI_INDEX_ENABLE    4
#define VBE_DISPI_DISABLED   0x00
#define VBE_DISPI_ENABLED    0x01
#define VBE_DISPI_LFB_ENABLED 0x40
#define VBE_DISPI_ID         0xB0C4   /* BGA v4, accepted by NexOS    */

/* ---- COM1 serial ---- */
#define COM1_BASE  0x3F8u
#define COM1_LSR   0x3FDu    /* Line Status Register: MUST return 0x60 */
/* LSR bits: 0x20 = THR empty, 0x40 = TEMT transmitter empty -> 0x60 */

/* ---- ATA PIO (kernel.cpp L1050+) ---- */
#define ATA_PRIMARY   0x1F0u
#define ATA_SECONDARY  0x170u
/* offsets: DATA=0, ERR=1, SC=2, LBA_LO=3, LBA_MID=4, LBA_HI=5, DRV=6, CMD/STATUS=7 */

/* ---- PCI config ---- */
#define PCI_CFG_ADDR  0xCF8u
#define PCI_CFG_DATA  0xCFCu

/* ---- PIT ---- */
#define PIT_CH0       0x40u
#define PIT_MODE      0x43u

/* ---- PIC ---- */
#define PIC_MASTER_CMD    0x20u
#define PIC_MASTER_IMR    0x21u
#define PIC_SLAVE_CMD     0xA0u
#define PIC_SLAVE_IMR     0xA1u

/* ---- i8042 PS/2 ---- */
#define PS2_DATA      0x60u
#define PS2_STATUS    0x64u
#define PS2_CMD       0x64u

/* ---- exports ---- */
void dev_init(uint8_t* disk, uint32_t disk_size);

uint8_t  inb(uint16_t port);
void     outb(uint16_t port, uint8_t v);
uint16_t inw(uint16_t port);
void     outw(uint16_t port, uint16_t v);
uint32_t ind(uint16_t port);
void     outd(uint16_t port, uint32_t v);

/* physical memory accessors (ARCHITECTURE.md section 4) */
uint64_t phys_read(uint64_t addr, int size);
void     phys_write(uint64_t addr, int size, uint64_t val);
uint8_t* phys_ptr(uint64_t addr);

/* serial */
int  dev_serial_pop(void);
void dev_serial_push(uint8_t b);
int  dev_serial_pending(void);

/* framebuffer shadow */
uint8_t* dev_get_fb(void);
uint32_t dev_get_fb_w(void);
uint32_t dev_get_fb_h(void);
uint32_t dev_get_fb_bpp(void);

/* disk helper */
void dev_disk_read(uint32_t lba, uint8_t* dst, uint32_t sectors);

/* wasm memory exports (proof.c pattern) */
__attribute__((export_name("mem_base"))) uint32_t mem_base(void);
__attribute__((export_name("mem_size"))) uint32_t mem_size(void);
__attribute__((export_name("fb_base")))  uint32_t fb_base(void);
__attribute__((export_name("fb_size")))  uint32_t fb_size(void);

#endif /* WEBEMU_DEV_H */
