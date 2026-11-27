# 已验证的技术事实（lead 实测，别再踩坑）

## ✅ Milestone 1 已达成
用 `src/cpu_min.c` + clang wasm32，真的跑通了一个 16 位裸机 Hello World：
- 手写机器码放 0x0，cpu_reset 后逐条执行
- 15 条指令（mov al/mov ah/int 0x10/hlt）全部正确
- 串口输出 `HI!\r\n`
- **wasm imports = 0**（完全自包含）

## ⚠️ 踩过的坑（必看）

### 坑1：clang -nostdlib 仍会生成 memset 调用
报错 `WebAssembly.instantiate(): Import #0 "env": module is not an object or function`
原因：clang 把大数组清零优化成 `memset()` 调用，但 -nostdlib 没提供。
**修复**：在源码里自己实现 `memset` 和 `memcpy`（注意签名用 `unsigned long n` 不是 size_t）。
修完 imports 变 0。

### 坑2：x86 8 位寄存器编码是"分裂"的（最危险）
`0xB0..0xB7` 是 `mov r8,imm8`，寄存器索引编码：
  0=AL 1=CL 2=DL 3=BL 4=AH 5=CH 6=DH 7=BH
**AH/CH/DH/BH 不是独立寄存器**，它们是 r0/r1/r2/r3 的**高字节**。
错误写法 `c.r[op-0xB0]=v` 会把 `mov ah,0x0E` 写到 **SP(r4)**，导致栈指针被破坏。
正确写法：
```c
int idx=op-0xB0; int hi=idx>>2; int r=idx&3;
if(hi==0) c.r[r]=(c.r[r]&~0xFFull)|v;              /* AL..BL 低字节 */
else      c.r[r]=(c.r[r]&~0xFF00ull)|((uint64_t)v<<8); /* AH..BH 高字节 */
```
同样注意 0x50-0x57 push 用完整寄存器，但 mov 的 8 位形式要分裂处理。

### 坑3：内存布局
`ram_base()` 实测 = 0x1A10（不是 0）。JS 写 guest 物理地址 X 要用 `ram_base() + X`。
`fb_base()` = 0x18001A10（384MB guest RAM 之后）。帧缓冲是独立数组，不在 guest RAM 里。
（2026-11-22 实测：ram_base 随 GUEST_RAM/布局变动，别把这两个常量写死在任何脚本里。）

## 已验证的磁盘布局（模拟器必须实现）
```
LBA 0       : boot.bin      512B   -> 载入 0x7C00
LBA 1..32   : stage2.bin    16384B -> 载入 0x8000
LBA 33..    : kernel.bin    1152扇区 -> 载入 0x10000
LBA 2048    : kernel64.bin
LBA 6144    : SFS
LBA 25600   : linux_sfs
```
实测确认 os_v2.img 的 LBA0/LBA1-32/LBA33 与 boot.bin/stage2.bin/kernel.bin 逐字节一致。

## BIOS 中断语义（已从源码确认）
- **INT 13h AH=42h**（扩展读，DAP 在 DS:SI）：
  DAP 布局: [0]=size(16) [1]=res [2..3]=扇区数 [4..5]=buf_off [6..7]=buf_seg [8..11]=LBA(qword)
  返回 AH=0 表示成功，CF=0
- **INT 10h AH=0Eh**：teletype 输出，AL=字符
- **INT 15h AH=88h**：返回扩展内存大小(KB) in AX

## CPUID 策略（重要）
必须让 `CPUID.80000001:ECX bit2 (SVM) = 0`，否则 NexOS 的 vmm 会尝试 VMRUN 然后崩。
vendor 可以返回 AuthenticAMD（NexOS 的检测逻辑会打印这个）。
## M3 诊断更新（2026-11-01 实测，工具链就绪后）

