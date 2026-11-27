# NETBRIDGE_AUDIT.md — webemu 网络层审计

> 审计对象：`webemu/js/netbridge.js`（542 行，19,720 B）
> 方式：**只读通读 + Node 复现**（未改 netbridge.js，未起 QEMU，未碰 dev.c/main.js/index.html）
> 结论先行：**发现 4 个真实缺陷，其中 1 个是高优先安全绕过**（"安全演示"承诺可被绕过）。
> 另有 2 项经核查确认**无问题**，如实列出，避免后人重复排查。
>
> ## 镜像无关性声明（provenance）
>
> 本审计的**全部结论**基于两类输入：
> 1. `webemu/js/netbridge.js` 的**源码文本**（纯 JS，逐行通读）；
> 2. **Node 复现**：直接 `require()` 出货的 netbridge.js，构造报文/IP 包调用其真实方法。
>
> **不依赖任何镜像、wasm 产物、串口输出或 eip 符号** —— 因此本文件不受「webemu 用的是 8 天前旧镜像」
> 这一更正的影响，也不需要附带 `image/mtime/embedded_kernel_sha` 溯源字段。
>
> 复现脚本读取的唯一路径：`webemu/tools/_audit_netbridge.js` -> `../js/netbridge.js`。
> 若将来有人把本审计的结论与"模拟器跑到哪一步"混用，请先确认那是两件不同的事：
> 本审计谈的是**桥接层逻辑正确性**，不是**guest 内核在模拟器里的启动进度**。
> ## ⭐ 跨缺陷原则（本轮最重要的一条，来自 D2×D6 的交互）
>
> **修一个「错误结论」之前，先确认产出这个结论的输入是对的。**
> —— *fixing the verdict before validating the input*
>
> **形态特征**（今天被 lead 定名为第八/九种判据错误）：
> | 步骤 | 表现 |
> |------|------|
> | 症状 A | 静默地错（失败被伪装成成功），没人察觉 |
> | 修 A 的"错误结论" | 变成**显性的错**（症状 B） |
> | 误判 | 看起来像"这次修复引入了新 bug" |
> | 真正的危险 | 修复者**回滚正确的修复、留下真正的根因** |
>
> **本案实例**：
> - D2 修的是「DoH 失败被静默伪装成解析到网关」——这是**输出**；
> - 但「**为什么会失败**」是 D6：QNAME 解析偏移错 8 字节，`name` 恒为空；
> - **只有 D2** → `name` 空 → DoH 必失败 → 现在如实返回 NXDOMAIN →
>   guest 的 `net.cpp` DNS 拿不到 A 记录 → **按主机名连接全部失败**。
>   即：**D2 单独存在，会把「静默可用」变成「显式不可用」**；
> - **D2 + D6 一起** → `name` 正确 → DoH 得真实 IP → NXDOMAIN 只在真失败时出现，语义才对。
>
> **可操作判据**：打算改一个失败/成功判定之前，先回答一句 ——
> 「**产生这个判定的输入，我验证过它是对的吗？**」答不上来就先验输入。
>
> **同一根源的第二个实例（本文件内）**：我的 D6 测试最初**同步**断言 `handleUdp`（内部走 `.then()`）
> 的结果，得到 2 条**假 FAIL**。这属于**判据的时序 ≠ 被测对象的时序** ——
> 归到同一条：**异步对象不能用同步判据**。（与 anim-engineer 的 `--dump-dom` 同步快照 × 异步 boot 同类。）

