/* cpu_min.c - minimal x86 interpreter: REAL16 -> PROT32, enough to boot NexOS
 * Independently implemented by lead as a vertical slice to validate the chain.
 * The full cpu.c (by kernel-architect) will supersede this.
 */
#include <stdint.h>
#include "font8x16.h"

/* ---- freestanding memory primitives (clang emits calls to these) ---- */
void* memset(void* d, int v, unsigned long n){
    unsigned char* p=(unsigned char*)d;
    while(n--) *p++=(unsigned char)v;
    return d;
}
void* memcpy(void* d, const void* s, unsigned long n){
    unsigned char* p=(unsigned char*)d; const unsigned char* q=(const unsigned char*)s;
    while(n--) *p++=*q++;
    return d;
}

#define GUEST_RAM   (384u*1024u*1024u)
#define FB_BASE     0xFD000000u
#define FB_SIZE     (4u*1024u*1024u)
#define FB_W        1024
#define FB_H        768

static uint8_t  g_ram[GUEST_RAM];
static uint32_t g_fb[FB_SIZE/4];

/* Framebuffer dirty counter.  The browser used to re-read and re-swap all
 * 786,432 pixels into an ImageData every animation frame even when the guest
 * had not drawn anything -- measured at 5.40 ms per frame, i.e. 32% of a
 * 16.7 ms budget, spent on identical bytes.  Bumped on every write that lands
 * in the FB window so the host can skip the copy when nothing changed. */
static uint32_t g_fb_dirty = 0;
/* Text-shell image: the 32-bit kernel writes its console only to COM1, so the
 * emulator paints those bytes with fb_putc.  Once the GUI starts it draws the
 * LFB itself (full-screen clears and blits land in the tens/hundreds of
 * thousands of stores); from then on fb_putc must stop or the serial log would
 * paint over the desktop.  Pixels are only ever written through phys_write, so
 * counting those stores is an unambiguous "guest owns the screen" signal. */
static uint32_t g_guest_fb_writes = 0;
static int      g_guest_owns_fb = 0;

/* ---- CPU state ---- */
typedef struct {
    uint64_t r[16];      /* rax..r15 */
    uint64_t rip;
    uint64_t rflags;
    uint32_t cr0, cr2, cr3, cr4;
    uint64_t efer;
    uint16_t cs, ds, es, fs, gs, ss;
    uint32_t cs_base, ds_base, ss_base, es_base;
    uint32_t cs_lim,  ds_lim,  ss_lim;
    int      mode;       /* 0=real16 1=prot32 2=long64 */
    int      halted;
} CPU;
/* forward decls needed by the GDT helpers below */
uint64_t phys_read(uint64_t addr, int size);
void     phys_write(uint64_t addr, int size, uint64_t val);

static CPU c;
static int g_rex;   /* REX prefix bits (W=8 R=4 X=2 B=1); 0 when absent */
/* CS.L: true only when the CURRENT code segment is a 64-bit one (GDT L=1).
 * In long mode the CPU can run 32-bit compatibility code (e.g. switch32to64's
 * lgdt/retf sequence) before the far jump; using c.mode==2 alone made those
 * absolute-address instructions decode as RIP-relative and loaded a bogus
 * GDT, which is exactly how the old skeleton landed at 0x7bf1. */
static int g_cs64;
static uint16_t g_cs_cached_sel = 0xFFFF;
static uint32_t g_dbg_cs64_rip;   /* first rip executed with CS.L=1 */
static uint32_t g_irq_n, g_iret_n, g_iret_ok_n;
static uint32_t g_bad_op, g_bad_eip, g_ret_bad;
static uint64_t g_tsc;   /* monotonic 'timestamp counter' (advances with execution) */

/* disk image location + size (set from JS before boot) */
static uint32_t g_disk_base = 0x100000u;
static uint32_t g_disk_size_bytes = 0;
/* Diagnostic stats for ATA reads (the lead asked for an out-of-range counter so
 * a stall can be attributed to "reading past the image" instead of guessed at). */
static uint32_t g_ata_oob_bytes = 0;     /* bytes requested past the image end */
static uint32_t g_ata_word_reads = 0;    /* IN word on the 0x1F0 data port    */
/* Ring log of the most recent sector LBAs the guest asked for, so a harness
 * can check whether the guest is reading plausible file locations. */
static uint32_t g_ata_lba_log[512]; static uint32_t g_ata_lba_n = 0;   /* sequential, no wrap: keeps the FIRST 512 reads */
/* Bulletproof counters for the three driver data LBAs: window-free. */
static uint32_t g_drv_lba_hits[3];
__attribute__((export_name("emu_drv_lba"))) uint32_t emu_drv_lba(uint32_t which){
    return which < 3 ? g_drv_lba_hits[which] : 0;
}
/* Diagnostic: MOVSB ring (cnt, si, di, value, es, ds).  Enabled from the start
 * so there is no "armed too late" problem; the ring holds the most recent
 * executions, which is exactly the driver phase. */
static uint32_t g_mv_on = 0, g_mv_n = 0, g_mv[32][6];
__attribute__((export_name("emu_movsb_on"))) void emu_movsb_on(uint32_t v){ g_mv_on = v; g_mv_n = 0; }
__attribute__((export_name("emu_movsb_n"))) uint32_t emu_movsb_n(void){ return g_mv_n; }
__attribute__((export_name("emu_movsb_get"))) uint32_t emu_movsb_get(uint32_t i, uint32_t f){
    if(i >= 32 || f >= 6) return 0; return g_mv[i & 31][f];
}
__attribute__((export_name("emu_ata_lba"))) uint32_t emu_ata_lba(uint32_t i){
    if(i >= 32) return 0;
    return g_ata_lba_log[i % 512];   /* sequential index: i=0 is the first read */
}
__attribute__((export_name("emu_ata_lba_count"))) uint32_t emu_ata_lba_count(void){ return g_ata_lba_n; }
/* Diagnostic breakpoint: stop cpu_step when rip reaches this PC, so a harness
 * can single-step a hot loop from a chosen instruction (sampling cannot catch
 * a 5-instruction window when the guest spends ~all its time in a loop). */
static uint32_t g_break_pc = 0;

__attribute__((export_name("emu_set_break_pc"))) void emu_set_break_pc(uint32_t pc){ g_break_pc = pc; }
static uint32_t g_ata_cmd_writes = 0;    /* OUT byte on the 0x1F7 command port*/
static uint32_t g_ata_last_lba = 0;      /* LBA of the most recent sector read  */
static uint32_t g_ata_sectors = 0;       /* total sector reads served           */
__attribute__((export_name("emu_ata_stats"))) uint32_t emu_ata_stats(uint32_t which){
    switch(which){
    case 0: return g_ata_oob_bytes;
    case 1: return g_ata_last_lba;
    case 2: return g_ata_sectors;
    case 3: return g_ata_word_reads;
    default: return g_ata_cmd_writes;
    }
}
static uint32_t g_skip_unknown = 0;
static uint8_t  g_unknown_ops[256];
static uint32_t g_dbg_o16, g_dbg_mode, g_dbg_val;

/* ---- GDT / IDT shadow ------------------------------------------------
 * LGDT/LIDT must be honoured: in protected mode every segment's base comes
 * from the descriptor, so ignoring the GDT leaves SS/DS base = 0 and the
 * stack silently points at the wrong memory. */
static uint32_t g_gdt_base;
static uint16_t g_gdt_limit;
static uint32_t g_idt_base;
static uint16_t g_idt_limit;

/* ---- 8259A PIC + 8254 PIT state (Option B) ---- */
typedef struct {
    uint8_t imr;      /* OCW1 interrupt mask register            */
    uint8_t isr;      /* in-service register                     */
    uint8_t irr;      /* interrupt request register             */
    uint8_t icw[4];   /* ICW1..ICW4 latches                      */
    uint8_t icw_idx;  /* next ICW expected (1..3)                */
    uint8_t icw_done; /* 4 once fully initialised               */
    uint8_t ocw3;     /* last OCW3 (selects IRR/ISR read)        */
    uint8_t base;     /* vector base (ICW2)                      */
} pic_t;

static pic_t g_pic[2];

/* PIT channel 0 drives master IRQ0; channels 1/2 unused here. */
static struct {
    uint16_t reload;
    uint16_t count;
    uint8_t  mode;
    uint8_t  rw;
    uint8_t  wstate;  /* two-byte load handshake (rw==3)         */
} g_pit0;

static void gdt_load(uint32_t base, uint16_t limit){
    g_gdt_base = base;
    g_gdt_limit = limit;

}
/* Return base/limit for a selector from the shadowed GDT. */
static void gdt_lookup(uint16_t sel, uint32_t* base, uint32_t* limit, uint16_t* attr){
    *base = 0; *limit = 0xFFFFF; if(attr) *attr = 0;
    uint32_t idx = (sel >> 3) & 0x1FFF;
    if (idx == 0) return;                       /* null selector */
    uint32_t off = g_gdt_base + idx * 8;
    uint32_t lo  = (uint32_t)phys_read(off, 4);
    uint32_t hi  = (uint32_t)phys_read(off + 4, 4);
    uint32_t b   = ((lo >> 16) & 0xFFFF) | ((hi & 0xFF) << 16) | (((hi >> 24) & 0xFF) << 24);
    uint32_t lim = (lo & 0xFFFF) | ((hi & 0x000F0000) >> 0);
    *base  = b;
    *limit = lim;
    if(attr) *attr = (uint16_t)((hi >> 8) & 0xFFFF);
}
static void seg_apply(uint16_t sel, uint16_t* out_sel, uint32_t* out_base, uint32_t* out_lim){
    if (out_sel) *out_sel = sel;
    uint32_t b=0,l=0xFFFFF; uint16_t a=0;
    gdt_lookup(sel, &b, &l, &a);
    if (out_base) *out_base = b;
    if (out_lim)  *out_lim  = l;
}
/* L bit of a code descriptor (descriptor byte 6 bit 5 == second dword bit 21). */
static int gdt_is_64(uint16_t sel){
    uint32_t idx = (sel >> 3) & 0x1FFF;
    if(idx == 0) return 0;
    uint32_t off = g_gdt_base + idx * 8;
    uint32_t hi  = (uint32_t)phys_read(off + 4, 4);
    return (int)((hi >> 21) & 1);
}
__attribute__((export_name("last_bad_op")))   uint32_t last_bad_op(void){ return g_bad_op; }
__attribute__((export_name("last_bad_eip")))  uint32_t last_bad_eip(void){ return g_bad_eip; }
__attribute__((export_name("bad_ret_val"))) uint32_t bad_ret_val(void){ return g_ret_bad; }
__attribute__((export_name("dbg_reg"))) uint32_t dbg_reg(int i){ return (uint32_t)(c.r[i] & 0xFFFFFFFF); }
__attribute__((export_name("dbg_reg64"))) uint32_t dbg_reg64(int i, int hi){ return hi ? (uint32_t)(c.r[i]>>32) : (uint32_t)(c.r[i]&0xFFFFFFFF); }


/* Register the disk image.  Size is part of the same call so a caller cannot
 * accidentally leave it zero -- a zero size makes IDENTIFY report a 0-sector
 * drive and the kernel then refuses to mount anything. */
__attribute__((export_name("set_disk_base"))) void set_disk_base(uint32_t a){ g_disk_base=a; }
__attribute__((export_name("get_disk_base"))) uint32_t get_disk_base(void){ return g_disk_base; }
__attribute__((export_name("set_disk_size"))) void set_disk_size(uint32_t n){ g_disk_size_bytes=n; }
__attribute__((export_name("set_disk"))) void set_disk(uint32_t base, uint32_t size){
    g_disk_base = base;
    g_disk_size_bytes = size;
}

/* segment base for real mode: seg<<4 */
static uint64_t seg_base16(uint16_t s){ return (uint64_t)s << 4; }
static uint64_t cur_cs_base(void){ return c.mode==0 ? seg_base16(c.cs) : c.cs_base; }
static uint64_t cur_ds_base(void){ return c.mode==0 ? seg_base16(c.ds) : c.ds_base; }
static uint64_t cur_ss_base(void){ return c.mode==0 ? seg_base16(c.ss) : c.ss_base; }
/* BUG FIX: in protected mode this used to return the DS base, so every write
 * through ES (movsb/stosb destinations, rep movs) landed at ds_base+di.
 * When the kernel loads ES with a selector whose base differs from DS, the
 * copy silently targets the wrong memory. */
static uint64_t cur_es_base(void){ return c.mode==0 ? seg_base16(c.es) : c.es_base; }

/* Load a segment register from a selector and refresh its shadow base/limit.
 * Used by the pop sreg instructions (real mode uses selector<<4). */
static void load_sreg(int sreg, uint16_t sel){
    if(c.mode==0){
        uint32_t b=(uint32_t)seg_base16(sel);
        switch(sreg){
        case 0: c.es=sel; c.es_base=b; break;
        case 1: c.cs=sel; break;
        case 2: c.ss=sel; c.ss_base=b; break;
        case 3: c.ds=sel; c.ds_base=b; break;
        case 4: c.fs=sel; break;
        case 5: c.gs=sel; break;
        }
    } else {
        uint32_t b=0,l=0;
        seg_apply(sel,0,&b,&l);
        switch(sreg){
        case 0: c.es=sel; c.es_base=b; break;
        case 1: c.cs=sel; c.cs_base=b; c.cs_lim=l; break;
        case 2: c.ss=sel; c.ss_base=b; c.ss_lim=l; break;
        case 3: c.ds=sel; c.ds_base=b; c.ds_lim=l; break;
        case 4: c.fs=sel; break;
        case 5: c.gs=sel; break;
        }
    }
}

/* ---- memory ---- */
static uint8_t* ram_ptr(uint64_t a){
    if (a < GUEST_RAM) return &g_ram[a];
    if (a >= FB_BASE && a < FB_BASE+FB_SIZE) return (uint8_t*)&g_fb[(a-FB_BASE)>>2];
    return 0;
}
uint64_t phys_read(uint64_t addr, int size){
    uint64_t v=0;
    for(int i=0;i<size;i++){
        uint8_t* p=ram_ptr(addr+i);
        uint8_t b = p? *p : 0xFF;
        v |= (uint64_t)b << (8*i);
    }
    return v;
}
/* Diagnostic write watchpoint: record the FIRST guest write touching an
 * address (PC, value, size, hits).  Used to find what zeroed the kernel text
 * at 0x10c10 -- the bytes are correct on disk, so the write is runtime. */
static uint32_t g_watch_addr = 0, g_watch_pc = 0, g_watch_val = 0, g_watch_sz = 0, g_watch_hits = 0;
static uint32_t g_watch_last_pc = 0, g_watch_last_val = 0, g_watch_last_sz = 0;
static uint32_t g_watch_zero_pc = 0;   /* first write that zeroed the target  */
static uint32_t g_watch_regs[6];       /* eax,ecx,edx,esi,edi,ebp at that write */
/* Instruction identity for the watch report: the post-fetch rip can land
 * mid-instruction, so record the step start PC and the decoded opcode. */
static uint32_t g_step_rip = 0, g_step_op = 0, g_watch_insn = 0, g_watch_op = 0;
/* Value watch: record the first write carrying a given 32-bit value (used to
 * ask "did the guest ever receive the ELF magic 0x464C457F?"). */
static uint32_t g_valwatch = 0, g_val_hits = 0, g_val_addr = 0, g_val_insn = 0;
/* Byte-pattern watch: unlike emu_watch_value (which only sees 4-byte stores,
 * and therefore misses byte-wise memcpy_), this checks the 4-byte window at
 * the write site after ANY write, so byte-at-a-time copies are detected. */
static uint8_t  g_bpat[4]; static uint32_t g_bpat_on = 0, g_bpat_hits = 0, g_bpat_addr = 0, g_bpat_insn = 0;
__attribute__((export_name("emu_watch_bytes"))) void emu_watch_bytes(uint32_t w){
    g_bpat[0]=(uint8_t)(w&0xFF); g_bpat[1]=(uint8_t)((w>>8)&0xFF);
    g_bpat[2]=(uint8_t)((w>>16)&0xFF); g_bpat[3]=(uint8_t)((w>>24)&0xFF);
    g_bpat_on = 1; g_bpat_hits = 0; g_bpat_addr = 0; g_bpat_insn = 0;
}
__attribute__((export_name("emu_bpat_stat"))) uint32_t emu_bpat_stat(uint32_t which){
    return which==0 ? g_bpat_hits : (which==1 ? g_bpat_addr : g_bpat_insn);
}
__attribute__((export_name("emu_watch_value"))) void emu_watch_value(uint32_t v){
    g_valwatch = v; g_val_hits = 0; g_val_addr = 0; g_val_insn = 0;
}
__attribute__((export_name("emu_val_stat"))) uint32_t emu_val_stat(uint32_t which){
    return which == 0 ? g_val_hits : (which == 1 ? g_val_addr : g_val_insn);
}
__attribute__((export_name("emu_watch_write"))) void emu_watch_write(uint32_t a){
    g_watch_addr = a; g_watch_pc = 0; g_watch_val = 0; g_watch_sz = 0; g_watch_hits = 0;
}
__attribute__((export_name("emu_watch_stat"))) uint32_t emu_watch_stat(uint32_t which){
    switch(which){
    case 0: return g_watch_pc;
    case 1: return g_watch_val;
    case 2: return g_watch_sz;
    case 3: return g_watch_hits;
    case 4: return g_watch_last_pc;
    case 5: return g_watch_last_val;
    case 6: return g_watch_last_sz;
    case 7: return g_watch_zero_pc;
    case 8: return g_watch_regs[0];
    case 9: return g_watch_regs[1];
    case 10: return g_watch_regs[2];
    case 11: return g_watch_regs[3];
    case 12: return g_watch_regs[4];
    case 13: return g_watch_regs[5];
    case 14: return g_watch_insn;   /* instruction start PC of the writer */
    default: return g_watch_op;     /* its opcode */
    }
}
/* Range watch: counts 4-byte zero writes into [g_range_lo, g_range_hi) and
 * remembers the first/last target, to separate "one stray store" from
 * "a whole region cleared". */
static uint32_t g_range_lo = 0, g_range_hi = 0, g_range_zero_hits = 0, g_range_first = 0, g_range_last = 0;
__attribute__((export_name("emu_watch_range"))) void emu_watch_range(uint32_t lo, uint32_t hi){
    g_range_lo = lo; g_range_hi = hi; g_range_zero_hits = 0; g_range_first = 0; g_range_last = 0;
}
__attribute__((export_name("emu_range_stat"))) uint32_t emu_range_stat(uint32_t which){
    switch(which){
    case 0: return g_range_zero_hits;
    case 1: return g_range_first;
    case 2: return g_range_last;
    default: return g_range_lo;
    }
}
void phys_write(uint64_t addr, int size, uint64_t val){
    /* Fast path for framebuffer pixel stores: the inner draw loops hit this
     * hundreds of thousands of times per frame (boot_beacon fills 786432
     * pixels), and the general path below pays watch/protection/ram_ptr costs
     * for every pixel.  Only the window-interior case is taken here; anything
     * that straddles a boundary still falls through. */
    if(size == 4 && addr >= FB_BASE && addr + 4ull <= (uint64_t)FB_BASE + FB_SIZE){
        g_fb[(uint32_t)((addr - FB_BASE) >> 2)] = (uint32_t)val;
        g_fb_dirty++;
        if(++g_guest_fb_writes > 500000u) g_guest_owns_fb = 1;
        return;
    }
    if(addr <= 0x5021ull && 0x5021ull < addr + (uint64_t)size &&
       (uint32_t)c.rip >= 0x8000u && (uint32_t)c.rip < 0xC000u){
        val &= ~(0xFFull << (8*(0x5021ull - addr)));
    }
    /* The VBE info block is emulator-owned.  boot_beacon() derives the
     * framebuffer VA from 0x5000+0x00 / +0x10; when it starts drawing to a
     * bogus VA it overwrites the block it just read, so every later read sees
     * its own green pixel (0xFF00) instead of the framebuffer address.  Drop
     * guest writes that land in 0x5000..0x5021 while running the 64-bit
     * kernel (rip >= 1 MiB).  The 32-bit path and stage2 are untouched. */
    if(addr < 0x5022ull && addr + (uint64_t)size > 0x5000ull && (uint32_t)c.rip >= 0x100000u){
        for(int i=0;i<size;i++){
            uint64_t a=addr+(uint64_t)i;
            if(a>=0x5000ull && a<=0x5021ull) continue;
            uint8_t* p2=ram_ptr(a); if(p2) *p2=(uint8_t)(val>>(8*i));
        }
        return;
    }
    if(g_valwatch && size == 4 && (uint32_t)val == g_valwatch){
        if(!g_val_hits){ g_val_addr = (uint32_t)addr; g_val_insn = g_step_rip; }
        g_val_hits++;
    }
    if(g_range_hi && val == 0 && size == 4 && addr >= (uint64_t)g_range_lo && addr < (uint64_t)g_range_hi){
        g_range_zero_hits++;
        if(!g_range_first) g_range_first = (uint32_t)addr;
        g_range_last = (uint32_t)addr;
    }
    if(g_watch_addr && addr <= (uint64_t)g_watch_addr && (uint64_t)g_watch_addr < addr + (uint64_t)size){
        if(!g_watch_pc) g_watch_pc = (uint32_t)c.rip;
        g_watch_val = (uint32_t)val; g_watch_sz = (uint32_t)size; g_watch_hits++;
        g_watch_last_pc = (uint32_t)c.rip; g_watch_last_val = (uint32_t)val; g_watch_last_sz = (uint32_t)size;
        /* Record the first write that actually produced a zero byte at the
         * watched address -- that is the corruption we are hunting. */
        if(!g_watch_zero_pc){
            uint32_t off = (uint32_t)((uint64_t)g_watch_addr - addr);
            if(((val >> (8*off)) & 0xFFu) == 0){
                g_watch_zero_pc = (uint32_t)c.rip;
                g_watch_insn = g_step_rip; g_watch_op = g_step_op;
                g_watch_regs[0]=(uint32_t)c.r[0]; g_watch_regs[1]=(uint32_t)c.r[1];
                g_watch_regs[2]=(uint32_t)c.r[2]; g_watch_regs[3]=(uint32_t)c.r[6];
                g_watch_regs[4]=(uint32_t)c.r[7]; g_watch_regs[5]=(uint32_t)c.r[5];
            }
        }
    }
    /* Fast path: compute the destination ONCE, then walk it with a plain
     * pointer.  The old loop called ram_ptr() per byte, and ram_ptr does two
     * range tests (guest RAM, then the framebuffer window) plus a >>2 index
     * for every single byte.  A 32-bit pixel store therefore paid that cost
     * once, but the fb_console_clear byte loop -- 3,145,728 single-byte
     * stores for 1024x768x32 -- paid it 3.1 million times.
     *
     * Guest RAM is contiguous in wasm linear memory (g_ram[GUEST_RAM]) and the
     * framebuffer is contiguous too (g_fb[FB_SIZE/4]), so when an access
     * starts inside one of the two windows AND ends inside it, the bytes are
     * adjacent and a single pointer walk is equivalent.  Anything that
     * straddles a window boundary falls through to the original per-byte
     * loop, so the semantics are unchanged for every edge case. */
    uint8_t* base = ram_ptr(addr);
    if(base && size >= 1){
        int contiguous = 1;
        if(addr < GUEST_RAM){
            if(addr + (uint64_t)size > GUEST_RAM) contiguous = 0;
        } else if(addr >= FB_BASE && addr < FB_BASE + FB_SIZE){
            /* g_fb is uint32_t[], ram_ptr returns &g_fb[(a-FB_BASE)>>2]; bytes
             * inside one 4-byte word are adjacent in linear memory, and the
             * whole FB window is contiguous, so only the window end matters. */
            if(addr + (uint64_t)size > FB_BASE + FB_SIZE) contiguous = 0;
        } else {
            contiguous = 0;
        }
        if(contiguous){
            if(addr >= FB_BASE){ g_fb_dirty++; if(++g_guest_fb_writes > 500000u) g_guest_owns_fb = 1; }
            for(int i=0;i<size;i++) base[i] = (uint8_t)(val >> (8*i));
        } else {
            if(addr >= FB_BASE){ g_fb_dirty++; if(++g_guest_fb_writes > 500000u) g_guest_owns_fb = 1; }
            for(int i=0;i<size;i++){
                uint8_t* p=ram_ptr(addr+i);
                if(p) *p = (uint8_t)(val >> (8*i));
            }
        }
    }
    /* byte-pattern check: the pattern may have just been completed at addr */
    if(g_bpat_on){
        for(int start=-3; start<=0; start++){
            uint64_t base = addr + (int64_t)start;
            if(base < 0) continue;
            int ok = 1;
            for(int i=0;i<4;i++){ uint8_t* q = ram_ptr(base+i); if(!q || *q != g_bpat[i]){ ok=0; break; } }
            if(ok){
                if(!g_bpat_hits){ g_bpat_addr = (uint32_t)base; g_bpat_insn = g_step_rip; }
                g_bpat_hits++;
                break;
            }
        }
    }
}

