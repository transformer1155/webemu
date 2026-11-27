# Project path standard (see tools/verify_all.sh header):
#   repository root = NEXOS_ROOT env var, else derived from this script's location.
# Never hardcode E:/ D:/ /mnt/e: they break elsewhere, and /mnt/e is not even the
# real VM mount point (that is /media/sf_NexOS, mapping E:\NexOS, no /NexOS suffix).
WEBEMU="$(cd "$(dirname "$0")/.." && pwd)"
REPO="$(cd "$WEBEMU/.." && pwd)"
#!/bin/bash
cd "$WEBEMU" || exit 1
echo "=== boot run: VBE + key markers ==="
node tools/_boot_now.js > /tmp/boot_out.txt 2>&1
echo "exit=$?"
grep -E "VBE|K1\]|K2\]|Detection Complete|not available" /tmp/boot_out.txt | head -15
echo
echo "=== exact required substring present? ==="
grep -c "\[HW\] VBE: available 1024x768" /tmp/boot_out.txt
