# NexOS Web Emulator (Wasm x86-64)

从零手搓的 x86 解释器，**不依赖 QEMU / Emscripten**，编译为 WebAssembly 在浏览器里跑 NexOS。

## 快速开始

```bash
# 1) 工具链（VM 内）：clang 21 + wasm-ld + node
export PATH=/usr/lib/llvm-21/bin:$PATH

# 2) 构建产物
bash tools/build.sh          # 编译 emu.wasm（需要 clang 21 / wasm32 target）

# 3) 一条命令跑完回归（推荐先跑这个，出问题它会告诉你是构建还是功能）
bash tools/verify_all.sh

# 4) 起服务并打开页面
python3 -m http.server 8000  # 必须用 HTTP（fetch 不支持 file://）
# 浏览器打开 http://localhost:8000/
```

### ⚠️ 共享目录写入陷阱（会静默产出全零产物）

`lld`（clang 调用的链接器）通过 **mmap** 写输出文件，而 VirtualBox 共享目录
（vboxsf，如 `/media/sf_NexOS`）**不持久化 mmap 写入**：文件长度正确，但**每个字节都是 0**，
而链接器**仍然返回 0（成功）**。实测：clang 直写共享目录 → magic `00000000`、非零字节 0；
同一目录用 `cp` / `dd` / `head -c` 写 → 完全正常。GNU ld 用 `write()`，所以 `kernel.elf` 一直没受影响。

**因此 `tools/build.sh` 现在先链到 `/tmp`，再用 `cp` 复制进共享目录**，并在两处断言 magic、
另加『非零字节数 > 1000』。**不要**把 `-o` 直接指到共享目录 —— 那样你会得到一个静默的空产物。

### 归类词：`CONSUMER_MISMATCH`

构建会断言 **`js/main.js` / `index.html` 里引用到的每个 `ex.<name>()` 都存在于 wasm 导出表**。
失败时 stderr 打印的是 **`[build] CONSUMER_MISMATCH: exported symbols MISSING from the wasm: <名字>`**
—— 看到这个词，说明**消费者与产物不匹配**（改名只改了一边、或引用了死文件），**不是编译器/链接器坏了**。
（实例：`main.js` 曾调用 `ex.mem_base()`，而 wasm 实际导出的是 `ram_base`。）

如果产物可疑，30 秒定位：

```bash
od -An -tx1 -N4 emu.wasm      # 必须是 00 61 73 6d
tr -d '\000' < emu.wasm | wc -c   # 必须接近文件大小，不能是 0
```

## 文件

| 文件 | 说明 |
|---|---|
| `index.html` | 页面：Canvas 屏幕 + 串口控制台 + 输入框 |
| `js/main.js` | 前端：加载 wasm/镜像、时间切片、帧缓冲渲染、串口 |
| `src/cpu_min.c` | **CPU 核心 / 唯一的构建输入**：x86 解释器 + BIOS + 内存 + 外设（自包含） |
| `src/dev.c` / `src/dev.h` | **不参与构建**（已自我声明；`build.sh` 的 `SRC` 只指向 `cpu_min.c`）。详见 `DEV_C_STATUS.md` |
| `emu.wasm` | 构建产物（零 imports） |
| `os_v2.img` | **webemu 专用镜像（31 MB，走 32 位内核路径）**。**禁止**替换成 `NexOS/build/os_v2.img`（31 MB QEMU 长模式镜像：webemu 的 long mode 只是骨架，会在 `[K32]` 段跳到 `0x7bf1` 死循环）。备份见 `tools/_archive/` |
| `tools/build.sh` | **构建唯一入口**（先链 /tmp 再 cp；见下方陷阱说明） |
| `tools/verify_all.sh` | **一条命令跑完回归**（语法→产物有效性→重建→引导→网络） |
| `tools/baseline.json` | 各回归项的期望片段与超时（改期望改这里，不埋在脚本里） |
| `tools/_verify.sh` | 干净重建 + 导入/导出检查（被 verify_all 调用） |
| `tools/_boot_now.js` | Node 引导栈：加载 wasm+镜像跑到停机/上限 |
| `tools/_browser_sim.js` | 复刻 `js/main.js` 的加载路径（唯一覆盖前端路径的测试） |
| `tools/_nettest.js` | `js/netbridge.js` 的单元测试（vm 沙箱 + 假 fetch） |
| `tools/_tx.js` / `_rx2.js` / `_dma.js` | NE2000 的 TX / RX / DMA 三个方向闭环 |
| `tools/_summary.js` | 状态摘要（无断言，诊断用，**不进回归**） |
| `TOOLS_INVENTORY.md` | tools/ 全量清单：作用/是否有效/是否被引用 |
| `VERIFIED_NOTES.md` | 工具链用法、实测基线、待查根因 |

### 已删除