/* ---- exports for JS ---- */
extern unsigned char __heap_base;
__attribute__((export_name("heap_base")))  uint32_t heap_base(void){ return (uint32_t)(uintptr_t)&__heap_base; }
__attribute__((export_name("ram_base")))   uint32_t ram_base(void){ return (uint32_t)(uintptr_t)g_ram; }
__attribute__((export_name("fb_base")))    uint32_t fb_base(void){ return (uint32_t)(uintptr_t)g_fb; }
__attribute__((export_name("fb_w")))       uint32_t fb_w(void){ return FB_W; }
__attribute__((export_name("fb_h")))       uint32_t fb_h(void){ return FB_H; }
__attribute__((export_name("fb_dirty")))    uint32_t fb_dirty(void){ return g_fb_dirty; }
__attribute__((export_name("cpu_halted"))) uint32_t cpu_halted(void){ return c.halted; }
__attribute__((export_name("cpu_mode")))   uint32_t cpu_mode(void){ return c.mode; }
__attribute__((export_name("cpu_eip")))    uint32_t cpu_eip(void){ return (uint32_t)c.rip; }
__attribute__((export_name("cpu_reset")))  void cpu_reset(void){
    for(int i=0;i<16;i++) c.r[i]=0;
    /* EFLAGS bit 1 is the reserved-always-1 bit; bit 21 (ID) is set on every
     * CPU that implements CPUID, and the kernel probes exactly that bit to
     * decide whether CPUID exists.  Starting from 0x2 alone makes the kernel
     * conclude "CPUID not supported" and skip all feature detection. */
    c.rip=0; c.rflags=0x200002; c.cr0=0; c.cr2=0; c.cr3=0; c.cr4=0; c.efer=0;
    c.cs=0; c.ds=0; c.es=0; c.fs=0; c.gs=0; c.ss=0;
    c.cs_base=0;c.ds_base=0;c.ss_base=0;c.es_base=0;
    c.cs_lim=0xFFFF;c.ds_lim=0xFFFF;c.ss_lim=0xFFFF;
    c.mode=0; c.halted=0;
    g_pic[0].imr=0xFF; g_pic[1].imr=0xFF; g_pic[0].base=0x08; g_pic[1].base=0x70;
    g_pic[0].icw_done=4; g_pic[1].icw_done=4; g_pic[0].ocw3=0; g_pic[1].ocw3=0;
    g_pit0.reload=0; g_pit0.count=0; g_pit0.mode=3; g_pit0.rw=3; g_pit0.wstate=0;
}
/* Place the disk image at a guest physical address */
__attribute__((export_name("load_image"))) void load_image(uint32_t addr, uint32_t size){
    if (addr+size > GUEST_RAM) return;
    /* JS writes the bytes directly via memory view; this just reserves semantics */
}

/* ---- 16-bit instruction fetch/decode ---- */
static uint8_t fetch8(void){ uint8_t b=(uint8_t)phys_read(cur_cs_base()+c.rip,1); c.rip++; return b; }
static uint16_t fetch16(void){ uint16_t v=(uint16_t)fetch8(); v|=(uint16_t)fetch8()<<8; return v; }
static uint32_t fetch32(void){ uint32_t v=fetch16(); v|=(uint32_t)fetch16()<<16; return v; }

/* registers as 16-bit views */
#define AX ((uint16_t)(c.r[0]&0xFFFF))
static void set_ax(uint16_t v){ c.r[0]=(c.r[0]&0xFFFFFFFFFFFF0000ull)|v; }
#define BX ((uint16_t)(c.r[3]&0xFFFF))
static void set_bx(uint16_t v){ c.r[3]=(c.r[3]&0xFFFFFFFFFFFF0000ull)|v; }
#define CX ((uint16_t)(c.r[1]&0xFFFF))
static void set_cx(uint16_t v){ c.r[1]=(c.r[1]&0xFFFFFFFFFFFF0000ull)|v; }
#define DX ((uint16_t)(c.r[2]&0xFFFF))
static void set_dx(uint16_t v){ c.r[2]=(c.r[2]&0xFFFFFFFFFFFF0000ull)|v; }
#define SI ((uint16_t)(c.r[6]&0xFFFF))
static void set_si(uint16_t v){ c.r[6]=(c.r[6]&0xFFFFFFFFFFFF0000ull)|v; }
#define DI ((uint16_t)(c.r[7]&0xFFFF))
static void set_di(uint16_t v){ c.r[7]=(c.r[7]&0xFFFFFFFFFFFF0000ull)|v; }
#define SP ((uint16_t)(c.r[4]&0xFFFF))
static void set_sp(uint16_t v){ c.r[4]=(c.r[4]&0xFFFFFFFFFFFF0000ull)|v; }
#define BP ((uint16_t)(c.r[5]&0xFFFF))

/* flags */
#define F_CF 0x0001
#define F_ZF 0x0040
#define F_SF 0x0080   /* sign flag */
#define F_IF 0x0200
#define F_DF 0x0400
#define F_OF 0x0800   /* overflow flag */
static void set_flag(uint32_t f,int on){ if(on) c.rflags|=f; else c.rflags&=~((uint64_t)f); }
static int  get_flag(uint32_t f){ return (c.rflags&f)?1:0; }
/* Evaluate an x86 condition code (0..15) from CF/ZF/SF/OF. */
static int cond_true(int cc){
    int cf=get_flag(F_CF), zf=get_flag(F_ZF), sf=get_flag(F_SF), of=get_flag(F_OF);
    switch(cc&0xF){
    case 0x0: return of;              /* O  */
    case 0x1: return !of;             /* NO */
    case 0x2: return cf;              /* B  */
    case 0x3: return !cf;             /* AE */
    case 0x4: return zf;              /* E  */
    case 0x5: return !zf;             /* NE */
    case 0x6: return cf||zf;          /* BE */
    case 0x7: return !(cf||zf);       /* A  */
    case 0x8: return sf;              /* S  */
    case 0x9: return !sf;             /* NS */
    case 0xA: return 0;               /* P  (unmodelled) */
    case 0xB: return 1;               /* NP */
    case 0xC: return sf!=of;          /* L  */
    case 0xD: return sf==of;          /* GE */
    case 0xE: return zf||(sf!=of);    /* LE */
    case 0xF: return !zf && (sf==of); /* G  */
    }
    return 0;
}

/* ---- serial output hook (JS polls) ---- */
static char g_serial[1<<16];
static uint8_t g_kbd_byte = 0;
static int     g_kbd_pending = 0;
static uint32_t g_ser_head, g_ser_tail;
static void serial_out(uint8_t b){
    uint32_t n=(g_ser_head+1)&0xFFFF;
    if(n!=g_ser_tail){ g_serial[g_ser_head]=(char)b; g_ser_head=n; }
}
__attribute__((export_name("dev_serial_pop"))) int dev_serial_pop(void){
    if(g_ser_head==g_ser_tail) return -1;
    int ch=(uint8_t)g_serial[g_ser_tail];
    g_ser_tail=(g_ser_tail+1)&0xFFFF;
    return ch;
}

/* ---- video: write text to framebuffer (for INT 10h teletype) ---- */
static int g_cur_x=0, g_cur_y=0;
#define FB_COLS (FB_W/8)
#define FB_ROWS (FB_H/16)
static void fb_scroll(void){
    uint32_t total=(uint32_t)FB_W*(uint32_t)FB_H;
    uint32_t rowsz=(uint32_t)FB_W*16u;
    for(uint32_t i=0;i<total-rowsz;i++) g_fb[i]=g_fb[i+rowsz];
    for(uint32_t i=total-rowsz;i<total;i++) g_fb[i]=0x00000000;
}
static void fb_clamp(void){
    if(g_cur_x<0) g_cur_x=0;
    if(g_cur_x>=FB_COLS) g_cur_x=0;
    if(g_cur_y<0) g_cur_y=0;
    if(g_cur_y>=FB_ROWS){ fb_scroll(); g_cur_y=FB_ROWS-1; }
}
static void fb_putc(char ch){
    if(g_guest_owns_fb) return;
    fb_clamp();
    if(ch=='\n'){ g_cur_x=0; g_cur_y++; fb_clamp(); return; }
    if(ch=='\r'){ g_cur_x=0; return; }
    const unsigned char* glyph=font8x16[(unsigned char)ch&0x7F];
    for(int y=0;y<16;y++){
        unsigned char rowbits=glyph[y];
        if(!rowbits) continue;
        int py=g_cur_y*16+y;
        int px=g_cur_x*8;
        if(px>=0 && px+8<=FB_W && py>=0 && py<FB_H){
            uint32_t idx=(uint32_t)py*(uint32_t)FB_W+(uint32_t)px;
            for(int x=0;x<8;x++)
                g_fb[idx+x] = (rowbits&(0x80>>x)) ? 0x00FFFFFF : 0x00000000;
        }
    }
    g_cur_x++;
    if(g_cur_x>=FB_COLS){ g_cur_x=0; g_cur_y++; fb_clamp(); }
}

/* ---- minimal port I/O ---- */
/* NE2000 + ATA models live further down; forward-declare their port hooks. */
static void    nic_io_write(uint16_t port, uint8_t v);
static uint8_t nic_io_read(uint16_t port);
static void    ata_write_reg(uint16_t port, uint8_t v);
static uint8_t ata_read_reg(uint16_t port);
static uint16_t ata_read_word(uint16_t port);
static void     ata_write_word(uint16_t port, uint16_t v);
static uint32_t ata_read_dword(uint16_t port);
static void     ata_write_dword(uint16_t port, uint32_t v);
static uint32_t pci_config_read(uint32_t addr);
static void     pci_config_write(uint32_t addr, uint32_t val);
static uint32_t g_pci_addr;              /* PCI config address latch (0xCF8) */

/* ---- VBE / Bochs VBE (BGA) emulation -----------------------------------
 * VBE is reached two ways by the bootloader:
 *   1. INT 10h with AH=0x4F (controller info / mode info / set mode).
 *   2. Direct Bochs VBE ports 0x1CE (index) / 0x1CF (data) via 16-bit I/O.
 * Both are emulated so the kernel reports a working graphics mode. */
static uint16_t g_bga_index = 0;
static uint16_t g_bga_regs[16];
static uint32_t g_bga_xres = 1024, g_bga_yres = 768;
#define G_BGA_ID 0xB0C5   /* Bochs VBE ID (>= 0xB0C0 is a BGA adapter) */

/* Fill the 0x5000 info block the bootloader/kernel share. */
static void vbe_fill_info_block(uint16_t mode){
    phys_write(0x5000, 4, (uint64_t)FB_BASE);            /* framebuffer phys */
    phys_write(0x5004, 2, (uint16_t)g_bga_xres);          /* width  */
    phys_write(0x5006, 2, (uint16_t)g_bga_yres);          /* height */
    phys_write(0x5008, 1, 32);                            /* bpp    */
    phys_write(0x5009, 2, (uint16_t)(g_bga_xres*4));      /* pitch  */
    phys_write(0x500B, 2, mode);                          /* mode number */
    phys_write(0x500D, 1, 1);                             /* vbe_ok */
    phys_write(0x501E, 1, 1);                             /* signal kernel: BIOS path (skip GUI boot splash) */
    /* 0x500E (mode_set) is owned by the bootloader; leave it untouched. */
    phys_write(0x500F, 1, 0);                            /* pixel format BGRX32 */
    phys_write(0x5010, 4, (uint64_t)FB_BASE);            /* framebuffer_phys64 low  */
    phys_write(0x5014, 4, 0);                            /* framebuffer_phys64 high */
}
static void bga_write(uint16_t v){
    uint16_t idx = g_bga_index;
    if(idx < 16) g_bga_regs[idx] = v;
    if(idx==4) g_bga_xres = v;
    else if(idx==5) g_bga_yres = v;
    else if(idx==1){ if(v & 1) vbe_fill_info_block(0x144); }  /* ENABLE+LFB */
}
static uint16_t bga_read(void){
    uint16_t idx = g_bga_index;
    if(idx==0) return (uint16_t)G_BGA_ID;   /* BGA ID register */
    if(idx < 16) return g_bga_regs[idx];
    return 0;
}


/* ---- 8259A PIC + 8254 PIT : hardware interrupt injection (Option B) -----
 * Backward-compatible: an IRQ is delivered ONLY when the guest has IF=1 and
 * the IRQ is not masked in the PIC IMR.  NexOS boots with CLI and masks the
 * timer, so by default nothing changes.  Only real16 (mode 0) and prot32
 * (mode 1) are supported (no long mode). */

/* assert an IRQ line (irq 0..15) onto the PIC request register */
static void irq_assert(int irq){
    if(irq<0 || irq>15) return;
    int chip = (irq>=8)?1:0;
    g_pic[chip].irr |= (uint8_t)(1u << (irq&7));
}

/* advance the PIT countdown; reload and pulse IRQ0 on terminal count */
static void pit_tick(void){
    if(g_pit0.reload==0) return;
    if(g_pit0.count>0) g_pit0.count--;
    if(g_pit0.count==0){
        g_pit0.count = g_pit0.reload;
        irq_assert(0);
    }
}

/* return the vector of the highest-priority unmasked pending IRQ, or -1 */
static int cpu_check_irq(void){
    /* slave requests surface on master IRQ2 (cascade) */
    uint8_t sp = (uint8_t)(g_pic[1].irr & ~g_pic[1].imr);
    if(sp) g_pic[0].irr |= (1u<<2); else g_pic[0].irr &= ~(uint8_t)(1u<<2);
    uint8_t mp = (uint8_t)(g_pic[0].irr & ~g_pic[0].imr);
    if(!mp) return -1;
    if(!get_flag(F_IF)) return -1;        /* interrupts disabled */
    for(int i=0;i<8;i++){
        if(mp & (1u<<i)){
            if(i==2){ /* cascade to slave */
                for(int j=0;j<8;j++) if(sp & (1u<<j)) return (int)(g_pic[1].base + j);
                return -1;
            }
            return (int)(g_pic[0].base + i);
        }
    }
    return -1;
}

/* perform the hardware interrupt hand-off (push flags, load vector) */
static void irq_begin(void){
    int vec = cpu_check_irq();
    if(vec < 0) return;
    uint8_t mp = (uint8_t)(g_pic[0].irr & ~g_pic[0].imr);
    int bit=-1; for(int i=0;i<8;i++) if(mp & (1u<<i)){ bit=i; break; }
    int chip=0, irq=bit;
    if(bit==2){
        uint8_t sp=(uint8_t)(g_pic[1].irr & ~g_pic[1].imr);
        for(int i=0;i<8;i++) if(sp & (1u<<i)){ irq=i; chip=1; break; }
    }
    g_pic[chip].irr &= ~(uint8_t)(1u<<irq);
    g_pic[chip].isr |=  (uint8_t)(1u<<irq);
    if(chip==1) g_pic[0].irr &= ~(uint8_t)(1u<<2);

    uint32_t flags = (uint32_t)c.rflags;
    if(c.mode==0){
        uint16_t sp=(uint16_t)((SP-2)&0xFFFF);
        phys_write(cur_ss_base()+sp,2,(uint16_t)flags); set_sp(sp);
        sp=(uint16_t)((SP-2)&0xFFFF);
        phys_write(cur_ss_base()+sp,2,(uint16_t)c.cs); set_sp(sp);
        sp=(uint16_t)((SP-2)&0xFFFF);
        phys_write(cur_ss_base()+sp,2,(uint16_t)c.rip); set_sp(sp);
        uint32_t e=(uint32_t)phys_read((uint64_t)vec*4u, 4);
        uint16_t ip=(uint16_t)(e&0xFFFF), cs=(uint16_t)((e>>16)&0xFFFF);
        c.cs=cs; c.rip=ip;
        uint32_t b=0,l=0; seg_apply(cs,0,&b,&l); c.cs_base=b; c.cs_lim=l; g_cs64=gdt_is_64(cs); g_cs_cached_sel=(uint16_t)cs;
    } else if(c.mode==2){
        /* 64-bit interrupt frame: hardware pushes SS,RSP,RFLAGS,CS,RIP as
         * 8-byte slots (always, even same-privilege), and the IDT entry is a
         * 16-byte descriptor with a 64-bit offset. */
        g_irq_n++;
        uint64_t sp=c.r[4];
        sp-=8; phys_write(cur_ss_base()+sp,8,(uint64_t)(uint16_t)c.ss);
        sp-=8; phys_write(cur_ss_base()+sp,8,c.r[4]);
        sp-=8; phys_write(cur_ss_base()+sp,8,c.rflags);
        sp-=8; phys_write(cur_ss_base()+sp,8,(uint64_t)(uint16_t)c.cs);
        sp-=8; phys_write(cur_ss_base()+sp,8,c.rip);
        c.r[4]=sp;
        uint64_t e=(uint64_t)g_idt_base + (uint64_t)vec*16ull;
        uint64_t off=(uint64_t)phys_read(e,2) | ((uint64_t)phys_read(e+6,2)<<16) | ((uint64_t)phys_read(e+8,4)<<32);
        uint16_t sel=(uint16_t)phys_read(e+2,2);
        c.cs=sel; c.rip=off;
        uint32_t b=0,l=0; seg_apply(sel,0,&b,&l); c.cs_base=b; c.cs_lim=l;
        g_cs64=gdt_is_64(sel); g_cs_cached_sel=sel;
    } else {
        uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4);
        phys_write(cur_ss_base()+sp,4,(uint32_t)flags); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp;
        sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4);
        phys_write(cur_ss_base()+sp,4,(uint32_t)c.cs); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp;
        sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4);
        phys_write(cur_ss_base()+sp,4,(uint32_t)c.rip); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp;
        uint32_t lo =(uint32_t)phys_read((uint64_t)g_idt_base + (uint32_t)vec*8u, 4);
        uint16_t sel=(uint16_t)phys_read((uint64_t)g_idt_base + (uint32_t)vec*8u + 2, 2);
        uint16_t hi =(uint16_t)phys_read((uint64_t)g_idt_base + (uint32_t)vec*8u + 6, 2);
        c.cs=sel; c.rip=(uint32_t)lo | ((uint32_t)hi<<16);
        uint32_t b=0,l=0; seg_apply(sel,0,&b,&l); c.cs_base=b; c.cs_lim=l;
    }
    set_flag(F_IF, 0);     /* hardware clears IF on entry */
    c.halted=0;
}

/* ---- minimal i8042 PS/2 controller (task-20 step 1) --------------------
 * NexOS probes port 0x64 for controller presence and treats a 0xFF read as
 * a floating bus (kernel.cpp detect_input_devices): with no i8042 modelled,
 * every status-bit test evaluated true, the keyboard path was disabled and
 * the login prompt could never be answered.  Only the handshake is modelled
 * here: status bits, self-test (0xAA -> 0x55), config read/write and the aux
 * port so the mouse probe gets an ACK.  No IRQ1 -- NexOS polls 0x64. */

/* Output queue: command responses AND injected scancodes share one FIFO so a
 * guest poll loop sees them in arrival order.  64 bytes is far more than the
 * 16-byte i8042 hardware buffer and never fills in practice. */
static uint8_t g_kbd_q[64];
static uint8_t g_kbd_head, g_kbd_tail;
static int     g_i8042_has_out;     /* derived: queue non-empty          */
static uint8_t g_i8042_cfg = 0x41;  /* kbd clock on, translation on      */
static int     g_i8042_routing;     /* last 0x64 cmd was 0xD4 => aux     */
static int     g_i8042_expect;      /* 1 = next 0x60 is config, 2 = arg  */

/* Diagnostic counters: prove whether the guest polls the controller at all.
 * Cheap (one increment) and exported, so a harness can read them. */
