/* =====================================================================
 *  boot.c  -  BIOS interrupt simulation + boot entry point (WebEmu)
 * ---------------------------------------------------------------------
 *  Milestone 1: minimal stub that proves BIOS INT 10h teletype +
 *  INT 13h LBA read + WASM memory + Canvas render all work.
 *
 *  Real boot path (NexOS):
 *    1. BIOS loads boot.bin to 0x7C00 (512 bytes, sector 0 of disk)
 *    2. boot.asm INT 13h AH=42h (DAP) reads stage2 from LBA 1 to 0x8000
 *    3. Far-jump 0x0000:0x8000 -> stage2 switches to protected mode
 *
 *  This file implements INT 10h AH=0Eh (teletype) and INT 13h AH=42h
 *  (Extended LBA read via DAP) + AH=02h (CHS fallback).  INT 15h/16h
 *  are stubs that return sensible defaults.
 *
 *  Does NOT implement x86 instruction decode — that lives in cpu.c (task-4).
 *  The dummy CPU here just loops and calls BIOS INT 10h to print strings,
 *  proving the BIOS + WASM + Canvas pipeline end-to-end.
 * ===================================================================== */

#include <stdint.h>
#include <stddef.h>

/* ---- linked modules (cpu.c / dev.c) ---- */
extern void     cpu_reset(void);
extern int      cpu_step(void);
extern uint32_t cpu_get_eip(void);
extern uint32_t cpu_insn_count(void);
extern void     boot_at(uint32_t seg, uint32_t off);
extern void     dev_init(uint8_t* disk, uint32_t size);

/* ---- Contract ----
 * cpu.c provides these externs (linked at build time):
 *   void     cpu_reset(void);
 *   int      cpu_step(void);
 *   uint32_t cpu_get_eip(void);
 *   uint32_t cpu_insn_count(void);
 * dev.c provides these externs:
 *   uint8_t* phys_ptr(uint64_t addr);
 *   uint8_t  inb(uint16_t port);
 *   void     outb(uint16_t port, uint8_t v);
 *   void     dev_disk_read(uint32_t lba, uint8_t* dst, uint32_t sectors);
 *   int      dev_serial_pop(void);
 *   void     dev_serial_push(uint8_t b);
 *   uint8_t* dev_get_fb(void);
 *   uint32_t dev_get_fb_w(void);
 *   uint32_t dev_get_fb_h(void);
 *   uint32_t dev_get_fb_bpp(void);
 *
 * For Milestone 1 we stub cpu.c — a dummy step counter, no decode.
 * dev.c functions we call directly (they'll be provided by driver-network).
 * ===================================================================== */

/* ----- forward decls (dev.c / phys interface) ----- */
uint8_t* phys_ptr(uint64_t addr);
void dev_disk_read(uint32_t lba, uint8_t* dst, uint32_t sectors);
int dev_serial_pop(void);
void dev_serial_push(uint8_t b);
uint8_t* dev_get_fb(void);
uint32_t dev_get_fb_w(void);
uint32_t dev_get_fb_h(void);
uint32_t dev_get_fb_bpp(void);

/* ----- dummy CPU state (Milestone 1 — replaced by task-4 cpu.c) ----- */
static uint32_t g_eip = 0;
static uint32_t g_insns = 0;
static uint32_t g_cs = 0;
static uint32_t g_ds = 0;
static uint32_t g_es = 0;
static uint32_t g_ss = 0;
static uint32_t g_ip = 0x7C00;   /* real-mode boot entry */
static uint32_t g_fs = 0;
static uint32_t g_gs = 0;
static uint32_t g_regs[8];       /* ax..bp */
static int      g_in_rm = 1;     /* real mode flag */

