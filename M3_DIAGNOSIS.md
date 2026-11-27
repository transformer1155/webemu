# webemu M3 诊断（定案）

**任务**：task-30　**作者**：kernel-architect　**性质**：静态阅读 + 本机 Node 复现；未改任何源文件
**唯一写入**：本文件。**定案时间**：2026-11-01。

## 0. 硬规矩：webemu 固定使用自带镜像

**webemu 的演示与回归固定使用 webemu/os_v2.img（自带的 24 MB 版），不得使用 NexOS/build/os_v2.img。**

- 后者（31 MB，今天）是 **QEMU / 真实硬件**用的镜像，其内核会打印
  [K] boot: 0x5021 set -> auto-switch to long mode 并走长模式切换；
  webemu 的长模式只是骨架 ⇒ **必然**在 0x3F4C7 附近撞上坏指令（cpu_step 返回 -1）而 halt。
- 前者跑到 === NexOS Security Login === login:（3,518 B 串口，20.7M 指令，无坏指令、无越界）⇒
  **webemu 现在就能演示到登录界面**；此前"进不了 GUI"的观感，源于我们一直在喂 QEMU 用的镜像。
- 这与 task-25 的 TEXT_BOOT（抑制 0x5021 自动切换）是同一件事：webemu 需要的是**不做自动切换**的镜像。
- 两个镜像**不是同一个东西**，混用会稳定地产生"越修越坏"的假象。

## 1. 根因链（已定案）

**远跳转后 cs_base 从未刷新 + 操作数宽度由被提前置 1 的 c.mode 决定。**

1. stage2.asm（BITS 16）：cli → lgdt [gdt_descriptor] → mov eax,cr0 / or eax,1 / mov cr0,eax（PE=1）
   → jmp CODE_SEG:init_pm（16 位模式下编码为 EA imm16:sel16）→ mov ss,ax → mov esp,0x90000。
2. cpu_min.c:1238-1240：mov cr0 在 PE=1 时**立即**把 c.mode=1（不是延迟到下一次远跳转）。
3. cpu_min.c:723-724：int def16 = (c.mode==0); int o16 = p66 ? !def16 : def16;
   ⇒ **宽度判据来自 c.mode**，而此时它已被置 1。
4. cpu_min.c 的 case 0xEA 因此**按 32 位读偏移**，把 sel16 吞进偏移；随后 fetch16() 取到的是
   init_pm 的首两个字节，**CS = 垃圾**；即便选择子侥幸正确，cur_cs_base() 走的仍是**实模式** seg<<4。
5. ⇒ 之后**每一条取指都来自错误地址**，指令流解成垃圾（现场表现为「0x17116 的 RET 弹出错误地址」）。

**宽度判据应来自「旧 CS 描述符的 D 位」**，而不是 c.mode —— 通用陷阱：mov CR0 提前切模式 + BITS16 远跳转，
两者叠加会让宽度判据失真。

### 修复形态（与同文件 iret 0xCF 一致）
- case 0xEA：按 **16 位**读偏移（宽度取旧 CS 的 D 位）；
- 并调用 seg_apply(sel,0,&b,&l) 刷新 CS 描述符（iret 早已这么做，只有 0xEA 漏了）。
- **不动栈、不动 stage2、不动偏移宽度常量。**

### 实测对照
| | 修复前 | 修复后 |
|---|---|---|
| EIP | 漂到 0x5D907E9C（RAM 外） | finalEip=0x130E5，12,000 万条指令内**无越界** |
| 串口 | 停在 VBEFQ0 | 3,518 B，走完 32 位初始化到 === NexOS Security Login === login: |

## 2. 次级放大器（不是根因，但值得记录）

cpu_min.c:167-186 的内存路径：ram_ptr() 越界**返回 NULL** → phys_read 越界**静默返回 0xFF**、
phys_write 越界**静默丢弃**、fetch8()（L220）**没有任何边界检查**。
再加上 ret 的守卫（L1350：弹出值 ==0xFFFFFFFF 或 >=GUEST_RAM 才 halt），
一个**恰好落在 RAM 内**的坏目标（如 0x1FFF15C，距 32 MB 顶仅 3.7 KB）不会被拦下：
它在零填充区解码、前进、越顶、吃 0xFF，一路漂到 0x5D907E9C（7.8 亿条指令）。

⇒ 建议（**不是** task-30 的修复项，属健壮性）：fetch8() 加「取指越界即 halt 并打印 EIP」的守卫，
把「静默跑飞」变成「当场停在线图上」。**只测正例不够 —— 这类守卫必须测负例**（本队今日已验证过的教训）。

## 3. 我独立复验到的、与「修 far-jmp 就好」**不同**的两点

### 3.1 ⚠️ webemu 需要 **>= 384 MiB** guest RAM，当前实现只有 32 MB