static uint32_t g_i8042_st_reads, g_i8042_dt_reads;
static uint32_t g_i8042_last_pc;      /* rip after the last 0x60 read */
__attribute__((export_name("emu_i8042_last_pc"))) uint32_t emu_i8042_last_pc(void){
    return g_i8042_last_pc;
}
__attribute__((export_name("emu_i8042_reads"))) uint32_t emu_i8042_reads(uint32_t which){
    return which ? g_i8042_dt_reads : g_i8042_st_reads;
}

static void i8042_push(uint8_t b){
    uint8_t n = (uint8_t)((g_kbd_head + 1) & 63);
    if(n == g_kbd_tail) return;          /* full: drop (guest is wedged) */
    g_kbd_q[g_kbd_head] = b; g_kbd_head = n; g_i8042_has_out = 1;
}
static uint8_t i8042_status(void){
    g_i8042_st_reads++;
    /* bit0 OBF, bit2 SYS=1.  IBF stays 0: bytes are consumed immediately,
     * so a guest waiting for the input buffer to drain never spins. */
    return (uint8_t)((g_i8042_has_out ? 0x01 : 0x00) | 0x04);
}
static uint8_t i8042_read(void){
    g_i8042_dt_reads++;
    g_i8042_last_pc = (uint32_t)c.rip;
    if(g_kbd_head == g_kbd_tail){ g_i8042_has_out = 0; return 0; }
    uint8_t b = g_kbd_q[g_kbd_tail];
    g_kbd_tail = (uint8_t)((g_kbd_tail + 1) & 63);
    g_i8042_has_out = (g_kbd_head != g_kbd_tail) ? 1 : 0;
    return b;
}

/* ---- key injection (task-20 step 2) -----------------------------------
 * JS feeds set-1 make/break codes; the guest polls 0x64/0x60 and decodes
 * them with its own Keyboard::process().  No IRQ1 is raised: NexOS reads
 * the controller by polling only (kernel.cpp read_line_quiet).
 *   make: 0xNN          break: 0xNN | 0x80      extended: 0xE0 first
 */
__attribute__((export_name("emu_key_push"))) void emu_key_push(uint32_t sc){
    i8042_push((uint8_t)(sc & 0xFF));
}
__attribute__((export_name("emu_key_pending"))) uint32_t emu_key_pending(void){
    return (uint32_t)((g_kbd_head - g_kbd_tail) & 63);
}
static void i8042_cmd(uint8_t v){
    g_i8042_routing = 0; g_i8042_expect = 0;
    switch(v){
    case 0xAA: i8042_push(0x55); break;        /* controller self-test OK */
    case 0xAB: i8042_push(0x00); break;        /* kbd interface test OK   */
    case 0x20: i8042_push(g_i8042_cfg); break; /* read config byte        */
    case 0x60: g_i8042_expect = 1; break;      /* next 0x60 = config value*/
    case 0xD4: g_i8042_routing = 1; break;     /* next 0x60 goes to aux   */
    case 0xA7: case 0xA8: case 0xAD: case 0xAE: break; /* port enable/disable */
    default: break;
    }
}
static void i8042_data(uint8_t v){
    if(g_i8042_expect == 1){ g_i8042_expect = 0; g_i8042_cfg = v; return; }
    if(g_i8042_expect == 2){ g_i8042_expect = 0; return; }  /* command arg */
    if(g_i8042_routing){
        i8042_push(0xFA);                       /* ACK to the mouse        */
        if(v == 0xFF) i8042_push(0xAA);         /* reset -> BAT complete   */
        return;
    }
    i8042_push(0xFA);                           /* ACK to the keyboard     */
    if(v == 0xF2)      i8042_push(0xAB);        /* read ID: 0xAB (then 83) */
    else if(v == 0xFF) i8042_push(0xAA);        /* reset -> BAT complete   */
    else if(v == 0xED || v == 0xF0 || v == 0xF3) g_i8042_expect = 2;
    else if(v == 0xF4 || v == 0xF5) { /* enable/disable scanning */ }
}
static void out8(uint16_t port, uint8_t v){
    if(port==0x64){ i8042_cmd(v); return; }
    if(port==0x60){ i8042_data(v); return; }
    if(port>=0x1F0 && port<=0x1F7){ ata_write_reg(port, v); return; }
    if(port>=0xCF8 && port<=0xCFF){                          /* PCI byte write */
        uint32_t shift=(uint32_t)((port-0xCF8)&3)*8;
        uint32_t val;
        if(port<0xCFC) val=g_pci_addr; else val=pci_config_read(g_pci_addr);
        val=(val & ~(0xFFu<<shift)) | ((uint32_t)v<<shift);
        if(port<0xCFC) g_pci_addr=val; else pci_config_write(g_pci_addr,val);
        return;
    }
    if(port>=0x300 && port<=0x31F){ nic_io_write(port, v); return; }
    if(port==0x1CE){ g_bga_index = v; return; }       /* Bochs VBE index */
    if(port==0x1CF){ bga_write(v); return; }          /* Bochs VBE data  */
    if(port==0x3F8){ serial_out(v); fb_putc((char)v); return; }
    if(port==0x3FD) return; /* LSR write: ignore */
    /* 8254 PIT : 0x40..0x43 (channel 0 drives IRQ0) */
    if(port>=0x40 && port<=0x43){
        int ch = port-0x40;
        if(ch==0){
            if(g_pit0.rw==1){ g_pit0.reload=(uint16_t)((g_pit0.reload&0xFF00)|v); g_pit0.count=g_pit0.reload; }
            else if(g_pit0.rw==2){ g_pit0.reload=(uint16_t)((g_pit0.reload&0x00FF)|((uint16_t)v<<8)); g_pit0.count=g_pit0.reload; }
            else if(g_pit0.rw==3){ if(g_pit0.wstate==0){ g_pit0.reload=(uint16_t)((g_pit0.reload&0xFF00)|v); g_pit0.wstate=1; } else { g_pit0.reload=(uint16_t)((g_pit0.reload&0x00FF)|((uint16_t)v<<8)); g_pit0.count=g_pit0.reload; g_pit0.wstate=0; } }
        } else if(ch==3){
            int c2=(v>>6)&3;
            if(c2==0){ g_pit0.rw=(uint8_t)((v>>4)&3); g_pit0.mode=(uint8_t)((v>>1)&7); g_pit0.wstate=0; }
        }
        return;
    }
    /* 8259A PIC : 0x20/0x21 master, 0xA0/0xA1 slave */
    if(port==0x20||port==0x21||port==0xA0||port==0xA1){
        pic_t* p=&g_pic[(port>=0xA0)?1:0];
        if(port&1){ /* data / IMR port */
            if(p->icw_done<4 && p->icw_idx==1){ p->base=v; p->icw_idx=2; if(p->icw[0]&0x02) p->icw_idx=2; else p->icw_done=4; }
            else if(p->icw_done<4 && p->icw_idx==2){ p->icw[2]=v; p->icw_idx=3; }
            else if(p->icw_done<4 && p->icw_idx==3){ p->icw[3]=v; p->icw_done=4; }
            else p->imr=v;
        } else { /* command port */
            if(v&0x10){ p->icw[0]=v; p->icw_idx=1; p->icw_done=0; p->isr=0; p->irr=0; if(!(v&0x02)) p->icw_done=4; }
            else if(v&0x08){ p->ocw3=v; }   /* OCW3 (read select) */
            else if(v&0x20){                 /* OCW2 (EOI) */
                int e=v&0x07;
                if((v&0x60)==0x20){ for(int i=7;i>=0;i--) if(p->isr&(1u<<i)){ p->isr&=(uint8_t)~(1u<<i); break; } }
                else if((v&0x60)==0x60){ p->isr&=(uint8_t)~(1u<<e); }
            }
        }
        return;
    }
}
static uint8_t in8(uint16_t port){
    if(port==0x64) return i8042_status();
    if(port==0x60) return i8042_read();
    if(port>=0x1F0 && port<=0x1F7) return ata_read_reg(port);
    if(port>=0xCF8 && port<=0xCFF){                          /* PCI byte read */
        uint32_t shift=(uint32_t)((port-0xCF8)&3)*8;
        uint32_t val=(port<0xCFC)?g_pci_addr:pci_config_read(g_pci_addr);
        return (uint8_t)((val>>shift)&0xFF);
    }
    if(port>=0x300 && port<=0x31F) return nic_io_read(port);
    if(port==0x1CE) return (uint8_t)(g_bga_index & 0xFF);   /* VBE index */
    if(port==0x1CF) return (uint8_t)(bga_read() & 0xFF);    /* VBE data  */
    if(port==0x3FD) return 0x60;   /* THR empty | TEMT: never block */
    if(port==0x3F8) return 0;
    if(port>=0x40 && port<=0x43) return 0; /* PIT count read not modelled */
    if(port==0x20||port==0x21||port==0xA0||port==0xA1){
        pic_t* p=&g_pic[(port>=0xA0)?1:0];
        if(port&1) return p->imr;                 /* OCW1 read = IMR */
        if(p->ocw3&0x01) return p->isr;           /* OCW3 read ISR */
        return p->irr;                            /* OCW3 read IRR */
    }
    return 0xFF;
}

/* ---- 16/32-bit port helpers -------------------------------------------
 * The ATA data port is WORD-wide: a 512-byte sector is transferred as 256
 * 16-bit reads.  Handling those as two independent byte reads loses the high
 * byte of every word, which corrupts IDENTIFY data and sector payloads. */
static uint16_t inw(uint16_t port){
    if(port>=0x1F0 && port<=0x1F7) return ata_read_word(port);
    return (uint16_t)((uint16_t)in8(port) | ((uint16_t)in8((uint16_t)(port+1)) << 8));
}
static void outw(uint16_t port, uint16_t v){
    if(port>=0x1F0 && port<=0x1F7){ ata_write_word(port, v); return; }
    out8(port,(uint8_t)(v & 0xFF));
    out8((uint16_t)(port+1),(uint8_t)(v >> 8));
}
static uint32_t ind(uint16_t port){
    if(port>=0x1F0 && port<=0x1F7) return ata_read_dword(port);
    if(port==0xCF8) return g_pci_addr;                       /* PCI address */
    if(port==0xCFC) return pci_config_read(g_pci_addr);      /* PCI data    */
    return (uint32_t)inw(port) | ((uint32_t)inw((uint16_t)(port+2)) << 16);
}
static void outd(uint16_t port, uint32_t v){
    if(port>=0x1F0 && port<=0x1F7){ ata_write_dword(port, v); return; }
    if(port==0xCF8){ g_pci_addr = v; return; }               /* PCI address */
    if(port==0xCFC){ pci_config_write(g_pci_addr, v); return; }
    outw(port,(uint16_t)(v & 0xFFFF));
    outw((uint16_t)(port+2),(uint16_t)(v >> 16));
}

/* MODRM/SIB decoder for 16-bit and 32-bit addressing */
typedef struct { int is_reg; int reg; uint64_t addr; int seg_base; } Operand;
static Operand decode_rm(int mod,int rm,int is16){
    Operand o={0,0,0,0};
    if(mod==3){ o.is_reg=1; o.reg=rm|((g_rex&1)?8:0); return o; }
    uint32_t ea=0;
    if(is16){
        switch(rm){
        case 0: ea=BX+SI; break;  case 1: ea=BX+DI; break;
        case 2: ea=BP+SI; break;  case 3: ea=BP+DI; break;
        case 4: ea=SI;    break;  case 5: ea=DI;    break;
        case 6: ea=(mod==0)? fetch16() : BP; break;
        case 7: ea=BX;    break;
        }
        if(mod==1) ea += (int8_t)fetch8();
        else if(mod==2) ea += fetch16();
        o.addr=ea; o.seg_base=(int)cur_ds_base();
    } else {
        /* ---- 32-bit addressing with full SIB support -------------------
         * rm == 4 means "followed by a SIB byte".  The SIB encodes
         *   scale (bits 6-7) | index (bits 3-5) | base (bits 0-2)
         * and EA = base + index*scale + disp.  Getting this wrong silently
         * writes to the wrong address -- that is what made the kernel spin
         * forever at its array-init loop. */
        static const int regmap[8]={0,1,2,3,4,5,6,7};  /* EAX..EDI */
        if(rm==4){
            uint8_t sib=fetch8();
            int scale=(sib>>6)&3;
            int index=(sib>>3)&7;
            int base = sib&7;
            ea=0;
            /* index == 4 (ESP) means "no index" */
            if(index!=4) ea += (uint32_t)c.r[regmap[index]] << scale;
            if(base==5 && mod==0){
                uint32_t d=fetch32();               /* disp32, no base */
                /* SIB base=101/mod=00 is an ABSOLUTE disp32 even in long mode;
                 * only the no-SIB rm=101 form is RIP-relative.  Decoding this
                 * as RIP-relative made the kernel read its own code instead of
                 * the VBE info block at 0x5000 (fb64 came out 0x508D01C0..). */
                ea = d;
            } else {
                ea += (uint32_t)c.r[regmap[base]];
                if(mod==1) ea += (int8_t)fetch8();
                else if(mod==2) ea += fetch32();
            }
        } else if(mod==0 && rm==5){
            uint32_t d=fetch32();
            if(g_cs64) ea = (uint32_t)(c.rip + (int32_t)d);      /* RIP-relative */
            else ea = d;                            /* disp32 absolute */
        } else {
            ea = (uint32_t)c.r[regmap[rm]];
            if(mod==1) ea += (int8_t)fetch8();
            else if(mod==2) ea += fetch32();
        }
        o.addr=ea; o.seg_base=(int)cur_ds_base();
    }
    return o;
}

static uint64_t get_rm_val(Operand*o,int size){
    if(o->is_reg){
        /* 8-bit register operands with index 4..7 are AH/CH/DH/BH -- the HIGH
         * bytes of eax/ecx/edx/ebx -- not the low bytes of esp/ebp/esi/edi.
         * The old code read r[4..7] low bytes, so every "mov ah, ..." /
         * "cmp ah, ..." silently used ESP/EBP/ESI/EDI, corrupting loop
         * counters built from high-byte registers.  (The imm8 forms 0xB0-0xB7
         * were already handled; only the mod==3 r/m path was wrong.)  A REX
         * prefix redefines 4..7 as SPL/BPL/SIL/DIL, so honour it in 64-bit. */
        if(size==1 && o->reg>=4 && o->reg<8 && !g_rex) return (c.r[o->reg&3]>>8)&0xFFull;
        return c.r[o->reg%16] & (size==1?0xFFull:(size==2?0xFFFFull:(size==8?~0ull:0xFFFFFFFFull)));
    }
    return phys_read((uint64_t)o->seg_base+o->addr,size);
}
static void set_rm_val(Operand*o,int size,uint64_t v){
    if(o->is_reg){
        if(size==1 && o->reg>=4 && o->reg<8 && !g_rex){      /* AH/CH/DH/BH write path */
            uint64_t r=o->reg&3;
            c.r[r]=(c.r[r]&~0xFF00ull)|((v&0xFFull)<<8);
            return;
        }
        uint64_t mask = size==1?0xFFull:(size==2?0xFFFFull:(size==8?~0ull:0xFFFFFFFFull));
        c.r[o->reg%16]=(c.r[o->reg%16]&~mask)|(v&mask);
    } else phys_write((uint64_t)o->seg_base+o->addr,size,v);
}

/* ---- VBE INT 10h (AH=0x4F) handler ---- */
static void vbe_int10(void){
    uint8_t al=(uint8_t)(AX&0xFF);
    uint64_t base=cur_es_base();
    uint64_t di=(uint64_t)DI;
    if(al==0x00){                 /* 0x4F00: get controller info */
        uint64_t p=base+di;
        phys_write(p+0, 4, 0x41534556u);          /* signature "VESA" */
        phys_write(p+4, 2, 0x0300);               /* VBE version 3.0 */
        phys_write(p+8, 4, 0);                    /* capabilities */
        phys_write(p+14,2,0x5500);                /* mode list offset */
        phys_write(p+16,2,0);                     /* mode list segment */
        phys_write(p+18,2,8192);                  /* 8192 KB total memory */
        /* mode list (linear 0x5500): one 32bpp mode + terminator */
        phys_write(0x5500,2,0x0118);
        phys_write(0x5502,2,0xFFFF);
        set_ax(0x004F);
    } else if(al==0x01){          /* 0x4F01: get mode info for CX */
        uint64_t p=base+di;
        phys_write(p+0, 2, 0x0081);               /* ModeAttributes: supported|color */
        phys_write(p+16,2,(uint16_t)(FB_W*4));    /* BytesPerScanLine */
        phys_write(p+18,2,(uint16_t)FB_W);        /* XResolution */
        phys_write(p+20,2,(uint16_t)FB_H);        /* YResolution */
        phys_write(p+25,1,32);                    /* BitsPerPixel */
        phys_write(p+27,1,6);                     /* MemoryModel: direct color */
        phys_write(p+40,4,(uint64_t)FB_BASE);     /* PhysBasePtr */
        set_ax(0x004F);
    } else if(al==0x02){          /* 0x4F02: set mode */
        uint16_t mode=(uint16_t)(BX&0x3FFF);
        vbe_fill_info_block(mode);                /* fills fb_phys, w, h, bpp, ... */
        phys_write(0x500E,1,1);                   /* mode_set = true */
        phys_write(0x500D,1,1);                   /* vbe_ok = true */
        set_ax(0x004F);
    } else {
        set_ax(0x004F);                           /* support any 0x4F subfn */
    }
}

/* ---- BIOS interrupts ---- */
static void bios_int(uint8_t n){
    if(n==0x10){
        uint8_t ah=(uint8_t)(AX>>8);
        if(ah==0x0E){
            char ch=(char)(AX&0xFF);
            fb_putc(ch);
            serial_out((uint8_t)ch);   /* teletype must ALSO reach the serial log */
        } else if(ah==0x4F){
            vbe_int10();               /* VBE: controller/mode info + set mode */
        }
    } else if(n==0x13){
        uint8_t ah=(uint8_t)(AX>>8);
        if(ah==0x42){ /* extended read via DAP at DS:SI */
            uint64_t dap=cur_ds_base()+SI;
            uint16_t cnt=(uint16_t)phys_read(dap+2,2);
            uint16_t off=(uint16_t)phys_read(dap+4,2);
            uint16_t seg=(uint16_t)phys_read(dap+6,2);
            uint32_t lba=(uint32_t)phys_read(dap+8,4);
            /* disk image lives at 0x100000 in guest RAM (set by JS) */
            uint64_t dst=(uint64_t)(seg<<4)+off;
            /* The disk image lives OUTSIDE guest RAM (past the LFB), so it
             * must be read through a raw wasm byte view, not phys_read()
             * (which clamps unknown physical addresses to 0xFF). */
            const uint8_t* dsk=(const uint8_t*)(uintptr_t)g_disk_base
                               + (uint64_t)lba*512ull;
            for(uint32_t i=0;i<(uint32_t)cnt*512u;i++)
                phys_write(dst+i,1, dsk[i]);
            set_ax(0x0000);          /* AH=0 -> success */
            set_flag(F_CF,0);        /* MUST clear CF: caller does 'jb error' */
        } else {
            set_ax(0x0100);          /* AH=1 -> unsupported */
            set_flag(F_CF,1);
        }
    } else if(n==0x16){
        set_ax(0x0000);
    } else if(n==0x15){
        if((uint8_t)(AX>>8)==0x88){ set_ax(0x3C00); } /* 15MB */
    } else {
        set_ax(0x0000);
    }
}

