/* ==========================================================================
 *  !! NOT BUILT - THIS FILE IS NOT PART OF ANY TARGET !!
 * --------------------------------------------------------------------------
 *  No build in this tree compiles src/dev.c.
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
 *  dev.c  -  WebEmu device model  (wasm32, -nostdlib)
 * --------------------------------------------------------------------------
 *  Port I/O + MMIO shadow model for NexOS guest.  All unknown ports return
 *  0xFF so NexOS degrades gracefully instead of wedging.
 *
 *  CRITICAL invariants:
 *    1. COM1 LSR (port 0x3FD read) MUST return 0x60 (THR empty | TEMT).
 *       kernel.cpp L92 busy-loops on this; anything else == infinite hang.
 *    2. Bochs VBE port 0x1CE/0x1CF:
 *       outw(0x1CE, index) -> sets which register to read/write
 *       outw(0x1CF, value) -> writes that register
 *       inw(0x1CF)         -> reads that register
 *       gui.cpp L463-468 reads INDEX_ID=0 and expects 0xB0C0..0xB0C6.
 *       Our default inb->inw path returns 0xFFFF — so we MUST override inw
 *       to intercept port 0x1CF based on g_vbe_index.
 *    3. memset/memcpy MUST be global (not static), else clang emits
 *       env.memset import and browser instantiate fails.
 * ========================================================================*/
#include "dev.h"

/* ---- global freestanding memory primitives (clang MUST see these) ---- */
void* memset(void* d, int v, unsigned long n){
    unsigned char* p=(unsigned char*)d;
    while(n--) *p++=(unsigned char)v;
    return d;
}
void* memcpy(void* d, const void* s, unsigned long n){
    unsigned char* p=(unsigned char*)d;
    const unsigned char* q=(const unsigned char*)s;
    while(n--) *p++=*q++;
    return d;
}

/* ==========================================================================
 *  PHYSICAL MEMORY  (MMIO shadow model, ARCHITECTURE.md section 3)
 * =======================================================================*/
static uint8_t g_mem[GUEST_RAM_SIZE];       /* 32 MB guest RAM          */
static uint8_t g_fb[LFB_SIZE];              /* 4 MB VBE LFB shadow      */

__attribute__((export_name("mem_base"))) uint32_t mem_base(void){
    return (uint32_t)(uintptr_t)g_mem;
}
__attribute__((export_name("mem_size"))) uint32_t mem_size(void){
    return GUEST_RAM_SIZE;
}
__attribute__((export_name("fb_base"))) uint32_t fb_base(void){
    return (uint32_t)(uintptr_t)g_fb;
}
__attribute__((export_name("fb_size"))) uint32_t fb_size(void){
    return LFB_SIZE;
}

uint8_t* phys_ptr(uint64_t addr){
    if (addr < GUEST_RAM_SIZE) return &g_mem[addr];
    if (addr >= LFB_BASE && addr < LFB_BASE + LFB_SIZE)
        return &g_fb[addr - LFB_BASE];
    return 0;
}

uint64_t phys_read(uint64_t addr, int size){
    uint8_t* p = phys_ptr(addr);
    if (!p) return 0;
    uint64_t v = 0;
    for (int i = 0; i < size && i < 8; i++) v |= ((uint64_t)p[i]) << (8*i);
    return v;
}

void phys_write(uint64_t addr, int size, uint64_t val){
    uint8_t* p = phys_ptr(addr);
    if (!p) return;
    for (int i = 0; i < size && i < 8; i++) p[i] = (uint8_t)((val >> (8*i)) & 0xFF);
}

/* ==========================================================================
 *  DISK image (NexOS boots from LBA 0 via INT 13h, stage2 reads ATA)
 * =======================================================================*/
#define ATA_SECTOR 512u
static uint8_t*  g_disk    = 0;
static uint32_t  g_disk_sz = 0;

void dev_disk_read(uint32_t lba, uint8_t* dst, uint32_t sectors){
    if (!g_disk || g_disk_sz == 0 || !dst) return;
    uint64_t byte_off = (uint64_t)lba * ATA_SECTOR;
    uint64_t n = (uint64_t)sectors * ATA_SECTOR;
    if (byte_off + n > g_disk_sz) n = g_disk_sz - byte_off;
    memcpy(dst, g_disk + byte_off, n);
}

/* ==========================================================================
 *  COM1 SERIAL (0x3F8)
 * =======================================================================*/
