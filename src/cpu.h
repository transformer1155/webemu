/* ============================================================================
 *  cpu.h  -  x86-64 interpreter (freestanding wasm32, -nostdlib)
 * =========================================================================*/
#ifndef CPU_H
#define CPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- exported WASM symbols (called by main.js) ---- */
__attribute__((export_name("cpu_reset")))  void cpu_reset(void);
__attribute__((export_name("cpu_step")))   int  cpu_step(void);
__attribute__((export_name("cpu_run")))    void cpu_run(uint32_t n);
__attribute__((export_name("cpu_get_eip"))) uint32_t cpu_get_eip(void);
__attribute__((export_name("cpu_insn_count"))) uint32_t cpu_insn_count(void);

/* ---- external linkages (implemented by dev.c) ---- */
extern uint64_t phys_read(uint64_t addr, int size);
extern void     phys_write(uint64_t addr, int size, uint64_t val);
extern uint8_t* phys_ptr(uint64_t addr);

extern uint8_t  inb(uint16_t port);
extern void     outb(uint16_t port, uint8_t v);
extern uint16_t inw(uint16_t port);
extern void     outw(uint16_t port, uint16_t v);
extern uint32_t ind(uint16_t port);
extern void     outd(uint16_t port, uint32_t v);

/* ---- mode ---- */
typedef enum { MODE_REAL16 = 16, MODE_PROT32 = 32, MODE_LONG64 = 64 } CpuMode;

/* ---- segment descriptor ---- */
typedef struct {
    uint16_t sel;
    uint64_t base;
    uint32_t limit;
    uint16_t attr;
} SegReg;

/* ---- register indices for cpu_get_reg/cpu_set_reg ---- */
enum {
    RAX=0, RCX=1, RDX=2, RBX=3, RSP=4, RBP=5, RSI=6, RDI=7,
    R8=8,  R9=9,  R10=10, R11=11, R12=12, R13=13, R14=14, R15=15
};

/* ---- internal state access (for dev.c / boot.c) ---- */
CpuMode cpu_mode(void);

#ifdef __cplusplus
}
#endif
#endif /* CPU_H */