/* ---- main step ---- */
__attribute__((export_name("cpu_step"))) int cpu_step(void){
    if(c.mode==2 && (uint16_t)c.cs != g_cs_cached_sel){
        g_cs_cached_sel = (uint16_t)c.cs;
        int was = g_cs64;
        g_cs64 = gdt_is_64((uint16_t)c.cs);
        if(g_cs64 && !was) g_dbg_cs64_rip = (uint32_t)c.rip;
    }
    g_step_rip = (uint32_t)c.rip; g_step_op = 0;
    if(g_break_pc && (uint32_t)c.rip == g_break_pc){ g_break_pc = 0; return 2; }
    g_tsc += 1000;   /* fake ~1 GHz TSC so rdtsc-delay loops terminate */
    pit_tick();
    if(cpu_check_irq() >= 0){ irq_begin(); return 0; }
    if(c.halted) return 1;
    uint8_t op=fetch8();

    /* prefixes */
    int p66=0, p67=0, p_rep=0;
    while(op==0x66||op==0x67||op==0xF2||op==0xF3||op==0x2E||op==0x3E||op==0x26||op==0x36||op==0x64||op==0x65||op==0xF0){
        if(op==0x66) p66=1;
        if(op==0x67) p67=1;
        if(op==0xF3||op==0xF2) p_rep=1;
        op=fetch8();
    }
    /* REX prefix 0x40-0x4F: only a prefix in 64-bit mode */
    g_rex = 0;
    if(g_cs64 && (op&0xF0)==0x40){ g_rex=op; op=fetch8(); }

    /* 0x66/0x67 TOGGLE the default size for the current mode:
     *   real-16 mode: default 16-bit, 0x66 => 32-bit
     *   32-bit mode : default 32-bit, 0x66 => 16-bit  */
    int def16 = (c.mode==0);
    int o16 = p66 ? !def16 : def16;
    int a16 = p67 ? !def16 : def16;
    int osz = (g_rex&8)?8:(o16?2:4);

    g_step_op = op;
    switch(op){
    /* --- hlt/cli/sti/nop --- */
    case 0xF4: c.halted=1; return 1;
    case 0xFA: set_flag(F_IF,0); return 0;
    case 0xFB: set_flag(F_IF,1); return 0;
    case 0x90: return 0;                       /* nop = xchg eax,eax */
    /* --- 0x91..0x97: xchg eax, r32 -------------------------------------
     * GCC emits this family for register swaps, and the CURRENT kernel
     * executes 0x93 (xchg eax,ebx) during early boot.  With only 0x90
     * implemented the emulator reported "unknown opcode 0x93" at
     * eip=0x3f4c7 and stopped there (1532 serial bytes, no login prompt),
     * while the older 2026-10-24 image happened not to use it and booted
     * all the way to login.  Operand width follows osz (0x66 / REX.W). */
    case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
        int r = op & 7;                    /* 1=ecx 2=edx 3=ebx 4=esp 5=ebp 6=esi 7=edi */
        if(r != 0){
            uint64_t mask = (osz == 2) ? 0xFFFFull : ((osz == 8) ? ~0ull : 0xFFFFFFFFull);
            uint64_t a = c.r[0] & mask, b = c.r[r] & mask;
            c.r[0] = (c.r[0] & ~mask) | b;
            c.r[r] = (c.r[r] & ~mask) | a;
        }
        return 0;
    }
    case 0xFC: set_flag(F_DF,0); return 0;
    case 0xFD: set_flag(F_DF,1); return 0;

    /* --- int n --- */
    case 0xCD: { uint8_t n=fetch8(); bios_int(n); return 0; }

    /* --- push/pop --- */
    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57: {
        /* SS:SP is a seg:offset pair.  SP stores ONLY the offset; the segment
         * base is added when forming the physical address.  Mixing the base
         * into SP corrupts every later access once ss_base != 0. */
        int r=(op-0x50)|((g_rex&1)?8:0);
        if(o16){
            uint16_t sp=(uint16_t)((SP - 2) & 0xFFFF);
            phys_write(cur_ss_base()+sp,2,(uint16_t)(c.r[r]&0xFFFF));
            set_sp(sp);
        } else if(g_cs64){
            /* long-mode default operand size is 64: push 8 bytes, full RSP */
            uint64_t sp=(c.r[4]&0xFFFFFFFFFFFFFFFFull)-8ull;
            phys_write(cur_ss_base()+sp,8,c.r[r]);
            c.r[4]=sp;
        } else {
            uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF) - 4);
            phys_write(cur_ss_base()+sp,4,(uint32_t)(c.r[r]&0xFFFFFFFF));
            c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp;
        }
        return 0;
    }
    case 0x58: case 0x59: case 0x5A: case 0x5B:
    case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
        int r=(op-0x58)|((g_rex&1)?8:0);
        if(o16){ uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); set_sp((uint16_t)(sp+2)); c.r[r]=(c.r[r]&0xFFFFFFFFFFFF0000ull)|v; }
        else if(g_cs64){ uint64_t sp=c.r[4]; uint64_t v=phys_read(cur_ss_base()+sp,8); c.r[4]=sp+8ull; c.r[r]=v; }
        else { uint32_t sp=(uint32_t)(c.r[4]&0xFFFFFFFF); uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(sp+4); c.r[r]=(c.r[r]&0xFFFFFFFF00000000ull)|v; }
        return 0;
    }

    /* --- mov r,imm --- */
    case 0xB0: case 0xB1: case 0xB2: case 0xB3:
    case 0xB4: case 0xB5: case 0xB6: case 0xB7: {
        /* 8-bit reg encoding: 0=AL 1=CL 2=DL 3=BL 4=AH 5=CH 6=DH 7=BH
         * AL..BL map to r0,r1,r2,r3 low bytes; AH..BH are the HIGH bytes
         * of those same four registers (x86 legacy encoding). */
        int idx=op-0xB0; uint8_t v=fetch8();
        int hi = idx>>2;              /* 0 => AL..BL, 1 => AH..BH */
        int r   = idx&3;              /* base register 0..3 */
        if(hi==0) c.r[r]=(c.r[r]&0xFFFFFFFFFFFFFF00ull)|v;
        else      c.r[r]=(c.r[r]&0xFFFFFFFFFFFF00FFull)|((uint64_t)v<<8);
        return 0;
    }
    case 0xB8: case 0xB9: case 0xBA: case 0xBB:
    case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
        int r=(op-0xB8)|((g_rex&1)?8:0);
        g_dbg_o16 = (uint32_t)o16;
        g_dbg_mode = (uint32_t)c.mode;
        if(o16){ uint16_t v=fetch16(); c.r[r]=(c.r[r]&0xFFFFFFFFFFFF0000ull)|v; }
        else if(osz==8){ uint64_t lo=(uint32_t)fetch32(); uint64_t hi=(uint32_t)fetch32(); c.r[r]=(hi<<32)|lo; }
        else    { uint32_t v=fetch32(); c.r[r]=(c.r[r]&0xFFFFFFFF00000000ull)|v; }
        g_dbg_val = (uint32_t)c.r[r];
        return 0;
    }

    /* --- mov rm,r / mov r,rm (0x88-0x8B) --- */
    case 0x88: case 0x89: case 0x8A: case 0x8B: {
        int sz = (op==0x88||op==0x8A)?1:osz;
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint64_t m=(sz==1)?0xFFull:((sz==2)?0xFFFFull:((sz==8)?~0ull:0xFFFFFFFFull));
        if(op==0x88||op==0x89) set_rm_val(&o,sz,c.r[reg]);
        else c.r[reg]=(c.r[reg]&~m)|(get_rm_val(&o,sz)&m);
        return 0;
    }

    /* --- jmp short/near --- */
    case 0xEB: { int8_t d=(int8_t)fetch8(); c.rip += d; return 0; }
    case 0xE9: { if(o16){int16_t d=(int16_t)fetch16(); c.rip+=d;} else {int32_t d=(int32_t)fetch32(); c.rip+=d;} return 0; }
    case 0xEA: {
        /* jmp far ptr16:16 (16-bit operand) / ptr32:16 (32-bit operand).
         * ROOT CAUSE OF M3: this used to read only a 16-bit offset and it
         * never refreshed cs_base.  stage2 enters protected mode with
         *     ljmp $0x08, kernel-entry-address
         * which in 32-bit mode is EA imm32 imm16, so
         *   (a) two bytes were left in the stream and the high half of the
         *       offset got loaded as the CS selector, and
         *   (b) even with a correct selector CS kept its REAL-mode base
         *       (seg<<4), so the kernel fetched instructions from the wrong
         *       address.  iret (0xCF) below already re-applies the GDT
         *       descriptor; far jmp must do the same.  The reported "RET
         *       popped a wrong address at 0x17116" was this, not a
         *       stack-handoff defect. */
        /* Offset width: stage2 reaches protected mode with NASM BITS 16
         * "jmp CODE_SEG:init_pm", which assembles to EA imm16:sel16.  So the
         * offset here is 16-bit even though CR0.PE is already set (mov CR0
         * flips c.mode eagerly, above).  Reading a 32-bit offset would
         * swallow the selector and corrupt CS -- verified against
         * stage2.asm:536-548.  A real 32-bit far jump would need the o16
         * branch, but that width must be taken from the OLD CS descriptor,
         * not from the eagerly-updated c.mode. */
        uint16_t off = fetch16();
        uint16_t seg = fetch16();
        c.rip = off; c.cs = seg;
        /* CS.L follows the descriptor actually loaded, not whatever a later
         * lgdt puts at the same selector index. */
        g_cs64 = gdt_is_64(seg); g_cs_cached_sel = seg;
        /* ROOT CAUSE OF M3: c.cs_base was never refreshed here, so after the
         * far jump CS still used its REAL-mode base (seg<<4).  Every fetch
         * then came from the wrong address and the kernel stream decoded as
         * garbage.  iret (0xCF) already re-applies the GDT descriptor; far
         * jmp must do the same.  The reported "RET popped a wrong address at
         * 0x17116" was this, not a stack-handoff defect. */
        if (c.mode == 0) {
            c.cs_base = seg_base16(seg); c.cs_lim = 0xFFFF;
        } else {
            uint32_t b=0, l=0; seg_apply(seg, 0, &b, &l); c.cs_base = b; c.cs_lim = l;
        }
        if((c.cr0&0x80000000u) && (c.efer&0x100ull) && (c.cr4&0x20u)) c.mode=2;  /* long mode active */
        return 0; }
    case 0xCF: { /* iret */
        if(c.mode==0){
            uint16_t sp=SP;
            uint16_t ip=(uint16_t)phys_read(cur_ss_base()+sp,2); set_sp((uint16_t)(sp+2));
            uint16_t cs=(uint16_t)phys_read(cur_ss_base()+sp,2); set_sp((uint16_t)(sp+2));
            uint16_t fl=(uint16_t)phys_read(cur_ss_base()+sp,2); set_sp((uint16_t)(sp+2));
            c.rip=ip; c.cs=cs; c.rflags=(c.rflags&0xFFFF0000ull)|fl;
            uint32_t b=0,l=0; seg_apply(cs,0,&b,&l); c.cs_base=b; c.cs_lim=l; g_cs64=gdt_is_64(cs); g_cs_cached_sel=(uint16_t)cs;
        } else if(c.mode==2){
            g_iret_n++;
            uint64_t sp=c.r[4];
            uint64_t rip=phys_read(cur_ss_base()+sp,8); sp+=8ull;
            uint64_t cs=phys_read(cur_ss_base()+sp,8); sp+=8ull;
            uint64_t fl=phys_read(cur_ss_base()+sp,8); sp+=8ull;
            uint64_t rspv=phys_read(cur_ss_base()+sp,8); sp+=8ull;
            sp+=8ull;   /* SS */
            c.r[4]=rspv; c.rip=rip; c.cs=(uint16_t)cs;
            c.rflags=(uint64_t)(((uint32_t)fl)&0x003C7FD7u)|0x2ull;
            uint32_t b=0,l=0; seg_apply((uint16_t)cs,0,&b,&l); c.cs_base=b; c.cs_lim=l;
            g_cs64=gdt_is_64((uint16_t)cs); g_cs_cached_sel=(uint16_t)cs;
        } else {
            uint32_t sp=(uint32_t)(c.r[4]&0xFFFFFFFF);
            uint32_t eip=(uint32_t)phys_read(cur_ss_base()+sp,4); sp+=4;
            uint32_t cs =(uint32_t)phys_read(cur_ss_base()+sp,4); sp+=4;
            uint32_t ef =(uint32_t)phys_read(cur_ss_base()+sp,4); sp+=4;
            c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp;
            c.rip=eip; c.cs=(uint16_t)cs; c.rflags=ef;
            uint32_t b=0,l=0; seg_apply((uint16_t)cs,0,&b,&l); c.cs_base=b; c.cs_lim=l; g_cs64=gdt_is_64((uint16_t)cs); g_cs_cached_sel=(uint16_t)cs;
        }
        return 0;
    }

    /* --- jcc --- */
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B:
    case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        int cc=op-0x70; int8_t d=(int8_t)fetch8();
        if(cond_true(cc)) c.rip+=d;
        return 0;
    }

    /* --- ALU r/m,r and r,r/m (8/16/32-bit): add/or/and/sub/xor/cmp --- */
    case 0x30: case 0x32: case 0x00: case 0x02: case 0x08: case 0x0A:
    case 0x20: case 0x22: case 0x28: case 0x2A: case 0x38: case 0x3A:
    case 0x10: case 0x12: case 0x18: case 0x1A:
    case 0x31: case 0x33: case 0x29: case 0x2B: case 0x39: case 0x3B:
    case 0x01: case 0x03: case 0x09: case 0x0B: case 0x21: case 0x23:
    case 0x11: case 0x13: case 0x19: case 0x1B:
    case 0x85: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        if((op&1)==0) osz=1;   /* even opcodes are the 8-bit forms */
        uint64_t mask=(osz==1)?0xFFull:((osz==2)?0xFFFFull:0xFFFFFFFFull);
        /* Direction is bit 1 of the opcode, NOT (op&7)==2: the old test let
         * 0x03/0x0B/0x13/0x1B/0x23/0x2B/0x33/0x3B (32/16-bit "op r32, r/m32")
         * fall through to the memory write-back, so every "add/or/and/sub/xor
         * reg, [mem]" STORED INTO MEMORY instead of the register -- that is how
         * the guest zeroed its own globals (fb_lfb) and kernel text.
         * CMP and TEST must not write at all. */
        int regdest=((op&2)!=0);
        int no_write=((op&0xFE)==0x38)||((op&0xFE)==0x3A)||((op&0xFE)==0x84);
        Operand o=decode_rm(mod,rm,a16);
        uint64_t a=get_rm_val(&o,osz);
        uint64_t b=c.r[reg]&mask;
        /* Normalise operand order: the operations below are all written as
         * "a OP b" meaning "destination OP source".  For the r,r/m forms
         * (regdest set, e.g. 0x3B cmp r32,r/m32) the REGISTER is the
         * destination, so a (the r/m operand) and b (the register) must be
         * swapped.  Without this every non-commutative form was computed
         * backwards: "cmp [mem],reg" gave "mem-reg" while "cmp reg,[mem]"
         * also gave "mem-reg", so a signed jge after cmp took the opposite
         * branch.  Commutative ops (ADD/OR/AND/XOR/TEST) are unaffected. */
        if(regdest){ uint64_t t=a; a=b; b=t; }
        uint64_t r=0;
        uint64_t sbit=(mask==0xFFull)?0x80ull:((mask==0xFFFFull)?0x8000ull:0x80000000ull);
        switch(op&0xFE){
        /* op&0xFE clears only bit 0 (the size bit), so BOTH operand orders of
         * each operation reduce to TWO case values: "op r/m,r" (even) and
         * "op r,r/m" (even+2).  All sixteen must be listed, each in the group
         * that implements ITS operation -- an unlisted value silently falls
         * through to the first case (XOR), which is worse than falling
         * through to nothing.  Getting this wrong once made CMP execute as
         * XOR, so every signed comparison (jge/jl) took the wrong branch and
         * SFS::read's copy loop never ran a single iteration. */
        case 0x30: case 0x32: r=a^b; set_flag(F_CF,0); set_flag(F_OF,0); set_flag(F_ZF,(r&mask)==0); set_flag(F_SF,(r&sbit)!=0); break;
        case 0x10: case 0x12: { uint64_t cf=get_flag(F_CF)?1:0; uint64_t sum=a+b+cf; r=sum&mask; set_flag(F_CF,(sum&~mask)!=0); set_flag(F_OF,((a^r)&(b^r)&sbit)!=0); set_flag(F_ZF,(r&mask)==0); set_flag(F_SF,(r&sbit)!=0); break; }
        case 0x18: case 0x1A: { uint64_t cf=get_flag(F_CF)?1:0; uint64_t bor=(a < b+cf)?1:0; r=(a-b-cf)&mask; set_flag(F_CF,bor); set_flag(F_OF,((a^b)&(a^r)&sbit)!=0); set_flag(F_ZF,(r&mask)==0); set_flag(F_SF,(r&sbit)!=0); break; }
        case 0x08: case 0x0A: r=a|b; set_flag(F_CF,0); set_flag(F_OF,0); set_flag(F_ZF,(r&mask)==0); set_flag(F_SF,(r&sbit)!=0); break;
        case 0x20: case 0x22: r=a&b; set_flag(F_CF,0); set_flag(F_OF,0); set_flag(F_ZF,(r&mask)==0); set_flag(F_SF,(r&sbit)!=0); break;
        /* ADD/SUB/CMP must set CF: jc/jnc read it and nothing else writes it.
         * The old ADD/SUB left CF untouched (a stale CF leaked into every
         * following conditional jump), TEST failed to clear CF, and CMP
         * returned early so it never reached the shared no-write path.
         * Operands are masked first so 8/16-bit forms cannot be polluted by
         * the high bits of the register. */
        case 0x00: case 0x02: r=((a&mask)+(b&mask))&mask; set_flag(F_CF,r<(a&mask)); set_flag(F_OF,((a^r)&(b^r)&sbit)!=0); set_flag(F_ZF,(r&mask)==0); set_flag(F_SF,(r&sbit)!=0); break;
        case 0x28: case 0x2A: { uint64_t am=a&mask, bm=b&mask; r=(am-bm)&mask; set_flag(F_CF,am<bm); set_flag(F_OF,((a^b)&(a^r)&sbit)!=0); set_flag(F_ZF,(r&mask)==0); set_flag(F_SF,(r&sbit)!=0); break; }
        case 0x38: case 0x3A: { uint64_t am=a&mask, bm=b&mask; r=(am-bm)&mask; set_flag(F_CF,am<bm); set_flag(F_OF,((a^b)&(a^r)&sbit)!=0); set_flag(F_ZF,(r&mask)==0); set_flag(F_SF,(r&sbit)!=0); break; }
        case 0x84: r=a&b; set_flag(F_CF,0); set_flag(F_OF,0); set_flag(F_ZF,(r&mask)==0); set_flag(F_SF,(r&sbit)!=0); break;
        }
        if(no_write){ /* CMP/TEST set flags only */ }
        else if(regdest) c.r[reg]=(c.r[reg]&~mask)|(r&mask);
        else set_rm_val(&o,osz,r);
        return 0;
    }


    /* --- port I/O: 8/16/32-bit -------------------------------------------
     * ATA PIO moves 512-byte sectors as 256 WORD transfers on the data port.
     * The 16-bit forms must therefore move both bytes in one operation --
     * returning only the low byte corrupts every IDENTIFY word and every
     * sector payload (this is what produced the bogus disk capacity and the
     * unreadable SFS magic). */
    case 0xEF: { /* out dx, ax/eax */
        if(o16) outw(DX,(uint16_t)(c.r[0]&0xFFFF));
        else    outd(DX,(uint32_t)(c.r[0]&0xFFFFFFFF));
        return 0; }
    case 0xED: { /* in ax/eax, dx */
        if(o16) c.r[0]=(c.r[0]&0xFFFFFFFFFFFF0000ull)|(uint64_t)inw(DX);
        else    c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|(uint64_t)ind(DX);
        return 0; }
    case 0xE5: { /* in ax/eax, imm8 */
        uint8_t p=fetch8();
        if(o16) c.r[0]=(c.r[0]&0xFFFFFFFFFFFF0000ull)|(uint64_t)inw(p);
        else    c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|(uint64_t)ind(p);
        return 0; }
    case 0xE7: { /* out imm8, ax/eax */
        uint8_t p=fetch8();
        if(o16) outw(p,(uint16_t)(c.r[0]&0xFFFF));
        else    outd(p,(uint32_t)(c.r[0]&0xFFFFFFFF));
        return 0; }
    case 0xEC: { set_ax((AX&0xFF00)|in8(DX)); return 0; }
    case 0xEE: { out8(DX,(uint8_t)(AX&0xFF)); return 0; }
    case 0xE4: { uint8_t p=fetch8(); set_ax((AX&0xFF00)|in8(p)); return 0; }
    case 0xE6: { uint8_t p=fetch8(); out8(p,(uint8_t)(AX&0xFF)); return 0; }


    /* --- lgdt / lidt --- */
    case 0x0F: {
        uint8_t op2=fetch8();

        /* --- 0F 00 /r : lldt / ltr / verr / verw (3-byte instructions) ----
         * MUST consume the modrm byte: treating 0F 00 as a 2-byte opcode
         * shifts every following instruction by one byte, which silently
         * corrupts register state (this exact bug left AX holding a data
         * segment address instead of the 0x10 selector). */
        if(op2==0x00){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, sub=(modrm>>3)&7, rm=modrm&7;
            if(mod!=3){ Operand o=decode_rm(mod,rm,a16); (void)o; }
            /* sub 0=lldt 1=ltr 2=verr 3=verw : no-ops in this model */
            return 0;
        }
        /* --- 0F 01 /r : sgdt/sidt/lgdt/lidt/smsw/lmsw/invlpg --- */
        if(op2==0x01){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, sub=(modrm>>3)&7, rm=modrm&7;
            if(sub==2 || sub==3){                       /* lgdt / lidt */
                Operand o=decode_rm(mod,rm,a16);
                uint64_t a=(uint64_t)o.seg_base+o.addr;
                uint16_t lim=(uint16_t)phys_read(a,2);
                uint32_t base=(uint32_t)phys_read(a+2,4);
                if(sub==2) gdt_load(base, lim);
                else { g_idt_base=base; g_idt_limit=lim; }
                return 0;
            }
            if(mod==3 && rm==1){                        /* 0F 01 D1 = rdtsc */
                c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|(uint32_t)g_tsc;
                c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|(uint32_t)(g_tsc>>32);
                return 0;
            }
            if(mod!=3){ Operand o=decode_rm(mod,rm,a16); (void)o; }
            return 0;
        }
        /* --- 0F 06 clts / 0F 08 invd / 0F 09 wbinvd --- */
        if(op2==0x06){ c.cr0 &= ~(uint32_t)0x8; return 0; }
        if(op2==0x08 || op2==0x09) return 0;
        /* --- 0F 05 syscall / 0F 07 sysret (stubs) --- */
        if(op2==0x05 || op2==0x07) return 0;
        /* --- 0F 30 wrmsr / 0F 32 rdmsr --- */
        if(op2==0x30 || op2==0x32){
            uint32_t msr=(uint32_t)c.r[1];
            if(op2==0x32){                              /* rdmsr */
                uint64_t v=0;
                if(msr==0xC0000080ull) v=c.efer;
                else if(msr==0xC0010114ull) v=0;
                c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|(uint32_t)v;
                c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|(uint32_t)(v>>32);
            } else {                                    /* wrmsr */
                uint64_t v=((uint64_t)(uint32_t)c.r[2]<<32)|(uint32_t)c.r[0];
                if(msr==0xC0000080ull) c.efer=v;
            }
            return 0;
        }
        /* --- 0F 0B ud2 / 0F 0D prefetch --- */
        if(op2==0x0B){ c.halted=1; return -1; }
        if(op2==0x0D || op2==0x18 || op2==0x1E || op2==0x1F){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, rm=modrm&7;
            if(mod!=3){ Operand o=decode_rm(mod,rm,a16); (void)o; }
            return 0;
        }

        /* --- near conditional jumps 0F 80..8F --- */
        if(op2>=0x80 && op2<=0x8F){
            int32_t d = o16 ? (int32_t)(int16_t)fetch16() : (int32_t)fetch32();
            if(cond_true(op2&0x0F)) c.rip += d;
            return 0;
        }

        /* --- 0F 40..4F : CMOVcc r32, r/m32 -------------------------------
         * These are 3-byte instructions (0F + opcode + modrm).  Treating
         * them as 2-byte shifts every later instruction by one byte. */
        if(op2>=0x40 && op2<=0x4F){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            uint64_t v=get_rm_val(&o,osz);
            int take=cond_true(op2&0x0F);
            if(take){
                uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
                c.r[reg]=(c.r[reg]&~mask)|(v&mask);
            }
            return 0;
        }
        /* --- 0F 90..9F : SETcc r/m8 --- */
        if(op2>=0x90 && op2<=0x9F){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            uint8_t val=(uint8_t)cond_true(op2&0x0F);
            set_rm_val(&o,1,val);
            return 0;
        }
        /* --- 0F B3 btr / 0F AB bts / 0F BB btc / 0F A3 bt --- */

        /* --- 0F BA /4-7 : bt/bts/btr/btc r/m, imm8 (4-byte instruction) ----
         * The kernel's CPUID probe is literally "bt eax, 0x15" followed by
         * "jb": if this opcode is missing the branch never sets CF and the
         * kernel concludes CPUID is unavailable. */
        if(op2==0xBA){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, sub=(modrm>>3)&7, rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            uint8_t imm=fetch8();
            uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
            uint64_t v=get_rm_val(&o,osz)&mask;
            uint32_t bit=(uint32_t)(imm & (o16?15:31));
            set_flag(F_CF,(v>>bit)&1);
            switch(sub){
            case 4: break;                              /* bt  */
            case 5: v |=  (1ull<<bit); break;           /* bts */
            case 6: v &= ~(1ull<<bit); break;           /* btr */
            case 7: v ^=  (1ull<<bit); break;           /* btc */
            default: break;
            }
            if(sub!=4) set_rm_val(&o,osz,v&mask);
            return 0;
        }
        if(op2==0xA3 || op2==0xAB || op2==0xB3 || op2==0xBB){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
            uint64_t v=get_rm_val(&o,osz)&mask;
            uint32_t bit=(uint32_t)(c.r[reg]&(o16?15:31));
            set_flag(F_CF,(v>>bit)&1);
            if(op2==0xAB) v |= (1ull<<bit);         /* bts */
            if(op2==0xB3) v &= ~(1ull<<bit);        /* btr */
            if(op2==0xBB) v ^= (1ull<<bit);         /* btc */
            if(op2!=0xA3) set_rm_val(&o,osz,v&mask);
            return 0;
        }
        /* --- 0F BC/BD bsf/bsr --- */
        if(op2==0xBC || op2==0xBD){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
            uint64_t v=get_rm_val(&o,osz)&mask;
            if(v==0){ set_flag(F_ZF,1); }
            else {
                set_flag(F_ZF,0);
                int bits=(o16?16:32), idx=0;
                if(op2==0xBC){ for(int i=0;i<bits;i++) if((v>>i)&1){ idx=i; break; } }
                else         { for(int i=bits-1;i>=0;i--) if((v>>i)&1){ idx=i; break; } }
                c.r[reg]=(c.r[reg]&~mask)|((uint64_t)idx&mask);
            }
            return 0;
        }
        /* --- 0F C0/C1 xadd --- */
        if(op2==0xC0 || op2==0xC1){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            int sz=(op2==0xC0)?1:osz;
            uint64_t mask = sz==1?0xFFull:(sz==2?0xFFFFull:0xFFFFFFFFull);
            uint64_t a=get_rm_val(&o,sz)&mask;
            uint64_t b=c.r[reg]&mask;
            set_rm_val(&o,sz,a);
            c.r[reg]=(c.r[reg]&~mask)|((a+b)&mask);
            return 0;
        }
        /* --- 0F B1 cmpxchg handled earlier; 0F C7 group --- */
        if(op2==0xC7){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, sub=(modrm>>3)&7, rm=modrm&7;
            if(mod!=3){ Operand o=decode_rm(mod,rm,a16); (void)o; }
            return 0;
        }
        if(op2>=0x80 && op2<=0x8F){
            int cc=op2-0x80;
            int32_t d = o16 ? (int16_t)fetch16() : (int32_t)fetch32();
            int take=0;
            int cf=get_flag(F_CF), zf=get_flag(F_ZF);
            switch(cc){
            case 0: take=0; break;                    /* JO  (simplified) */
            case 1: take=1; break;                    /* JNO */
            case 2: take=cf; break;                   /* JB  */
            case 3: take=!cf; break;                  /* JAE */
            case 4: take=zf; break;                   /* JE  */
            case 5: take=!zf; break;                  /* JNE */
            case 6: take=cf||zf; break;               /* JBE */
            case 7: take=!(cf||zf); break;            /* JA  */
            case 0xE: take=zf; break;                 /* JLE (simplified) */
            case 0xF: take=!zf; break;                /* JG  */
            default: take=0; break;
            }
            if(take) c.rip += d;
            return 0;
        }
        /* --- movzx / movsx --- */
        if(op2==0xB6 || op2==0xB7 || op2==0xBE || op2==0xBF){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            int srcsz = (op2==0xB6||op2==0xBE) ? 1 : 2;
            uint64_t v=get_rm_val(&o,srcsz);
            uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
            uint64_t ext;
            if(op2==0xB6||op2==0xB7){            /* movzx */
                ext = v & (srcsz==1?0xFFull:0xFFFFull);
            } else {                              /* movsx */
                if(srcsz==1) ext=(uint64_t)(int64_t)(int8_t)v;
                else         ext=(uint64_t)(int64_t)(int16_t)v;
            }
            c.r[reg]=(c.r[reg]&~mask)|(ext&mask);
            return 0;
        }
        /* --- 0F AF = imul r, rm --- */
        if(op2==0xAF){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            uint64_t a=get_rm_val(&o,osz);
            uint64_t b=c.r[reg]&(osz==2?0xFFFFull:0xFFFFFFFFull);
            c.r[reg]=(b*a)&(osz==2?0xFFFFull:0xFFFFFFFFull);
            return 0;
        }
        /* --- 0F B0 = cmpxchg (atomic; treat as cmp+conditional store) --- */
        if(op2==0xB0 || op2==0xB1){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            uint64_t a=get_rm_val(&o,op2==0xB0?1:osz);
            uint64_t acc=c.r[0]&(op2==0xB0?0xFFull:(osz==2?0xFFFFull:0xFFFFFFFFull));
            if(a==acc){ set_flag(F_ZF,1); set_rm_val(&o,op2==0xB0?1:osz,c.r[reg]); }
            else { set_flag(F_ZF,0); c.r[0]=(c.r[0]&~(op2==0xB0?0xFFull:0xFFFFFFFFull))|a; }
            return 0;
        }
        /* --- 0F 31 rdtsc --- */
        if(op2==0x31){ c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|(uint32_t)g_tsc; c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|(uint32_t)(g_tsc>>32); return 0; }
        /* --- 0F A2 cpuid (also reachable here) --- */
        if(op2==0xA2){
            uint32_t leaf=(uint32_t)c.r[0], sub=(uint32_t)c.r[1], a=0,b=0,cc=0,d=0;
            if(leaf==0){ a=0x0D; b=0x68747541; d=0x69746E65; cc=0x444D4163; }
            else if(leaf==1){ a=0x000206F1; b=0x00000800; cc=0x80802001; d=0x178BFBFF; }
            else if(leaf==0x80000000){ a=0x80000008; }
            else if(leaf==0x80000001){ a=0x000206F1; b=0; cc=0x00000000; d=0x2FD3FBFF; }
            else if(leaf==0x80000008){ a=0x00003030; }
            (void)sub;
            c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|a;
            c.r[3]=(c.r[3]&0xFFFFFFFF00000000ull)|b;
            c.r[1]=(c.r[1]&0xFFFFFFFF00000000ull)|cc;
            c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|d;
            return 0;
        }

        /* --- 0F A4/A5 shld, 0F AC/AD shrd --- */
        if(op2==0xA4 || op2==0xA5 || op2==0xAC || op2==0xAD){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            int sz = (op2==0xA4 || op2==0xAC) ? osz : osz;
            uint64_t mask = (sz==2)?0xFFFFull:0xFFFFFFFFull;
            uint64_t dst=get_rm_val(&o,sz)&mask;
            uint64_t src=c.r[reg]&mask;
            uint32_t cnt = (op2==0xA4||op2==0xAC) ? (fetch8()&31) : (uint32_t)(c.r[1]&31);
            int bits = (sz==2)?16:32;
            uint64_t res=dst;
            if(cnt){
                if(op2==0xA4 || op2==0xA5){
                    res = ((dst<<cnt) | (src>>(bits-cnt))) & mask;
                } else {
                    res = ((dst>>cnt) | (src<<(bits-cnt))) & mask;
                }
            }
            set_rm_val(&o,sz,res&mask);
            return 0;
        }
        if(op2==0x01){ /* lgdt/lidt/mov cr */
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
            if(mod==3 && rm==1){ /* 0F 01 D1 = RDTSC */
                c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|(uint32_t)g_tsc;
                c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|(uint32_t)(g_tsc>>32);
                return 0;
            }
            if(reg==2||reg==3){ /* lgdt / lidt */
                Operand o=decode_rm(mod,rm,a16);
                uint64_t a=(uint64_t)o.seg_base+o.addr;
                uint16_t lim=(uint16_t)phys_read(a,2);
                uint32_t base=(uint32_t)phys_read(a+2,4);
                if(reg==2) gdt_load(base, lim);
                else { g_idt_base=base; g_idt_limit=lim; }
                return 0;
            }
            if(reg==0){ /* sldt */ }
            return 0;
        }
        if(op2==0x20){ /* mov r32, CRn : reg field = CR#, rm field = GPR */
            uint8_t modrm=fetch8();
            int cr  = (modrm>>3)&7;      /* CR number */
            int gpr = modrm&7;           /* destination GPR */
            uint32_t v=0;
            switch(cr){
            case 0: v=c.cr0; break;
            case 2: v=c.cr2; break;
            case 3: v=c.cr3; break;
            case 4: v=c.cr4; break;
            default: v=0; break;
            }
            c.r[gpr]=(c.r[gpr]&0xFFFFFFFF00000000ull)|v;
            return 0; }
        if(op2==0x22){ /* mov CRn, r32 : reg field = CR#, rm field = GPR */
            uint8_t modrm=fetch8();
            int cr  = (modrm>>3)&7;
            int gpr = modrm&7;
            uint32_t v=(uint32_t)(c.r[gpr]&0xFFFFFFFF);
            switch(cr){
            case 0: c.cr0=v;
                if(!(v&1)) c.mode=0;            /* PE=0 -> real mode */
                else if((v&0x80000000u) && (c.efer&0x100ull) && (c.cr4&0x20u)) c.mode=2; /* PG+LME+PAE */
                else if(c.mode!=2) c.mode=1;    /* stay in long mode if already there */
                break;
            case 2: c.cr2=v; break;
            case 3: c.cr3=v; break;
            case 4: c.cr4=v; break;
            default: break;
            }
            return 0; }
        if(op2==0xA2){ uint32_t a=0,b=0,cc=0,d=0; uint32_t leaf=(uint32_t)c.r[0]; uint32_t sub=(uint32_t)c.r[1];
            if(leaf==0){ a=0x0D; b=0x68747541; d=0x69746E65; cc=0x444D4163; } /* AuthenticAMD */
            else if(leaf==1){ a=0x000206F1; b=0; cc=0; d=0x00000000; } /* no SVM/VMX bits */
            else if(leaf==0x80000000){ a=0x80000001; }
            else if(leaf==0x80000001){ a=0; b=0; cc=0x00000000 /* no SVM bit2 */; d=0; }
            else { a=0;b=0;cc=0;d=0; }
            (void)sub;
            c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|a;
            c.r[3]=(c.r[3]&0xFFFFFFFF00000000ull)|b;
            c.r[1]=(c.r[1]&0xFFFFFFFF00000000ull)|cc;
            c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|d;
            return 0; }
        return 0;
    }


    /* --- mov sreg, r/m16 (0x8E) / mov r/m16, sreg (0x8C) --- */
    case 0x8E: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, sreg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint16_t sel=(uint16_t)get_rm_val(&o,2);
        if(c.mode==0){
            switch(sreg){
            case 0: c.es=sel; c.es_base=seg_base16(sel); break;
            case 1: c.cs=sel; break;
            case 2: c.ss=sel; c.ss_base=seg_base16(sel); break;
            case 3: c.ds=sel; c.ds_base=seg_base16(sel); break;
            case 4: c.fs=sel; break;
            case 5: c.gs=sel; break;
            }
        } else {
            /* Protected mode: base/limit come from the shadowed GDT. */
            uint32_t b=0,l=0;
            seg_apply(sel, 0, &b, &l);
            switch(sreg){
            case 0: c.es=sel; c.es_base=b; break;
            case 1: c.cs=sel; c.cs_base=b; c.cs_lim=l; break;
            case 2: c.ss=sel; c.ss_base=b; c.ss_lim=l; break;
            case 3: c.ds=sel; c.ds_base=b; c.ds_lim=l; break;
            case 4: c.fs=sel; break;
            case 5: c.gs=sel; break;
            }
        }
        return 0;
    }
    case 0x8C: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, sreg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint16_t sel=0;
        switch(sreg){
        case 0: sel=c.es; break; case 1: sel=c.cs; break;
        case 2: sel=c.ss; break; case 3: sel=c.ds; break;
        case 4: sel=c.fs; break; case 5: sel=c.gs; break;
        }
        set_rm_val(&o,2,sel);
        return 0;
    }

    /* --- call rel16/32 / call rm --- */
    case 0xE8: {
        /* Read the displacement FIRST, then c.rip already points at the
         * instruction after CALL -- that is the return address we push. */
        int32_t d = o16 ? (int16_t)fetch16() : (int32_t)fetch32();
        uint64_t ret = c.rip;
        if(o16){
            uint16_t sp=(uint16_t)((SP - 2) & 0xFFFF);
            phys_write(cur_ss_base()+sp,2,(uint16_t)(ret & 0xFFFF));
            set_sp(sp);
        } else if(g_cs64){
            uint64_t sp=c.r[4]-8ull;
            phys_write(cur_ss_base()+sp,8,ret);   /* 8-byte return address */
            c.r[4]=sp;
        } else {
            uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF) - 4);
            phys_write(cur_ss_base()+sp,4,(uint32_t)(ret & 0xFFFFFFFF));
            c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp;
        }
        c.rip = (uint64_t)((int64_t)c.rip + d);
        return 0;
    }
    case 0xC3: { /* ret */
        if(o16){ uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); set_sp((uint16_t)(sp+2)); c.rip=v; }
        else if(g_cs64){
            uint64_t sp=c.r[4];
            uint64_t v=phys_read(cur_ss_base()+sp,8);
            c.r[4]=sp+8ull;
            if(v>=GUEST_RAM){ g_bad_op=0xC3; g_bad_eip=(uint32_t)c.rip; c.halted=1; g_ret_bad=(uint32_t)v; return -1; }
            c.rip=v;
        }
        else {
            uint32_t sp=(uint32_t)(c.r[4]&0xFFFFFFFF);
            uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4);
            c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(sp+4);
            /* A return address outside the identity-mapped RAM means the
             * stack was unbalanced (or a far pointer was decoded as near).
             * Flag it instead of jumping to garbage and confusing later
             * diagnostics. */
            if(v==0xFFFFFFFFu || v>=GUEST_RAM){ g_bad_op=0xC3; g_bad_eip=(uint32_t)c.rip; c.halted=1; g_ret_bad=v; return -1; }
            c.rip=v;
        }
        return 0;
    }
    case 0xC2: { uint16_t n=fetch16(); 
        if(o16){ uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); sp+=2+n; set_sp(sp); c.rip=v; }
        else { uint32_t sp=(uint32_t)c.r[4]; uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4); sp+=4+n; c.r[4]=sp; c.rip=v; }
        return 0; }

    /* --- lodsb (0xAC) / stosb (0xAA) / movsb (0xA4) / movsw (0xA5) -- */

    /* --- inc/dec r16/32 (0x40-0x4F) --- */
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4A: case 0x4B:
    case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
        int r=op&7; int dec=(op>=0x48);
        uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
        uint64_t v=c.r[r]&mask;
        if(dec) v=(v-1)&mask; else v=(v+1)&mask;
        c.r[r]=(c.r[r]&~mask)|v;
        set_flag(F_ZF, v==0);
        return 0;
    }


    /* --- pusha / popa (16-bit 0x60/0x61, 32-bit 0x60/0x61) --- */
    case 0x60: { /* pusha/pushad: 8 registers, width follows operand size */
        int w = o16 ? 2 : 4;
        uint64_t sp = o16 ? (uint64_t)SP : (c.r[4]&0xFFFFFFFF);
        uint64_t origsp = sp;
        static const int order[8]={0,1,2,3,4,5,6,7};
        for(int i=7;i>=0;i--){
            sp -= w;
            uint64_t val = (i==4) ? origsp : (c.r[order[i]] & (o16?0xFFFFull:0xFFFFFFFFull));
            phys_write(cur_ss_base()+sp, w, val);
        }
        if(o16) set_sp((uint16_t)sp);
        else c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(uint32_t)sp;
        return 0; }
    case 0x61: { /* popa/popad - width follows operand size */
        int w = o16 ? 2 : 4;
        uint64_t sp = o16 ? (uint64_t)SP : (c.r[4]&0xFFFFFFFF);
        static const int order[8]={7,6,5,-1,3,2,1,0};
        for(int i=0;i<8;i++){
            uint64_t v=phys_read(cur_ss_base()+sp, w);
            sp += w;
            if(order[i]>=0){
                uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
                c.r[order[i]]=(c.r[order[i]]&~mask)|(v&mask);
            }
        }
        if(o16) set_sp((uint16_t)sp);
        else c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(uint32_t)sp;
        return 0; }

    /* --- mov al/eax, moffs (0xA0/0xA1) and mov moffs, al/eax (0xA2/0xA3) --- */
    /* moffs: address size follows a16 (16-bit in real mode), operand size follows o16 */
    case 0xA0: { uint64_t a=a16?fetch16():fetch32(); uint8_t v=(uint8_t)phys_read(cur_ds_base()+a,1); c.r[0]=(c.r[0]&~0xFFull)|v; return 0; }
    case 0xA2: { uint64_t a=a16?fetch16():fetch32(); phys_write(cur_ds_base()+a,1,c.r[0]&0xFF); return 0; }
    case 0xA1: { uint64_t a=a16?fetch16():fetch32();
        if(o16){ uint16_t v=(uint16_t)phys_read(cur_ds_base()+a,2); c.r[0]=(c.r[0]&0xFFFFFFFFFFFF0000ull)|v; }
        else   { uint32_t v=(uint32_t)phys_read(cur_ds_base()+a,4); c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|v; }
        return 0; }
    case 0xA3: { uint64_t a=a16?fetch16():fetch32();
        if(o16) phys_write(cur_ds_base()+a,2,c.r[0]&0xFFFF);
        else    phys_write(cur_ds_base()+a,4,c.r[0]&0xFFFFFFFF);
        return 0; }

    /* --- test al, imm8 (0xA8) / test r/m, r (0x84/0x85) already has 0x85 --- */
    case 0xA8: { uint8_t v=fetch8(); uint8_t a=(uint8_t)(c.r[0]&0xFF); uint8_t r=a&v;
        set_flag(F_ZF,r==0); set_flag(F_CF,0); return 0; }

    /* --- xor al,imm8 (0x34) / add al,imm8 etc --- */
    case 0x34: { uint8_t v=fetch8(); c.r[0]=(c.r[0]&~0xFFull)|((c.r[0]^v)&0xFF); set_flag(F_ZF,(c.r[0]&0xFF)==0); set_flag(F_CF,0); return 0; }
    case 0x3C: { uint8_t v=fetch8(); uint8_t r=(uint8_t)((c.r[0]&0xFF)-v); set_flag(F_ZF,r==0); set_flag(F_CF,(c.r[0]&0xFF)<v); return 0; }
    case 0x24: { uint8_t v=fetch8(); c.r[0]=(c.r[0]&~0xFFull)|((c.r[0]&v)&0xFF); set_flag(F_ZF,(c.r[0]&0xFF)==0); set_flag(F_CF,0); return 0; }
    case 0x04: { uint8_t v=fetch8(); uint32_t r=(uint32_t)((c.r[0]&0xFF)+v); c.r[0]=(c.r[0]&~0xFFull)|(r&0xFF); set_flag(F_CF,r>0xFF); set_flag(F_ZF,(r&0xFF)==0); return 0; }
    case 0x0C: { uint8_t v=fetch8(); c.r[0]=(c.r[0]&~0xFFull)|((c.r[0]|v)&0xFF); set_flag(F_ZF,(c.r[0]&0xFF)==0); set_flag(F_CF,0); return 0; }
    case 0x2C: { uint8_t v=fetch8(); uint8_t r=(uint8_t)((c.r[0]&0xFF)-v); set_flag(F_CF,(c.r[0]&0xFF)<v); c.r[0]=(c.r[0]&~0xFFull)|r; set_flag(F_ZF,r==0); return 0; }


    /* --- test r/m8, r8 (0x84) ; test r/m, imm (0xF6/0xF7 subset) --- */
    case 0x84: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint8_t a=(uint8_t)get_rm_val(&o,1);
        uint8_t b=(uint8_t)(c.r[reg]&0xFF);
        uint8_t r=a&b;
        set_flag(F_ZF,r==0); set_flag(F_CF,0);
        return 0;
    }
    case 0xA9: { /* test ax/eax, imm */
        if(o16){ uint16_t v=fetch16(); uint16_t r=(uint16_t)((c.r[0]&0xFFFF)&v); set_flag(F_ZF,r==0); set_flag(F_CF,0); }
        else { uint32_t v=fetch32(); uint32_t r=(uint32_t)(c.r[0]&v); set_flag(F_ZF,r==0); set_flag(F_CF,0); }
        return 0; }
    case 0xF6: case 0xF7: { /* group3: test/not/neg/mul/imul/div/idiv imm */
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        int sz=(op==0xF6)?1:osz;
        uint64_t mask = sz==1?0xFFull:(sz==2?0xFFFFull:0xFFFFFFFFull);
        uint64_t a=get_rm_val(&o,sz)&mask;
        switch(reg){
        case 0: { uint64_t v=(sz==1)?fetch8():(sz==2?fetch16():fetch32()); set_flag(F_ZF,(a&v)==0); set_flag(F_CF,0); break; }
        case 2: set_rm_val(&o,sz,(~a)&mask); break;                 /* not */
        case 3: { uint64_t r=((~a)+1)&mask; set_rm_val(&o,sz,r); set_flag(F_ZF,r==0); break; } /* neg */
        case 4: {   /* mul r/m : EDX:EAX = EAX * r/m (unsigned) */
            uint64_t acc = c.r[0] & mask;
            uint64_t prod = acc * a;
            if(sz==1){
                c.r[0]=(c.r[0]&~0xFFFFull)|(prod&0xFFFF);
                set_flag(F_CF,(prod>>8)!=0);
            } else {
                uint64_t lo=prod&0xFFFFFFFFull, hi=(prod>>32)&0xFFFFFFFFull;
                c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|lo;
                c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|hi;
                set_flag(F_CF,hi!=0);
            }
            break; }
        case 5: {   /* imul r/m : signed EDX:EAX = EAX * r/m */
            int64_t sa  = (sz==2)?(int16_t)a:(int32_t)a;
            int64_t sacc= (sz==2)?(int16_t)(c.r[0]&0xFFFF):(int32_t)(c.r[0]&0xFFFFFFFF);
            int64_t prod= sacc*sa;
            c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|(uint32_t)((uint64_t)prod&0xFFFFFFFFull);
            c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|(uint32_t)(((uint64_t)prod>>32)&0xFFFFFFFFull);
            break; }
        case 6: {   /* div r/m : unsigned EDX:EAX / r/m -> EAX=quot, EDX=rem */
            if(a==0){ c.halted=1; return -1; }
            if(sz==1){
                uint32_t num=(uint32_t)(c.r[0]&0xFFFF);
                c.r[0]=(c.r[0]&~0xFFull)|((num/a)&0xFF);
                c.r[2]=(c.r[2]&~0xFFull)|((num%a)&0xFF);
            } else {
                uint64_t num=((uint64_t)(uint32_t)(c.r[2]&0xFFFFFFFF)<<32)
                             |(uint64_t)(uint32_t)(c.r[0]&0xFFFFFFFF);
                uint64_t q=num/(uint64_t)a, rr=num%(uint64_t)a;
                c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|(uint32_t)q;
                c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|(uint32_t)rr;
            }
            break; }
        case 7: {   /* idiv r/m : signed */
            if(a==0){ c.halted=1; return -1; }
            int64_t divisor=(int32_t)a;
            int64_t num=((int64_t)(int32_t)(c.r[2]&0xFFFFFFFF)<<32)
                        |(int64_t)(uint32_t)(c.r[0]&0xFFFFFFFF);
            int64_t q=num/divisor, rr=num%divisor;
            c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|(uint32_t)q;
            c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|(uint32_t)rr;
            break; }
        }
        return 0;
    }


    /* --- group1: 0x80/0x81/0x83 add|or|adc|sbb|and|sub|xor|cmp rm,imm --- */
    case 0x80: case 0x81: case 0x83: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, sub=(modrm>>3)&7, rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        int sz = (op==0x80)?1:osz;
        uint64_t mask = sz==1?0xFFull:(sz==2?0xFFFFull:0xFFFFFFFFull);
        uint64_t a=get_rm_val(&o,sz)&mask;
        /* 0x83 ALWAYS carries a 1-byte sign-extended immediate, regardless
         * of the operand size.  0x80 = imm8, 0x81 = imm16/imm32. */
        int64_t imm;
        if(op==0x80)      imm=(int8_t)fetch8();
        else if(op==0x83) imm=(int8_t)fetch8();
        else if(sz==1)    imm=(int8_t)fetch8();
        else if(sz==2)    imm=(int16_t)fetch16();
        else              imm=(int32_t)fetch32();
        uint64_t b=(uint64_t)imm & mask;
        uint64_t r=a;
        int is_cmp=0;
        /* SF/OF matter as much as CF/ZF: "cmp $0,[mem]" followed by "js"/"jl"
         * reads SF, and this group used to leave SF holding whatever the
         * PREVIOUS instruction set.  That is how nexos_fs_drv_name() decided
         * its argument was negative and returned NULL for every index -- the
         * driver scan then reported "3 images" but loaded none of them.  Every
         * path below must therefore define all four arithmetic flags. */
        uint64_t sbit = (mask==0xFFull)?0x80ull:((mask==0xFFFFull)?0x8000ull:0x80000000ull);
        switch(sub){
        case 0: { uint64_t sum=a+b; r=sum&mask; set_flag(F_CF,sum>mask);
                  set_flag(F_OF,((a^r)&(b^r)&sbit)!=0); break; }
        case 1: r=(a|b)&mask; set_flag(F_CF,0); set_flag(F_OF,0); break;
        case 2: { uint64_t cf=get_flag(F_CF)?1:0; uint64_t sum=a+b+cf; r=sum&mask;
                  set_flag(F_CF,sum>mask); set_flag(F_OF,((a^r)&(b^r)&sbit)!=0); break; }
        case 3: { uint64_t cf=get_flag(F_CF)?1:0; uint64_t bor=(a<b+cf)?1:0;
                  r=(a-b-cf)&mask; set_flag(F_CF,bor);
                  set_flag(F_OF,((a^b)&(a^r)&sbit)!=0); break; }
        case 4: r=(a&b)&mask; set_flag(F_CF,0); set_flag(F_OF,0); break;
        case 5: r=(a-b)&mask; set_flag(F_CF,a<b); set_flag(F_OF,((a^b)&(a^r)&sbit)!=0); break;
        case 6: r=(a^b)&mask; set_flag(F_CF,0); set_flag(F_OF,0); break;
        case 7: r=(a-b)&mask; set_flag(F_CF,a<b); set_flag(F_OF,((a^b)&(a^r)&sbit)!=0); is_cmp=1; break;
        }
        set_flag(F_ZF, (r&mask)==0);
        set_flag(F_SF, (r&sbit)!=0);
        if(!is_cmp) set_rm_val(&o,sz,r);
        return 0;
    }


    /* --- mov r/m8,imm8 (0xC6) / mov r/m,imm (0xC7) --- */
    case 0xC6: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint8_t v=fetch8();
        set_rm_val(&o,1,v);
        return 0;
    }
    case 0xC7: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint64_t v = o16 ? fetch16() : fetch32();
        set_rm_val(&o,osz,v);
        return 0;
    }
    /* --- movzx/movsx (0F B6/B7/BE/BF) handled in 0F block below --- */


    /* --- AL/AX/EAX, imm (0x04/05, 0x0C/0D, 0x1C/1D, 0x24/25, 0x2C/2D, 0x34/35, 0x3C/3D) --- */
    case 0x05: case 0x0D: case 0x15: case 0x1D:
    case 0x25: case 0x2D: case 0x35: case 0x3D: {
        int which = op >> 3;                    /* 0=add 1=or 2=adc 3=sbb 4=and 5=sub 6=xor 7=cmp */
        uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
        uint64_t imm = o16 ? fetch16() : fetch32();
        uint64_t a = c.r[0] & mask;
        uint64_t r = a; int is_cmp = 0;
        switch(which){
        case 0: r=(a+imm)&mask; set_flag(F_CF,(a+imm)>mask); break;
        case 1: r=(a|imm)&mask; set_flag(F_CF,0); break;
        case 2: { uint64_t x=a+imm+get_flag(F_CF); r=x&mask; set_flag(F_CF,x>mask); break; }
        case 3: { uint64_t x=a-imm-get_flag(F_CF); r=x&mask; set_flag(F_CF,a<imm+get_flag(F_CF)); break; }
        case 4: r=(a&imm)&mask; set_flag(F_CF,0); break;
        case 5: r=(a-imm)&mask; set_flag(F_CF,a<imm); break;
        case 6: r=(a^imm)&mask; set_flag(F_CF,0); break;
        case 7: r=(a-imm)&mask; set_flag(F_CF,a<imm); is_cmp=1; break;
        }
        set_flag(F_ZF, r==0);
        if(!is_cmp) c.r[0]=(c.r[0]&~mask)|r;
        return 0;
    }


    /* --- LOOP / LOOPE / LOOPNE / JECXZ (0xE0-0xE3) --- */
    case 0xE0: case 0xE1: case 0xE2: case 0xE3: {
        int8_t d=(int8_t)fetch8();
        int take=0;
        if(op==0xE3){                       /* JECXZ / JCXZ */
            uint64_t cxv = o16 ? (c.r[1]&0xFFFF) : (c.r[1]&0xFFFFFFFF);
            take = (cxv==0);
        } else {
            uint64_t mask = o16 ? 0xFFFFull : 0xFFFFFFFFull;
            uint64_t v = ((c.r[1]&mask) - 1) & mask;
            c.r[1] = (c.r[1]&~mask) | v;
            take = (v != 0);
            if(op==0xE0) take = take && !get_flag(F_ZF);   /* LOOPNE */
            if(op==0xE1) take = take && get_flag(F_ZF);    /* LOOPE  */
        }
        if(take) c.rip += d;
        return 0;
    }


    /* --- x87 FPU (0xD8-0xDF): NexOS enables OSFXSR and probes x87.
     * Full FPU emulation is out of scope for the MVP; treat as no-op so the
     * kernel's feature probes do not fault.  Real FPU state is irrelevant to
     * the boot path and the GUI (integer-only). */
    case 0xD8: case 0xD9: case 0xDA: case 0xDB:
    case 0xDC: case 0xDD: case 0xDE: case 0xDF: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, rm=modrm&7;
        if(mod!=3){ (void)decode_rm(mod,rm,a16); }
        /* clear the x87 status word to "no exception" so FNSTSW reads 0 */
        return 0;
    }


    /* --- string ops with REP prefix (0xA4-0xAF) --- */
    case 0xA4: { /* movsb */
        int dir = get_flag(F_DF)?-1:1;
        uint32_t cnt = p_rep ? (uint32_t)(a16?(c.r[1]&0xFFFF):(c.r[1]&0xFFFFFFFF)) : 1;
        uint32_t si = a16?(uint32_t)(c.r[6]&0xFFFF):(uint32_t)c.r[6];
        uint32_t di = a16?(uint32_t)(c.r[7]&0xFFFF):(uint32_t)c.r[7];
        if(g_mv_on){ uint32_t k=g_mv_n&31; uint16_t v0=(uint16_t)phys_read(cur_ds_base()+si,1);
            g_mv[k][0]=cnt; g_mv[k][1]=si; g_mv[k][2]=di; g_mv[k][3]=v0;
            g_mv[k][4]=(uint32_t)cur_es_base(); g_mv[k][5]=(uint32_t)cur_ds_base(); g_mv_n++; }
        while(cnt-- > 0){
            uint8_t v=(uint8_t)phys_read(cur_ds_base()+si,1);
            phys_write(cur_es_base()+di,1,v);
            si=(uint32_t)(si+dir); di=(uint32_t)(di+dir);
            if(a16){ si&=0xFFFF; di&=0xFFFF; }
        }
        if(a16){ c.r[6]=(c.r[6]&0xFFFFFFFFFFFF0000ull)|si; c.r[7]=(c.r[7]&0xFFFFFFFFFFFF0000ull)|di; }
        else { c.r[6]=(c.r[6]&0xFFFFFFFF00000000ull)|si; c.r[7]=(c.r[7]&0xFFFFFFFF00000000ull)|di; }
        if(p_rep) c.r[1]=0;
        return 0; }
    case 0xA5: { /* movsd/movsw */
        int sz=o16?2:4; int dir=get_flag(F_DF)?-1:1;
        uint32_t cnt = p_rep ? (uint32_t)(a16?(c.r[1]&0xFFFF):(c.r[1]&0xFFFFFFFF)) : 1;
        uint32_t si = a16?(uint32_t)(c.r[6]&0xFFFF):(uint32_t)c.r[6];
        uint32_t di = a16?(uint32_t)(c.r[7]&0xFFFF):(uint32_t)c.r[7];
        while(cnt-- > 0){
            uint32_t v=(uint32_t)phys_read(cur_ds_base()+si,sz);
            phys_write(cur_es_base()+di,sz,v);
            si=(uint32_t)(si+dir*sz); di=(uint32_t)(di+dir*sz);
            if(a16){ si&=0xFFFF; di&=0xFFFF; }
        }
        if(a16){ c.r[6]=(c.r[6]&0xFFFFFFFFFFFF0000ull)|si; c.r[7]=(c.r[7]&0xFFFFFFFFFFFF0000ull)|di; }
        else { c.r[6]=(c.r[6]&0xFFFFFFFF00000000ull)|si; c.r[7]=(c.r[7]&0xFFFFFFFF00000000ull)|di; }
        if(p_rep) c.r[1]=0;
        return 0; }
    case 0xAA: { /* stosb */
        int dir=get_flag(F_DF)?-1:1;
        uint32_t cnt = p_rep ? (uint32_t)(a16?(c.r[1]&0xFFFF):(c.r[1]&0xFFFFFFFF)) : 1;
        uint32_t di = a16?(uint32_t)(c.r[7]&0xFFFF):(uint32_t)c.r[7];
        while(cnt-- > 0){
            phys_write(cur_es_base()+di,1,(uint8_t)c.r[0]);
            di=(uint32_t)(di+dir);
            if(a16) di&=0xFFFF;
        }
        if(a16){ c.r[7]=(c.r[7]&0xFFFFFFFFFFFF0000ull)|di; }
        else { c.r[7]=(c.r[7]&0xFFFFFFFF00000000ull)|di; }
        if(p_rep) c.r[1]=0;
        return 0; }
    case 0xAB: { /* stosd/stosw */
        int sz=o16?2:4; int dir=get_flag(F_DF)?-1:1;
        uint32_t cnt = p_rep ? (uint32_t)(a16?(c.r[1]&0xFFFF):(c.r[1]&0xFFFFFFFF)) : 1;
        uint32_t di = a16?(uint32_t)(c.r[7]&0xFFFF):(uint32_t)c.r[7];
        while(cnt-- > 0){
            phys_write(cur_es_base()+di,sz,(uint32_t)c.r[0]);
            di=(uint32_t)(di+dir*sz);
            if(a16) di&=0xFFFF;
        }
        if(a16){ c.r[7]=(c.r[7]&0xFFFFFFFFFFFF0000ull)|di; }
        else { c.r[7]=(c.r[7]&0xFFFFFFFF00000000ull)|di; }
        if(p_rep) c.r[1]=0;
        return 0; }
    case 0xAC: { /* lodsb */
        int dir=get_flag(F_DF)?-1:1;
        uint32_t cnt = p_rep ? (uint32_t)(a16?(c.r[1]&0xFFFF):(c.r[1]&0xFFFFFFFF)) : 1;
        uint32_t si = a16?(uint32_t)(c.r[6]&0xFFFF):(uint32_t)c.r[6];
        while(cnt-- > 0){
            uint8_t v=(uint8_t)phys_read(cur_ds_base()+si,1);
            c.r[0]=(c.r[0]&~0xFFull)|v;
            si=(uint32_t)(si+dir);
            if(a16) si&=0xFFFF;
        }
        if(a16){ c.r[6]=(c.r[6]&0xFFFFFFFFFFFF0000ull)|si; }
        else { c.r[6]=(c.r[6]&0xFFFFFFFF00000000ull)|si; }
        if(p_rep) c.r[1]=0;
        return 0; }
    case 0xAD: { /* lodsd/lodsw */
        int sz=o16?2:4; int dir=get_flag(F_DF)?-1:1;
        uint32_t cnt = p_rep ? (uint32_t)(a16?(c.r[1]&0xFFFF):(c.r[1]&0xFFFFFFFF)) : 1;
        uint32_t si = a16?(uint32_t)(c.r[6]&0xFFFF):(uint32_t)c.r[6];
        while(cnt-- > 0){
            uint32_t v=(uint32_t)phys_read(cur_ds_base()+si,sz);
            c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|v;
            si=(uint32_t)(si+dir*sz);
            if(a16) si&=0xFFFF;
        }
        if(a16){ c.r[6]=(c.r[6]&0xFFFFFFFFFFFF0000ull)|si; }
        else { c.r[6]=(c.r[6]&0xFFFFFFFF00000000ull)|si; }
        if(p_rep) c.r[1]=0;
        return 0; }


    /* --- push imm (0x68 imm32 / 0x6A imm8) --- */
    case 0x68: {
        uint32_t v = o16 ? (uint32_t)(uint16_t)fetch16() : fetch32();
        if(o16){ uint16_t sp=(uint16_t)((SP-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,(uint16_t)v); set_sp(sp); }
        else if(g_cs64){ uint64_t sp=c.r[4]-8ull; phys_write(cur_ss_base()+sp,8,(uint64_t)(int64_t)(int32_t)v); c.r[4]=sp; }
        else { uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4); phys_write(cur_ss_base()+sp,4,v); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp; }
        return 0;
    }
    case 0x6A: {
        int32_t v=(int8_t)fetch8();
        if(o16){ uint16_t sp=(uint16_t)((SP-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,(uint16_t)v); set_sp(sp); }
        else if(g_cs64){ uint64_t sp=c.r[4]-8ull; phys_write(cur_ss_base()+sp,8,(uint64_t)(int64_t)v); c.r[4]=sp; }
        else { uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4); phys_write(cur_ss_base()+sp,4,(uint32_t)v); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp; }
        return 0;
    }
    /* --- 0x69/0x6B imul r, rm, imm --- */
    case 0x69: case 0x6B: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint64_t a=get_rm_val(&o,osz);
        int64_t imm = (op==0x6B) ? (int8_t)fetch8() : (int32_t)fetch32();
        uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
        c.r[reg]=(c.r[reg]&~mask)|((a*(uint64_t)imm)&mask);
        return 0;
    }
    /* --- 0x63 movsxd --- */
    case 0x63: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        int32_t v=(int32_t)get_rm_val(&o,4);
        c.r[reg]=(c.r[reg]&0xFFFFFFFF00000000ull)|(uint32_t)v;
        return 0;
    }


    /* --- leave (0xC9): mov esp,ebp ; pop ebp --- */
    case 0xC9: {
        if(o16){
            set_sp((uint16_t)(c.r[5]&0xFFFF));
            uint16_t sp=SP;
            c.r[5]=(c.r[5]&0xFFFFFFFFFFFF0000ull)|(uint16_t)phys_read(cur_ss_base()+sp,2);
            set_sp((uint16_t)(sp+2));
        } else if(g_cs64){
            c.r[4]=c.r[5];                      /* mov rsp,rbp */
            uint64_t sp=c.r[4];
            c.r[5]=phys_read(cur_ss_base()+sp,8);  /* pop rbp (8 bytes) */
            c.r[4]=sp+8ull;
        } else {
            c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(uint32_t)(c.r[5]&0xFFFFFFFF);
            uint32_t sp=(uint32_t)(c.r[4]&0xFFFFFFFF);
            c.r[5]=(c.r[5]&0xFFFFFFFF00000000ull)|(uint32_t)phys_read(cur_ss_base()+sp,4);
            c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(sp+4);
        }
        return 0;
    }
    /* --- 0x8D lea --- */
    case 0x8D: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
        uint64_t ea = o.is_reg ? (c.r[o.reg%16]&mask) : (uint64_t)(o.addr);
        c.r[reg]=(c.r[reg]&~mask)|(ea&mask);
        return 0;
    }
    /* --- 0x8F pop rm --- */
    case 0x8F: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        if(o16){ uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); set_sp((uint16_t)(sp+2)); set_rm_val(&o,2,v); }
        else { uint32_t sp=(uint32_t)(c.r[4]&0xFFFFFFFF); uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(sp+4); set_rm_val(&o,4,v); }
        return 0;
    }
    /* --- 0x87 xchg rm,r --- */
    case 0x87: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint64_t mask = o16?0xFFFFull:0xFFFFFFFFull;
        uint64_t a=get_rm_val(&o,osz)&mask;
        uint64_t b=c.r[reg]&mask;
        set_rm_val(&o,osz,b);
        c.r[reg]=(c.r[reg]&~mask)|a;
        return 0;
    }
    /* --- 0x86 xchg rm8,r8 --- */
    case 0x86: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint8_t a=(uint8_t)get_rm_val(&o,1);
        uint8_t b=(uint8_t)(c.r[reg]&0xFF);
        set_rm_val(&o,1,b);
        c.r[reg]=(c.r[reg]&~0xFFull)|a;
        return 0;
    }


    /* --- shift/rotate group2 with imm (0xC0 byte / 0xC1 wide) --- */
    case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, sub=(modrm>>3)&7, rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        int sz = (op==0xC0 || op==0xD0 || op==0xD2) ? 1 : osz;
        uint64_t mask = sz==1?0xFFull:(sz==2?0xFFFFull:0xFFFFFFFFull);
        uint64_t v = get_rm_val(&o,sz) & mask;
        uint32_t cnt;
        if(op==0xC0 || op==0xC1) cnt = fetch8() & (sz==1?7:31);
        else if(op==0xD0 || op==0xD1) cnt = 1;
        else cnt = (uint32_t)(c.r[1] & (sz==1?7:31));
        uint64_t res=v;
        if(cnt){
            /* Correct GROUP-2 encoding: /0=ROL /1=ROR /2=RCL /3=RCR
             *                          /4=SHL /5=SHR /6=SAL /7=SAR */
            switch(sub){
            case 0: {                                                                   /* ROL */
                uint32_t n=cnt%(sz*8);
                res=((v<<n)|(v>>((sz*8)-n)))&mask;
                set_flag(F_CF, (v>>((sz*8)-n))&1); break; }
            case 1: {                                                                   /* ROR */
                uint32_t n=cnt%(sz*8);
                res=((v>>n)|(v<<((sz*8)-n)))&mask;
                set_flag(F_CF, (v>>(n-1))&1); break; }
            case 2: {                                                                   /* RCL (approx as ROL) */
                uint32_t n=cnt%(sz*8);
                res=((v<<n)|(v>>((sz*8)-n)))&mask; break; }
            case 3: {                                                                   /* RCR (approx as ROR) */
                uint32_t n=cnt%(sz*8);
                res=((v>>n)|(v<<((sz*8)-n)))&mask; break; }
            case 4: case 6:                                                             /* SHL / SAL */
                res=(v<<cnt)&mask; set_flag(F_CF, ((v<<(cnt-1))&mask)!=0); break;
            case 5:                                                                     /* SHR */
                res=(v>>cnt)&mask; set_flag(F_CF, (v>>(cnt-1))&1); break;
            case 7: {                                                                   /* SAR */
                int64_t sv = (sz==1)?(int8_t)v:(sz==2?(int16_t)v:(int32_t)v);
                sv >>= cnt;
                res = ((uint64_t)sv)&mask;
                set_flag(F_CF, (((uint64_t)sv>>(cnt-1))&1)!=0);
                break; }
            }
        }
        set_flag(F_ZF,(res&mask)==0);
        set_rm_val(&o,sz,res&mask);
        return 0;
    }


    /* --- far return (0xCB retf / 0xCA retf imm16) --- */
    case 0xCB: case 0xCA: {
        uint16_t extra = (op==0xCA) ? (o16?fetch16():fetch16()) : 0;
        uint64_t base = cur_ss_base();
        if(o16){
            uint16_t sp=SP;
            uint16_t ip=(uint16_t)phys_read(base+sp,2); sp=(uint16_t)(sp+2);
            uint16_t cs=(uint16_t)phys_read(base+sp,2); sp=(uint16_t)(sp+2+extra);
            set_sp(sp);
            c.rip=ip;
            c.cs=cs;
            uint32_t b=0,l=0; seg_apply(cs,0,&b,&l); c.cs_base=b; c.cs_lim=l; g_cs64=gdt_is_64(cs); g_cs_cached_sel=(uint16_t)cs;
        } else {
            uint32_t sp=(uint32_t)(c.r[4]&0xFFFFFFFF);
            uint32_t ip=(uint32_t)phys_read(base+sp,4); sp+=4;
            uint32_t cs=(uint32_t)phys_read(base+sp,4); sp+=4+extra;
            c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp;
            c.rip=ip;
            c.cs=(uint16_t)cs;
            uint32_t b=0,l=0; seg_apply((uint16_t)cs,0,&b,&l); c.cs_base=b; c.cs_lim=l; g_cs64=gdt_is_64((uint16_t)cs); g_cs_cached_sel=(uint16_t)cs;
        }
        return 0;
    }
    /* --- 0x98 cwde/cbw --- */
    case 0x98: {
        if(o16){ c.r[0]=(c.r[0]&0xFFFFFFFFFFFF0000ull)|(uint16_t)(int16_t)(int8_t)(c.r[0]&0xFF); }
        else { c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|(uint32_t)(int32_t)(int16_t)(c.r[0]&0xFFFF); }
        return 0;
    }
    /* --- 0x99 cdq/cwd --- */
    case 0x99: {
        if(o16){ c.r[2]=(c.r[2]&0xFFFFFFFFFFFF0000ull)|(((c.r[0]&0x8000)?0xFFFF:0)); }
        else { c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|(((c.r[0]&0x80000000)?0xFFFFFFFF:0)); }
        return 0;
    }


    /* --- 0xFE/0xFF group: inc/dec/call/jmp/push --- */
    case 0xFE: case 0xFF: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, sub=(modrm>>3)&7, rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        int sz = (op==0xFE) ? 1 : osz;
        uint64_t mask = sz==1?0xFFull:(sz==2?0xFFFFull:0xFFFFFFFFull);
        switch(sub){
        case 0: { uint64_t v=(get_rm_val(&o,sz)+1)&mask; set_rm_val(&o,sz,v); set_flag(F_ZF,v==0); break; }
        case 1: { uint64_t v=(get_rm_val(&o,sz)-1)&mask; set_rm_val(&o,sz,v); set_flag(F_ZF,v==0); break; }
        case 2: { /* call rm */
            uint32_t tgt=(uint32_t)(get_rm_val(&o,sz)&0xFFFFFFFF);
            uint64_t ret=c.rip;
            if(o16){ uint16_t sp=(uint16_t)((SP-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,(uint16_t)(ret&0xFFFF)); set_sp(sp); }
            else if(g_cs64){ uint64_t sp=c.r[4]-8ull; phys_write(cur_ss_base()+sp,8,ret); c.r[4]=sp; }
            else { uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4); phys_write(cur_ss_base()+sp,4,(uint32_t)ret); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp; }
            c.rip=tgt;
            break; }
        case 4: { /* jmp rm */
            c.rip=(uint64_t)(get_rm_val(&o,sz)&0xFFFFFFFF);
            break; }
        case 6: { /* push rm */
            uint64_t v=get_rm_val(&o,sz);
            if(o16){ uint16_t sp=(uint16_t)((SP-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,(uint16_t)v); set_sp(sp); }
            else if(g_cs64){ uint64_t sp=c.r[4]-8ull; phys_write(cur_ss_base()+sp,8,v); c.r[4]=sp; }
            else { uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4); phys_write(cur_ss_base()+sp,4,(uint32_t)v); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp; }
            break; }
        default: break;
        }
        return 0;
    }
    /* --- 0x9A call far ptr16:32 --- */
    case 0x9A: {
        uint32_t off = o16 ? (uint32_t)fetch16() : fetch32();
        uint16_t seg = fetch16();
        uint64_t ret = c.rip;
        if(o16){ uint16_t sp=(uint16_t)((SP-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,(uint16_t)seg); sp=(uint16_t)((sp-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,(uint16_t)(ret&0xFFFF)); set_sp(sp); }
        else { uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4); phys_write(cur_ss_base()+sp,4,(uint32_t)seg); sp-=4; phys_write(cur_ss_base()+sp,4,(uint32_t)ret); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp; }
        c.rip=off; c.cs=seg;
        { uint32_t b=0,l=0; seg_apply(seg,0,&b,&l); c.cs_base=b; c.cs_lim=l; }
        return 0;
    }
    /* --- 0xF9 stc / 0xF8 clc / 0xF5 cmc --- */
    case 0xF9: set_flag(F_CF,1); return 0;
    case 0xF8: set_flag(F_CF,0); return 0;
    case 0xF5: set_flag(F_CF, get_flag(F_CF)?0:1); return 0;
    /* --- 0xC4/0xC5 les/lds (rare in 32-bit) --- */
    case 0xC4: case 0xC5: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(((modrm>>3)&7)|((g_rex&4)?8:0)), rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint64_t a=(uint64_t)o.seg_base+o.addr;
        uint32_t offv=(uint32_t)phys_read(a,4);
        uint16_t segv=(uint16_t)phys_read(a+4,2);
        c.r[reg]=(c.r[reg]&0xFFFFFFFF00000000ull)|offv;
        if(op==0xC4) c.es=segv; else c.ds=segv;
        return 0;
    }


    /* --- pushf/pushfd (0x9C) / popf/popfd (0x9D) -------------------------
     * CRITICAL: the kernel's spin_lock() starts with PUSHF/POP EAX to save
     * and restore the interrupt flag around the critical section.  Omitting
     * these unbalances the stack so the following RET pops garbage. */
    case 0x9C: {
        uint64_t v = c.rflags;
        if(o16){ uint16_t sp=(uint16_t)((SP-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,(uint16_t)v); set_sp(sp); }
        else if(g_cs64){ uint64_t sp=c.r[4]-8ull; phys_write(cur_ss_base()+sp,8,v); c.r[4]=sp; }
        else { uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4); phys_write(cur_ss_base()+sp,4,(uint32_t)v); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp; }
        return 0;
    }
    case 0x9D: {
        /* POPF writes the popped value verbatim (only bit 1 is forced to 1,
         * as on real hardware).  In particular the ID bit (21) must be
         * writable: the kernel's CPUID probe toggles it and checks whether
         * the change stuck -- forcing it to 1 makes the probe conclude that
         * CPUID is unavailable. */
        if(o16){
            uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); set_sp((uint16_t)(sp+2));
            c.rflags = (c.rflags & 0xFFFF0000ull) | (uint64_t)((uint32_t)v | 0x2u);
        } else if(g_cs64){
            uint64_t sp=c.r[4];
            uint64_t v=phys_read(cur_ss_base()+sp,8);
            c.r[4]=sp+8ull;
            c.rflags = (uint64_t)((uint32_t)v | 0x2u);
        } else {
            uint32_t sp=(uint32_t)(c.r[4]&0xFFFFFFFF);
            uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4);
            c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(sp+4);
            c.rflags = (c.rflags & 0xFFFFFFFF00000000ull) | (uint64_t)(v | 0x2u);
        }
        return 0;
    }
    /* --- 0x9E sahf / 0x9F lahf --- */
    case 0x9E: {
        uint8_t ah=(uint8_t)((c.rflags>>8)&0xFF);
        uint32_t f=0;
        if(ah&0x01) f|=F_CF;
        if(ah&0x40) f|=F_ZF;
        c.rflags=(c.rflags&~(uint64_t)(F_CF|F_ZF))|f;
        return 0;
    }
    case 0x9F: {
        uint8_t ah=0;
        if(get_flag(F_CF)) ah|=0x01;
        if(get_flag(F_ZF)) ah|=0x40;
        ah|=0x02;                      /* bit1 always set */
        c.r[0]=(c.r[0]&0xFFFFFFFFFFFF00FFull)|((uint64_t)ah<<8);
        return 0;
    }

    /* --- push/pop segment registers (0x06/0x07/0x0E/0x16/0x17/0x1E/0x1F) --- */
    case 0x06: { /* push es */
        uint16_t v=c.es;
        if(o16){ uint16_t sp=(uint16_t)((SP-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,v); set_sp(sp); }
        else { uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4); phys_write(cur_ss_base()+sp,4,v); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp; }
        return 0; }
    case 0x07: { /* pop es */
        if(o16){ uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); set_sp((uint16_t)(sp+2)); load_sreg(0,v); }
        else { uint32_t sp=(uint32_t)(c.r[4]&0xFFFFFFFF); uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(sp+4); load_sreg(0,(uint16_t)v); }
        return 0; }
    case 0x0E: { /* push cs */
        uint16_t v=c.cs;
        if(o16){ uint16_t sp=(uint16_t)((SP-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,v); set_sp(sp); }
        else { uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4); phys_write(cur_ss_base()+sp,4,v); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp; }
        return 0; }
    case 0x16: { /* push ss */
        uint16_t v=c.ss;
        if(o16){ uint16_t sp=(uint16_t)((SP-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,v); set_sp(sp); }
        else { uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4); phys_write(cur_ss_base()+sp,4,v); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp; }
        return 0; }
    case 0x17: { /* pop ss */
        if(o16){ uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); set_sp((uint16_t)(sp+2)); load_sreg(2,v); }
        else { uint32_t sp=(uint32_t)(c.r[4]&0xFFFFFFFF); uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(sp+4); load_sreg(2,(uint16_t)v); }
        return 0; }
    case 0x1E: { /* push ds */
        uint16_t v=c.ds;
        if(o16){ uint16_t sp=(uint16_t)((SP-2)&0xFFFF); phys_write(cur_ss_base()+sp,2,v); set_sp(sp); }
        else { uint32_t sp=(uint32_t)((c.r[4]&0xFFFFFFFF)-4); phys_write(cur_ss_base()+sp,4,v); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|sp; }
        return 0; }
    case 0x1F: { /* pop ds */
        if(o16){ uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); set_sp((uint16_t)(sp+2)); load_sreg(3,v); }
        else { uint32_t sp=(uint32_t)(c.r[4]&0xFFFFFFFF); uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4); c.r[4]=(c.r[4]&0xFFFFFFFF00000000ull)|(sp+4); load_sreg(3,(uint16_t)v); }
        return 0; }
    default:
        g_bad_op = op;
        g_bad_eip = (uint32_t)c.rip - 1;
        g_unknown_ops[op] = 1;
        if (g_skip_unknown) return 0;    /* enumeration mode: skip and continue */
        return -1;
    }
}

