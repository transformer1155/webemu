# webemu/tools 清单（task-32 第一步）

> 目的：在写 `verify_all.sh` 之前，先把现状摊开 —— 哪些是真验证入口、哪些是调试残留。
> 方法：逐个读脚本头部与全文（14 个文件），并核对 `README.md` 是否引用。**未运行任何脚本**（闸门被占）。

## 一、总表

| 脚本 | 一句话作用 | 有效？ | README 引用 | 判定 |
| --- | --- | --- | --- | --- |
| `build.sh` | 官方构建：clang wasm32 编译 `src/cpu_min.c` → `emu.wasm` | ✅ | ✅ 快速开始 + 文件表 | **真入口** |
| `build_emu.sh` | 与 `build.sh` **链接参数完全相同**，但路径写死 `/mnt/e/...`、无 CLANG 覆盖、导入检查不失败 | ⚠️ 重复 | ❌ | **重复实现**（见 §三.1，已更正） |
| `_verify.sh` | 干净重建 + 产物存在 + wasm 导入/导出检查 | ✅ | ❌ | **真入口**（建议纳入回归） |
| `_boot_now.js` | Node 引导栈：加载 emu.wasm + os_v2.img，跑到停机/上限 | ✅ | ❌ | **真入口**（被两个脚本调用） |
| `_browser_sim.js` | 复刻 `js/main.js` 的加载路径（`__data_end`、`emu_load_image`） | ✅ | ❌ | **真入口**（前端路径唯一覆盖） |
| `_nettest.js` | 用 `vm` 沙箱 + 假 fetch 单独测 `js/netbridge.js` | ✅ | ❌ | **真入口**（网络层单元测试） |
| `_tx.js` | 客机侧构造帧 → NE2000 TX → 桥接捕获 | ✅ | ❌ | **真入口**（README 的 TX 闭环） |
| `_rx2.js` | 桥接注入帧 → 客机 RX 读取 | ✅ | ❌ | **真入口**（README 的 RX 闭环） |
| `_dma.js` | NE2000 remote DMA 环形缓冲/页寻址往返 | ✅ | ❌ | **真入口**（README 的 DMA 闭环） |
| `_summary.js` | 打印 wasm 导出/导入/大小 + 一次引导，作状态摘要 | ⚠️ 半 | ❌ | 人读报告，非断言 → 可留作诊断 |
| `_verify_vbe.sh` | 跑引导并 grep VBE 标记，含「必需子串」计数 | ⚠️ 半 | ❌ | 有价值但断言写死一条（见 §三.2） |
| `_verify_vbe2.sh` | 打印原始输出 **并 dump `_boot_now.js` 源码** | ❌ | ❌ | **调试残留**（自我检视用） |
| `_compile_probe.sh` | 把 `cpu_min.c` 拷到 /tmp 编译，只看 IMPORTS 数 | ❌ | ❌ | **调试残留**（一次性探针） |
| `_findwasm.sh` | `find` 找 emu.wasm 并重建看落点 | ❌ | ❌ | **调试残留**（路径排查用） |

统计：**14 个脚本中，README 只引用了 1 个（`build.sh`）**。其余 13 个是「只有作者知道怎么用」的状态 ——
这正是「新人无法复现验证」的直接原因。

## 二、按作用分类

### A. 构建（1）
`build.sh` — 唯一被文档引用的入口；自带 `set -e`、相对路径 `cd $(dirname $0)/..`，可移植。

### B. 引导/前端（2）
`_boot_now.js`、`_browser_sim.js` — 两者分别覆盖「内核引导链」与「`js/main.js` 加载路径」，
**不可互相替代**（后者才检查 `__data_end` 之后的镜像放置，前者检查 boot 执行到哪一步）。

### C. 网络（4）
`_nettest.js`（桥接单体）、`_tx.js` / `_rx2.js` / `_dma.js`（NE2000 三个方向）。
这四条正好对应 README「已验证的闭环」表里的网络项，**是回归该覆盖的部分**。

### D. 状态报告（1）
`_summary.js` — 输出人读摘要，没有 PASS/FAIL 断言，适合作为失败时的诊断工具，不适合当回归项。