### 工具链（此前不可用，现已就绪）
在 Ubuntu VM 内（`vm-run 'bash ...'`）：
```
export PATH=/usr/lib/llvm-21/bin:$PATH
clang --version        # Ubuntu clang version 21.1.8
wasm-ld --version      # Ubuntu LLD 21.1.8  (apt install lld-21)
node -v                # v22.22.1           (apt install nodejs)
```
共享目录挂载点 = `/media/sf_NexOS`（映射 Windows `E:\NexOS`，注意**不带** `/NexOS` 后缀）。

### ✅ 浏览器入口首次被验证（2026-11-01）—— 以及为什么它能长期没被发现

**历史事实**：`main.js:194` 曾调用 `ex.mem_base()`，而 `emu.wasm` 导出的是 **`ram_base`**
（`mem_base` 只存在于已废弃的 `webemu.wasm`）。因为该调用发生在 **boot 第一步**（把 LBA0 拷到 0x7C00），
所以 **浏览器入口（`index.html` + `main.js`）从来没有真正跑通过**，而我们所有的 M1/M2 结论都来自 Node harness
（`_browser_sim.js` 用的是正确的 `ex.ram_base()`）。

实测对比（同机同 Chrome 156，CDP 取证）：
| | `#st` | 串口字节 | 内容 |
|---|---|---|---|
| 修复前 | `error` | 154 | `[emulator] ex.mem_base is not a function` |
| 修复后 | `running` | **3,451** | Stage1 → Stage2 → kernel → `MEM: 256 MiB … paging ON` → **`login:`** |

修复：`main.js:194` `ex.mem_base()` → `ex.ram_base()`（一个标识符）。

### ⚠️ 验证方法学：`--dump-dom` **不可**用于验证这个页面
`--dump-dom` 是**同步快照**，而 `boot()` 是**异步过程**（fetch wasm + fetch 23MB 镜像 + 长时间 emu_run）。
实测：在 boot 完成前就 dump ⇒ 拿到**空 DOM**，而空 DOM 极易被误读成「页面没渲染」或「跑通了但没输出」。
**这是「验证工具的时序与被测对象不匹配」——另一种判据错误形态。**

正确做法（已验证可用）：
```
Node 起最小静态服务器（含 application/wasm MIME）
  -> headless Chrome（--headless=new）
  -> CDP（Node 内建 WebSocket）调 Runtime.evaluate
  -> 读 #st / #serial，等真实时间 ~20s
```
探针脚本：`webemu/tools/_cdp_probe.js`（可复用；任何人可据此验证浏览器路径是否还活着）。

### ⚠️ 诊断陷阱：catch 吞掉了真实错误类型
`boot()` 的 catch 曾对**任何**异常都打印「If this is a fetch/CORS error…」，
于是一个**纯导出名错误**被伪装成网络问题 —— 这很可能是它长期没被发现的原因之一。
修法：只有 `TypeError` 且 message 含 fetch/CORS 关键字时才给网络提示；其它打印 `err.name` + `err.message` + `at <stack首帧>`。
### ⚠️ 性能测量硬规矩：绝对 ms 不可比，只有**交错测得的比值**可辩护

实测（2026-11-01，anim-engineer §8）：**同一段 blit 代码**，
§5 测到 `p50 3.16 ms`，§8 测到 `p50 1.473 ms` —— **差 2.1 倍**，
而两处测的是**完全相同的代码**。差异来自运行时缓存 / JIT / 内存压力状态。

⇒ **可辩护的结论只能是「交错测得的比值」**（如 `−42% ~ −50%`），**不是绝对 ms**。
⇒ **任何非交错的「改前 / 改后」绝对 ms 对比都不可信。**

做性能对比时必须：
1. **交错**跑 A/B/B/A / A/B/C/A/B/C 轮转，而不是「先跑完 A 再跑 B」；
2. 报**比值**（p50 前 / p50 后）而不是两个绝对 ms；
3. 绑定**产物 sha**（见「产物身份」一节）—— 否则不知道数字属于哪个 wasm；
4. 注明测量时的**运行时状态**（是否预热、采样次数、是否与其它负载共存）。