| 文件 | 为什么删 |
|---|---|
| `tools/build_emu.sh` | 与 `build.sh` 的链接参数**完全相同**（已程序化比对确认），但路径写死 `/mnt/e/NexOS/webemu`（真实挂载点是 `/media/sf_NexOS`）、不支持 `CLANG` 覆盖、且导入检查不失败。留着只会让两套构建互相漂移。**构建唯一入口 = `tools/build.sh`。** |

## 技术要点

### 工具链
**没有用 Emscripten**（环境里没有 emcc 且无网络）。改用 clang 原生 wasm32 目标。

### 内存模型
- guest RAM 384 MB（`g_ram`，覆盖内核 256–384 MB 的堆窗口；wasm 初始内存 512 MB），帧缓冲影子 4 MB（`g_fb`）
- 磁盘镜像必须放在 **`__data_end` 之后**，否则会覆盖设备状态变量
- 物理地址 → wasm 偏移 = `ram_base() + X`

### 磁盘布局（实测对齐）
```
LBA 0      boot.bin      -> 0x7C00
LBA 1..32  stage2.bin    -> 0x8000
LBA 33..   kernel.bin    -> 0x10000
LBA 2048   kernel64.bin
LBA 6144   SFS
```

### 已验证的引导链
```
[Stage1] Loading Stage2 from disk...
[Stage1] Stage2 loaded, jumping...
[Stage2] Two-stage bootloader -> C++ kernel
[Stage2] Kernel loaded, switching to 32-bit PM...
```
CPU 进入 **32 位保护模式**（mode=1），执行到 kernel 主体，VBE 初始化完成。

## 实现范围

### 已实现
- **三种模式**：REAL16 / PROT32（LONG64 骨架）
- **指令集**：MOV 全部变体（含 8 位寄存器分裂编码）、算术/逻辑、移位、JMP/Jcc/CALL/RET/LOOP、PUSH/POP/PUSHA/POPA、串操作 + REP、IN/OUT（8/16 位）、INT、LGDT/LIDT、MOV CR0/CR3/CR4、CPUID、RDTSC、x87 跳过
- **GDT 影子**：LGDT 保存，段描述符基址正确加载
- **BIOS**：INT 10h（teletype）、INT 13h AH=42h（DAP 扩展读）/ AH=02h（CHS）
- **外设**：COM1 串口（LSR 返回 0x60 防死锁）、VBE 端口、帧缓冲
- **前端**：时间切片（8ms/帧）、ImageData 渲染（BGRX/16bpp 转换）、串口输入

### 已知限制
1. **引导链走到 32 位保护模式的 kernel 主体后停止**。`0x17116` 的 `RET` 弹出错误地址，根因是 stage2 用 32 位远跳转进入保护模式时栈指针初始化与本模拟器的衔接不完整。
2. **x87 FPU 未实现**（按 NOP 跳过），SSE 未实现。
3. **LONG64 模式是骨架**：REX.W 完整语义、64 位分页尚未完整。
4. **无硬件虚拟化**：CPUID 明确返回 SVM/VMX 不支持，NexOS 走软件路径。

## 关键 bug 修复记录

| Bug | 症状 | 修复 |
|---|---|---|
| clang 生成 `env.memset` import | 浏览器 instantiate 失败 | 自带 memset/memcpy，签名 `unsigned long n` |
| 8 位寄存器编码分裂 | `mov ah,x` 写到 SP | `idx=op-0xB0; hi=idx>>2; r=idx&3` |
| **`0x83` 立即数宽度** | `sub ax,0x10` 结果错 | `0x83` 永远读 **1 字节**符号扩展 |
| `0x66` 前缀方向 | 16/32 位判断反了 | `o16 = p66 ? !def16 : def16` |
| 0x88 被 0x8A 吞掉 | stage2 卡在 0x8001 | 分离处理 |
| PUSHA 压 9 个 word | RET 返回地址错 | 只压 8 个（第 5 个是原 SP） |
| PUSH 混入段基址 | 保护模式栈全错 | SP 只存偏移 |
| INT 13h 未清 CF | `jb` 误判失败 | 成功时 clear CF |
| 磁盘读用 phys_read | 越界返回 0xFF | 直接 raw view 读 |
| 磁盘放在 fb 后 | 覆盖设备状态 | 放在 `__data_end` 之后 |

## 里程碑状态

- **M1 测试引擎** ✅ 16 位 hello world 跑通（串口输出 `HI!`）
- **M2 引导 NexOS** ✅ **达成** — NexOS 真实 boot.bin + stage2 完整跑通，内核加载并进入 32 位保护模式
- **M3 完整闭环** ⚠️ **部分** — kernel 在保护模式执行到 `0x1E069`，栈衔接缺陷导致无法完成 kmain 全部初始化

## 环境依赖