### E. 调试残留（3）
`_verify_vbe2.sh`、`_compile_probe.sh`、`_findwasm.sh` — 都是「当时为了查某件事」写的一次性脚本：
`_verify_vbe2.sh` 甚至把 `_boot_now.js` 的源码 dump 出来给人看。

## 三、两个具体问题

### 1. ~~`build_emu.sh` 与 `build.sh` 已经漂移~~ —— **本条更正：不成立，我读错了**

**更正说明（重要）**：我第一版写下「两者参数漂移」是**错的**。当时我只读了 `build.sh` 的前 22 行，
看到 `--no-entry --export-all` 就停了，**没有读到后面的 memory 参数，却按「没看到 = 不存在」下了结论**。

读了全文并**用程序提取比对**之后，事实是：

    build.sh     flags: --allow-undefined --export-all --export-memory
                         --initial-memory=100663296 --max-memory=1073741824 --no-entry
    build_emu.sh flags: **完全相同**（集合逐一相等，程序判定 IDENTICAL: true）

两者真正的差异只在**工程性**上，而这一侧全部是 `build.sh` 占优：

| 维度 | build.sh | build_emu.sh |
| --- | --- | --- |
| 路径 | `cd $(dirname $0)/..`（可移植） | 硬编码 `/mnt/e/NexOS/webemu` |
| 编译器 | `CLANG=${CLANG:-clang}`（可用环境变量覆盖） | 硬编码 `clang` |
| 导入检查 | imports≠0 时 **`process.exit(1)`**（会失败） | 只打印数字，**不失败** |
| 产物大小 | 打印 KB | 打印字节 |
| 预清理 | 无（交给 clang 覆盖） | 先 `rm -f emu.wasm` |

⇒ **结论更新：不存在参数漂移，不需要「先并参数」这一步。**
  `build.sh` 已是严格更优者，可直接删除 `build_emu.sh`（但仍按约定：先在 README 写清删谁、为什么）。

**这条错误本身值得记入流程**：我犯的是「读了文件的一部分，把未读部分当作不存在」——
与你们这几天反复出现的「判断用的值不是实际在用的值」同类，只不过这次错在**读者**而不是工具。
以后我报「A 与 B 不同」之前，会对两者的**同一维度做程序化提取比对**，而不是靠通读的印象。

### 2. 断言写死在脚本里，且路径不可移植

- `_verify_vbe.sh` 断言的是 `[HW] VBE: available 1024x768` 这一条字符串，分辨率变了就误报；
  而 README 记录的引导链标记（`[Stage1]`/`[Stage2]`）它并不检查。
- `_boot_now.js`/`_browser_sim.js`/`_tx.js`/`_rx2.js`/`_dma.js`/`_nettest.js` 里大量 **`E:/NexOS/...` 绝对路径**，
  `build_emu.sh`/`_verify.sh` 里是 **`/mnt/e/NexOS/...`** —— 两套硬编码，**陌生人在别的机器上必然跑不通**。
  这是「README 可复现」这条验收标准的**首要障碍**，比脚本数量问题更严重。

⇒ 我把「改成相对路径 / 用环境变量定位仓库根」列为 `verify_all.sh` 的**前置改造项**。

## 四、给 `verify_all.sh` 的覆盖建议（待你定）

| 项 | 用哪个脚本 | 断言形式 |
| --- | --- | --- |
| M1 hello（16 位 `HI!`） | 需新写小型 harness 或复用 `_boot_now.js` 的早期停机点 | 串口输出含 `HI!` |
| M2 引导链 | `_boot_now.js` | 输出含 `[Stage1]`/`[Stage2]`/`Kernel loaded` |
| wasm 新鲜度 | 新增检查 | `emu.wasm` mtime > `src/*.c` mtime，否则 FAIL 并打印差值 |
| 网络 7 项 | `_nettest.js` + `_tx/_rx2/_dma.js` | 各脚本已有 PASS 行，需统一为退出码 |
| 前端加载路径 | `_browser_sim.js` | `__data_end` 放置正确 + `emu_init` 成功 |

