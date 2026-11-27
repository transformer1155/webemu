# NexOS WebEmu — 架构契约（强制，由 lead 定）

## 1. 工具链（已实测）
- **没有 emscripten**，网络不通，装不了。
- 用 **clang 18 原生 wasm32**：
  ```
  clang --target=wasm32 -nostdlib -O2 \
    -Wl,--no-entry -Wl,--export=<fn> -Wl,--export-memory \
    -Wl,--allow-undefined \
    -Wl,--initial-memory=536870912 -Wl,--max-memory=1073741824 \
    src/*.c -o webemu.wasm
  ```
- **必须 -nostdlib**，不能 include 标准头（stdint.h/stddef.h 除外）。
- 产物已验证可被 Node 和浏览器 WebAssembly.instantiate 加载。

## 2. 内存模型（关键！）
已实测 wasm 内存布局：
- wasm 总内存 = initial-memory（512MB 起，max 1GB）
- **guest 物理内存**是一块静态数组 g_mem，base = mem_base()（实测 = 1024 = 0x400）
- guest 物理地址 X 在 wasm 线性内存中的偏移 = **mem_base() + X**

**必须遵守**：
- JS 侧访问 guest 物理地址 X：`new DataView(memory.buffer).getUint8(mem_base() + X)`
- guest 物理内存 **384MB**（覆盖内核 256–384MB 的堆窗口；早期 32MB 会触发内核 `[HEAP] OOM`）
- **绝对不要把 0xFD000000 之类的 MMIO 地址放进 g_mem**（根本装不下）

## 3. MMIO / 帧缓冲必须用"影子缓冲"
NexOS 的 VBE LFB 在物理地址 0xFD000000 附近（远超 wasm 内存）。
**方案**：CPU 的 phys 读写函数里做地址判断：
- 若 addr < GUEST_RAM_SIZE(32MB) → 直接读写 g_mem[addr]
- 若 addr 在 LFB 窗口 [0xFD000000, +4MB) → 读写 **g_fb 影子缓冲**（独立 4MB 数组）
- JS 通过 `dev_get_fb()` 拿 g_fb 的指针，转成 wasm 偏移渲染

这样 CPU 完全不用知道 wasm 内存限制。

## 4. 三个模块的接口契约（谁实现谁）
```c
/* ---- cpu.h（kernel-architect 实现）---- */
void     cpu_reset(void);
int      cpu_step(void);          /* 0=ok, 1=halt, <0=异常 */
void     cpu_run(uint32_t n);     /* 跑 n 条 */
uint32_t cpu_get_eip(void);
uint32_t cpu_insn_count(void);
/* 内存访问统一走这里，CPU 不直接摸 g_mem */
uint64_t phys_read(uint64_t addr, int size);
void     phys_write(uint64_t addr, int size, uint64_t val);

/* ---- dev.h（driver-network 实现）---- */
void     dev_init(uint8_t* disk, uint32_t disk_size);
uint8_t  inb(uint16_t port);
void     outb(uint16_t port, uint8_t v);
uint16_t inw(uint16_t port);  void outw(uint16_t port, uint16_t v);
uint32_t ind(uint16_t port);  void outd(uint16_t port, uint32_t v);

/* 串口 COM1 */
int      dev_serial_pop(void);        /* -1 if empty */
void     dev_serial_push(uint8_t b);  /* JS -> guest */
int      dev_serial_pending(void);

/* 帧缓冲影子 */
uint8_t* dev_get_fb(void);
uint32_t dev_get_fb_w(void);
uint32_t dev_get_fb_h(void);
uint32_t dev_get_fb_bpp(void);

/* 磁盘（ATA PIO 用） */
void     dev_disk_read(uint32_t lba, uint8_t* dst, uint32_t sectors);

/* ---- 共享的 phys 读写（dev.c 实现，cpu.c 调用）---- */
uint64_t phys_read(uint64_t addr, int size);
void     phys_write(uint64_t addr, int size, uint64_t val);
uint8_t* phys_ptr(uint64_t addr);   /* RAM 直接指针；MMIO 返回影子指针 */
```

## 5. BIOS 引导（gui-designer 的 boot.c）
NexOS 真实引导链（已读源码确认）：
1. BIOS 把 boot.bin 加载到 **0x7C00**，CS:IP=0x0000:0x7C00，16位实模式
2. boot.asm 用 **INT 13h AH=42h**（DAP 扩展读）从 LBA 1 读 **32 个扇区**到 **0x8000**
3. 跳转到 0x0000:0x8000 执行 stage2
4. stage2 切保护模式、加载 kernel.bin，后续自己走

**必须实现的中断**：
- INT 10h AH=0Eh（teletype 输出，写到帧缓冲或串口）
- INT 13h AH=42h（DAP 读盘，DAP 格式：size,reserved,sectors,buf_off,buf_seg,lba_lo,lba_hi）
- INT 13h AH=0x02（CHS 读，老式路径）
- INT 15h AH=0xE8/AH=0x88（内存大小查询）
- INT 16h（键盘，可返回空）

## 6. 时间切片（main.js）
已实测：1000 万条指令 <1ms，所以极快。但仍必须切片：
```js
function frame(){
  const t0=performance.now();
  while(performance.now()-t0 < 8) emu_run(50000);  // 8ms 预算
  requestAnimationFrame(frame);
}
```

## 7. CPUID 策略（重要）
NexOS 的 vmm.cpp 会查 CPUID 判断 SVM/VMX。
**必须返回"不支持 SVM/VMX"**（ECX bit2/bit5 = 0），让 NexOS 走软件路径，
否则它会尝试 VMRUN 然后崩。这条能省掉无数麻烦。

## 8. 编译分工
- cpu.c 只导出：cpu_reset/cpu_step/cpu_run/cpu_get_eip/cpu_insn_count
- dev.c 只导出：dev_* 和 inb/outb/inw/outw/ind/outd/phys_read/phys_write
- boot.c 导出：emu_init/emu_load_image/emu_run
- 最终 main.js 通过 emu_* 驱动