同类规则在 QEMU 侧已经立过：**独占闸门 + 3 次中位数 + TSC 闸门** —— 同一个道理的两种形态。
### ⚠️ 产物身份：**一律以 sha256 为准，禁止用文件大小当身份**
实测教训（2026-11-01）：同一天内 `emu.wasm` 出现过 **54,272 / 54,278 / 54,297 B 三个不同大小**，
分别对应不同源码状态的构建产物。**仅凭大小无法回溯「这个数字是哪个 wasm 测出来的」**。

当前基线（2026-11-01 18:28，含 far-jmp 修复）：
```
emu.wasm   54,278 B   sha256=1C5FE1B37697...   （完整 sha 见下）
```
任何人报性能/行为数字时，必须同时报 `sha256`；对不上 sha 的数字一律视为不可比。

相关文件身份（同一时刻）：
| 文件 | 大小 | mtime | sha256(前12) |
|---|---|---|---|
| `emu.wasm` | 54,278 B | 18:28:54 | `1C5FE1B37697` |
| `js/main.js` | 7,803 B | 13:31:16 | `65C4C20FA4EE` |
| `js/netbridge.js` | 21,504 B | 18:10:56 | `28A13043C1AE` |
| `index.html` | 2,956 B | 13:31:16 | `CD3B2E08565E` |
### 重编 emu.wasm（真实执行，非推断）
```
cd /media/sf_NexOS/webemu
rm -f emu.wasm                      # 干净重建，防旧产物掩盖编译失败
clang --target=wasm32 -nostdlib -O2 \
  -Wl,--no-entry -Wl,--export-all -Wl,--export-memory -Wl,--allow-undefined \
  -Wl,--initial-memory=100663296 -Wl,--max-memory=1073741824 \
  src/cpu_min.c -o emu.wasm
```
`IMPORTS=0` 自包含契约成立。**注意 `emu_get_insns()` 是空桩（恒返回 0）**——
真计数器在 `src/boot.c:352` 的 `emu_get_insns(){ return g_insns; }`，但 `boot.c` 未被任何构建编入，
所以 JS 侧读到的是 0，UI 显示的 `M insn/s` 是名义值（`insnAccum += 20000` 累加）。

### ✅ 根因定案：`mov CR0` 提前切模式 + far jmp `0xEA` 不刷新 `cs_base`
```
stage2.asm:538  lgdt
stage2.asm:540  mov cr0, eax|1        → cpu_min.c:1238 立刻置 c.mode=1（过早）
stage2.asm:545  jmp CODE_SEG:init_pm  → cpu_min.c:806  case 0xEA
```
两处缺陷：
1. `c.mode` 在 `mov CR0` 时就被置 1，但此时 CS 仍持实模式基址 `seg<<4`；
2. `case 0xEA`（far jmp）**从未刷新 `c.cs_base`**（同文件的 `case 0xCF`（iret）却调用了 `seg_apply`）。
⇒ 之后的**每一次取指都来自错误地址** → 指令流解码成垃圾 → EIP 漂出 RAM（`0x1FFF15C` → `0x20000FC`）→
`ram_ptr()` 越界返回 `NULL` → `phys_read()` 写 `p? *p : 0xFF` → **越界取指静默读到 0xFF 继续跑** → 最终 `0x5D907E9C`。
README 里记的「0x17116 的 RET 弹出错误地址」就是这个，**不是栈衔接缺陷**。

**修复（最小形）**：`case 0xEA` 按 **16 位**读偏移（宽度应由**旧 CS 描述符的 D 位**决定，
而非已被提前置 1 的 `c.mode`——这一条是踩过的坑，改成 32 位读会吞掉选择子），随后 `seg_apply(seg,...)` 刷新 `cs_base`，
与 `iret` 的形态保持一致。

