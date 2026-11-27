/* cpu_min.c - minimal x86 interpreter: REAL16 -> PROT32, enough to boot NexOS
 * Independently implemented by lead as a vertical slice to validate the chain.
 * The full cpu.c (by kernel-architect) will supersede this.
 */
#include <stdint.h>

/* dev.c owns the authoritative memset/memcpy; mark these weak so linking
 * cpu.c alone OR together with dev.c both succeed. */
__attribute__((weak)) void* memset(void* d, int v, unsigned long n){
    unsigned char* p=(unsigned char*)d;
    while(n--) *p++=(unsigned char)v;
    return d;
}
__attribute__((weak)) void* memcpy(void* d, const void* s, unsigned long n){
    unsigned char* p=(unsigned char*)d; const unsigned char* q=(const unsigned char*)s;
    while(n--) *p++=*q++;
    return d;
}

/* ---- guest memory lives in dev.c (it also owns the device side) --------
 * Per ARCHITECTURE.md, dev.c owns the physical memory model so the frame
 * buffer shadow and the RAM array live in one place.  cpu.c only reaches
 * memory through phys_read/phys_write/phys_ptr. */
extern uint64_t phys_read(uint64_t addr, int size);
extern void     phys_write(uint64_t addr, int size, uint64_t val);
extern uint8_t* phys_ptr(uint64_t addr);
extern uint8_t* dev_get_fb(void);
extern uint32_t dev_get_fb_w(void);
extern uint32_t dev_get_fb_h(void);
extern void     dev_disk_read(uint32_t lba, uint8_t* dst, uint32_t sectors);
extern void     dev_serial_push(uint8_t b);
extern int      dev_serial_pop(void);


/* ---- CPU state ---- */
typedef struct {
    uint64_t r[16];      /* rax..r15 */
    uint64_t rip;
    uint64_t rflags;
    uint32_t cr0, cr3, cr4;
    uint64_t efer;
    uint16_t cs, ds, es, fs, gs, ss;
    uint32_t cs_base, ds_base, ss_base, es_base;
    uint32_t cs_lim,  ds_lim,  ss_lim;
    /* LGDT target. Descriptors are read lazily through phys_read() when a
     * selector is loaded, so only base+limit need to be kept. */
    uint32_t gdt_base, gdt_lim;
    int      mode;       /* 0=real16 1=prot32 2=long64 */
    int      halted;
} CPU;
static CPU c;
static uint32_t g_bad_op, g_bad_eip;
__attribute__((export_name("last_bad_op")))   uint32_t last_bad_op(void){ return g_bad_op; }
__attribute__((export_name("last_bad_eip")))  uint32_t last_bad_eip(void){ return g_bad_eip; }

/* Where the disk image lives in guest RAM (JS writes it before boot). */
static uint32_t g_disk_base=0x100000u;
__attribute__((export_name("set_disk_base"))) void set_disk_base(uint32_t a){ g_disk_base=a; }
__attribute__((export_name("get_disk_base"))) uint32_t get_disk_base(void){ return g_disk_base; }

/* segment base for real mode: seg<<4 */
static uint64_t seg_base16(uint16_t s){ return (uint64_t)s << 4; }
static uint64_t cur_cs_base(void){ return c.mode==0 ? seg_base16(c.cs) : c.cs_base; }
static uint64_t cur_ds_base(void){ return c.mode==0 ? seg_base16(c.ds) : c.ds_base; }
static uint64_t cur_ss_base(void){ return c.mode==0 ? seg_base16(c.ss) : c.ss_base; }
/* BUG FIX: the ES base used to fall back to ds_base, so every ES-relative
 * access silently used the DS descriptor.  Harmless while both are flat and
 * based at 0, wrong as soon as a real GDT is loaded. */
static uint64_t cur_es_base(void){ return c.mode==0 ? seg_base16(c.es) : c.es_base; }

/* Decode the GDT descriptor for a selector into base/limit.
 * Returns 0 on success, -1 when LGDT has not run or the index is past the
 * table limit.  G=1 scales the limit to 4 KiB granularity. */
