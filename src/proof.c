
#include <stdint.h>

#define MEM_SIZE (16u*1024u*1024u)
static uint8_t g_mem[MEM_SIZE];

/* CPU stub state */
static uint64_t g_regs[16];
static uint32_t g_eip;
static uint32_t g_insns;

__attribute__((export_name("mem_base"))) uint32_t mem_base(void){ return (uint32_t)(uintptr_t)g_mem; }
__attribute__((export_name("mem_size"))) uint32_t mem_size(void){ return MEM_SIZE; }

__attribute__((export_name("reset"))) void reset(void){
    for(int i=0;i<16;i++) g_regs[i]=0;
    g_eip=0; g_insns=0;
}
__attribute__((export_name("get_eip"))) uint32_t get_eip(void){ return g_eip; }
__attribute__((export_name("get_insns"))) uint32_t get_insns(void){ return g_insns; }

/* write a byte into guest memory */
__attribute__((export_name("poke"))) void poke(uint32_t addr, uint8_t v){
    if(addr<MEM_SIZE) g_mem[addr]=v;
}
__attribute__((export_name("peek"))) uint32_t peek(uint32_t addr){
    return addr<MEM_SIZE ? g_mem[addr] : 0;
}

/* fake "run" that just increments insns - proves the loop plumbing */
__attribute__((export_name("run"))) void run(uint32_t n){
    for(uint32_t i=0;i<n;i++){ g_insns++; g_eip++; }
}