/* ----- BIOS INT dispatch ----- */
/* We emulate only the subset needed by boot.bin and stage2. */
static void bios_int10_teletype(uint8_t al, uint8_t bl, uint16_t cx) {
    /* AL = char to print, BL = page, CX = repeat count */
    uint32_t w = dev_get_fb_w();
    uint32_t h = dev_get_fb_h();
    (void)bl;
    if (w == 0) w = 1024;
    if (h == 0) h = 768;

    /* Track cursor position in a static — real BIOS would use row/col. */
    static int cur_x = 0, cur_y = 0;
    static const int CH_W = 8, CH_H = 16;
    uint8_t* fb = dev_get_fb();
    if (!fb) return;
    uint32_t bpp = dev_get_fb_bpp();
    if (bpp == 0) bpp = 32;
    uint32_t bytes_per_pixel = bpp / 8;

    for (uint16_t i = 0; i < cx; i++) {
        if (al == '\n' || al == '\r') {
            cur_x = 0;
            cur_y += CH_H;
            if (cur_y + CH_H > (int)h) {
                cur_y = (int)h - CH_H;
                /* simple scroll — copy rows up */
                uint32_t stride = w * bytes_per_pixel;
                uint8_t* dst = fb;
                uint8_t* src = fb + stride * CH_H;
                uint32_t copy_bytes = stride * ((uint32_t)h - CH_H);
                for (uint32_t j = 0; j < copy_bytes; j++) dst[j] = src[j];
                /* clear last row */
                uint8_t* last = fb + stride * ((uint32_t)h - CH_H);
                for (uint32_t j = 0; j < stride * CH_H; j++) last[j] = 0x00;
            }
            continue;
        }
        /* Draw a single pixel rectangle for the char (8x16 block, solid) */
        if (al == ' ') { /* space — advance cursor */ }
        else {
            /* Teletype: white foreground, black bg — simple filled block */
            /* Real BIOS uses 8x16 font; for Milestone 1 we paint a solid block
             * per char so we prove the FB path works. */
            for (int py = 0; py < CH_H; py++) {
                for (int px = 0; px < CH_W; px++) {
                    int tx = cur_x + px;
                    int ty = cur_y + py;
                    if (tx < 0 || ty < 0 || tx >= (int)w || ty >= (int)h) continue;
                    uint32_t off = (ty * w + tx) * bytes_per_pixel;
                    /* White pixel (0x00FFFFFF in BGRX) */
                    fb[off+0] = 0xFF; /* B */
                    fb[off+1] = 0xFF; /* G */
                    fb[off+2] = 0xFF; /* R */
                    fb[off+3] = 0x00; /* X */
                }
            }
        }
        cur_x += CH_W;
        if (cur_x + CH_W > (int)w) { cur_x = 0; cur_y += CH_H; }
        dev_serial_push(al); /* echo to serial <pre> */
    }
}

/* INT 13h AH=42h: Extended Read (LBA with DAP)
 * AL   = 42h
 * DL   = drive number (0x80 = first HDD)
 * DS:SI -> DAP (Disk Address Packet) structure:
 *   +00 size (16) +01 reserved (0)
 *   +02 sectors (word) +04 buf_off (word) +06 buf_seg (word)
 *   +08 lba_lo (dword) +0C lba_hi (dword)
 * Returns: CF=0 ok, CF=1 error; AH = error code
 */
static int bios_int13_ext_read(uint8_t drive, uint16_t dap_off, uint16_t dap_seg) {
    uint64_t dap_phys = ((uint64_t)dap_seg << 4) + dap_off;
    uint8_t* dap = phys_ptr(dap_phys);
    if (!dap || dap[0] != 16) return 1; /* bad DAP size */
    uint16_t sectors = (uint16_t)dap[2] | ((uint16_t)dap[3] << 8);
    uint16_t buf_off = (uint16_t)dap[4] | ((uint16_t)dap[5] << 8);
    uint16_t buf_seg = (uint16_t)dap[6] | ((uint16_t)dap[7] << 8);
    uint32_t lba = (uint32_t)dap[8] | ((uint32_t)dap[9] << 8) |
                   ((uint32_t)dap[10] << 16) | ((uint32_t)dap[11] << 24);
    (void)drive;
    uint64_t buf_phys = ((uint64_t)buf_seg << 4) + buf_off;
    uint8_t* dst = phys_ptr(buf_phys);
    if (!dst) return 1;
    dev_disk_read(lba, dst, sectors);
    return 0; /* CF=0 = ok */
}