### ⚠️⚠️ 硬规矩：webemu 只能喂 `webemu/os_v2.img`，**绝不能喂 `NexOS/build/os_v2.img`**

实测（2026-11-01，同一份 wasm `sha 1C5FE1B37697`）对照两个镜像：

| 镜像 | 大小 | 结果 |
|---|---|---|
| `webemu/os_v2.img`（仓库自带，10-24） | 24,080,384 B | `insns=20,700,000 stepRet=0 eip=0x33e56`，串口 **3,518 B**，跑到 `=== NexOS Security Login ===  login:` ✅ |
| `NexOS/build/os_v2.img`（QEMU 用，今天） | 31,063,040 B | `insns=200,000 stepRet=-1 eip=0x3f4c8`，串口 **1,457 B**，停在 `[K2] VBE graphics mode active` ❌ |

**原因**：31MB 那版内核会打印 `[K] boot: 0x5021 set -> auto-switch to long mode`，
而 webemu 的 LONG64 是**骨架**（REX.W/64 位分页未完整）⇒ 必然撞上未实现指令后 halt。
自带的 24MB 版**不做自动切换**，所以能一路跑到 login。

⇒ **webemu 的演示与回归一律固定用 `webemu/os_v2.img`。**
两个镜像是给不同消费者的，不是同一件东西 —— 混用会得到「越修越坏」的假象。
（这与 task-25「TEXT_BOOT 抑制 0x5021 自动切换」是同一类需求。）

### 另一个独立硬约束（单独立项，不阻塞 M3）
`cpu_min.c:19` 的 `GUEST_RAM = 32 MB`，而**新版内核**需要 384 MiB 的 supervisor 堆窗口
（`[VMM] Paging enabled (0-256 MiB + 256-384 MiB supervisor heap window)`）。
超出 32MB 的写会被 `phys_write()` 的 `if(p)` 静默丢弃。
升到 384MB 可行（wasm 上限 1GB，384+31≈415MB 装得下），但属独立改动，排在 i8042 之后。
注意：**旧 24MB 镜像不需要这个窗口**（它打印 `MEM: 256 MiB RAM, paging ON (32-bit PSE)`），
所以这不是「webemu 一直只能跑半截」，而是「新内核的堆布局要求更高」。
### 实测对比（同一台机器）
| | 修复前 | 修复后 |
|---|---|---|
| 最终 EIP | `0x5D907E9C`（漂出 RAM，一路 0xFF） | `0x130e5` |
| 串口字节 | 176（停在 `VBEFQ0`） | **3,518** |
| 走到 | `[Stage2] switching to 32-bit PM` | `=== NexOS Security Login === login:` |
| 越界 | `prevEip=0x1FFF15C → badEip=0x20000FC` | `NO_OUT_OF_RANGE_IN_120000000` |

修复后串口完整走通：`VBEFQ0` → `[K0] kmain` → GDT/IDT/PIC → `[VMM] Paging enabled` →
`[HW]` 硬件探测（PCI 3 设备 / VBE 1024x768 BGRX32 / 磁盘 22MB）→ `[FBCON]` → PMM/HEAP →
plugin manager 全注册 → command-line shell → 登录提示。

### ⚠️ 剩余唯一阻塞：没有 i8042 键盘（= task-20）
```
[HW] PS/2 controller: absent (port 0x64 reads 0xFF)
WARNING: no PS/2 (i8042) keyboard controller detected. Keyboard input is unavailable.
[MOUSE] no i8042 controller - mouse init skipped
```
没有键盘 ⇒ 过不了 `login:` ⇒ 进不了桌面。**这不是解释器 bug，是缺一个外设。**

### 已排除
- ~~陈旧产物~~（虽然产物确实落后源码 7 天，但重编后仍复现；重编后最终定位到 far-jmp）
- ~~stage2 栈衔接~~（`EA imm32 imm16` 的宽度问题已在上述修复中一并解决）
- ~~`.bss`/堆布局~~（与本问题无关）