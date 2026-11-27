#!/usr/bin/env bash
# ======================================================================
#  build.sh - build NexOS Web Emulator (wasm32, no emscripten required)
# ======================================================================
#
#  Toolchain: clang 18 native wasm32 target (emcc is NOT required).
#  Verified: zero wasm imports, loads in Node and browsers.
#
#  Usage:   bash tools/build.sh
#  Output:  emu.wasm  (load with index.html)
# ======================================================================
set -e
cd "$(dirname "$0")/.." || exit 1

CLANG=${CLANG:-clang}
SRC=src/cpu_min.c
OUT=emu.wasm

# Pre-clean: a stale emu.wasm can mask a failed build.  Delete it first,
# then assert below that a fresh one really appeared -- "deleted but not
# produced" must fail loudly, not leave an empty directory that looks fine.
rm -f "$OUT"

# ----------------------------------------------------------------------
# WHY WE BUILD TO A TEMP DIR AND COPY INSTEAD OF WRITING $OUT DIRECTLY
#
# lld (the LLVM linker clang invokes) writes its output through an mmap-ed
# FileOutputBuffer.  On a VirtualBox shared folder (vboxsf, e.g.
# /media/sf_NexOS) the mmap write is NOT persisted: the file is created at the
# right LENGTH but every byte is zero, and the linker still exits 0.
# Measured on this VM: clang -> shared dir gave magic 00000000 with 0 non-zero
# bytes and rc=0, while cp/dd/head redirection into the same directory were
# fine.  GNU ld uses write() and is unaffected, which is why kernel.elf has
# always been good.
#
# So: link into TMPDIR (a real ext4/tmpfs), verify the result, then copy.
# "Build succeeded but produced a zero file" is a silent failure -- the worst
# kind -- so the assertions below are mandatory, not advisory.
# ----------------------------------------------------------------------
# FIXED file name on purpose.  lld writes the OUTPUT FILE NAME into the wasm
# module-name section, so a PID/suffix in this name lands in the published
# artifact: builds stop being reproducible (same source -> different sha every
# time) and a meaningless string ships inside the module.  Measured: same source
# to two different output paths gave different sha with identical sizes, and
# `strings` showed the differing paths inside.  Keep the NAME fixed; if parallel
# builds are ever allowed, make the DIRECTORY unique instead:
#     TMPWASM="$(mktemp -d)/emu_build.wasm"
TMPWASM="${TMPDIR:-/tmp}/emu_build.wasm"

echo "[build] $CLANG --target=wasm32 -nostdlib  ->  $TMPWASM (then cp to $OUT)"
$CLANG --target=wasm32 -nostdlib -O2 \
  -Wl,--no-entry \
  -Wl,--export-all \
  -Wl,--export-memory \
  -Wl,--allow-undefined \
  -Wl,--initial-memory=536870912 \
  -Wl,--max-memory=1073741824 \
  $SRC -o "$TMPWASM"

# Assertion 1: the linker really produced a wasm module (magic 00 61 73 6d).
if [ "$(od -An -tx1 -N4 "$TMPWASM" | tr -d " \n")" != "0061736d" ]; then
  echo "[build] FATAL: $TMPWASM is not a wasm module (bad magic) -- refusing to install it"
  rm -f "$TMPWASM"; exit 1
fi

# Copy into the shared folder, then verify the COPY too: this is the exact
# step that used to be done by the linker, so it is the step that can zero out.
cp "$TMPWASM" "$OUT"
if [ "$(od -An -tx1 -N4 "$OUT" | tr -d " \n")" != "0061736d" ]; then
  echo "[build] FATAL: $OUT is not a wasm module after copy -- shared folder write is broken"
  rm -f "$TMPWASM"; exit 1
fi

# Assertion 2: a non-empty payload. A zero-filled file of the right size would
# otherwise sail through a naive existence check.
NONZERO=$(tr -d "\000" < "$OUT" | wc -c)
if [ "$NONZERO" -lt 1000 ]; then
  echo "[build] FATAL: $OUT has only $NONZERO non-zero bytes -- looks zero-filled"
  rm -f "$TMPWASM"; exit 1
fi

# ----------------------------------------------------------------------
# EXPORT/SYMBOL CONSISTENCY (fail, not warn).
#
# The browser entry point calls ex.<name>() directly.  If main.js names an
# export the wasm does not have, the page throws on the very first call --
# and every Node harness (which uses the correct names) still passes, so the
# failure is invisible unless we check the PRODUCT against its consumer.
# This catches both a dead file being treated as live, and a rename that was
# applied on only one side (real case: main.js called ex.mem_base() while the
# wasm exports ram_base).
#
# The expected set is EXTRACTED from main.js, never hardcoded here: a
# hardcoded list would drift and then assert the wrong thing confidently.
# Only 'ex.NAME(' counts, so property reads like ex.memory.buffer are ignored.
# ----------------------------------------------------------------------
CONSUMERS="${CONSUMERS:-js/main.js,index.html}" node -e "
  const fs=require('fs');
  const wasm=new WebAssembly.Module(fs.readFileSync('$OUT'));
  const have=new Set(WebAssembly.Module.exports(wasm).map(e=>e.name));
  // CONSUMERS is overridable so a negative test can point the same logic at a
  // deliberately broken copy -- testing the REAL assertion instead of a replica.
  const consumers=(process.env.CONSUMERS||'js/main.js,index.html').split(',').filter(f=>fs.existsSync(f));
  const want=new Set();
  for(const f of consumers){
    const src=fs.readFileSync(f,'utf8');
    const re=/\bex\.([A-Za-z_][A-Za-z0-9_]*)\s*\(/g;
    let m; while((m=re.exec(src))) want.add(m[1]);
  }
  const missing=[...want].filter(n=>!have.has(n)).sort();
  console.log('[build] consumers reference '+want.size+' exports; wasm exports '+have.size);
  if(missing.length){
    // The classification word is in the message on purpose: whoever greps the log
    // must instantly see this is a consumer/product mismatch, not a compiler fault.
    console.log('[build] CONSUMER_MISMATCH: exported symbols MISSING from the wasm: '+missing.join(', '));
    console.log('[build]        a consumer calls these but the module does not define them');
    process.exit(1);
  }
  console.log('[build] OK  every referenced export exists');
";
if [ $? -ne 0 ]; then rm -f "$TMPWASM"; exit 1; fi

node -e "
  const fs=require('fs');
  WebAssembly.compile(fs.readFileSync('$OUT')).then(m=>{
    const imp=WebAssembly.Module.imports(m);
    const exp=WebAssembly.Module.exports(m);
    console.log('[build] wasm imports:', imp.length);
    console.log('[build] wasm exports:', exp.length);
    if(imp.length) { console.log('[build] WARNING: imports must be zero'); process.exit(1); }
    console.log('[build] OK  '+(fs.statSync('$OUT').size/1024).toFixed(1)+' KB, nonzero bytes: $NONZERO');
  });
";
rm -f "$TMPWASM"