当前 32 位内核串口（我跑出的原文）：

    [VMM] Paging enabled (0-256 MiB + 256-384 MiB supervisor heap window identity-mapped, 4 MiB PSE)

而 cpu_min.c:19-21：#define GUEST_RAM (32u*1024u*1024u)、FB_BASE 0xFD000000、FB_SIZE 4 MiB。

⇒ 内核的**堆窗口在 0x10000000-0x18000000（256-384 MiB）**，完全落在 webemu 实现的 32 MB **之外**：
（**范围澄清**：这是**当前 31MB 镜像**的内核需求；自带的 24MB 镜像打印的是 MEM: 256 MiB RAM ... paging ON (32-bit PSE)，
布局不同、不需要该窗口，且能跑到 login: ⇒ 这是「新内核需要 >=384MB 才完整初始化」，不是「webemu 一直只能跑半截」。
升到 384MB 可行（wasm 上限 1GB），但应**单独立项**，排在 task-20 之后，不要与 M3 收尾混在一起。）
堆上的读回 0xFF、写**被静默丢弃**。kernel.cpp:3808-3813 自己就有一条针对此的 FATAL：

    [HEAP] FATAL: only <addr> of the 0x10000000-0x18000000 heap window is RAM-backed -- launch QEMU with -m 512

**webemu 要么把 GUEST_RAM 提到 >=384 MiB（并同步 build.sh 的 --initial-memory），要么就不要跑当前镜像。**

另一处口径不一致：内核打印 [HW] E820 (CMOS fallback): 256 MiB usable，而 cpu_min.c **没有任何 CMOS/RTC 模拟**
（L865 的 case 0x70 是 Jcc 指令，不是端口）⇒ 该「256 MiB」是**从缺省 0xFF 推算出来的假值**，不是真实容量。

### 3.2 ⚠️ 结果**强依赖镜像版本**（这是本次最大的混淆变量）

| 镜像 | wasm（54,278 B @10:28） | 结果 |
|---|---|---|
| webemu/os_v2.img（10-24，24 MB） | 同上 | 过保护模式 → [K-VBE] VBE info available (GUI ready) → 20M 步内无越界，随后停在 0x4A196-0x4A19F 的 **memset 循环** |
| NexOS/build/os_v2.img（今天，31 MB） | 同上 | **cpu_step 在 insn 141,935 返回 -1（坏指令 halt）于 0x3F4C7**，串口止于 [K2] VBE graphics mode active |

两份镜像串口的**唯一关键差异**：当前镜像打印 [K] boot: 0x5021 set -> auto-switch to long mode，旧镜像没有。
⇒ 当前镜像会走**长模式自动切换**路径，而 webemu 的 32 位解释器在此处撞上未实现/坏指令（st=-1，见 cpu_min.c:2024/2028）。
**结论：webemu 演示该用「不做自动切换」的镜像**（这也解释了为何旧镜像反而跑得更远）。

## 4. 剩余唯一阻塞（已不由本任务负责）

    [HW] PS/2 controller: absent (port 0x64 reads 0xFF)

⇒ 没有 i8042 键盘，过不了 login:，进不了桌面。**task-20（在 cpu_min.c 里实现 i8042）** 是收尾项。

## 5. 交叉风险：本队的「陈旧产物」有一个**机制性**解释（重要）

Lead 已验证：在 /media/sf_NexOS（VirtualBox 共享目录）里用 **clang/lld 直接写输出**会得到**全零文件且 rc=0**
（LLVM 的 FileOutputBuffer 用 mmap，vboxsf 不持久化 mmap 写）；而 **GNU ld / cp / dd** 正常。
⇒ 这**正好解释**了我在本轮最早发现的「emu.wasm 比 src/cpu_min.c 旧 7-8 天」：
正确的构建从未真正落盘（能落盘的都是误打误撞用了 /tmp + cp 的人）。

**行动规则（已由 Lead 发布，此处固化）：**
1. clang/lld 产物一律先写 /tmp，再 cp 进共享目录；
2. 写完**校验魔数**（wasm 必须是 00 61 73 6d），**不能只看 rc**；
3. 见到「构建成功但行为没变/产物是旧的」，**先怀疑产物是不是全零**，再怀疑源码。

## 6. 我自己的三条判据错误（记录，避免后人重犯）

1. 用 strings emu.wasm 去 grep 注释文本，判断「产物是否含修复」—— **无效**，注释根本不会编进 wasm。
2. 用正则判断「0xEA 是否调用 seg_apply」得到 false，而**直接提取原文显示确有此行** —— 结论性判断改为直接提取。
3. 我把「陈旧产物」当成 M3 的**充分**解释 —— 实测显示旧组合已跑过报告中的故障点；**过度归因**，已更正。

## 7. 修复清单（供 task-29 分派）