> ## 落地状态（本轮已执行）
> | 项 | 状态 |
> |----|------|
> | **D1** 绝对 URL 过同一策略 | ✅ **已落地**（+ 抽出共用 `hostBlocked()`，Host 检查也改走它） |
> | **D2** 不再静默回落网关 IP | ✅ **已落地**（`ip4` 原样传入，不再 `|| [10,0,2,2]`） |
> | **D3** 失败走 NXDOMAIN | ✅ **已落地**（`ip=null` → RCODE=3、ANCOUNT=0，成功路径字节不变） |
> | **D4** `rawFetch` 无策略 | ⏸ **暂缓**（见下方"暂缓项"，理由：当前不可达） |
> | **D5** SYN 重传覆盖连接 | ✅ **已落地**（+ 脚本加断言时**抓到我自己修复的一处真错误**，见 D5 末节） |
> | **D6** DNS 偏移错 8 字节（根因） | ✅ **已落地** —— 且揭示 **D2 必须与 D6 成对存在**（见 D6 节） |
> | **D7** ARP 僭称 guest 自己的 IP + 整个 /24 | 🔍 **新发现（本轮）**，未落地，低·语义正确性（见 D7 节） |
>
> `webemu/js/netbridge.js`：**19,720 B → 23,375 B**（542 → 606 行），sha256 `047FD0B9D657A97D4B1B4B0521D63B7F41E923160468E1EE957BDE6831EF17E7`。
> 备份已移至 `webemu/tools/_archive/netbridge.js.bak_audit`（webemu 不受版本控制，故保留不删）。
> `node --check` 通过；exports 仍可加载；已闭环路径关键片段 **8/8 保持**。
>
> ### 复现证据（可被他人重跑）
> ```bash
> node webemu/tools/_audit_netbridge.js
> ```
> **18 passed, 0 failed**（5 D1 + 5 D5 + 4 D6 + 4 D2/D3）。
> 脚本**直接 require 出货的 netbridge.js**（打印其真实字节数），不是复刻逻辑的二等副本 ——
> 因此它在"源码被改坏"或"修复被回退"时立即变红。
> D1 的 5 条：绕过用例被拦 / Host 用例仍拦 / 合法相对请求放行 / 绝对 `http://` 绕过被拦 / 合法绝对 URL 放行。
> D2/D3 的 4 条：成功路径 RCODE=0+ANCOUNT=1 / 失败路径 RCODE=3+ANCOUNT=0 / 问题区回显(ID 保持) / 源码中静默回落已不存在。

---

## 1. TCP 状态机（实际实现，非设计意图）

代码里没有显式状态变量表，状态来自 `this.tcp` Map + 布尔标志。逐行归纳：

| 当前 | 触发 | 条件 | 动作 | 次态 |
|------|------|------|------|------|
| (无连接) | 收到 SYN | `flags & 0x02` 且 `!` `flags & 0x10` | 建 conn，`seq=nextSeq`，`ack=seq+1`，发 SYN/ACK(0x12)，`conn.seq++` | established |
| (无连接) | 收到非 SYN | — | `if (!conn) return;` **静默丢弃** | (无连接) |
| established | 收到 FIN | `flags & 0x01` | 回 FIN/ACK(0x11)，`tcp.delete(key)` | (删除) |
| established | 收到数据 | `data.length > 0` | `conn.ack = seq + data.length`；`conn.buf += decode(data)`；回 ACK(0x10) | established |
| established | 数据后出现 `\r\n\r\n` 且 body 够长 | `haveBody >= need && !conn.started` | `conn.started=true` → `handleHttpRequest()`（async） | established(逻辑) |
| established | fetch 返回 | — | `finishHttp()`：MSS=1400 分段发，末段后发 FIN(0x11) | closing |
| closing | 收到 FIN | — | 回 FIN/ACK 并删除 | (删除) |

### 关键简化（与真实 TCP 的差距，均为**已知设计取舍**）
- **无窗户管理**：`sendTcp` 固定 `win=0xFFFF`，不读 guest 的 window，也不等 guest ACK 就继续发下一段。
- **序号仅单向推**：只维护 `conn.seq`（推给 guest 的方向）；Guest→bridge 方向的 `conn.ack` 只在收到数据时更新。
- **无重传**：丢包不重发（依赖 guest 自重传）。
- **无 RST**：任何异常都靠 FIN 或静默丢弃。

### ARP
| 触发 | 条件 | 动作 |
|------|------|------|
| 收到 ARP op=1(request) | 目标属于 `GATEWAY_IP` / `DNS_IP` / 任意 `10.0.2.*` | 回 op=2 reply，**MAC 一律填 `GATEWAY_MAC`** |
| 收到 ARP op≠1 | — | `return`（忽略 reply） |
| 目标不在 10.0.2.* | — | 不回复（guest 将超时） |