/*
 *  kernel.cpp L92:  while ((inb(0x3FD) & 0x20) == 0);
 *  LSR bits: 0x20=THR empty, 0x40=TEMT transmitter empty -> 0x60
 *  LSR MUST return 0x60 or NexOS hangs forever before every serial_putc().
 */
#define SERIAL_RING 4096u
static uint8_t  g_serial_out[SERIAL_RING];   /* guest -> JS */
static uint32_t g_serial_head = 0;
static uint32_t g_serial_tail = 0;

int dev_serial_pop(void){
    if (g_serial_head == g_serial_tail) return -1;
    uint8_t b = g_serial_out[g_serial_tail];
    g_serial_tail = (g_serial_tail + 1u) % SERIAL_RING;
    return (int)b;
}
int dev_serial_pending(void){
    int n = (int)(g_serial_head - g_serial_tail);
    if (n < 0) n += (int)SERIAL_RING;
    return n;
}
void dev_serial_push(uint8_t b){
    /* JS injects into ring for guest input (future) */
    uint32_t next = (g_serial_head + 1u) % SERIAL_RING;
    if (next != g_serial_tail) {
        g_serial_out[g_serial_head] = b;
        g_serial_head = next;
    }
}

/* ==========================================================================
 *  BOCHS VBE (0x1CE/0x1CF)  — gui.cpp L425-468
 * =======================================================================*/
/*
 *  Protocol:
 *    outw(0x1CE, index)  -> 0x1CE is "select which register"
 *    outw(0x1CF, value)  -> writes that register
 *    inw(0x1CF)          -> reads that register
 *  gui.cpp bga_detect() does:
 *    outw(0x1CE, 0);   // INDEX_ID
 *    uint16_t id = inw(0x1CF);
 *    return (id >= 0xB0C0 && id <= 0xB0C6);
 *
 *  So inw(0x1CF) when g_vbe_index==0 MUST return 0xB0C4.
 *  Our default inb returns 0xFF -> inw returns 0xFFFF -> FAILS detection!
 *  FIX: inw() overrides default for port 0x1CF.
 */
static uint16_t g_vbe_index = 0;
static uint16_t g_vbe_xres  = 1024;
static uint16_t g_vbe_yres  = 768;
static uint8_t  g_vbe_bpp   = 24;
static uint16_t g_vbe_enable = VBE_DISPI_DISABLED;
#define VBE_DISPI_DEFAULT_ID 0xB0C4   /* BGA v4 — gui.cpp accepts B0C0..B0C6 */

/* ==========================================================================
 *  ATA PIO (0x1F0, primary channel) — kernel.cpp L1050-1100
 * =======================================================================*/
typedef struct {
    uint16_t base;          /* 0x1F0 or 0x170 */
    uint8_t  drv;           /* 0xE0 master, 0xF0 slave */
    uint8_t  head;          /* last written to base+6 */
    uint8_t  err;
    uint8_t  sc;
    uint8_t  lba[3];        /* base+3, base+4, base+5 */
    uint8_t  cmd;           /* base+7 written value */
    uint32_t cur_lba;
    int      in_read;       /* mid-PIO read sequence */
    int      words_left;    /* remaining 16-bit words to serve */
} AtaDev;

static AtaDev g_ata_pri  = { .base=ATA_PRIMARY,  .drv=0xE0 };
static AtaDev g_ata_sec  = { .base=ATA_SECONDARY, .drv=0xF0 };

/* quick disk-present test */
static int ata_disk_ok(void){
    return (g_disk && g_disk_sz > 0);
}

static AtaDev* ata_find(uint16_t base){
    if (base == ATA_PRIMARY)   return &g_ata_pri;
    if (base == ATA_SECONDARY) return &g_ata_sec;
    return 0;
}

/* read one 16-bit word from the disk image at (lba, word_idx 0..255) */
static uint16_t ata_word(uint32_t lba, int wi){
    if (!g_disk || g_disk_sz == 0) return 0xFFFF;
    uint64_t off = (uint64_t)lba * ATA_SECTOR + (uint64_t)wi * 2;
    if (off + 2 > g_disk_sz) return 0xFFFF;
    return (uint16_t)g_disk[off] | ((uint16_t)g_disk[off+1] << 8);
}

/* ==========================================================================
 *  PCI CONFIG SPACE (0xCF8/0xCFC) — kernel.cpp L530-545
 * =======================================================================*/
static uint32_t g_pci_cfg_addr = 0;

/* Two fake devices on bus 0, dev 0 and dev 1.  Bus number > 0 or dev > 1
 * returns 0xFF so NexOS stops scanning. */