static int gdt_load_desc(uint16_t sel, uint32_t* out_base, uint32_t* out_lim){
    uint32_t idx = (sel >> 3) & 0x1FFF;
    if (c.gdt_base == 0) return -1;
    if ((idx + 1) * 8u > c.gdt_lim) return -1;
    uint64_t a = (uint64_t)c.gdt_base + (uint64_t)idx * 8ull;
    uint32_t lo = (uint32_t)phys_read(a, 4);
    uint32_t hi = (uint32_t)phys_read(a + 4, 4);
    *out_base = ((lo >> 16) & 0xFFFFu) | ((hi & 0xFFu) << 16) | ((hi >> 16) << 16);
    uint32_t l  = (lo & 0xFFFFu) | ((hi & 0x000F0000u) << 16);
    if (hi & 0x8000u) l = (l << 12) | 0xFFFu;
    *out_lim = l;
    return 0;
}

/* Resolve a selector and cache its base/limit for the current mode. */
static void seg_refresh(int sreg, uint16_t sel){
    uint32_t nb = 0, nl = 0;
    if (c.mode == 0) { nb = (uint32_t)seg_base16(sel); nl = 0xFFFFu; }
    else if (gdt_load_desc(sel, &nb, &nl) != 0) { nb = 0; nl = 0xFFFFFFFFu; }
    switch (sreg) {
    case 0: c.es_base = nb; break;
    case 1: c.cs_base = nb; c.cs_lim = nl; break;
    case 2: c.ss_base = nb; c.ss_lim = nl; break;
    case 3: c.ds_base = nb; break;
    default: break;
    }
}

/* ---- memory accessors (implemented in dev.c) --------------------------
 * cpu.c does NOT own guest memory.  Every access goes through dev.c so the
 * RAM array, the LFB shadow and the device decode stay in one place. */

