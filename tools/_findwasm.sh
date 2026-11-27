# Project path standard (see tools/verify_all.sh header):
#   repository root = NEXOS_ROOT env var, else derived from this script's location.
# Never hardcode E:/ D:/ /mnt/e: they break elsewhere, and /mnt/e is not even the
# real VM mount point (that is /media/sf_NexOS, mapping E:\NexOS, no /NexOS suffix).
WEBEMU="$(cd "$(dirname "$0")/.." && pwd)"
REPO="$(cd "$WEBEMU/.." && pwd)"
#!/bin/bash
cd "$WEBEMU" || exit 1
echo "=== where is emu.wasm? ==="
find $WEBEMU -name 'emu*.wasm' -printf '%p  %s bytes  %TY-%Tm-%Td %TH:%TM\n' 2>/dev/null
echo
echo "=== build.sh output path ==="
grep -n 'emu.wasm\|-o ' tools/build.sh | head
echo
echo "=== rebuild and see where it lands ==="
bash tools/build.sh 2>&1 | tail -6
ls -la --time-style=full-iso emu.wasm 2>&1