static uint16_t pci_vendor(int dev){
    if (dev == 0) return 0x1234;  /* QEMU VGA-compatible */
    if (dev == 1) return 0x8086;  /* Intel IDE controller */
    return 0;
}
static uint16_t pci_device(int dev){
    if (dev == 0) return 0x1111;
    if (dev == 1) return 0x7010;
    return 0;
}
static uint8_t pci_class(int dev){
    if (dev == 0) return 0x03;    /* Display controller */
    if (dev == 1) return 0x01;    /* Mass storage controller */
    return 0;
}
static uint8_t pci_subclass(int dev){
    if (dev == 0) return 0x00;    /* VGA */
    if (dev == 1) return 0x01;    /* IDE */
    return 0;
}

/* ==========================================================================
 *  PIC / PIT / i8042 — stub, just don't hang init
 * =======================================================================*/
static uint8_t g_pic_imr_m = 0xFF;   /* mask all */
static uint8_t g_pic_imr_s = 0xFF;

/* ==========================================================================
 *  PORT I/O DISPATCH
 * =======================================================================*/

uint8_t inb(uint16_t port){
    switch (port) {

    /* -------- COM1 LSR: MUST return 0x60 (CRITICAL) -------- */
    case COM1_BASE + 5: return 0x60;   /* THR empty | TEMT */

    /* COM1 RBR — serial input from JS */
    case COM1_BASE + 0: {
        if (g_serial_head != g_serial_tail) {
            uint8_t b = g_serial_out[g_serial_tail];
            g_serial_tail = (g_serial_tail + 1u) % SERIAL_RING;
            return b;
        }
        return 0x00;
    }
    case COM1_BASE + 1: return 0x00;   /* IER */
    case COM1_BASE + 2: return 0x00;   /* IIR */
    case COM1_BASE + 3: return 0x00;   /* LCR */
    case COM1_BASE + 4: return 0x00;   /* MCR */
    case COM1_BASE + 6: return 0x00;   /* MSR */
    case COM1_BASE + 7: return 0x00;   /* SCR */

    /* -------- ATA PRIMARY (0x1F0) -------- */
    case ATA_PRIMARY + 0: { /* DATA PIO read */
        AtaDev* d = ata_find(ATA_PRIMARY);
        if (d && d->in_read && d->words_left > 0){
            uint16_t w = ata_word(d->cur_lba, 256 - d->words_left);
            d->words_left--;
            if (d->words_left == 0) d->in_read = 0;
            return (uint8_t)w;   /* low byte first in PIO */
        }
        return 0xFF;
    }
    case ATA_PRIMARY + 1: return 0x00;
    case ATA_PRIMARY + 2: return 0x01;   /* sector count: we present 1 */
    case ATA_PRIMARY + 7: { /* STATUS */
        if (!ata_disk_ok()) return 0xFF;
        /* BSY=0, RDY=1(bit6), DRY=1(bit2), DRQ=1(bit3 if mid-read) */
        uint8_t st = 0x50;   /* RDY | DRDY */
        AtaDev* d = ata_find(ATA_PRIMARY);
        if (d && d->in_read) st |= 0x08;   /* DRQ */
        return st;
    }

    /* ATA SECONDARY (no disk, NexOS falls through) */
    case ATA_SECONDARY + 0:
    case ATA_SECONDARY + 1:
    case ATA_SECONDARY + 2:
    case ATA_SECONDARY + 7: return 0xFF;

    /* -------- PIC -------- */
    case PIC_MASTER_CMD: return 0x00;
    case PIC_MASTER_IMR: return g_pic_imr_m;
    case PIC_SLAVE_CMD:  return 0x00;
    case PIC_SLAVE_IMR:  return g_pic_imr_s;

    /* -------- PIT -------- */
    case PIT_CH0: case PIT_CH0+1: case PIT_CH0+2: case PIT_CH0+3: return 0x00;

    /* -------- i8042 PS/2 -------- */
    case PS2_DATA:  return 0x00;   /* no keystroke waiting */
    case PS2_STATUS: return 0x11;   /* sysflag + input_full (pretend present) */

    /* -------- PCI CFG DATA -------- */
    case PCI_CFG_DATA: {
        uint8_t bus = (uint8_t)((g_pci_cfg_addr >> 16) & 0xFF);
        uint8_t dev = (uint8_t)((g_pci_cfg_addr >> 11) & 0x1F);
        uint8_t fn  = (uint8_t)((g_pci_cfg_addr >> 8)  & 0x07);
        uint8_t off = (uint8_t)(g_pci_cfg_addr & 0xFC);

        if (bus != 0 || fn != 0 || dev > 1) return 0xFF;

        switch (off) {
        case 0x00: return (uint8_t)(pci_vendor(dev) & 0xFF);
        case 0x01: return (uint8_t)((pci_vendor(dev) >> 8) & 0xFF);
        case 0x02: return (uint8_t)(pci_device(dev) & 0xFF);
        case 0x03: return (uint8_t)((pci_device(dev) >> 8) & 0xFF);
        case 0x04: return 0x03;      /* cmd: I/O+MEM */
        case 0x05: return 0x00;
        case 0x06: return 0x80;      /* status: parerr */
        case 0x07: return 0x02;
        case 0x08: return 0x02;      /* revision */
        case 0x09: return 0x00;      /* programming IF */
        case 0x0A: return pci_subclass(dev);
        case 0x0B: return pci_class(dev);
        default:   return 0xFF;
        }
    }

    default: return 0xFF;
    }
}