/* ---- exports for JS ---- */
__attribute__((export_name("fb_w")))       uint32_t fb_w(void){ return dev_get_fb_w(); }
__attribute__((export_name("fb_h")))       uint32_t fb_h(void){ return dev_get_fb_h(); }
__attribute__((export_name("cpu_halted"))) uint32_t cpu_halted(void){ return c.halted; }
__attribute__((export_name("cpu_mode")))   uint32_t cpu_mode(void){ return c.mode; }
__attribute__((export_name("cpu_eip")))    uint32_t cpu_eip(void){ return (uint32_t)c.rip; }
__attribute__((export_name("cpu_get_eip"))) uint32_t cpu_get_eip(void){ return (uint32_t)c.rip; }
__attribute__((export_name("cpu_insn_count"))) uint32_t cpu_insn_count(void){ return 0; }
__attribute__((export_name("cpu_reset")))  void cpu_reset(void){
    for(int i=0;i<16;i++) c.r[i]=0;
    c.rip=0; c.rflags=0x2; c.cr0=0; c.cr3=0; c.cr4=0; c.efer=0;
    c.cs=0; c.ds=0; c.es=0; c.fs=0; c.gs=0; c.ss=0;
    c.cs_base=0;c.ds_base=0;c.ss_base=0;c.es_base=0;c.gdt_base=0;c.gdt_lim=0;
    c.cs_lim=0xFFFF;c.ds_lim=0xFFFF;c.ss_lim=0xFFFF;
    c.mode=0; c.halted=0;
}
/* Place the disk image at a guest physical address */
__attribute__((export_name("load_image"))) void load_image(uint32_t addr, uint32_t size){
    (void)addr; (void)size;   /* dev.c owns RAM; JS writes via mem_base */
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
#define F_IF 0x0200
#define F_DF 0x0400
static void set_flag(uint32_t f,int on){ if(on) c.rflags|=f; else c.rflags&=~((uint64_t)f); }
static int  get_flag(uint32_t f){ return (c.rflags&f)?1:0; }

/* ---- serial output hook (JS polls) ---- */
static char g_serial[1<<16];
static uint32_t g_ser_head, g_ser_tail;
static void serial_out(uint8_t b){
    dev_serial_push(b);   /* authoritative ring in dev.c */
    uint32_t n=(g_ser_head+1)&0xFFFF;
    if(n!=g_ser_tail){ g_serial[g_ser_head]=(char)b; g_ser_head=n; }
}
__attribute__((export_name("serial_pop"))) int serial_pop(void){
    if(g_ser_head==g_ser_tail) return -1;
    int ch=(uint8_t)g_serial[g_ser_tail];
    g_ser_tail=(g_ser_tail+1)&0xFFFF;
    return ch;
}

/* ---- video: write text to framebuffer (for INT 10h teletype) ---- */
static int g_cur_x=0, g_cur_y=0;
static void fb_putc(char ch){
    uint32_t FW=dev_get_fb_w(), FH=dev_get_fb_h();
    if(ch=='\n'){ g_cur_x=0; g_cur_y++; if(g_cur_y>=(int)(FH/16)) g_cur_y=0; return; }
    if(ch=='\r'){ g_cur_x=0; return; }
    /* draw 8x16 cell: simple bright pixel block so text is visible */
    for(int y=0;y<16;y++) for(int x=0;x<8;x++){
        int px=g_cur_x*8+x, py=g_cur_y*16+y;
        if(px<(int)FW&&py<(int)FH){
            uint32_t* fb=(uint32_t*)dev_get_fb();
            fb[py*FW+px] = ((ch>>(x&7))&1) ? 0x00FFFFFF : 0x00000000;
        }
    }
    g_cur_x++;
    if(g_cur_x>=(int)(FW/8)){ g_cur_x=0; g_cur_y++; }
}

/* ---- minimal port I/O ---- */
static void out8(uint16_t port, uint8_t v){
    if(port==0x3F8){ serial_out(v); fb_putc((char)v); }
    else if(port==0x3FD){} /* LSR write: ignore */
}
static uint8_t in8(uint16_t port){
    if(port==0x3FD) return 0x60;   /* THR empty | TEMT: never block */
    if(port==0x3F8) return 0;
    return 0xFF;
}

/* MODRM/SIB decoder for 16-bit and 32-bit addressing */
typedef struct { int is_reg; int reg; uint64_t addr; int seg_base; } Operand;
static Operand decode_rm(int mod,int rm,int is16){
    Operand o={0,0,0,0};
    if(mod==3){ o.is_reg=1; o.reg=rm; return o; }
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
        /* 32-bit modrm+sib - minimal */
        if(rm==4){ /* SIB */ (void)fetch8(); }
        if(mod==0&&rm==5){ ea=fetch32(); }
        else {
            static const int base_reg[8]={0,3,1,2,6,7,5,4};
            ea=(uint32_t)c.r[base_reg[rm]];
            if(mod==1) ea+=(int8_t)fetch8();
            else if(mod==2) ea+=fetch32();
        }
        o.addr=ea; o.seg_base=(int)cur_ds_base();
    }
    return o;
}

static uint64_t get_rm_val(Operand*o,int size){
    if(o->is_reg) return c.r[o->reg%16] & (size==1?0xFF:(size==2?0xFFFF:0xFFFFFFFFull));
    return phys_read((uint64_t)o->seg_base+o->addr,size);
}
static void set_rm_val(Operand*o,int size,uint64_t v){
    if(o->is_reg){
        uint64_t mask = size==1?0xFFull:(size==2?0xFFFFull:0xFFFFFFFFull);
        c.r[o->reg%16]=(c.r[o->reg%16]&~mask)|(v&mask);
    } else phys_write((uint64_t)o->seg_base+o->addr,size,v);
}