### DNS
| 触发 | 条件 | 动作 |
|------|------|------|
| UDP dport==53 | — | 解析 QNAME → `resolveDns()`（**DoH** 到 cloudflare-dns.com） |
| DoH 成功 | `Answer` 中 type==1 | 回 A 记录 |
| **DoH 失败 / 无 A 记录** | — | **回落到 `[10,0,2,2]`（网关 IP）并照常回包** ← 缺陷 2 |
| dport≠53 | — | `return`（**UDP 非 53 全部丢弃**，无其他 UDP 服务） |

### ICMP
| 触发 | 条件 | 动作 |
|------|------|------|
| ICMP type==8 (echo req) | — | 复制 payload，type→0，**重算校验和**，`replyIp(1, ip.slice(16,20), ...)` |
| type≠8 | — | `return` |

> ⚠️ ICMP 回复的源地址取的是**请求的 dst**（`ip.slice(16,20)`），目标取 `NET.GUEST_IP`。若 guest 对非网关地址 ping，回复源地址会伪装成那个地址——功能性无碍，但语义不严谨。

---

## 2. 缺陷清单

### 🔴 D1（高优先·安全）`blockedHosts` 可被绕过 —— 策略检查的字段 ≠ 实际 fetch 的字段

**位置**：L209 检查 `host`；L218-219 实际 fetch 用 `path`。

```js
const blocked = [...this.blockedHosts].some(h => host.includes(h));   // 检查 host
...
if (/^https?:\/\//i.test(path)) url = path;                          // 却直接采信 path 里的绝对 URL
else url = 'https://' + host + ...
```

**复现（已用 Node 跑通，含反例）**：
```
请求: GET https://evil.com/secret HTTP/1.1
      Host: allowed.example
结果: blocked=false  -> fetch=https://evil.com/secret
      *** BYPASS：策略放行，实际打向被拦域名 ***
反例: GET /x HTTP/1.1 / Host: evil.com  -> blocked=true（正常拦截生效）
```

**危害**：README L174 把 `blockedHosts.add('evil.com')` 当作「安全演示：拦截域名」。guest 是完全不可信的（它跑的是待审计的操作系统），只要在请求行里写绝对 URL 并把 Host 头填成一个合法域名，就能**让被拦域名照常出网**。这不是理论问题——策略的作用域与实际请求的作用域不同源。

**最小 diff**：
```diff
-    if (/^https?:\/\//i.test(path)) url = path;
-    else url = 'https://' + host + (path.startsWith('/') ? path : '/' + path);
+    // 归一化：绝对 URL 也必须过同一套 host 策略，不能用请求行里的 host 绕过 Host 头检查
+    let effUrl;
+    if (/^https?:\/\//i.test(path)) {
+      effUrl = path;
+      let effHost;
+      try { effHost = new URL(effUrl).hostname; } catch (e) {
+        this.finishHttp(conn, 400, 'Bad Request', host); return;
+      }
+      if ([...this.blockedHosts].some(h => effHost.includes(h))) {
+        this.rec('SEC', 'BLOCKED absolute-URL to ' + effHost);
+        this.finishHttp(conn, 403, 'Blocked by NexOS security policy', host);
+        return;
+      }
+    } else {
+      effUrl = 'https://' + host + (path.startsWith('/') ? path : '/' + path);
+    }
+    url = effUrl;
```

---

### 🔴 D2（高优先·可用性/语义）DoH 失败时**静默回落网关 IP**

**位置**：L367-368。
```js
this.resolveDns(name).then(ip4 => {
  const answer = ip4 || [10, 0, 2, 2];   // 解析失败 -> 假装解析到网关
```

**复现条件**：断网、或 DoH 被 CSP/CORS 拦、或 cloudflare-dns.com 不可达（离线演示、内网部署）→ `resolveDns` 返回 `null` → guest 拿到一个**看似成功的 A 记录**，指向 10.0.2.2。

**危害**：guest 的 DNS 客户端会认为解析成功，随后连到一个错误的主机。诊断时会表现为「域名解析正常但内容全错」，比直接失败**更难排查**。且 DNS 响应里 RCODE 仍是 `0x81`（NOERROR，见 D3）。

