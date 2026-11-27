# Project path standard (see tools/verify_all.sh header):
#   repository root = NEXOS_ROOT env var, else derived from this script's location.
# Never hardcode E:/ D:/ /mnt/e: they break elsewhere, and /mnt/e is not even the
# real VM mount point (that is /media/sf_NexOS, mapping E:\NexOS, no /NexOS suffix).
WEBEMU="$(cd "$(dirname "$0")/.." && pwd)"
REPO="$(cd "$WEBEMU/.." && pwd)"
#!/usr/bin/env bash
set -e
cd "$WEBEMU" || exit 1
echo '=== 1. clean build ==='
rm -f emu.wasm
bash tools/build.sh 2>&1 | tail -5
echo
echo '=== 2. artifacts ==='
ls -lh emu.wasm os_v2.img index.html js/main.js
echo
echo '=== 3. wasm sanity ==='
node -e "
const fs=require('fs');
const m=new WebAssembly.Module(fs.readFileSync('emu.wasm'));
const imp=WebAssembly.Module.imports(m);
const exp=WebAssembly.Module.exports(m).map(e=>e.name);
console.log('imports:',imp.length);
console.log('has emu_init:',exp.includes('emu_init'));
console.log('has emu_run:',exp.includes('emu_run'));
console.log('has dev_serial_pop:',exp.includes('dev_serial_pop'));
console.log('has fb_w:',exp.includes('fb_w'));
"
