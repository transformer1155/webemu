# DEV_C_STATUS.md — is `src/dev.c` live code, or dead code?

Read-only inventory, requested after it emerged that `dev.c` may not be linked at all.
Nothing was modified to produce this document: `dev.c`, `cpu_min.c` and `main.js` are untouched.

## TL;DR

**`dev.c` is dead code.** No build in the tree compiles it. The live emulator is a single
self-contained file, `src/cpu_min.c`, which has a working implementation of *every* subsystem
`dev.c` implements — and several `dev.c` lacks.

Recommendation: **(b) mark `dev.c` obsolete/archived; treat `cpu_min.c` as the single source of truth.**
Reasoning in the last section.

## 1. The file itself

```
webemu/src/dev.c      486 lines   18,393 B   mtime 2026-10-24 05:09
webemu/src/dev.h      112 lines    3,519 B   mtime 2026-10-24 05:04
webemu/src/cpu_min.c  2,630 lines 122,250 B  mtime 2026-11-01 11:01   <- the live one
```

`dev.c` exports 27 functions (in file order):
```
memset@24 memcpy@29 phys_ptr@55 phys_read@62 phys_write@70 dev_disk_read@83
dev_serial_pop@104 dev_serial_pending@110 dev_serial_push@115
ata_disk_ok@168 ata_find@172 ata_word@179
pci_vendor@193 pci_device@198 pci_class@203 pci_subclass@208
inb@224 outb@317 inw@394 outw@409 ind@430 outd@448
dev_get_fb@457 dev_get_fb_w@458 dev_get_fb_h@459 dev_get_fb_bpp@460 dev_init@465
```
`cpu_min.c` exports/functions 85, including: `gdt_load`, `load_sreg`, `ram_ptr`, `serial_out`,
`fb_putc`, `vbe_fill_info_block`, `bga_write/read`, `irq_assert`, `pit_tick`, `cpu_check_irq`,
`decode_rm`, `vbe_int10`, `bios_int`, `pci_find/config_read/config_write`,
`ata_build_identify`, `ata_start_read`, `ata_read_word`, **`ata_write_word`**, `ata_read_reg`,
**`ata_write_reg`**, a full **NE2000 NIC** (`nic_*`, `net_push_frame`), and the emu entry points.

## 2. Is dev.c linked?  No — by any build path

```
tools/build.sh      -> clang ... src/cpu_min.c -o emu.wasm        (only cpu_min.c)
tools/build_emu.sh  -> clang ... src/cpu_min.c -o emu.wasm        (only cpu_min.c; comment:
                       "cpu_min owns BIOS+memory+FB (self-contained); no dev.c/boot.c link")
README.md:19-20     -> "src/cpu_min.c | CPU core: x86 interpreter + BIOS + memory + peripherals (self-contained)"
```
There is no Makefile in `webemu/`, and no other script references `dev.c`.

### The decisive check: what the shipped artifact actually exports

Parsed from the real WebAssembly export sections (not substring search):

| export | emu.wasm (live, from cpu_min.c) | webemu.wasm (stale, modular) |
|---|---|---|
| `ram_base` | **yes** | no |
| `mem_base` | no | **yes** |
| `emu_run` / `emu_init` / `emu_load_image` | yes | yes |
| `dev_serial_pop` / `dev_serial_push` | yes | yes |
| `fb_w` / `fb_h` / `dev_get_fb` / `dev_get_fb_bpp` | yes | yes |
| `dev_init` | no | yes |

`webemu.wasm` (17,430 B, 2026-10-24 05:17) is the **old modular build** (the dev.c/boot.c/cpu.c
lineage). `emu.wasm` (54,775 B, 2026-11-01 11:04) is what `main.js` fetches.

## 3. Per-subsystem comparison: dev.c vs cpu_min.c