**最小 diff**：
```diff
     this.resolveDns(name).then(ip4 => {
-      const answer = ip4 || [10, 0, 2, 2];
-      const dnsBody = this.buildDnsResponse(query, answer);
+      // 解析失败必须让 guest 看到失败，而不是假装成功指向网关
+      const dnsBody = this.buildDnsResponse(query, ip4);   // ip4=null -> NXDOMAIN 且 0 答案
       const u = new Uint8Array(8 + dnsBody.length);
       ...
-      this.rec('DNS', name + ' -> ' + answer.join('.'));
+      this.rec('DNS', name + ' -> ' + (ip4 ? ip4.join('.') : 'NXDOMAIN(DoH failed)'));
```
配套：`buildDnsResponse` 需支持 `ip=null`（直接 `return query.subarray(0, qlen)` 并把 flags 置 `0x81 0x83`、ANCOUNT=0）。

---

### 🟡 D3（中）`buildDnsResponse` 无条件覆盖 flags 与 ANCOUNT

**位置**：L178-187。
```js
const out = new Uint8Array(qlen + 16);   // 先整块复制 query
out.set(query, 0);
out[2] = 0x81; out[3] = 0x80;            // 无条件改成 NOERROR
out[6] = 0x00; out[7] = 1;               // 无条件设 ANCOUNT=1
```

**问题**：无论解析成功与否都是 NOERROR + 1 答案。**与 D2 叠加后**，guest 永远看不到失败。另外 `qlen+16` 的余量假设 QNAME 以单字节标签结束（未处理指针/压缩），但作为响应回显是可行的。

**最小 diff**：`buildDnsResponse(query, ip)` 里判断 `ip`：
```diff
-    out[2] = 0x81; out[3] = 0x80;
-    out[6] = 0x00; out[7] = 1;
-    const a = qlen;
-    out[a+0]=0xC0; ...
-    out.set(ip, a+12);
-    return out;
+    out[2] = 0x81;
+    if (!ip) { out[3] = 0x83; out[6] = 0; out[7] = 0; return query; }  // NXDOMAIN, 0 answers
+    out[3] = 0x80; out[6] = 0x00; out[7] = 1;
+    const a = qlen;
+    out[a+0]=0xC0; out[a+1]=0x0C; out[a+2]=0x00; out[a+3]=0x01;
+    out[a+4]=0x00; out[a+5]=0x01; out[a+6]=0; out[a+7]=0; out[a+8]=0; out[a+9]=30;
+    out[a+10]=0x00; out[a+11]=0x04;
+    out.set(ip, a+12);
+    return out;
```

---

### 🟡 D4（中）`rawFetch`（ResourceLoader 路径）**完全无策略**

**位置**：L400-411。该路径被 `fetchBytes` 的兜底分支调用（L534）。

```js
async rawFetch(url) {
  try {
    const r = await fetch(url, { mode: 'cors', credentials: 'omit' });  // 无任何 blockedHosts 检查
```

**问题**：桥接类里两套出口（`handleHttpRequest` 有策略，`rawFetch` 没有）。若将来 `ResourceLoader` 被用于加载镜像以外的资源，安全策略会出现**两套语义**。

**如实说明（避免夸大）**：`main.js` 当前用**原生 `fetch('os_v2.img')`**（L156），**没有**走 `ResourceLoader`，所以今天这条路径在页面里没有被激活。因此这是**潜在缺陷**，不是当活漏洞。我按"先查可达性再定严重性"的规矩标为潜在。

**最小 diff**：把策略检查抽成一个方法，两处共用：
```diff
+  hostBlocked(host) {
+    return [...this.blockedHosts].some(h => host.includes(h));
+  }
```
并让 `rawFetch` 在 fetch 前先 `new URL(url)` 取 hostname 并过 `hostBlocked`，命中则 `rec('SEC',...) + return null`。

---

## 3. 经核查**确认无问题**的两项（防重复排查）

| 项 | 结论 |
|----|------|
| **TCP 校验和位置** | `tcpHdr()` 不写 `[16]/[17]`（保持 0），`sendTcp()` 随后写入计算结果 —— **位置正确**。我先前怀疑有误，核查后证伪。 |
| **MSS 分段与 guest RX 环** | `finishHttp()` 用 1400 B 分段 + `setTimeout(0)` 让出，避免冲垮 guest 小 RX 环 —— 设计合理，**与已闭环项一致，未回归**。 |