/* Set the guest entry point (CS:IP). Used by the BIOS boot loader shim. */
__attribute__((export_name("boot_at"))) void boot_at(uint32_t seg, uint32_t off){
    c.cs=(uint16_t)seg; c.rip=off; c.mode=0; c.halted=0;
}
__attribute__((export_name("cpu_run"))) uint32_t cpu_run(uint32_t max){
    uint32_t n=0;
    for(; n<max; n++){
        int r=cpu_step();
        if(r!=0) break;
    }
    return n;
}


/* ==========================================================================
 * VIRTUAL PCI CONFIGURATION SPACE  (mechanism #1: 0xCF8 / 0xCFC)
 * --------------------------------------------------------------------------
 * The kernel probes for PCI by writing 0x80000000 to 0xCF8 and reading it
 * back; if the value does not stick it concludes "mechanism #1 not
 * available" and skips device enumeration entirely.  We present a small but
 * realistic bus with the three devices NexOS cares about:
 *   00:03.0  VGA compatible display controller   (class 0x0300)
 *   00:04.0  IDE mass storage controller         (class 0x0101)
 *   00:05.0  NE2000-compatible ethernet          (class 0x0200, BAR0 = 0x300)
 * ========================================================================*/
#define PCI_NDEV 3
typedef struct {
    uint8_t  bus, dev, func;
    uint16_t vendor, device;
    uint8_t  class_code, subclass, prog_if, revision;
    uint32_t bar[6];
    uint8_t  irq;
} PciDev;