| dev.c subsystem | cpu_min.c equivalent | verdict |
|---|---|---|
| `memset` / `memcpy` | `memset@9` / `memcpy@14` | present (identical role) |
| `phys_ptr`/`phys_read`/`phys_write` (32 MB RAM + LFB shadow @0xFD000000) | `ram_ptr`/`phys_read@173`/`phys_write@182`; `GUEST_RAM 32MB`, `FB_BASE 0xFD000000`, `FB_SIZE 4MB` | present, **same sizes** |
| `dev_disk_read` | `dev_disk_read@2616` + `ata_load_sector` | present, richer |
| COM1 serial (LSR=0x60, ring buffer, push/pop) | `serial_out@280`, `dev_serial_push/pending` | present |
| ATA PIO **read** (`ata_word`, 0x20/0xEA) | `ata_start_read`, `ata_read_word`, `ata_build_identify` | present, richer (**real IDENTIFY block**) |
| ATA **write** — dev.c has **none** (0x31 unhandled; data writes fall through) | `ata_write_word@2240`, `ata_write_reg@2276` | **cpu_min.c only** |
| Bochs VBE DISPI 0x1CE/0x1CF | `bga_write@354` / `bga_read@361` | present |
| — (dev.c has no BIOS INT) | `vbe_int10@621`, `bios_int@659` | **cpu_min.c only** |
| PIC/PIT init | `irq_assert`, `pit_tick`, `cpu_check_irq`, `irq_begin` | present, richer (real IRQ model) |
| i8042 / PS/2 | PS/2 handling present | present |
| PCI config 0xCF8/0xCFC (2 fake devices) | `pci_find`, `pci_config_read/write` | present, richer |
| — (dev.c has **no NIC**) | full NE2000: `nic_write_reg`, `nic_io_write`, `net_push_frame` | **cpu_min.c only** |
| Framebuffer accessors `dev_get_fb_w/h` | `fb_w`/`fb_h` exports | present (renamed) |
| `dev_init(disk,size)` | `emu_init@2575`, `emu_load_image@2581` | present (renamed) |

**dev.c offers nothing cpu_min.c lacks.** cpu_min.c additionally has: BIOS `INT 10h` handling,
a real IRQ/PIC/PIT model, a full NE2000 NIC, ATA *write* support, and GDT/segment machinery.

## 4. A live bug this inventory exposed (in `main.js`, not in dev.c)

`js/main.js:194` calls:
```js
const ramBase = ex.mem_base();      // main.js, fetched emu.wasm
```
But `emu.wasm` exports **`ram_base`**, not `mem_base` (verified from the export section; 73 exports,
`ram_base` present, `mem_base` absent). There is **no fallback anywhere in main.js**
(`ram_base` occurs 0 times, `mem_base` once).

So the browser boot sequence should throw `ex.mem_base is not a function` at that line.
`mem_base` is the **old modular API** — it exists only in the stale `webemu.wasm`.
I did **not** change it (main.js is outside my scope and belongs to the webemu front-end work);
flagging it because it is exactly the "two implementations coexist" failure mode this document
is meant to eliminate. Fix is presumably `ex.mem_base()` -> `ex.ram_base()` (one line), but that
is for the owner to confirm against a working boot.

## 5. Verdict and reasoning

**Recommendation: (b) — mark `dev.c`/`dev.h` obsolete and keep `cpu_min.c` as the only implementation.**

Reasons, in order of weight:

1. **strict superset.** Every capability in dev.c exists in cpu_min.c (section 3), and cpu_min.c
   adds BIOS INT handling, IRQ/PIC/PIT, NE2000, and ATA write. Wiring dev.c in would *remove*
   working features unless those are ported first.
2. **It never had effect.** No build compiles it, so nothing in `dev.c` has ever influenced a
   shipped artifact. Any fix applied there would be unobservable — the worst kind of change:
   it looks like progress and produces none.
3. **Re-wiring means re-verifying everything.** Option (a) (link dev.c and gradually replace
   cpu_min.c) requires re-establishing M1/M2/M3 acceptance for the whole boot chain, on a
   2,630-line file that is currently the only known-good copy. That is a large, risky project
   with no user-visible payoff.
4. **Cost of doing nothing is near zero**, provided the file is clearly marked: it is 486 lines
   that no build reads. The real risk is *misreading it as live* — which is what happened
   (task-5 was scoped as "implement dev.c's peripherals", and that work would have been invisible).

A middle path worth noting, if module boundaries are wanted later: extract subsystems *out of*
`cpu_min.c` into separate translation units and link those. That keeps one implementation
while getting structure — the opposite direction from reviving dev.c.

## 6. Action items (for the owner, not done here)

| # | action | file |
|---|---|---|
| 1 | Mark `dev.c`/`dev.h` as obsolete at the top (comment: not linked by any build; see this doc) | `webemu/src/dev.c`, `dev.h` |
| 2 | Decide `main.js:194` `ex.mem_base()` -> `ex.ram_base()` | `webemu/js/main.js` |
| 3 | Re-scope task-5 ("implement dev.c peripherals") to `cpu_min.c`, or close it | team board |
| 4 | Note in README that `webemu.wasm` is a stale artifact of the abandoned modular build | `webemu/README.md` |
| 5 | Add a build-time assertion: every `ex.X` symbol main.js uses must exist in the built wasm | `webemu/tools/build.sh` |