void outb(uint16_t port, uint8_t v){
    switch (port) {

    /* -------- COM1 TX -------- */
    case COM1_BASE + 0: {
        uint32_t next = (g_serial_head + 1u) % SERIAL_RING;
        if (next != g_serial_tail) {
            g_serial_out[g_serial_head] = v;
            g_serial_head = next;
        }
        return;
    }
    /* All other COM1 registers: ignore */
    case COM1_BASE + 1: case COM1_BASE + 2: case COM1_BASE + 3:
    case COM1_BASE + 4: case COM1_BASE + 6: case COM1_BASE + 7: return;

    /* -------- ATA PRIMARY command path -------- */
    case ATA_PRIMARY + 1: { g_ata_pri.err = v; return; }
    case ATA_PRIMARY + 2: { g_ata_pri.sc  = v; return; }
    case ATA_PRIMARY + 3: { g_ata_pri.lba[0] = v; return; }
    case ATA_PRIMARY + 4: { g_ata_pri.lba[1] = v; return; }
    case ATA_PRIMARY + 5: { g_ata_pri.lba[2] = v; return; }
    case ATA_PRIMARY + 6: { g_ata_pri.head = v; return; }
    case ATA_PRIMARY + 7: {
        uint8_t cmd = v;
        g_ata_pri.cmd = cmd;
        if (cmd == 0x20) {           /* READ SECTORS */
            uint32_t lba = ((uint32_t)(g_ata_pri.head & 0x0F) << 24)
                         | ((uint32_t)g_ata_pri.lba[2] << 16)
                         | ((uint32_t)g_ata_pri.lba[1] << 8)
                         | (uint32_t)g_ata_pri.lba[0];
            g_ata_pri.cur_lba  = lba;
            g_ata_pri.in_read  = 1;
            g_ata_pri.words_left = 256;   /* one sector = 256 words */
        } else if (cmd == 0x30 || cmd == 0x70 || cmd == 0xE7) {
            g_ata_pri.in_read = 0;
        } else if (cmd == 0xEA) {      /* IDENTIFY DEVICE */
            g_ata_pri.cur_lba = 0;
            g_ata_pri.in_read = 1;
            g_ata_pri.words_left = 256;   /* return all zeros */
        }
        return;
    }

    /* ATA SECONDARY: silently ignore */
    case ATA_SECONDARY + 1: case ATA_SECONDARY + 2: case ATA_SECONDARY + 3:
    case ATA_SECONDARY + 4: case ATA_SECONDARY + 5: case ATA_SECONDARY + 6:
    case ATA_SECONDARY + 7: return;

    /* -------- PIC -------- */
    case PIC_MASTER_IMR: { g_pic_imr_m = v; return; }
    case PIC_SLAVE_IMR:  { g_pic_imr_s = v; return; }
    case PIC_MASTER_CMD: case PIC_SLAVE_CMD: return;

    /* -------- PIT -------- */
    case PIT_CH0: case PIT_CH0+1: case PIT_CH0+2: case PIT_CH0+3: return;

    /* -------- PCI CFG ADDR (byte lane access) -------- */
    case PCI_CFG_ADDR: {
        g_pci_cfg_addr = (g_pci_cfg_addr & 0xFFFFFF00u) | (uint32_t)v;
        return;
    }
    case PCI_CFG_DATA: return;

    /* -------- Bochs VBE DISPI: byte writes ignored (they use outw) -------- */
    case VBE_IOPORT_INDEX:
    case VBE_IOPORT_DATA: return;

    default: return;
    }
}

