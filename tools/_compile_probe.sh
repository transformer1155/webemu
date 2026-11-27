# Project path standard (see tools/verify_all.sh header):
#   repository root = NEXOS_ROOT env var, else derived from this script's location.
# Never hardcode E:/ D:/ /mnt/e: they break elsewhere, and /mnt/e is not even the
# real VM mount point (that is /media/sf_NexOS, mapping E:\NexOS, no /NexOS suffix).
WEBEMU="$(cd "$(dirname "$0")/.." && pwd)"
REPO="$(cd "$WEBEMU/.." && pwd)"
set -e
cd "$WEBEMU" || exit 1
cp src/cpu_min.c /tmp/cpu_min_test.c
clang --target=wasm32 -nostdlib -O2 -Wl,--no-entry -Wl,--export-all -Wl,--export-memory -Wl,--allow-undefined -Wl,--initial-memory=100663296 -Wl,--max-memory=1073741824 /tmp/cpu_min_test.c -o /tmp/emu_test.wasm
node -e "const fs=require('fs');WebAssembly.compile(fs.readFileSync('/tmp/emu_test.wasm')).then(m=>console.log('IMPORTS:'+WebAssembly.Module.imports(m).length))"
ls -la /tmp/emu_test.wasm