Item 5 would have caught both the dead-file confusion and the `mem_base` mismatch mechanically —
the same "verify the artifact, not the source" discipline the rest of the project has adopted.

---
*Method note: artifact facts (exports, sizes, hashes) were read from the built `.wasm` files
and source files directly; the export comparison parses the real WebAssembly export section
rather than grepping for symbol names, because name strings also occur in the data section.*

---

## 7. Verification of section 3 (task-5 re-scope: "confirm dev.c has nothing cpu_min.c lacks")

Each "cpu_min.c only" claim was checked against the actual FUNCTION BODY, not the name.
(Line numbers are definitions found by pattern, not forward declarations.)

| claim | evidence in cpu_min.c | verdict |
|---|---|---|
| ATA **write** | `ata_write_word` @L2317 — `g_ata_buf[g_ata_buf_idx & 0xFF] = v; ata_next_word();`; `ata_write_reg` @L2353 with a `case 0: /* data (write path) */` that merges the byte into the current word | **real implementation**; dev.c has no write path (its 0x31 falls through, data writes hit `default:`) |
| BIOS **INT 10h** | `bios_int` @L736 handles `n==0x10`; `AH==0x0E` teletype -> `fb_putc(ch)` **and** `serial_out(ch)`; `vbe_int10` @L698 implements the VESA path (writes signature `"VESA"` for `AL==0x00`) | **real**; dev.c has no BIOS INT handler at all |
| **IRQ model** | `irq_assert` @L375 sets the PIC IRR bit (`g_pic[chip].irr |= 1<<(irq&7)`); `pit_tick` @L382 counts down, reloads and pulses IRQ0; `cpu_check_irq` @L392 delivers | **real**; dev.c only stores the PIC IMR byte and ignores commands |
| **NE2000** | `nic_io_write` @L2620 (handles the RESET port, sets ISR_RST); `net_push_frame` @L2492 (bounded 2048-byte copy) | **real**; dev.c contains no NIC code whatsoever |

**Conclusion: section 3 holds.** dev.c offers no capability missing from cpu_min.c, and cpu_min.c is
strictly stronger in these four areas. Nothing in dev.c needs to be ported before it can be retired.

## 8. Acceptance evidence for this round

### 8.1 The annotation (task item 1) - DONE
Both files now begin with a `!! NOT BUILT - THIS FILE IS NOT PART OF ANY TARGET !!` block naming the
build commands, stating that edits here are unobservable, pointing at this document, and recording
that the correct future direction is to EXTRACT TUs from cpu_min.c rather than revive dev.c.
```
src/dev.c   18,373 -> 19,614 B   LF only (CRLF=0)
src/dev.h    3,519 ->  4,760 B   LF only (CRLF=0)
```

### 8.2 "rebuild, artifact size/magic unchanged" - the criterion needs correcting
The re-scope asked for the artifact size and magic to be unchanged after a rebuild. Measurement says:
```
rebuild A -> /tmp/rep_A.wasm        55450 B   magic 0061736d
rebuild B -> /tmp/rep_B.wasm        55450 B   magic 0061736d   (A != B, byte 54080)
rebuild   -> /tmp/emu_recheck.wasm  55357 B   magic 0061736d
live      -> emu.wasm               55461 B   magic 0061736d
```
So magic is stable (as required) but **size and bytes are not**. Root cause, isolated by experiment:

1. Two builds to the SAME output path are **byte-identical** -> lld is deterministic.
2. Two builds to DIFFERENT output paths differ, starting exactly inside the name section:
   the bytes are `name` + the output file's basename (`rep_A.wasm` vs `rep_B.wasm`).
3. The shipped artifact carries the string **`emu_build_198304.wasm`** - build.sh links to
   `${TMPDIR:-/tmp}/emu_build_$$.wasm` and the `$$` PID is embedded in the module name.

**Therefore "same size after rebuild" is unsatisfiable by construction**: every build embeds a fresh
PID, so the bytes (and the total size, as the name length changes) move with it. This is not a
defect in my edit - `dev.c`/`dev.h` are not inputs to any build (`SRC=src/cpu_min.c` in build.sh), so
an annotation there is provably incapable of affecting emu.wasm.