/* ---- BIOS interrupts ---- */
static void bios_int(uint8_t n){
    if(n==0x10){
        uint8_t ah=(uint8_t)(AX>>8);
        if(ah==0x0E){
            char ch=(char)(AX&0xFF);
            fb_putc(ch);
            serial_out((uint8_t)ch);   /* teletype must ALSO reach the serial log */
        }
    } else if(n==0x13){
        uint8_t ah=(uint8_t)(AX>>8);
        if(ah==0x42){ /* extended read via DAP at DS:SI */
            uint64_t dap=cur_ds_base()+SI;
            uint16_t cnt=(uint16_t)phys_read(dap+2,2);
            uint16_t off=(uint16_t)phys_read(dap+4,2);
            uint16_t seg=(uint16_t)phys_read(dap+6,2);
            uint32_t lba=(uint32_t)phys_read(dap+8,4);
            uint64_t dst=(uint64_t)(seg<<4)+off;
            /* Use dev.c's authoritative disk model (it owns the image pointer).
             * Returns physically-correct wasm pointer for the destination. */
            uint8_t* p=phys_ptr(dst);
            if(p) dev_disk_read(lba, p, cnt);
            set_ax(0x0000);          /* AH=0 success */
            set_flag(F_CF,0);        /* caller does 'jb error' -- must clear */
        } else if(ah==0x02){
            /* CHS read: derive LBA from CHS (16 heads, 63 spt) */
            uint16_t cx=(uint16_t)(c.r[1]&0xFFFF);
            uint16_t dxr=(uint16_t)(c.r[2]&0xFFFF);
            uint8_t cl=(uint8_t)(cx&0xFF), chh=(uint8_t)((cx>>8)&0xFF);
            uint8_t head=(uint8_t)((dxr>>8)&0xFF);
            uint8_t sect=(uint8_t)(cl&0x3F);
            uint8_t count=(uint8_t)(c.r[0]&0xFF);
            uint32_t lba=((uint32_t)chh*16u+(uint32_t)head)*63u + (sect?sect-1:0);
            uint16_t bxv=(uint16_t)(c.r[3]&0xFFFF);
            uint64_t dst=(uint64_t)(cur_es_base()<<4)+bxv;
            uint8_t* p=phys_ptr(dst);
            if(p) dev_disk_read(lba, p, count);
            set_ax(0x0000);
            set_flag(F_CF,0);
        } else {
            set_ax(0x0100);          /* unsupported */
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
    if(c.halted) return 1;
    uint8_t op=fetch8();

    /* prefixes */
    int p66=0, p67=0;
    while(op==0x66||op==0x67||op==0xF2||op==0xF3||op==0x2E||op==0x3E){
        if(op==0x66) p66=1;
        if(op==0x67) p67=1;
        op=fetch8();
    }

    /* 0x66/0x67 TOGGLE the default size for the current mode:
     *   real-16 mode: default 16-bit, 0x66 => 32-bit
     *   32-bit mode : default 32-bit, 0x66 => 16-bit  */
    int def16 = (c.mode==0);
    int o16 = p66 ? !def16 : def16;
    int a16 = p67 ? !def16 : def16;
    int osz = o16?2:4;

    switch(op){
    /* --- hlt/cli/sti/nop --- */
    case 0xF4: c.halted=1; return 1;
    case 0xFA: set_flag(F_IF,0); return 0;
    case 0xFB: set_flag(F_IF,1); return 0;
    case 0x90: return 0;
    case 0xFC: set_flag(F_DF,0); return 0;
    case 0xFD: set_flag(F_DF,1); return 0;

    /* --- int n --- */
    case 0xCD: { uint8_t n=fetch8(); bios_int(n); return 0; }

    /* --- push/pop --- */
    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57: {
        int r=op-0x50;
        uint64_t sp=cur_ss_base()+ (SP & (o16?0xFFFF:0xFFFFFFFF));
        if(o16){ sp=(sp-2)&0xFFFF; sp=cur_ss_base()+sp; phys_write(sp,2,c.r[r]&0xFFFF); set_sp((uint16_t)sp);}
        else { sp=(sp-4)&0xFFFFFFFF; sp=cur_ss_base()+sp; phys_write(sp,4,c.r[r]&0xFFFFFFFF); c.r[4]=sp; }
        return 0;
    }
    case 0x58: case 0x59: case 0x5A: case 0x5B:
    case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
        int r=op-0x58;
        if(o16){ uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); sp+=2; set_sp(sp); c.r[r]=(c.r[r]&0xFFFFFFFFFFFF0000ull)|v; }
        else { uint32_t sp=(uint32_t)c.r[4]; uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4); sp+=4; c.r[4]=sp; c.r[r]=(c.r[r]&0xFFFFFFFF00000000ull)|v; }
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
        int r=op-0xB8;
        if(o16){ uint16_t v=fetch16(); c.r[r]=(c.r[r]&0xFFFFFFFFFFFF0000ull)|v; }
        else    { uint32_t v=fetch32(); c.r[r]=(c.r[r]&0xFFFFFFFF00000000ull)|v; }
        return 0;
    }

    /* --- mov rm,r / mov r,rm (0x88-0x8B) --- */
    case 0x88: case 0x89: case 0x8A: case 0x8B: {
        int sz = (op==0x88||op==0x8A)?1:osz;
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(modrm>>3)&7, rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        if(op==0x88||op==0x89) set_rm_val(&o,sz,c.r[reg]);
        else c.r[reg]=(c.r[reg]&~(sz==1?0xFFull:(sz==2?0xFFFFull:0xFFFFFFFFull)))|(get_rm_val(&o,sz)&(sz==1?0xFFull:(sz==2?0xFFFFull:0xFFFFFFFFull)));
        return 0;
    }

    /* --- jmp short/near --- */
    case 0xEB: { int8_t d=(int8_t)fetch8(); c.rip += d; return 0; }
    case 0xE9: { if(o16){int16_t d=(int16_t)fetch16(); c.rip+=d;} else {int32_t d=(int32_t)fetch32(); c.rip+=d;} return 0; }
    case 0xEA: {
        /* jmp far, 16-bit offset form.
         * NOTE ON WIDTH: stage2 reaches protected mode with NASM BITS 16
         * "jmp CODE_SEG:init_pm", which assembles to EA imm16:sel16 (see
         * stage2.asm:536-548).  mov CR0 flips this emulator into prot mode
         * eagerly, so o16 is NOT a reliable guide at that transition --
         * taking a 32-bit offset there swallows the selector and corrupts CS.
         * (An earlier revision of this fix did exactly that; reverted.) */
        uint16_t off = fetch16();
        uint16_t seg = fetch16();
        c.rip = off; c.cs = seg;
        seg_refresh(1, seg);   /* CS base MUST be re-read from the GDT here */
        return 0; }

    /* --- jcc --- */
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B:
    case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        int cc=op-0x70; int8_t d=(int8_t)fetch8();
        int take=0;
        switch(cc){
        case 0x0: take=get_flag(F_CF)==0; break;             /* JO */
        case 0x1: take=get_flag(F_CF)!=0; break;             /* JNO */
        case 0x2: take=get_flag(F_CF); break;                /* JB */
        case 0x3: take=get_flag(F_CF)==0; break;             /* JAE */
        case 0x4: take=get_flag(F_ZF); break;                /* JE */
        case 0x5: take=get_flag(F_ZF)==0; break;             /* JNE */
        case 0x6: take=get_flag(F_CF)||get_flag(F_ZF); break;/* JBE */
        case 0x7: take=!(get_flag(F_CF)||get_flag(F_ZF)); break;
        case 0xC: take=0; break;                              /* JL: simplified */
        case 0xD: take=1; break;
        case 0xE: take=get_flag(F_ZF); break;
        case 0xF: take=get_flag(F_ZF)==0; break;
        }
        if(take) c.rip+=d;
        return 0;
    }

    /* --- xor r,r (31 /r) 和 add/sub/cmp 基础 --- */
    case 0x31: case 0x33: case 0x29: case 0x2B: case 0x39: case 0x3B:
    case 0x01: case 0x03: case 0x09: case 0x0B: case 0x21: case 0x23:
    case 0x85: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, reg=(modrm>>3)&7, rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint64_t a=get_rm_val(&o,osz);
        uint64_t b=c.r[reg]&(osz==2?0xFFFFull:0xFFFFFFFFull);
        uint64_t r=0;
        switch(op){
        case 0x31: case 0x33: r=a^b; set_flag(F_CF,0); set_flag(F_ZF,(r&(osz==2?0xFFFF:0xFFFFFFFFull))==0); break;
        case 0x09: case 0x0B: r=a|b; set_flag(F_CF,0); set_flag(F_ZF,(r&(osz==2?0xFFFF:0xFFFFFFFFull))==0); break;
        case 0x21: case 0x23: r=a&b; set_flag(F_CF,0); set_flag(F_ZF,(r&(osz==2?0xFFFF:0xFFFFFFFFull))==0); break;
        case 0x01: case 0x03: r=a+b; break;
        case 0x29: case 0x2B: r=a-b; break;
        case 0x39: case 0x3B: r=a-b; set_flag(F_ZF,(r&(osz==2?0xFFFF:0xFFFFFFFFull))==0); return 0;
        case 0x85: r=a&b; set_flag(F_ZF,(r&(osz==2?0xFFFF:0xFFFFFFFFull))==0); break;
        }
        if(op==0x01||op==0x03||op==0x09||op==0x0B||op==0x21||op==0x23) set_rm_val(&o,osz,r);
        else set_rm_val(&o,osz,r);   /* 0x29/0x31 等也写回 rm */
        return 0;
    }

    /* --- in/out --- */
    case 0xE4: { uint8_t p=fetch8(); set_ax((AX&0xFF00)|in8(p)); return 0; }
    case 0xE6: { uint8_t p=fetch8(); out8(p,(uint8_t)(AX&0xFF)); return 0; }
    case 0xEC: { set_ax((AX&0xFF00)|in8(DX)); return 0; }
    case 0xEE: { out8(DX,(uint8_t)(AX&0xFF)); return 0; }

    /* --- lgdt / lidt --- */
    case 0x0F: {
        uint8_t op2=fetch8();
        /* --- near conditional jumps 0F 80..8F --- */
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
            int mod=modrm>>6, reg=(modrm>>3)&7, rm=modrm&7;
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
            int mod=modrm>>6, reg=(modrm>>3)&7, rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            uint64_t a=get_rm_val(&o,osz);
            uint64_t b=c.r[reg]&(osz==2?0xFFFFull:0xFFFFFFFFull);
            c.r[reg]=(b*a)&(osz==2?0xFFFFull:0xFFFFFFFFull);
            return 0;
        }
        /* --- 0F B0 = cmpxchg (atomic; treat as cmp+conditional store) --- */
        if(op2==0xB0 || op2==0xB1){
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(modrm>>3)&7, rm=modrm&7;
            Operand o=decode_rm(mod,rm,a16);
            uint64_t a=get_rm_val(&o,op2==0xB0?1:osz);
            uint64_t acc=c.r[0]&(op2==0xB0?0xFFull:(osz==2?0xFFFFull:0xFFFFFFFFull));
            if(a==acc){ set_flag(F_ZF,1); set_rm_val(&o,op2==0xB0?1:osz,c.r[reg]); }
            else { set_flag(F_ZF,0); c.r[0]=(c.r[0]&~(op2==0xB0?0xFFull:0xFFFFFFFFull))|a; }
            return 0;
        }
        /* --- 0F 31 rdtsc --- */
        if(op2==0x31){ c.r[0]=(c.r[0]&0xFFFFFFFF00000000ull)|0x12345678; c.r[2]=(c.r[2]&0xFFFFFFFF00000000ull)|0x9ABCDEF0; return 0; }
        /* --- 0F A2 cpuid (also reachable here) --- */
        if(op2==0xA2){
            uint32_t leaf=(uint32_t)c.r[0], sub=(uint32_t)c.r[1], a=0,b=0,cc=0,d=0;
            if(leaf==0){ a=0x0D; b=0x68747541; d=0x69746E65; cc=0x444D4163; }
            else if(leaf==1){ a=0x000206F1; b=0x00000800; cc=0x00802001; d=0x178BFBFF; }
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
        if(op2==0x01){ /* lgdt/lidt/mov cr */
            uint8_t modrm=fetch8();
            int mod=modrm>>6, reg=(modrm>>3)&7, rm=modrm&7;
            if(reg==2||reg==3){ /* lgdt/lidt */
                Operand o=decode_rm(mod,rm,a16);
                uint64_t a=(uint64_t)o.seg_base+o.addr;
                uint16_t lim=(uint16_t)phys_read(a,2);
                uint32_t base=(uint32_t)phys_read(a+2,4);
                /* BUG FIX: LGDT was parsed and thrown away, so protected mode
                 * had no descriptor table and every segment base stayed at its
                 * real-mode value.  Store it; descriptors are decoded lazily by
                 * gdt_load_desc() when a selector is loaded. */
                if (reg == 2) { c.gdt_base = base; c.gdt_lim = lim; }
                /* lidt (reg==3): no asynchronous interrupts are delivered here
                 * and INT is handled directly, so the table is not consulted. */
                (void)lim;(void)base;
                return 0;
            }
            if(reg==0){ /* sldt */ }
            return 0;
        }
        if(op2==0x20){ /* mov r,cr */ uint8_t modrm=fetch8(); int reg=(modrm>>3)&7; int cr=modrm&7; if(cr==0) c.r[reg]=c.cr0; return 0; }
        if(op2==0x22){ /* mov cr,r */ uint8_t modrm=fetch8(); int reg=(modrm>>3)&7; int cr=modrm&7; if(cr==0){c.cr0=(uint32_t)c.r[reg]; if(c.cr0&1) c.mode=1;} return 0; }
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
        int mod=modrm>>6, sreg=(modrm>>3)&7, rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        uint16_t sel=(uint16_t)get_rm_val(&o,2);
        switch(sreg){
        case 0: c.es=sel; break;
        case 1: c.cs=sel; break;
        case 2: c.ss=sel; break;
        case 3: c.ds=sel; break;
        case 4: c.fs=sel; break;
        case 5: c.gs=sel; break;
        }
        /* BUG FIX: only SS was refreshed, and only to seg<<4, so after the
         * stage2 far jump CS kept its real-mode base and the kernel fetched
         * its instructions from the wrong address.  Refresh every segment from
         * the GDT that LGDT just installed. */
        seg_refresh(sreg, sel);
        return 0;
    }
    case 0x8C: {
        uint8_t modrm=fetch8();
        int mod=modrm>>6, sreg=(modrm>>3)&7, rm=modrm&7;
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
        uint64_t ret=c.rip + (o16?2:4);
        int32_t d = o16 ? (int16_t)fetch16() : (int32_t)fetch32();
        if(o16){ uint16_t sp=SP; sp-=2; phys_write(cur_ss_base()+sp,2,(uint16_t)ret); set_sp(sp); }
        else { uint32_t sp=(uint32_t)c.r[4]; sp-=4; phys_write(cur_ss_base()+sp,4,(uint32_t)ret); c.r[4]=sp; }
        c.rip += d;
        return 0;
    }
    case 0xC3: { /* ret */
        if(o16){ uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); sp+=2; set_sp(sp); c.rip=v; }
        else { uint32_t sp=(uint32_t)c.r[4]; uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4); sp+=4; c.r[4]=sp; c.rip=v; }
        return 0;
    }
    case 0xC2: { uint16_t n=fetch16(); 
        if(o16){ uint16_t sp=SP; uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); sp+=2+n; set_sp(sp); c.rip=v; }
        else { uint32_t sp=(uint32_t)c.r[4]; uint32_t v=(uint32_t)phys_read(cur_ss_base()+sp,4); sp+=4+n; c.r[4]=sp; c.rip=v; }
        return 0; }

    /* --- lodsb (0xAC) / stosb (0xAA) / movsb (0xA4) / movsw (0xA5) -- */
    case 0xAC: { /* lodsb: AL = [DS:SI], SI += (DF?-1:1) */
        uint8_t v=(uint8_t)phys_read(cur_ds_base()+SI,1);
        c.r[0]=(c.r[0]&~0xFFull)|v;
        set_si((uint16_t)(SI + (get_flag(F_DF)?-1:1)));
        return 0; }
    case 0xAA: { /* stosb: [ES:DI] = AL, DI += dir */
        phys_write(cur_ds_base()+DI,1,c.r[0]&0xFF);
        set_di((uint16_t)(DI + (get_flag(F_DF)?-1:1)));
        return 0; }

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
    case 0x60: { /* pusha */
        uint16_t sp=SP;
        static const int order[8]={0,1,2,3,4,5,6,7};
        uint16_t origsp=sp;
        for(int i=0;i<8;i++){ int r=order[i]; sp-=2; phys_write(cur_ss_base()+sp,2,(uint16_t)c.r[r]); }
        sp-=2; phys_write(cur_ss_base()+sp,2,origsp);
        set_sp(sp);
        return 0; }
    case 0x61: { /* popa */
        uint16_t sp=SP;
        sp+=2; /* skip saved SP */
        for(int i=7;i>=0;i--){ uint16_t v=(uint16_t)phys_read(cur_ss_base()+sp,2); sp+=2; c.r[i]=(c.r[i]&0xFFFFFFFFFFFF0000ull)|v; }
        set_sp(sp);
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
        int mod=modrm>>6, reg=(modrm>>3)&7, rm=modrm&7;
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
        int mod=modrm>>6, reg=(modrm>>3)&7, rm=modrm&7;
        Operand o=decode_rm(mod,rm,a16);
        int sz=(op==0xF6)?1:osz;
        uint64_t mask = sz==1?0xFFull:(sz==2?0xFFFFull:0xFFFFFFFFull);
        uint64_t a=get_rm_val(&o,sz)&mask;
        switch(reg){
        case 0: { uint64_t v=(sz==1)?fetch8():(sz==2?fetch16():fetch32()); set_flag(F_ZF,(a&v)==0); set_flag(F_CF,0); break; }
        case 2: set_rm_val(&o,sz,(~a)&mask); break;                 /* not */
        case 3: { uint64_t r=((~a)+1)&mask; set_rm_val(&o,sz,r); set_flag(F_ZF,r==0); break; } /* neg */
        case 4: { c.r[0]=(c.r[0]&~mask)|((a*a)&mask); break; }      /* mul (simplified) */
        case 5: { c.r[0]=(c.r[0]&~mask)|((a*a)&mask); break; }      /* imul */
        case 6: if(a){ /* div */ } break;
        case 7: if(a){ /* idiv */ } break;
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
        int64_t imm;
        if(sz==1) imm=(int8_t)fetch8();
        else if(sz==2) imm=(int16_t)fetch16();
        else imm = (op==0x83) ? (int8_t)fetch8() : (int32_t)fetch32();
        uint64_t b=(uint64_t)imm & mask;
        uint64_t r=a;
        int is_cmp=0;
        switch(sub){
        case 0: r=(a+b)&mask; set_flag(F_CF, (a+b)>mask); break;
        case 1: r=(a|b)&mask; set_flag(F_CF,0); break;
        case 2: { uint64_t x=a+b+get_flag(F_CF); r=x&mask; set_flag(F_CF,x>mask); break; }
        case 3: { uint64_t x=a-b-get_flag(F_CF); r=x&mask; set_flag(F_CF,a<b+get_flag(F_CF)); break; }
        case 4: r=(a&b)&mask; set_flag(F_CF,0); break;
        case 5: r=(a-b)&mask; set_flag(F_CF,a<b); break;
        case 6: r=(a^b)&mask; set_flag(F_CF,0); break;
        case 7: r=(a-b)&mask; set_flag(F_CF,a<b); is_cmp=1; break;
        }
        set_flag(F_ZF, r==0);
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


    /* --- AL/AX/EAX, imm (0x04/05 0x0C/0D 0x14/15 0x1C/1D 0x24/25 0x2C/2D 0x34/35 0x3C/3D) --- */
    case 0x05: case 0x0D: case 0x15: case 0x1D:
    case 0x25: case 0x2D: case 0x35: case 0x3D: {
        int which = op >> 3;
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
    default:
        g_bad_op = op;
        g_bad_eip = (uint32_t)c.rip - 1;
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