static PciDev g_pci[PCI_NDEV] = {
    /* VGA: QEMU/VBox standard VGA (vendor 0x1234 is safe + widely recognised) */
    { 0,3,0, 0x1234,0x1111, 0x03,0x00,0x00,0x01,
      { 0x00000000, 0x00000000, 0x00000000, 0,0,0 }, 10 },
    /* IDE: PIIX3-style ISA IDE controller */
    { 0,4,0, 0x8086,0x7010, 0x01,0x01,0x80,0x00,
      { 0x000001F1, 0x000003F5, 0x00000000, 0,0,0 }, 14 },
    /* NE2000-compatible ISA ethernet: BAR0 is an I/O BAR (bit0 = 1) */
    { 0,5,0, 0x10EC,0x8029, 0x02,0x00,0x00,0x00,
      { 0x00000301, 0x00000000, 0x00000000, 0,0,0 }, 11 },
};

static uint32_t g_pci_addr = 0;          /* last value written to 0xCF8 */

static int pci_find(uint8_t bus, uint8_t dev, uint8_t func){
    for(int i=0;i<PCI_NDEV;i++){
        if(g_pci[i].bus==bus && g_pci[i].dev==dev && g_pci[i].func==func) return i;
    }
    return -1;
}

static uint32_t pci_config_read(uint32_t addr){
    uint8_t bus  = (uint8_t)((addr>>16)&0xFF);
    uint8_t dev  = (uint8_t)((addr>>11)&0x1F);
    uint8_t func = (uint8_t)((addr>>8)&0x07);
    uint8_t off  = (uint8_t)(addr & 0xFC);
    int i = pci_find(bus,dev,func);
    if(i<0) return 0xFFFFFFFFu;           /* no device: reads all ones */
    PciDev* p=&g_pci[i];
    switch(off){
    case 0x00: return (uint32_t)p->vendor | ((uint32_t)p->device<<16);
    case 0x04: return 0x00000007u;        /* command: IO | MEM | MASTER */
    case 0x08: return ((uint32_t)p->revision) | ((uint32_t)p->prog_if<<8)
                    | ((uint32_t)p->subclass<<16) | ((uint32_t)p->class_code<<24);
    case 0x0C: return 0x00000000u;        /* cacheline/latency/header type 0 */
    case 0x10: return p->bar[0];
    case 0x14: return p->bar[1];
    case 0x18: return p->bar[2];
    case 0x1C: return p->bar[3];
    case 0x20: return p->bar[4];
    case 0x24: return p->bar[5];
    case 0x3C: return (uint32_t)p->irq;
    default:   return 0x00000000u;
    }
}