**已知要处理的可移植性问题**：上表 6 个 JS 脚本的绝对路径必须先改，否则「干净环境全 PASS」做不到。

## 五、我建议现在不做的事

- **不删任何脚本**：本条只盘点。删除需你批准，且按你的要求**先在 README 写清删谁、为什么**。
- **不写 `verify_all.sh`**：按你的指示，先交盘点，等你定覆盖范围。

## 六、给 README 的补充点（下一步）

1. 快速开始里「`bash tools/build.sh`」之后应加 **`node tools/_verify.sh`**（否则新人建完不知道对不对）
2. 文件表补 `tools/` 一节，把 A/B/C 三类的入口列出来并标注「需 Node」
3. 明确写「所有 tools 脚本必须在仓库根可跑，不得依赖绝对路径」

## 七、2026-11-22 新增（字体 / 镜像诊断）

| 脚本 | 作用 | 用法 |
| --- | --- | --- |
| `gen_font.py` | 从 Consolas 渲染出 8x16 点阵，生成 `src/font8x16.h`（`fb_putc` 的字库） | `python tools/gen_font.py src/font8x16.h` |
| `_font_boot_test.js` | 浏览器同款引导路径跑到底，把帧缓冲导出为 PGM，用于目视检查字形 | `node tools/_font_boot_test.js` |
| `_img_probe.js` | **镜像体检**：加载任意镜像跑到 login/停机/死循环，输出串口尾部、EIP、fb 白/彩色像素数，可 dump 帧缓冲 PGM | `node tools/_img_probe.js <img> [maxInsns] [dump.pgm]` |

**镜像排查要点（2026-11-22 实测）**：`webemu/os_v2.img` 必须是**走 32 位路径**的版本；`NexOS/build/os_v2.img`（QEMU 长模式）在 webemu 里会在 `[K32]` 段跳进 `0x7bf1` 死循环。另：浏览器 HTTP 缓存会继续喂旧 `emu.wasm`/旧镜像，表现为「改了没效果」——`js/main.js` 的 fetch 已加 `cache:'no-store'`。
## 八、2026-11-22 新增（登录 / GUI 回归）

| 脚本 | 作用 | 用法 |
| --- | --- | --- |
| `_login_probe.js` | 登录闭环：boot 到 login，用 PS/2 扫描码注入用户名/密码，验证内核响应 | `node tools/_login_probe.js` |
| `_gui_probe.js` | 完整回归：登录 → shell → 注入 `gui` → 桌面绘制，统计帧缓冲并 dump PPM | `node tools/_gui_probe.js [user] [pass] [outDir]` |

**登录凭据（实测，`bootloader/kernel.cpp:3473`）**：`root / admin`、`guest / guest`。

**PS/2 注入规则（实测）**：**只发 make 码**。该内核把 break 码（`0xNN|0x80`）也解码成字符，发 make+break 会得到 `rroooott` 双份字符。

**fb 归属切换（实测）**：32 位内核的文本 shell 只写 COM1，画面靠 `fb_putc` 描绘；进入 GUI 后内核自己全屏重绘 LFB。模拟器用「guest 写 FB 窗口超过 50 万次」判定内核接管屏幕，此后 `fb_putc` 停用，否则串口日志会糊住桌面。
**GUI 黑屏根因（2026-11-22 定位，内核侧）**：`mforms.cpp` 里 `Host.SetTextGamma` 的声明/实现/注册被 `#if defined(__x86_64__)` 包住，32 位内核因此没有该 icall；而镜像里的 `shell.mex` 无条件调用它 → `clr.cpp:764` 命中 bind==-1 直接 `fault()` → `PaintWall` 失败 → 黑帧被缓存成壁纸并反复 blit = 永久黑屏。证据：镜像偏移 `0x8EA6B`（`Shell::Paint`，32 位 kernel.bin 区）存在，`0x1FA4A8`（`SetTextGamma`）只在 kernel64.bin 区。修复：`gfx_draw.inc` 的 32 位 `#else` 分支补 `extern "C" int gui_set_text_gamma(int sel){(void)sel;return 1;}`，并把 `mforms.cpp` 三处 `#if` 去掉，重建 32 位镜像。