/* INT 13h AH=02h: CHS Read (legacy path) */
static int bios_int13_chs_read(uint8_t drive, uint8_t al, uint16_t cx, uint16_t dx,
                               uint16_t buf_off, uint16_t buf_seg) {
    uint8_t cl = (uint8_t)(cx & 0xFF);
    uint8_t ch = (uint8_t)((cx >> 8) & 0xFF);
    /* CHS encoding: CL[5:0]=sector, CH=cyl low, DH=head, DL=drive.
     * Note DH is the HIGH byte of DX. */
    uint8_t dh = (uint8_t)((dx >> 8) & 0xFF);
    uint8_t head = dh;
    uint32_t lba = ((uint32_t)dh * 16 + head) * 63 + (cl & 0x3F) - 1 +
                   (uint32_t)ch * 16 * 63;
    uint64_t buf_phys = ((uint64_t)buf_seg << 4) + buf_off;
    uint8_t* dst = phys_ptr(buf_phys);
    if (!dst) return 1;
    dev_disk_read(lba, dst, al);
    return 0;
}

/* ----- BIOS INT dispatcher ----- */
static void bios_interrupt(uint8_t num) {
    switch (num) {
    case 0x10: { /* Video */
        uint8_t ah = (uint8_t)(g_regs[0] >> 8);
        if (ah == 0x0E) { /* Teletype */
            uint8_t al = (uint8_t)g_regs[0];
            uint8_t bl = (uint8_t)(g_regs[1] >> 8);
            uint16_t cx = g_regs[6]; /* cx */
            bios_int10_teletype(al, bl, cx ? cx : 1);
        }
        break;
    }
    case 0x13: { /* Disk */
        uint8_t ah = (uint8_t)(g_regs[0] >> 8);
        uint8_t al = (uint8_t)g_regs[0];
        uint8_t dl = (uint8_t)(g_regs[4] & 0xFF); /* dl */
        uint16_t cx = g_regs[5]; /* cx */
        uint16_t dx = g_regs[4]; /* dx */
        uint16_t si = g_regs[6]; /* si */
        uint16_t es = g_es & 0xFFFF;
        if (ah == 0x42) {
            int err = bios_int13_ext_read(dl, si, es);
            /* Set CF in FLAGS (bit 0 of g_regs[7] placeholder) */
            g_regs[0] = (g_regs[0] & 0xFF00) | (err ? 1 : 0);
        } else if (ah == 0x02) {
            /* Read AX sectors at CHS, buf ES:BX */
            uint16_t bx = g_regs[3]; /* bx */
            int err = bios_int13_chs_read(dl, al, cx, dx, bx, es);
            g_regs[0] = (g_regs[0] & 0xFF00) | (err ? 1 : 0);
        }
        break;
    }
    case 0x15: { /* Memory size / misc */
        uint8_t ah = (uint8_t)(g_regs[0] >> 8);
        if (ah == 0x88 || ah == 0xE8) {
            /* Return 32MB extended mem in AX (KB) */
            g_regs[0] = 32768;
        }
        break;
    }
    case 0x16: { /* Keyboard */
        /* No input → ZF set (no key) */
        int b = dev_serial_pop();
        if (b >= 0) {
            g_regs[0] = (uint32_t)b; /* AL */
            g_regs[2] = (uint32_t)b; /* AH = scancode = key */
        } else {
            g_regs[0] = 0; g_regs[2] = 0;
        }
        break;
    }
    default:
        /* Unknown INT — just mark a fake return */
        break;
    }
}

/* =====================================================================
 *  Milestone 1: Dummy boot sequence
 *  We don't have a real x86 decoder yet (task-4 cpu.c). So instead of
 *  running boot.bin, we simulate what boot.bin does:
 *    1. Print a welcome string via INT 10h teletype
 *    2. "Load" stage2 via INT 13h AH=42h (we just call dev_disk_read directly)
 *    3. Print done + instructions
 *  This proves: WASM boot.c compiled ok, BIOS INT dispatch works, framebuffer
 *  render path works, serial <pre> capture works.
 * ===================================================================== */
