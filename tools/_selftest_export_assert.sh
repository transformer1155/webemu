#!/usr/bin/env bash
# _selftest_export_assert.sh -- negative test for the build's export assertion.
#
# The assertion in build.sh catches 'a consumer calls an export the wasm does
# not define'.  Like any checker it must be proven able to FIRE: we point the
# SAME logic (via CONSUMERS) at a deliberately broken copy of main.js and require
# FATAL + exit 1.  Testing a replica of the logic would prove nothing about the
# real one, which is why build.sh takes CONSUMERS as an override.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"   # this script lives in webemu/tools/.
cd "$ROOT" || exit 1
T="/tmp/selftest_export_$$"; mkdir -p "$T"
P=0; F=0
ck() { if [ "$2" = "$3" ]; then echo "  PASS  $1"; P=$((P+1)); else echo "  FAIL  $1 (want rc=$2 got rc=$3)"; echo "        $4"; F=$((F+1)); fi; }

echo "=== export-assertion self-test (1 positive + 1 negative) ==="

# POSITIVE: the real consumer set must NOT be rejected wholesale
#   (note: today this legitimately reports the main.js mem_base bug; that is the
#    assertion working, so the positive case is 'the check runs and reports',
#    while 'clean' is asserted only on a consumer set known to be valid.)
GOODCONS="$T/good.js"
cat > "$GOODCONS" <<'EOF'
const a = ex.ram_base(); ex.emu_init(); ex.emu_run(); ex.fb_w();
EOF
OUT=$(CONSUMERS="$GOODCONS" bash tools/build.sh 2>&1); rc=$?
ck "P1 valid consumer set passes" 0 $rc "$(echo "$OUT" | tail -3)"
case "$OUT" in *"every referenced export exists"*) echo "        ok: positive case reaches the OK line";;
                *) echo "        positive case did not reach OK"; F=$((F+1));; esac

# NEGATIVE: rename an export in a copy -> must be CONSUMER_MISMATCH + exit 1
BADCONS="$T/broken.js"
sed 's/ex\.ram_base(/ex.ram_basex(/' "$GOODCONS" > "$BADCONS"
grep -q 'ram_basex' "$BADCONS" || { echo "  FAIL  fixture did not contain the rename"; F=$((F+1)); }
OUT=$(CONSUMERS="$BADCONS" bash tools/build.sh 2>&1); rc=$?
ck "CE_CONSUMER_MISMATCH renamed export is caught" 1 $rc "$(echo "$OUT" | tail -3)"
case "$OUT" in *CONSUMER_MISMATCH*) echo "        ok: classified as CONSUMER_MISMATCH";;
                *) echo "        did not carry the CONSUMER_MISMATCH word"; F=$((F+1));; esac
case "$OUT" in *ram_basex*) echo "        ok: names the missing symbol";;
                *) echo "        did not name the missing symbol"; F=$((F+1));; esac

echo; echo "=== selftest: $P passed, $F failed ==="
rm -rf "$T"
[ "$F" -eq 0 ] || exit 1
exit 0
