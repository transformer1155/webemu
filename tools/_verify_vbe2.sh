# Project path standard (see tools/verify_all.sh header):
#   repository root = NEXOS_ROOT env var, else derived from this script's location.
# Never hardcode E:/ D:/ /mnt/e: they break elsewhere, and /mnt/e is not even the
# real VM mount point (that is /media/sf_NexOS, mapping E:\NexOS, no /NexOS suffix).
WEBEMU="$(cd "$(dirname "$0")/.." && pwd)"
REPO="$(cd "$WEBEMU/.." && pwd)"
#!/bin/bash
cd "$WEBEMU" || exit 1
echo "=== raw run output ==="
node tools/_boot_now.js 2>&1 | head -30
echo "=== exit=$? ==="
echo
echo "=== does the script exist / what does it expect? ==="
ls -la tools/_boot_now.js 2>&1
head -30 tools/_boot_now.js 2>&1