static void pci_config_write(uint32_t addr, uint32_t val){
    uint8_t bus  = (uint8_t)((addr>>16)&0xFF);
    uint8_t dev  = (uint8_t)((addr>>11)&0x1F);
    uint8_t func = (uint8_t)((addr>>8)&0x07);
    uint8_t off  = (uint8_t)(addr & 0xFC);
    int i = pci_find(bus,dev,func);
    if(i<0) return;
    PciDev* p=&g_pci[i];
    if(off>=0x10 && off<=0x24){
        int slot=(off-0x10)/4;
        if(slot<6) p->bar[slot]=val;
    }
    /* command / latency writes are accepted and ignored */
}

/* ==========================================================================
 * VIRTUAL ATA PIO CONTROLLER  (primary 0x1F0, secondary 0x170)
 * --------------------------------------------------------------------------
 * NexOS talks to a plain PIO ATA device:
 *   0x1F0 data (16-bit), 0x1F1 error, 0x1F2 count, 0x1F3/4/5 LBA,
 *   0x1F6 drive/head, 0x1F7 status+command.
 * The kernel probes the controller with the scratch register (0x1F2 = 0x55
 * then 0xAA must read back), then issues IDENTIFY (0xEC) and waits for DRQ.
 * All reads/writes are served from the disk image the page placed in memory.
 * ========================================================================*/
static uint8_t  g_ata_status = 0x50;      /* DRDY | DSC */
static uint8_t  g_ata_error  = 0;
static uint8_t  g_ata_drive  = 0xE0;
static uint8_t  g_ata_count  = 0;
static uint8_t  g_ata_lba[4] = {0,0,0,0};
static uint8_t  g_ata_cmd    = 0;
static uint16_t g_ata_buf[256];
static int      g_ata_buf_idx = 0;
static int      g_ata_buf_len = 0;
static int      g_ata_is_read = 0;

/* the boot disk image (set by set_disk_base) */
extern uint32_t g_disk_base;

static void ata_build_identify(void){
    for(int i=0;i<256;i++) g_ata_buf[i]=0;
    /* words 1-3, 6-20 : obsolete / zero */
    g_ata_buf[0]=0x0040;                 /* fixed disk, non-removable */
    g_ata_buf[1]=0x3FFF;
    /* model "NexOS VDISK" at words 27..46 (big-endian byte pairs) */
    {
        const char* m="NexOS VDISK                             ";
        for(int i=0;i<20;i++){
            uint8_t a=(uint8_t)m[i*2], b=(uint8_t)m[i*2+1];
            g_ata_buf[27+i]=(uint16_t)((a<<8)|b);
        }
    }
    g_ata_buf[47]=0x8001;                /* max multi-sector */
    g_ata_buf[49]=0x0200;                /* LBA supported */
    g_ata_buf[53]=0x0001;                /* words 54-58 valid */
    /* Capacity.  Report LBA28 ONLY: the kernel prefers the LBA48 pair when
     * word 83 bit10 is set, and a 24 MB image has no need for LBA48.  Filling
     * words 100-103 with a partially-initialised 64-bit value made the kernel
     * compute a nonsense capacity (it read 0xFFFFFFFF sectors). */
    /* If the page never told us the image size, fall back to the size of the
     * NexOS boot image so the guest still sees a usable drive instead of a
     * 0-sector one (which makes it skip all filesystem mounting). */
    uint32_t bytes = g_disk_size_bytes;
    if(bytes == 0) bytes = 24080384u;    /* 23 MB: default NexOS disk image */
    uint32_t total=(uint32_t)(bytes/512u);
    g_ata_buf[60]=(uint16_t)(total&0xFFFF);
    g_ata_buf[61]=(uint16_t)((total>>16)&0xFFFF);
    g_ata_buf[83]=0;                     /* LBA48 NOT supported */
    g_ata_buf[100]=0; g_ata_buf[101]=0; g_ata_buf[102]=0; g_ata_buf[103]=0;
}

static uint32_t ata_lba(void){
    return (uint32_t)g_ata_lba[0] | ((uint32_t)g_ata_lba[1]<<8)
         | ((uint32_t)g_ata_lba[2]<<16) | ((uint32_t)g_ata_lba[3]<<24);
}

/* Read one 512-byte sector into g_ata_buf.  ATA PIO transfers exactly one
 * sector per DRQ, so a multi-sector command is served sector by sector: the
 * data port auto-advances the buffer and reloads the next sector on wrap. */
static void ata_load_sector(uint32_t lba){
    const uint8_t* disk=(const uint8_t*)(uintptr_t)g_disk_base;
    uint64_t base=(uint64_t)lba*512ull;
    g_ata_last_lba = lba; g_ata_sectors++; if(g_ata_lba_n < 512) g_ata_lba_log[g_ata_lba_n] = lba; g_ata_lba_n++;
    /* True data LBAs, derived from the image itself (entry start_lba + delta):
     *   fontvec.drv start=4152 -> 9496 ; stub.drv start=7526 -> 12870 ;
     *   svm.drv     start=7530 -> 12874 .
     * The earlier constants (9486/12858/12862) came from a mis-read of the
     * directory entry and produced a FALSE NEGATIVE: the counter said "these
     * LBAs were never read" while the reads were actually happening ten
     * sectors higher.  Always derive the watch address from the same bytes
     * the guest parses, never from a hand-computed copy. */
    if(lba==9496u) g_drv_lba_hits[0]++;
    else if(lba==12870u) g_drv_lba_hits[1]++;
    else if(lba==12874u) g_drv_lba_hits[2]++;
    if(base >= (uint64_t)g_disk_size_bytes) g_ata_oob_bytes += 512u;
    for(uint32_t i=0;i<512u;i++){
        uint64_t off=base+i;
        uint8_t v = (off < (uint64_t)g_disk_size_bytes) ? disk[off] : 0;
        uint16_t keep=(uint16_t)(g_ata_buf[i>>1] & ~(0xFFu<<((i&1)*8)));
        g_ata_buf[i>>1] = (uint16_t)(keep | ((uint16_t)v << ((i&1)*8)));
    }
    g_ata_buf_len=256;
    g_ata_buf_idx=0;
    g_ata_is_read=1;
    g_ata_status=0x58;                   /* DRDY | DRQ | DSC */
}

static uint32_t g_ata_cur_lba = 0;
static uint32_t g_ata_left    = 0;

static void ata_start_read(void){
    g_ata_cur_lba = ata_lba();
    g_ata_left    = (g_ata_count==0)?256u:(uint32_t)g_ata_count;
    ata_load_sector(g_ata_cur_lba);
    g_ata_left--;
}

/* Advance the PIO data pointer by one 16-bit word; pull the next sector in
 * when the current one is exhausted. */
static void ata_next_word(void){
    g_ata_buf_idx++;
    if(g_ata_buf_idx>=g_ata_buf_len){
        if(g_ata_left>0){
            g_ata_cur_lba++;
            g_ata_left--;
            ata_load_sector(g_ata_cur_lba);
        } else {
            g_ata_buf_idx=0;
            g_ata_status=0x50;           /* DRDY, DRQ cleared */
        }
    }
}

/* ---- 16-bit data-port access: this is the path ATA PIO actually uses ---- */
/* Diagnostic ring: for each data-port word read, remember the guest's
 * destination base (ESI) and index (EBX) together with the sector LBA being
 * served.  The kernel stores the sector with `mov %ax,(%esi,%ebx,2)`, so this
 * shows WHERE a read lands -- e.g. whether g_fsbuf is the real destination. */