A correct acceptance criterion for this change is:
```
magic == 0061736d        AND     the build still succeeds with its own assertions
AND  a rebuild of cpu_min.c alone is byte-identical when the output path is held constant
```

### 8.3 Suggested follow-up (for the build owner, not done here)
`webemu/tools/build.sh` links to a PID-named temp file, which makes **every artifact uniquely
non-reproducible** and embeds a meaningless build-PID string in the shipped wasm. Using a FIXED
temp name (e.g. `/tmp/emu_build.wasm`) would make builds byte-reproducible, which in turn makes
"did this rebuild actually change anything?" a checkable question. Builds are already serialized on
this VM, so a fixed name is safe; if parallel builds are ever allowed, a per-invocation subdirectory
would keep both properties.

### 8.4 Section 6 items - current status
```
1  annotate dev.c/dev.h                 DONE (this round)
2  main.js mem_base -> ram_base          assigned elsewhere (not touched here)
3  re-scope task-5                       DONE by lead
4  README note about webemu.wasm         belongs to the README rewrite (suggestion stands)
5  build-time export assertion           ALREADY IMPLEMENTED in tools/build.sh - it now extracts the
                                        expected names from CONSUMERS (js/main.js,index.html),
                                        compares against the real export section, and fails with
                                        'CONSUMER_MISMATCH' - exactly the guard proposed in this doc.
```

### 8.5 Reproducibility baseline + validated criterion for the build.sh fix

Measured 2026-11-01 (VM idle, clang 21.1.8, `src/cpu_min.c` @13:16).

**Baseline (verification B): lld is deterministic given a FIXED output path.**
```
two builds to /tmp/detB.wasm -> sha256[:16] 7ea555e61f4b2aac both times   => IDENTICAL
```
Recorded as a *property*, not a hash to compare forever: the sha depends on the source revision,
so it must be re-taken against the same cpu_min.c if it is ever used as a reference. What is stable
is `same path => identical bytes`. Build paths that differ produce different bytes because the output
basename is embedded in the wasm name section (section 8.2).

**Criterion for verification A, validated in advance on a KNOWN-PID artifact.**
Rather than trust the pattern, it was run against the current `emu.wasm`, whose ground truth is
known (it embeds `emu_build_198304.wasm`):
```
strings -a emu.wasm | grep -c 'emu_build_[0-9]'    ->  1    (PID present, correctly detected)
strings -a emu.wasm | grep -c 'emu_build\.wasm'   ->  0    (fixed name ABSENT, as expected pre-fix)
```
So the two checks form a proper before/after pair:
```
                 pre-fix   post-fix
emu_build_[0-9]     1         0      <- the discriminating indicator that the fix took effect
emu_build\.wasm    0        >=1      <- positive confirmation of the new fixed name
```
**A first attempt at this criterion was non-discriminating** and is recorded here as a caution:
```
^emu_build[0-9_]*\.wasm$   matches 1 on the CURRENT artifact -- but it also matches 'emu_build.wasm',
so it reports the same count before and after the fix.  It cannot distinguish the two states.
```
I proposed that form; the lead caught it. The corrected pair came from insisting that the test be
run against a case whose answer is already known -- the same rule this document applies to source
comparisons.

**AFTER-STATE CONFIRMED (post-fix, measured 2026-11-01 22:4x; build.sh 6,492 B @22:26:59, emu.wasm @22:34:12).**
build.sh now uses a fixed temp name (`/tmp/emu_build.wasm`, no `$$`), and all three checks were run:
```
a1) strings -a emu.wasm | grep -c 'emu_build_[0-9]'    ->  0     (was 1 before the fix)
a2) strings -a emu.wasm | grep -c 'emu_build\.wasm'   ->  1     (was 0 before the fix)
a3) embedded name                                      ->  emu_build.wasm   (no PID)
```
Reproducibility is now genuinely testable (with a PID it could never pass), and it holds end to end:
```
b1) rebuild vs rebuild          -> IDENTICAL
b2) rebuild vs LIVE emu.wasm    -> IDENTICAL     sha256[:16] f8d22cbd08b64cf6 (both)
```
b2 is the strong one: the shipped artifact is byte-identical to a fresh deterministic rebuild from the
current source using build.sh's exact fixed path. Before this fix that comparison was impossible by
construction, so the topic is now closed -- and 'did this rebuild change anything?' is answerable.