| # | 动作 | 落点 | 状态 |
|---|---|---|---|
| 1 | case 0xEA 按 16 位读偏移 + seg_apply 刷新 cs_base | src/cpu_min.c | 已由 gui-designer 落地（task-6） |
| 2 | clang/lld 产物先 /tmp 后 cp；构建自检「魔数 + 非零字节数」 | tools/build.sh、tools/verify_all.sh | 已指派（ai-engineer） |
| 3 | fetch8() 越界即 halt（健壮性；需测负例） | src/cpu_min.c | 待排 |
| 4 | i8042 键盘（收尾阻塞） | src/cpu_min.c | task-20（gui-designer） |
| 5 | 明确 webemu 的**目标镜像**，并让 GUEST_RAM 与内核 256-384 MiB 堆窗口需求对齐（或固定用不做自动切换的镜像） | tools/build.sh / index.html / src/cpu_min.c | **需决策（见 3.1/3.2）** |

## 8. 后续更正与最终状态（2026-11-02，本任务交付后由队友推进）

本节追加，不修改上文 —— 保留审计轨迹。

### 8.1 上文第 0 节的硬规矩需要修正（镜像版本）
经 gui-designer 发现、Lead 复核：
- webemu/os_v2.img = 2026-10-24（8 天前），NexOS/build/os_v2.img = 今天，二者 cmp **DIFFERENT**。
- 因此上文「跑到 login:」这一证据**只对旧镜像成立**；3.2 节的「镜像版本依赖」应升级为「**会使部分结论作废**」。
- 用**今天的**镜像跑，串口只到 1,532 B，**从未出现 login:**。

### 8.2 当前阻塞点已定位到两处真因（都不是栈衔接）
1. **模拟器缺 xchg eax,r32 整族（0x91-0x97）** —— gui-designer 已修（此前只实现过 0x90/nop）。
   修后串口从 1,532 增至 1,572 B，**首次出现** [FBCON] Framebuffer console initialized。
   这也解释了「新旧镜像行为不同」的一半：**旧镜像恰好没用 0x93**。
2. **emu_load_image 丢弃 size，导致 ATA 读全零**（Lead 顺着本文 3.1 节的「容量是否等于镜像实际字节」检查点挖到）：
   - cpu_min.c 的 emu_load_image(...) 里是 (void)size; 因此 g_disk_size_bytes **恒为 0**；
   - ATA 读的边界判断 off < g_disk_size_bytes 因此**恒假**，**每次扇区读都返回全零**；
   - ATA IDENTIFY 有硬编码兜底 24080384u（**旧镜像的精确尺寸**），所以 guest 一直看到 23 MB。
   - 佐证：旧镜像跑到 login 时串口里的 [SFS] mount_at(0) magic Fail bytes=00000000 —— 就是「读回全零」。
   - 这是**硬编码值掩盖真 bug** 的又一例；换镜像尺寸后必然暴露。

### 8.3 因此 task-29 的题面需要重新锚定
原题面（保护模式栈衔接 / 0x1E069 / 0x17116 RET）**已被证伪**：
第 1 节的 far-jmp 宽度判据才是那一轮的真因，且已修。当前真正的最后一公里是 8.2 的两条，与栈衔接无关。

### 8.4 本文档自己的第 4 条判据错误（第 6 节之外新增）
4. 第 3.1 节我给出的**方向对**（容量是否等于镜像实际字节），但我**没有沿它挖到代码**；
   Lead 顺着这条入口挖出了 8.2 的真因。教训：**给出检查点时，要顺手验证它的第一层结论。**

### 8.5 更正：我 3.2 节的「长模式切换」归因**已被实测否掉**

gui-designer 用 `build/os_textboot.img` 做了决定性实验：`TEXT_BOOT` 在**编译期**强制 `boot_switch64=0`
（kernel.cpp:10377-10386），串口里能打印 `[K] boot: TEXT_BOOT image -> 0x5021 auto-switch suppressed`（证明抑制真的生效），
**而它仍然停在同一点**（`[K-VBE] VBE info available (GUI ready)`）。

⇒ **停在长模式切换之外的那条路径上**：3.2 节把差异归因于「当前镜像走 0x5021 长模式切换、webemu 追不上」是**错的**。
   两条串口确实在第 5 行分叉，但那是 0x5021 的打印差异，**不是停因**。

当前已定位的真实阻塞（gui-designer 的数字）：
    guest 停在 `fs_read_sector` 的 **256 字 PIO 读循环**；
    `sectors=1` / `wordReads=1.92 亿` / `cmdWrites=3` / `oobBytes=0`
    ⇒ 不是重发命令、也不是越界读，而是**同一个循环出不去**。
    建议先验的假设：`rep insw`（F3 6D）在模拟器里**没有推进 ECX/EDI** ⇒ 计数永不归零。

（他另用**逐字节校验**确认了 `guest@0x10c1b` 与 `kernel_textboot.elf` 的反汇编一致，
  因此这次 eip→符号 的映射是可信的 —— 与 8.5 之前那次「拿今天的 elf 解释旧镜像」完全不同。）