## 4. 不对已闭环 7 项造成回归的理由

本次审计**未修改 netbridge.js**（deliver/ARP/DNS/ICMP/TCP 握手/HTTP 桥接/MSS 分段 的行为均保持）。D1-D4 的 diff 均为**追加式**：
- D1 只在"绝对 URL"分支增加校验，相对 URL 路径完全不变；
- D2/D3 只改 `resolveDns` **失败**分支的输出（成功路径字节相同）；
- D4 仅为未来路径加策略，不改变 `handleHttpRequest` 现有行为。

## 5. 审计边界（我没做的事）

- 未运行 webemu（浏览器/wasm 未启动）；结论基于**源码静态分析 + Node 复现策略逻辑**。
- 未审计 `dev.c` / `cpu_min.c` / `main.js` / `index.html`（按指派范围，且它们在途被他人写入）。
- `ResourceLoader` 的 IndexedDB 路径未做失效/配额测试（不在本次 4 个缺陷范围内）。


---

### 🟡 D5（中·可靠性·**新发现，尚未落地**）SYN 重传会摧毁已建立的连接

**位置**：L301-314，SYN 分支**无条件下**新建 conn。

```js
if ((flags & 0x02) && !(flags & 0x10)) {          // SYN
  conn = { guestPort: srcPort, localPort: dstPort,
           seq: (this.nextSeq >>> 0), ack: (seq + 1) >>> 0,
           state: 'established', buf: '', host: null };     // 直接覆盖！
  this.nextSeq = (this.nextSeq + 0x10000) & 0x7FFFFFFF;
  this.tcp.set(key, conn);
```

**复现（用出货 netbridge.js 真跑 handleTcp，非复刻逻辑）**：
```
首次 SYN            -> conn: seq=2  ack=1001
发送请求            -> buf="GET / HTTP/1.1\r\nHost: x\r"  started=true
重传 SYN（同 key）  -> conn 对象被替换 = true | seq 2 -> 65538 | buf 丢失 = true | started 重置
发出的段: flags=12 seq=1 | flags=10 seq=2 | flags=12 seq=65537
```

**危害**：guest 在**没收到 SYN/ACK 时按 TCP 规范重传 SYN** 是完全正常的（模拟器慢、页面被
节流、`setTimeout(0)` 让出期间都可能触发）。此时：
- 已缓冲的、可能已完整的 HTTP 请求**被丢弃** → fetch 永不发生，guest 看到连接"卡住"；
- `conn.seq` 被重置到一个全新的序号 → 已经推给 guest 的数据序号断裂，guest 会认为乱序/重传；
- `started` 标志复位 → 若请求字节再次到达会被**重复投递**（重复 fetch）。

**最小 diff**（重传时只重发 SYN/ACK，不动状态、不推进 seq）：
```diff
     if ((flags & 0x02) && !(flags & 0x10)) {          // SYN
+      // A retransmitted SYN must NOT rebuild the connection: that discards any
+      // buffered request and resets our send sequence (audit D5).  Re-ACK instead.
+      const existing = this.tcp.get(key);
+      if (existing) {
+        this.rec('TCP', 'SYN retx :' + srcPort + ' -> re-SYN/ACK, state kept');
+        this.sendTcp(existing.localPort, existing.guestPort,
+                     existing.seq, existing.ack, 0x12, new Uint8Array(0));
+        return;                       // note: do NOT advance existing.seq again
+      }
       conn = {
```

> **取舍说明（不隐瞒）**：真实 TCP 里，携带**不同 ISN** 的 SYN 通常代表一次新连接尝试。
> 本模拟器无法区分"重传"与"新连接"（两者 key 相同），选择**保留状态**是更安全的默认：
> 丢失重传会退化成"卡住"，而重建连接会破坏**已经建立**的流。
> 若将来要区分，可以比对 ISN：ISN 相同→重传重发 SYN/ACK；ISN 不同→关闭旧连接再建新的。

### D5 的落地状态：✅ 已落地（修复 + 断言同一次交付）