static void dummy_boot_sequence(void) {
    /* Welcome string */
    static const char* s1 = "NexOS WebEmu v0.1 - Milestone 1 OK\r\n";
    for (const char* p = s1; *p; p++) {
        g_regs[0] = (0x0E << 8) | (uint8_t)*p; /* AH=0Eh, AL=char */
        g_regs[1] = 0x0700; /* BL=0 (page), BH=7 (lightgray on black) */
        g_regs[6] = 1; /* CX = repeat 1 */
        bios_interrupt(0x10);
        g_insns++;
    }

    /* Print "Loading stage2..." */
    static const char* s2 = "BIOS boot.bin -> stage2...  ";
    for (const char* p = s2; *p; p++) {
        g_regs[0] = (0x0E << 8) | (uint8_t)*p;
        g_regs[6] = 1;
        bios_interrupt(0x10);
        g_insns++;
    }

    /* Simulate INT 13h AH=42h: read 32 sectors from LBA 1 to 0x8000 */
    uint8_t* dst = phys_ptr(0x8000);
    if (dst) {
        dev_disk_read(1, dst, 32);
    }
    /* Print stage2 presence check */
    if (dst && dst[0] != 0 && dst[1] != 0) {
        static const char* s3 = "stage2 loaded OK (non-empty)\r\n";
        for (const char* p = s3; *p; p++) {
            g_regs[0] = (0x0E << 8) | (uint8_t)*p;
            g_regs[6] = 1;
            bios_interrupt(0x10);
            g_insns++;
        }
    } else {
        static const char* s4 = "(stage2 empty or not found)\r\n";
        for (const char* p = s4; *p; p++) {
            g_regs[0] = (0x0E << 8) | (uint8_t)*p;
            g_regs[6] = 1;
            bios_interrupt(0x10);
            g_insns++;
        }
    }

    static const char* s5 = "Next: cpu.c (task-4) decode real x86 at 0x8000.\r\n";
    for (const char* p = s5; *p; p++) {
        g_regs[0] = (0x0E << 8) | (uint8_t)*p;
        g_regs[6] = 1;
        bios_interrupt(0x10);
        g_insns++;
    }
}

/* =====================================================================
 *  Exported WASM interface (matches ARCHITECTURE.md section 8)
 * ===================================================================== */

__attribute__((export_name("emu_init")))
void emu_init(void) {
    g_eip = 0x7C00;
    g_insns = 0;
    g_cs = 0; g_ds = 0; g_es = 0; g_ss = 0;
    g_ip = 0x7C00;
    g_fs = 0; g_gs = 0;
    for (int i = 0; i < 8; i++) g_regs[i] = 0;
    g_regs[4] = 0; /* dl = boot drive 0x00 */
    g_in_rm = 1;

    /* Bring the real interpreter up at the BIOS entry point: the firmware
     * hands control to 0000:7C00 in 16-bit real mode. */
    cpu_reset();
    boot_at(0x0000, 0x7C00);
    g_ip = 0x7C00;
}

__attribute__((export_name("emu_load_image")))
void emu_load_image(uint8_t* disk, uint32_t size) {
    /* Hand the disk image to dev.c so ATA PIO / INT 13h can read sectors. */
    dev_init(disk, size);
}

/* Run a time-slice of up to n "cycles" (Millestone 1: each char print = 1 cycle).
 * Real cpu.c will call cpu_run(n) which decodes x86 instructions. */
__attribute__((export_name("emu_run")))
int emu_run(uint32_t n) {
    /* Drive the real x86 interpreter from cpu.c.  cpu_step() returns
     * 0 = executed, 1 = halted, <0 = unsupported opcode. */
    int st = 0;
    for (uint32_t i = 0; i < n; i++) {
        st = cpu_step();
        g_insns++;
        if (st != 0) break;
    }
    g_ip = cpu_get_eip();
    return st;
}

__attribute__((export_name("emu_get_eip")))
uint32_t emu_get_eip(void) { return g_ip; }

__attribute__((export_name("emu_get_insns")))
uint32_t emu_get_insns(void) { return g_insns; }

__attribute__((export_name("emu_reset")))
void emu_reset(void) { emu_init(); }

/* ----- Legacy cpu_get_eip/insn_count (proof.c used these) ----- */
__attribute__((export_name("get_eip")))   uint32_t get_eip(void)    { return g_ip; }
__attribute__((export_name("get_insns"))) uint32_t get_insns(void)  { return g_insns; }