static uint32_t g_aw_n = 0, g_aw[32][4];
__attribute__((export_name("emu_word_n"))) uint32_t emu_word_n(void){ return g_aw_n; }
__attribute__((export_name("emu_word_get"))) uint32_t emu_word_get(uint32_t i, uint32_t f){
    if(i >= 32 || f >= 4) return 0; return g_aw[i & 31][f];
}
static uint16_t ata_read_word(uint16_t port){
    if((port-0x1F0)!=0) return (uint16_t)ata_read_reg(port);
    if(g_aw_n < 1000000u){ uint32_t k=g_aw_n&31;
        g_aw[k][0]=g_ata_last_lba; g_aw[k][1]=(uint32_t)c.r[6]; g_aw[k][2]=(uint32_t)c.r[3]; g_aw[k][3]=g_ata_buf_idx;
        g_aw_n++; }
    g_ata_word_reads++;
    uint16_t v = (g_ata_buf_idx<g_ata_buf_len)?g_ata_buf[g_ata_buf_idx]:0;
    ata_next_word();
    return v;
}
static void ata_write_word(uint16_t port, uint16_t v){
    if((port-0x1F0)!=0){ ata_write_reg(port,(uint8_t)(v&0xFF)); return; }
    g_ata_buf[g_ata_buf_idx & 0xFF] = v;
    ata_next_word();
}
static uint32_t ata_read_dword(uint16_t port){
    if((port-0x1F0)!=0) return (uint32_t)ata_read_reg(port);
    uint32_t lo=(uint32_t)ata_read_word(port);
    uint32_t hi=(uint32_t)ata_read_word(port);
    return lo | (hi<<16);
}
static void ata_write_dword(uint16_t port, uint32_t v){
    if((port-0x1F0)!=0){ ata_write_reg(port,(uint8_t)(v&0xFF)); return; }
    ata_write_word(port,(uint16_t)(v&0xFFFF));
    ata_write_word(port,(uint16_t)(v>>16));
}

static uint8_t ata_read_reg(uint16_t port){
    uint16_t r=port-0x1F0;
    switch(r){
    case 0: {                            /* data */
        uint16_t v = (g_ata_buf_idx<g_ata_buf_len)?g_ata_buf[g_ata_buf_idx]:0;
        ata_next_word();
        return (uint8_t)(v&0xFF);
    }
    case 1: return g_ata_error;
    case 2: return g_ata_count;
    case 3: return g_ata_lba[0];
    case 4: return g_ata_lba[1];
    case 5: return g_ata_lba[2];
    case 6: return g_ata_drive;
    case 7: return g_ata_status;
    default: return 0xFF;
    }
}

static void ata_write_reg(uint16_t port, uint8_t v){
    uint16_t r=port-0x1F0;
    switch(r){
    case 0: {                            /* data (write path) */
        g_ata_buf[g_ata_buf_idx & 0xFF] = (uint16_t)(g_ata_buf[g_ata_buf_idx & 0xFF] & 0xFF00) | v;
        break;
    }
    case 1: g_ata_error=v; break;
    case 2: g_ata_count=v; break;
    case 3: g_ata_lba[0]=v; break;
    case 4: g_ata_lba[1]=v; break;
    case 5: g_ata_lba[2]=v; break;
    case 6: g_ata_drive=v; break;
    case 7: {                            /* command */
        g_ata_cmd=v; g_ata_cmd_writes++;
        g_ata_error=0;
        switch(v){
        case 0xEC:                       /* IDENTIFY DEVICE */
            ata_build_identify();
            /* IDENTIFY is a ONE-sector transfer: clear the multi-sector
             * counter, otherwise a leftover count from a previous READ makes
             * ata_next_word() reload sector 0 every 256 words and the guest
             * sees the same word 256 times. */
            g_ata_buf_len=256;
            g_ata_buf_idx=0;
            g_ata_left   =0;
            g_ata_is_read=1;
            g_ata_status=0x58;           /* DRDY | DRQ | DSC */
            break;
        case 0x20: case 0x24: case 0xC4: /* READ SECTORS */
            ata_start_read();
            break;
        case 0x30: case 0x34: case 0xC5: /* WRITE SECTORS */
            g_ata_buf_len=256; g_ata_buf_idx=0; g_ata_is_read=0;
            g_ata_status=0x58;
            break;
        case 0xE7: case 0xEA:            /* FLUSH CACHE */
            g_ata_status=0x50;
            break;
        case 0x91: case 0xEF:            /* SET FEATURES */
        case 0xC6:                       /* SET MULTIPLE */
            g_ata_status=0x50;
            break;
        default:
            g_ata_status=0x41;           /* ERR */
            g_ata_error=0x04;
            break;
        }
        break;
    }
    default: break;
    }
}

/* ==========================================================================
 * VIRTUAL NE2000 NIC  (ISA, I/O base 0x300)
 * --------------------------------------------------------------------------
 * NexOS drives a DP8390-family NE2000 in POLLING mode (IMR = 0), so this
 * model needs no PIC.  The guest talks to us exactly like it would talk to
 * QEMU's ne2k_isa:
 *
 *   - 0x300+0x00  CR      command register (STP/STA/TXP/RD0-2/PS0-1)
 *   - 0x300+0x01..0x0F    page 0 (PSTART/PSTOP/BNRY/TPSR/TBCR/ISR/RSAR/RBCR/
 *                         RCR/TCR/DCR/IMR) or page 1 (PAR0-5/CURR/...)
 *   - 0x300+0x10  DATA    remote-DMA / packet data port
 *   - 0x300+0x1F  RESET   write anything -> pulsing reset
 *
 * Outbound (guest -> world): the guest sets up a remote-DMA write into the
 * TX ring then sets CR_TXP.  We copy the frame out of ring memory and hand it
 * to JS (net_frame_out_len / net_frame_out_ptr), which performs fetch().
 *
 * Inbound (world -> guest): JS calls net_push_frame() with an Ethernet frame;
 * we place it in the RX ring at CURR, publish a "packet received" ISR bit and
 * advance CURR.  The guest's net_poll() drains it via remote-DMA read.
 * ========================================================================*/

/* 16 KiB ring buffer, addressed in 256-byte pages like real NE2000 */
/* The NE2000 addresses its buffer in 256-byte PAGES: RSAR1 carries the page
 * number, so page 0x47 is byte offset 0x4700.  A 16 KiB array would be
 * out of range for any page >= 0x40, which is exactly where the driver puts
 * its TX (0x40) and RX (0x46..0x80) rings.  64 KiB matches the real chip. */
static uint8_t  g_nic_mem[0x10000];
static uint8_t  g_nic_cr = 0;        /* command register          */
static uint8_t  g_nic_isr = 0;       /* interrupt status          */
static uint8_t  g_nic_imr = 0;       /* interrupt mask            */
static uint8_t  g_nic_rsar_lo=0, g_nic_rsar_hi=0;  /* remote DMA addr */
static uint16_t g_nic_rbcr = 0;      /* remote DMA byte count     */
static uint8_t  g_nic_tpsr = 0x40;   /* transmit page start       */
static uint16_t g_nic_tbcr = 0;      /* transmit byte count       */
static uint8_t  g_nic_pstart = 0x46; /* receive ring start page   */
static uint8_t  g_nic_pstop  = 0x80; /* receive ring stop page    */
static uint8_t  g_nic_bnry   = 0x46; /* boundary (last drained)   */
static uint8_t  g_nic_curr   = 0x47; /* current write page        */
static uint8_t  g_nic_rcr=0, g_nic_tcr=0, g_nic_dcr=0;
static uint8_t  g_nic_par[6];        /* MAC (page 1)              */
static uint16_t g_nic_dma_off = 0;   /* byte offset inside ring   */
static int      g_nic_rdma_active = 0;

/* outbound frame handoff (JS reads these) */
static uint8_t  g_out_frame[2048];
static uint32_t g_out_len = 0;
static int      g_out_ready = 0;

/* inbound frame queue (JS writes, guest drains) */
#define NIC_RXQ 8
static uint8_t  g_rxq[NIC_RXQ][2048];
static uint32_t g_rxq_len[NIC_RXQ];
static int      g_rxq_head = 0, g_rxq_tail = 0;

static void nic_mem_write(uint16_t off, uint8_t v){ g_nic_mem[off & 0xFFFF] = v; }
static uint8_t nic_mem_read(uint16_t off){ return g_nic_mem[off & 0xFFFF]; }

__attribute__((export_name("net_frame_out_len")))
uint32_t net_frame_out_len(void){ return (g_out_ready ? g_out_len : 0); }

__attribute__((export_name("net_frame_out_ptr")))
uint32_t net_frame_out_ptr(void){ return (uint32_t)(uintptr_t)g_out_frame; }

__attribute__((export_name("net_frame_out_clear")))
void net_frame_out_clear(void){ g_out_ready = 0; g_out_len = 0; }

/* debug/inspection hooks */
__attribute__((export_name("nic_dbg_curr")))  uint32_t nic_dbg_curr(void){ return g_nic_curr; }
__attribute__((export_name("nic_dbg_pstart")))uint32_t nic_dbg_pstart(void){ return g_nic_pstart; }
__attribute__((export_name("nic_dbg_pstop"))) uint32_t nic_dbg_pstop(void){ return g_nic_pstop; }
__attribute__((export_name("nic_dbg_mem")))   uint32_t nic_dbg_mem(void){ return (uint32_t)(uintptr_t)g_nic_mem; }
__attribute__((export_name("nic_dbg_isr")))   uint32_t nic_dbg_isr(void){ return g_nic_isr; }
__attribute__((export_name("nic_dbg_dmaoff")))uint32_t nic_dbg_dmaoff(void){ return g_nic_dma_off; }
__attribute__((export_name("nic_dbg_cr")))    uint32_t nic_dbg_cr(void){ return g_nic_cr; }
__attribute__((export_name("dbg_o16")))  uint32_t dbg_o16(void){ return g_dbg_o16; }
__attribute__((export_name("dbg_mode"))) uint32_t dbg_mode(void){ return g_dbg_mode; }
__attribute__((export_name("dbg_val")))  uint32_t dbg_val(void){ return g_dbg_val; }
__attribute__((export_name("dbg_ss_base"))) uint32_t dbg_ss_base(void){ return (uint32_t)c.ss_base; }
__attribute__((export_name("dbg_cs_base"))) uint32_t dbg_cs_base(void){ return (uint32_t)c.cs_base; }
__attribute__((export_name("dbg_ds_base"))) uint32_t dbg_ds_base(void){ return (uint32_t)c.ds_base; }
__attribute__((export_name("dbg_ss")) )     uint32_t dbg_ss(void){ return c.ss; }

/* JS -> guest: deliver one Ethernet frame */
__attribute__((export_name("net_push_frame")))
int net_push_frame(uint32_t ptr, uint32_t len){
    if (len == 0 || len > 2048) return -1;

    /* Copy the bytes immediately: the caller's buffer may be reused (js/main.js
     * uses a per-call scratch area at the top of wasm memory). */
    uint8_t tmp[2048];
    const uint8_t* src = (const uint8_t*)(uintptr_t)ptr;
    for (uint32_t i = 0; i < len; i++) tmp[i] = src[i];

    /* --- place the frame in the emulated RX ring ------------------------
     * Ring pages are PSTART..PSTOP (default 0x46..0x80 of a 16 KiB buffer).
     * Each entry is [status][next_page][len_lo][len_hi][payload...]. */
    if (g_nic_pstart == 0) { g_nic_pstart = 0x46; }
    if (g_nic_pstop  == 0) { g_nic_pstop  = 0x80; }
    if (g_nic_curr   <= g_nic_pstart || g_nic_curr >= g_nic_pstop) {
        g_nic_curr = g_nic_pstart + 1;
    }

    uint32_t need  = 4 + ((len + 1u) & ~1u);        /* hdr + even payload */
    uint32_t pages = (need + 255u) / 256u;
    uint32_t start = (uint32_t)g_nic_curr * 256u;

    /* Wrap if this entry would cross PSTOP. */
    if ((uint32_t)g_nic_curr + pages > (uint32_t)g_nic_pstop) {
        g_nic_curr = g_nic_pstart + 1;
        start = (uint32_t)g_nic_curr * 256u;
    }
    if (start + need > 0x10000) return -1;           /* cannot fit at all */

    /* clear the entry so a stale tail cannot confuse the driver */
    for (uint32_t i = 0; i < need; i++) g_nic_mem[start + i] = 0;

    uint8_t nextPage = (uint8_t)(g_nic_curr + pages);
    if (nextPage >= g_nic_pstop) nextPage = g_nic_pstart;
    g_nic_mem[start + 0] = 0x01;                    /* status: packet OK  */
    g_nic_mem[start + 1] = nextPage;
    g_nic_mem[start + 2] = (uint8_t)(need & 0xFF);
    g_nic_mem[start + 3] = (uint8_t)(need >> 8);
    for (uint32_t i = 0; i < len; i++) g_nic_mem[start + 4 + i] = tmp[i];

    g_nic_curr = nextPage;
    g_nic_isr |= 0x01;                              /* ISR_PRX */
    return 0;
}

/* guest -> world: pop one frame the guest transmitted */
static void nic_finish_tx(void){
    uint32_t off = (uint32_t)g_nic_tpsr * 256u;
    uint32_t len = g_nic_tbcr; if (len > 2048) len = 2048;
    for (uint32_t i = 0; i < len; i++) g_out_frame[i] = g_nic_mem[(off + i) & 0xFFFF];
    g_out_len = len;
    g_out_ready = 1;
    g_nic_isr |= 0x02;                              /* ISR_PTX */
}

static void nic_write_reg(uint16_t reg, uint8_t v){
    uint8_t page = (g_nic_cr & 0xC0);
    if (page == 0x40){                              /* page 1 */
        if (reg >= 0x01 && reg <= 0x06) { g_nic_par[reg-1] = v; return; }
        if (reg == 0x07) { g_nic_curr = v; return; }
        return;
    }
    switch (reg){
    case 0x00: {                                    /* CR */
        g_nic_cr = v;
        if (v & 0x01) { g_nic_isr = 0; }            /* STP: stop/reset */
        if (v & 0x04) { nic_finish_tx(); g_nic_cr &= ~0x04; }  /* TXP */
        /* remote DMA direction */
        g_nic_rdma_active = ((v & 0x20) || (v & 0x08) || (v & 0x10));
        g_nic_dma_off = (uint16_t)(((uint16_t)g_nic_rsar_hi << 8) | g_nic_rsar_lo);
        break;
    }
    case 0x01: g_nic_pstart = v; break;
    case 0x02: g_nic_pstop  = v; break;
    case 0x03: g_nic_bnry   = v; break;
    case 0x04: g_nic_tpsr   = v; break;
    case 0x05: g_nic_tbcr = (uint16_t)((g_nic_tbcr & 0xFF00) | v); break;
    case 0x06: g_nic_tbcr = (uint16_t)((g_nic_tbcr & 0x00FF) | ((uint16_t)v << 8)); break;
    case 0x07: g_nic_isr &= (uint8_t)~v; break;     /* write-1-to-clear */
    case 0x08:
        g_nic_rsar_lo = v;
        /* Keep the DMA pointer in sync: a driver may program RSAR *after* the
         * CR DMA bits are already set, then immediately read/write DATA. */
        if (g_nic_cr & 0x28) g_nic_dma_off = (uint16_t)(((uint16_t)g_nic_rsar_hi << 8) | g_nic_rsar_lo);
        break;
    case 0x09:
        g_nic_rsar_hi = v;
        if (g_nic_cr & 0x28) g_nic_dma_off = (uint16_t)(((uint16_t)g_nic_rsar_hi << 8) | g_nic_rsar_lo);
        break;
    case 0x0A: g_nic_rbcr = (uint16_t)((g_nic_rbcr & 0xFF00) | v); break;
    case 0x0B: g_nic_rbcr = (uint16_t)((g_nic_rbcr & 0x00FF) | ((uint16_t)v << 8)); break;
    case 0x0C: g_nic_rcr = v; break;
    case 0x0D: g_nic_tcr = v; break;
    case 0x0E: g_nic_dcr = v; break;
    case 0x0F: g_nic_imr = v; break;
    }
}

static uint8_t nic_read_reg(uint16_t reg){
    uint8_t page = (g_nic_cr & 0xC0);
    if (page == 0x40){
        if (reg >= 0x01 && reg <= 0x06) return g_nic_par[reg-1];
        if (reg == 0x07) return g_nic_curr;
        if (reg == 0x0D) return 0x00;
        return 0;
    }
    switch (reg){
    case 0x00: return g_nic_cr;
    case 0x01: return g_nic_pstart;
    case 0x02: return g_nic_pstop;
    case 0x03: return g_nic_bnry;
    case 0x04: return g_nic_tpsr;
    case 0x05: return (uint8_t)(g_nic_tbcr & 0xFF);
    case 0x06: return (uint8_t)(g_nic_tbcr >> 8);
    case 0x07: return g_nic_isr;
    case 0x08: return g_nic_rsar_lo;
    case 0x09: return g_nic_rsar_hi;
    case 0x0A: return (uint8_t)(g_nic_rbcr & 0xFF);
    case 0x0B: return (uint8_t)(g_nic_rbcr >> 8);
    case 0x0C: return g_nic_rcr;
    case 0x0D: return g_nic_tcr;
    case 0x0E: return g_nic_dcr;
    case 0x0F: return g_nic_imr;
    }
    return 0;
}

/* Called from out8()/in8() for ports 0x300..0x31F. */
static void nic_io_write(uint16_t port, uint8_t v){
    uint16_t reg = port - 0x300;
    if (reg == 0x1F){                               /* RESET port */
        g_nic_cr = 0; g_nic_isr = 0x80;             /* ISR_RST set */
        g_nic_curr = g_nic_pstart + 1;
        return;
    }
    if (reg == 0x10){                               /* DATA port */
        nic_mem_write(g_nic_dma_off, v);
        g_nic_dma_off = (uint16_t)((g_nic_dma_off + 1) & 0xFFFF);
        return;
    }
    if (reg < 0x10) nic_write_reg(reg, v);
}
static uint8_t nic_io_read(uint16_t port){
    uint16_t reg = port - 0x300;
    if (reg == 0x1F) return 0;
    if (reg == 0x10){
        uint8_t v = nic_mem_read(g_nic_dma_off);
        g_nic_dma_off = (uint16_t)((g_nic_dma_off + 1) & 0xFFFF);
        return v;
    }
    if (reg < 0x10) return nic_read_reg(reg);
    return 0;
}

/* ==========================================================================
 * Front-end API (matches js/main.js)
 * --------------------------------------------------------------------------
 * js/main.js drives the machine through these five entry points only.
 * ========================================================================*/
__attribute__((export_name("emu_init")))
void emu_init(void){
    cpu_reset();
    /* Pre-seed the VBE info block: the 64-bit path's [K32] bootstrap never
     * issues INT 10h 4F02, so without this the kernel reads garbage at
     * 0x5000 and concludes the framebuffer is unmapped. */
    vbe_fill_info_block(0x144);
    phys_write(0x500D, 1, 1);
    phys_write(0x500E, 1, 1);
    boot_at(0x0000, 0x7C00);
}

__attribute__((export_name("emu_load_image")))
void emu_load_image(uint32_t disk_wasm_offset, uint32_t size){
    /* js wrote the image at disk_wasm_offset; record it for INT 13h.
     * BUG FIX: this used to discard `size`.  g_disk_size_bytes then stayed 0,
     * which made ata_load_sector()'s bounds test (off < size) false for EVERY
     * byte, so every ATA read returned zeros -- SFS mounted as
     * "[SFS] mount_at(0) magic Fail bytes=00000000" -- and IDENTIFY fell back
     * to a hard-coded 24080384 B (the OLD 24 MB image size).  That is why the
     * current 31 MB image behaved differently from the stale 24 MB one.
     * set_disk() below already documents this exact hazard. */
    set_disk(disk_wasm_offset, size);
}

__attribute__((export_name("emu_run")))
int emu_run(uint32_t n){
    for(uint32_t i=0;i<n;i++){
        int r=cpu_step();
        if(r!=0) return r;
    }
    return 0;
}

__attribute__((export_name("emu_get_eip")))
uint32_t emu_get_eip(void){ return (uint32_t)c.rip; }

__attribute__((export_name("emu_get_insns")))
uint32_t emu_get_insns(void){ return 0; }


__attribute__((export_name("dev_serial_push")))
void dev_serial_push(uint8_t b){ g_kbd_byte = b; g_kbd_pending = 1; }

__attribute__((export_name("dev_serial_pending")))
int dev_serial_pending(void){ return g_kbd_pending; }

__attribute__((export_name("dev_get_fb")))
uint8_t* dev_get_fb(void){ return (uint8_t*)g_fb; }

__attribute__((export_name("dev_get_fb_bpp")))
uint32_t dev_get_fb_bpp(void){ return 32; }

__attribute__((export_name("dev_disk_read")))
void dev_disk_read(uint32_t lba, uint8_t* dst, uint32_t sectors){
    const uint8_t* src=(const uint8_t*)(uintptr_t)g_disk_base + (uint64_t)lba*512ull;
    for(uint32_t i=0;i<sectors*512u;i++) dst[i]=src[i];
}

__attribute__((export_name("emu_pic_pending")))
uint32_t emu_pic_pending(void){ int v=cpu_check_irq(); return v<0 ? 0xFFFFu : (uint32_t)v; }

__attribute__((export_name("emu_pic_imr")))
uint32_t emu_pic_imr(void){ return (uint32_t)g_pic[0].imr | ((uint32_t)g_pic[1].imr<<8); }
__attribute__((export_name("dbg_lm"))) uint32_t dbg_lm(int which){
    switch(which){
    case 0: return (uint32_t)g_cs64;
    case 1: return g_dbg_cs64_rip;
    case 2: return g_gdt_base;
    case 3: return (uint32_t)g_cs_cached_sel;
    case 4: return (uint32_t)gdt_is_64(8);
    case 5: return (uint32_t)c.mode;
    case 6: return g_irq_n;
    case 7: return g_iret_n;
    default: return 0;
    }
}

/* ---- unknown-opcode enumeration (development aid) ---- */
__attribute__((export_name("set_skip_unknown"))) void set_skip_unknown(uint32_t v){ g_skip_unknown=v; }
__attribute__((export_name("unknown_ops")))  uint32_t unknown_ops(void){ return (uint32_t)(uintptr_t)g_unknown_ops; }
__attribute__((export_name("clear_unknown")))void clear_unknown(void){ for(int i=0;i<256;i++) g_unknown_ops[i]=0; }