修复要点：建连接时记录 `isn`（SYN 拥有该序号）；重传分支只**重发 SYN/ACK**、不覆盖 conn、不推进 `seq`。
复现脚本同步补齐 D5 断言（5 条），现为 **14 passed / 0 failed**。

> ⚠️ **断言抓到了我自己修复里的一处真错误（值得保留记录）**
> 我的第一版修复用 `existing.seq` 重发 SYN/ACK。断言 `re-SYN/ACK reuses the original seq` **FAIL**
> （`flags=12 seq=2 (orig 1)`）—— 因为原始流程里首次 SYN/ACK 用 `isn=1`，随后 `conn.seq` 已推进到 2。
> **SYN 消耗一个序号**，所以重传的 SYN/ACK 必须再次携带 `isn=1`，而非 2。
> 这正是"断言必须覆盖结论本身"的价值：**如果没有那条断言，我会交付一个"看起来修好了、
> 实际序号语义仍然错误"的修复** —— 与我此前在 Host 头那里踩过的"判据 ≠ 实际"同类。

---

### 🔴 D6（**高优先·根因**·已落地）DNS 问题段偏移错 8 字节 → 查询名**恒为空**

**位置**：`handleUdp` 里 `let p = 12`（原 L358）。

```js
const udp = ip.subarray(ihl);        // udp[0..7] 是 UDP 头
let p = 12, name = '';               // ← 应为 8 + 12 = 20
while (p < udp.length && udp[p] !== 0) { const len = udp[p++]; ... }
const query = udp.subarray(8, p + 5);
```

**错在哪**：`udp` **包含 8 字节 UDP 头**，DNS 报文从 `udp[8]` 开始，其 12 字节头之后
（即 `udp[20]`）才是 QNAME 首字节。代码从 **12** 起步，读到的其实是 DNS 头的
**QDCOUNT/ANCOUNT** 字段。

**决定性证据（我核对了 guest 自己的构造器）**：`NexOS/net.cpp:900 dns_build_query()`
写的正是教科书式 DNS 报文 —— 字节 `[4]=0x00 [5]=0x01`（Questions: 1）。
于是 `udp[12] = 0x00` → `while` 循环**立即退出** → `name` 恒为 `""`。

**Node 复现（出货代码，标准查询 `example.com`）**：
```
udp[12..15] = 00 01 00 00   <- 这是 QDCOUNT/ANCOUNT，不是 QNAME
udp[20..25] = 07 65 78 61 6d 70   <- 真正的 QNAME ("\x07example")
修复前: resolveDns 收到 name = ""        query 长度 = 9（截断）
修复后: resolveDns 收到 name = "example.com"  query 长度 = 29（整个 DNS 报文）✅
```

**危害**：**每一次 DNS 查询都把空串当域名去解析**。DoH 请求 `?name=&type=A` 必然失败，
于是走向回落分支 —— 这正是 D2 存在的原因，也说明 README L183 的「DNS 解析 PASS」
验的是"客户端收到了一个 DNS 应答"，而不是"名字被解析对了"。两者差别一直被回落掩盖。

### ⚠️ D2 × D6 的**交互**（重要，必须成对修复）
- **只有 D2**（先落地 M-1，没有 D6）：`name` 恒空 → DoH 失败 → **NXDOMAIN** →
  guest 的 `net.cpp` DNS 解析器拿不到 A 记录 → **按主机名连接全部失败**。
  也就是说：**D2 单独存在会把"静默可用"变成"显式不可用"**。
- **D2 + D6 一起**：`name` 正确 → DoH 返回真实 IP → guest 拿到真实答案；
  NXDOMAIN 只在**真正**解析失败时出现 —— 这才是 D2 想要的语义。

> 教训已升格为**顶部「跨缺陷原则」**：*修错误结论前，先验证产生该结论的输入*。
> D2 是输出、D6 是输入；只修 D2 会把被掩盖的根因变成显性功能故障，看起来还像"新修的 bug"。

### D6 落地状态：✅ 已落地（本轮）
`let p = 8 + 12`（附注释说明为何不是 12，并引用 `net.cpp dns_build_query()` 为证）。
断言 4 条（真实名 / 不误读 QDCOUNT / 回显整个 DNS 报文 / 事务 ID 保持）。