- clang 18+（支持 wasm32 target）
- Node.js（仅构建校验用）
- Python 3（起 HTTP 服务）
- **不需要** Emscripten、不需要网络

## 虚拟网络层（NE2000 → fetch 桥接）

### 架构

```
  NexOS 内核 (net.cpp)
       │  NE2000 ISA 驱动，端口 0x300-0x31F，轮询模式
       ▼
  ┌─────────────────────────────────────────┐
  │  虚拟 NE2000 控制器 (cpu_min.c)          │
  │   64 KB ring buffer，256 字节页寻址       │
  │   remote DMA 读写 / ISR / CR / RSAR      │
  └─────────────────────────────────────────┘
       │  net_frame_out_*   ↑  net_push_frame
       ▼                    │
  ┌─────────────────────────────────────────┐
  │  NexosNetBridge (js/netbridge.js)        │
  │   ARP / DNS / ICMP / TCP 状态机          │
  │   HTTP 请求 → fetch()  → HTTP 响应       │
  └─────────────────────────────────────────┘
       │
       ▼
  浏览器原生 fetch()  →  全互联网（含 HTTPS/CORS）
```

### 为什么能绕过 CORS

客机发出的是**明文 HTTP**，桥接层把它翻译成**浏览器自己的 `fetch()`**。
TLS 由浏览器完成，请求源是页面自身的 origin，所以：

- 跨域 HTTPS 资源可以直接拉取（浏览器做 TLS，不经过客机）
- 不需要后端代理服务器
- 客机看到的是标准 HTTP 响应，完全不知道自己「在浏览器里」

### 已验证的闭环（全部实测）

> **措辞纪律**：本表每一行都必须等于脚本实际断言的东西。
> 实例：DNS 一行曾写「DNS 解析 PASS」，而当时脚本只验了『客户端收到了应答』——
> QNAME 从 `udp[12]` 读取（那是 QDCOUNT 区），name 恒为空，失败的解析被『回落到网关 IP』掩盖。
> 这是**文档断言比代码断言宽**，与「结论与证据不匹配」同类。已修正为实际断言的内容。
> 改本表前，请先看 `tools/` 里对应脚本真实断言了什么。

| 测试 | 结果 |
|---|---|
| NE2000 复位（ISR.RST） | PASS |
| Remote DMA 读/写往返 | `11 22 33 44` 完整往返 PASS |
| **客机 TX** → 桥接捕获 | 55 条指令执行后 `aa bb cc dd ee ff 00 11` PASS |
| **桥接 RX** → 客机读取 | `01 48 2e 00 52 54`（status/next/len/MAC）PASS |
| ARP 应答 | `reply 10.0.2.2` PASS |
| TCP 三次握手 | `SYN :1234 -> :80  SYN/ACK` PASS |
| **HTTP → fetch** | `GET https://example.com/` → `200 31 bytes` PASS |
| DNS | 查询报文构造正确、QNAME 正确解析为 `example.com`、DoH 返回真实 IP；真正失败时返回 NXDOMAIN |

### 修掉的关键 bug

| Bug | 症状 | 根本原因 |
|---|---|---|
| **NIC ring 只有 16 KB** | RX 永远读到 0 | NE2000 用 256 字节页寻址，`RSAR1=0x47` 对应偏移 `0x4700`=18 KB，越界。改成 64 KB |
| **RSAR 不同步 dma_off** | 客机读 DATA 拿到旧地址 | 驱动先写 RSAR 再读 DATA，但 `dma_off` 只在写 CR 时更新。改为 RSAR 变更且 CR 处于 DMA 模式时实时同步 |
| **net_push_frame 索引错** | 帧写错位置 | `g_rxq[head?head-1:0]` 回绕时取错；改为取局部副本 |
| **curr 未初始化** | 首帧写到页 0 | 加 `curr <= pstart` 保护，重置到 `pstart+1` |

### 前端静态资源加载

`ResourceLoader`（netbridge.js）提供三级回退：

1. **内存缓存** — 同一会话内不重复拉取
2. **IndexedDB** — 刷新页面不必重下 23 MB 镜像
3. **直接 fetch → 桥接 rawFetch** — 同源直接拿，跨源走桥接

用法：

```js
const loader = new ResourceLoader({ db: 'nexos-cache' });
const img = await loader.load('os_v2.img', { cacheKey: 'os-v2-24080384' });
```

### 在页面上使用

桥接实例挂在 `window.__nexosBridge`，可以实时查看网络状态：

```js
window.__nexosBridge.stats   // { tx, rx, fetches, bytesIn, bytesOut, errors }
window.__nexosBridge.reqLog  // 最近的 HTTP 请求记录
window.__nexosBridge.blockedHosts.add('evil.com');  // 安全演示：拦截域名
```
#   w e b e m u  
 