/* ==========================================================================
 *  inw() — OVERRIDDEN for port 0x1CF!
 *  gui.cpp bga_detect() does: outw(0x1CE, ID=0); id=inw(0x1CF);
 *  MUST return 0xB0C4 when g_vbe_index==0.
 * =======================================================================*/
uint16_t inw(uint16_t port){
    if (port == VBE_IOPORT_DATA) {
        /* Bochs VBE DISPI DATA register read */
        switch (g_vbe_index) {
        case VBE_DISPI_INDEX_ID:      return VBE_DISPI_DEFAULT_ID;
        case VBE_DISPI_INDEX_XRES:    return g_vbe_xres;
        case VBE_DISPI_INDEX_YRES:    return g_vbe_yres;
        case VBE_DISPI_INDEX_BPP:     return (uint16_t)g_vbe_bpp;
        case VBE_DISPI_INDEX_ENABLE:  return g_vbe_enable;
        default:                      return 0x0000;
        }
    }
    return (uint16_t)inb(port) | ((uint16_t)inb(port + 1) << 8);
}

void outw(uint16_t port, uint16_t v){
    /* Bochs VBE trap FIRST — we need to update g_vbe_index/state
     * BEFORE outb() writes, so inb pair doesn't fire for these ports. */
    if (port == VBE_IOPORT_INDEX) {
        g_vbe_index = v;
        return;
    }
    if (port == VBE_IOPORT_DATA) {
        switch (g_vbe_index) {
        case VBE_DISPI_INDEX_XRES:     g_vbe_xres = v; break;
        case VBE_DISPI_INDEX_YRES:     g_vbe_yres = v; break;
        case VBE_DISPI_INDEX_BPP:      g_vbe_bpp  = (uint8_t)v; break;
        case VBE_DISPI_INDEX_ENABLE:   g_vbe_enable = v; break;
        default: break;
        }
        return;
    }
    outb(port,     (uint8_t)(v & 0xFF));
    outb(port + 1, (uint8_t)((v >> 8) & 0xFF));
}

uint32_t ind(uint16_t port){
    /* PCI CFG DATA is 32-bit word, must return full header entry */
    if (port == PCI_CFG_DATA) {
        uint8_t bus = (uint8_t)((g_pci_cfg_addr >> 16) & 0xFF);
        uint8_t dev = (uint8_t)((g_pci_cfg_addr >> 11) & 0x1F);
        uint8_t fn  = (uint8_t)((g_pci_cfg_addr >> 8)  & 0x07);
        uint8_t off = (uint8_t)(g_pci_cfg_addr & 0xFC);

        if (bus != 0 || fn != 0 || dev > 1) return 0xFFFFFFFFu;

        switch (off) {
        case 0x00: return (uint32_t)pci_vendor(dev) | ((uint32_t)pci_device(dev) << 16);
        default:   return 0xFFFFFFFFu;
        }
    }
    return (uint32_t)inw(port) | ((uint32_t)inw(port + 2) << 16);
}

void outd(uint16_t port, uint32_t v){
    if (port == PCI_CFG_ADDR) { g_pci_cfg_addr = v; return; }
    outw(port,     (uint16_t)(v & 0xFFFF));
    outw(port + 2, (uint16_t)((v >> 16) & 0xFFFF));
}

/* ==========================================================================
 *  FRAMEBUFFER ACCESSORS (JS calls to get pixel pointer + resolution)
 * =======================================================================*/
uint8_t* dev_get_fb(void){ return g_fb; }
uint32_t dev_get_fb_w(void){ return (uint32_t)g_vbe_xres; }
uint32_t dev_get_fb_h(void){ return (uint32_t)g_vbe_yres; }
uint32_t dev_get_fb_bpp(void){ return (uint32_t)g_vbe_bpp; }

/* ==========================================================================
 *  DEV_INIT — JS calls this before booting to feed in the disk image
 * =======================================================================*/
void dev_init(uint8_t* disk, uint32_t disk_size){
    g_disk = disk;
    g_disk_sz = disk_size;

    /* zero guest RAM */
    memset(g_mem, 0, GUEST_RAM_SIZE);
    /* zero framebuffer */
    memset(g_fb, 0, LFB_SIZE);

    /* reset serial ring */
    g_serial_head = g_serial_tail = 0;

    /* VBE defaults (Bochs VBE always exposes its DISPI registers) */
    g_vbe_index = VBE_DISPI_INDEX_ID;

    /* reset ATA */
    g_ata_pri.in_read = 0;
    g_ata_sec.in_read = 0;

    /* reset PCI */
    g_pci_cfg_addr = 0;
}