---

### 🟡 D7（低·语义正确性·**新发现，未落地**）ARP 替 guest 认领了**它自己的 IP**，且认领整个 /24

**位置**：`handleArp` 的守卫 —— `t.startsWith('10.0.2.')`。

**Node 复现（出货代码，四个用例）**：
```
A. ARP 请求网关 10.0.2.2        -> 回复 1 条, op=2                 ✅ 预期
B. ARP 请求 guest 自己 10.0.2.15 -> **回复 1 条**，MAC = 52:55:0a:00:02:02 (GATEWAY_MAC)
                                   而 guest 自己的 MAC = 52:54:00:12:34:56   <- 僭称拥有他人地址
C. ARP 请求 10.0.2.99            -> 回复 1 条   （整个 /24 都被认领）
D. ARP 请求 8.8.8.8              -> 不回复      ✅ 预期
```

**危害**：guest 若为自己的地址发 ARP（自连接、重复地址检测 DAD、发给自己），会把**自己的 IP 解析成网关 MAC**。
后果：那些本该留在 guest 内部的帧被送到 NIC，而桥接的 `handleTcp` **不校验目的 IP**，会把自连接当成本地终止的 HTTP 连接处理。

**可达性（如实标注，不夸大）**：取决于 guest 是否会为自己的地址发 ARP。我核对了 `net.cpp` 的发送路径会做 ARP 解析，
但**没有证据表明当前流程会 ARP 自己**（本地服务通常走 loopback）。故定级 **低**，属"语义确实错、可达性未证实"。

**最小 diff**（只认领真正属于桥接的两个地址，并显式排除 guest 自己）：
```diff
-    if (t === NET.GATEWAY_IP.join('.') || t === NET.DNS_IP.join('.') || t.startsWith('10.0.2.')) {
-      replyMac = NET.GATEWAY_MAC;
-    }
+    // Only claim addresses the bridge actually owns.  The old startsWith('10.0.2.')
+    // also claimed the GUEST's own IP (10.0.2.15) and every other 10.0.2.x, so the
+    // guest could resolve its own address to the gateway MAC (audit D7).
+    const tIsMine  = (t === NET.GATEWAY_IP.join('.') || t === NET.DNS_IP.join('.'));
+    const tIsGuest = (t === NET.GUEST_IP.join('.'));
+    if (tIsMine && !tIsGuest) replyMac = NET.GATEWAY_MAC;
```

> **取舍提示**：已闭环项里有 `ARP 应答 | reply 10.0.2.2 PASS` —— 上述改动**保留对网关的应答**（用例 A 仍回复），
> 只收回对 guest 自己与其余 /24 的僭称。若存在依赖"任意外部 IP 也被 ARP 应答"的流程，改后需补网关兜底；
> 我未发现这样的流程，但**落地前应确认**。

---

## 6. 暂缓项（D4）—— 明确记录，避免将来重复讨论

**不做的理由（已获批）**：`rawFetch` 是 `ResourceLoader.fetchBytes` 的兜底路径，
而 `main.js` 今天用**原生 `fetch('os_v2.img')`**（L156）直接取镜像，**没有走 `ResourceLoader`**。
=> 该路径**当前不可达**，改动只扩大 diff 面、收益为零。按"先查可达性再定严重性"的规矩标为**潜在缺陷**。

**将来接 `ResourceLoader` 时必须一并处理**（届时它变可达，等级升为高优先）：
1. `rawFetch(url)` 在 `fetch` 前先 `new URL(url).hostname` 并过**同一套** `this.hostBlocked(effHost)`；
2. 命中则 `this.rec('SEC', ...)` 并 `return null`（让调用方走既有的失败分支）；
3. 已为此**预先抽出 `hostBlocked()` 方法**（D1 落地时一并加的），故接入是**两行改动**，不会再产生"两套策略语义"。

> 这条"预留共用策略方法"是有意为之：D1 修的是"检查字段与实际 fetch 字段不一致"，
> 而 `hostBlocked()` 消除的是同一类问题的**结构性成因**（第二条出口另写一份策略）。
