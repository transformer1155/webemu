#!/usr/bin/env bash
# _selftest_baseline.sh -- prove the checker can actually SPEAK, before trusting it.
#
# A checker that never fires is indistinguishable from a checker that works, so
# a positive alone proves nothing.  This runs one positive and two negatives,
# exactly as required: a known-negative that is not detected means NO DELIVERY.
set -u
W="$(cd "$(dirname "$0")/.." && pwd)"
T=/tmp/selftest_base_$$; mkdir -p "$T"
CK="$W/tools/_check_artifact.sh"
BASE="$T/base.txt"
GOOD="$T/good.wasm"; ZERO="$T/zero.wasm"; BADM="$T/badmagic.wasm"

# build fixtures: a valid wasm, an all-zero file of the same size, a bad-magic file
if [ -f "$W/emu.wasm" ]; then cp "$W/emu.wasm" "$GOOD"; else printf '\0asm\1\0\0\0' > "$GOOD"; fi
SZ=$(stat -c%s "$GOOD")
head -c "$SZ" /dev/zero > "$ZERO"
printf 'XXXX' > "$BADM"; head -c $((SZ-4)) /dev/zero >> "$BADM"

P=0; F=0
ck() { # ck <name> <expected-exit> <got-exit> <output>
  if [ "$2" = "$3" ]; then echo "  PASS  $1"; P=$((P+1));
  else echo "  FAIL  $1 (expected rc=$2 got rc=$3)"; echo "        out: $4"; F=$((F+1)); fi
}

echo "=== baseline checker self-test (1 positive + 2 negatives) ==="

# POSITIVE 1: first run must RECORD, not judge
rm -f "$BASE"
OUT=$(bash "$CK" "$GOOD" "$BASE" 2>&1); rc=$?
ck "PASS1 first-run records, no verdict" 0 $rc "$OUT"
case "$OUT" in *RECORDED*) echo "        ok: $OUT";; *) echo "        MISSING 'RECORDED'"; F=$((F+1));; esac

# POSITIVE 2: second run must say SAME, with no false alarm
OUT=$(bash "$CK" "$GOOD" "$BASE" 2>&1); rc=$?
ck "PASS2 second-run says SAME" 0 $rc "$OUT"
case "$OUT" in *SAME*) echo "        ok: $OUT";; *) echo "        FALSE ALARM on unchanged artifact: $OUT"; F=$((F+1));; esac

# NEGATIVE 1: all-zero file must be called out
OUT=$(bash "$CK" "$ZERO" "$BASE" 2>&1); rc=$?
ck "CE_ALLZERO all-zero file is detected" 1 $rc "$OUT"
case "$OUT" in *ALL-ZERO*|*ZERO*) echo "        ok: $OUT";; *) echo "        did NOT say ALL-ZERO"; F=$((F+1));; esac

# NEGATIVE 2: magic changed -> must report CHANGED, not a bare failure
OUT=$(bash "$CK" "$BADM" "$BASE" 2>&1); rc=$?
ck "CE_BADMAGIC bad magic is a HARD-FAIL (physical fact)" 1 $rc "$OUT"
case "$OUT" in *magic*) echo "        ok: $OUT";; *) echo "        did not name the magic problem"; F=$((F+1));; esac

# NEGATIVE (CE_NEWENTRY): an artifact with NO baseline entry must be reported separately.
# 'Unknown' is neither 'changed' nor 'failed' -- conflating them is what produced
# a false alarm in a sibling checker (mode decided inside the loop: the first file
# created the baseline, so the second file took the compare branch and found nothing).
cp "$GOOD" "$T/newone.wasm"
BASE3="$T/base3.txt"
printf '%s\n' "someoneelse.wasm magic=0061736d size=1 nonzero=1 sha=deadbeef" > "$BASE3"
OUT=$(bash "$CK" "$T/newone.wasm" "$BASE3" 2>&1); rc=$?
ck "CE_NEWENTRY new artifact reports separately" 3 $rc "$OUT"
case "$OUT" in *"NO BASELINE ENTRY"*) echo "        ok: not reported as changed/failed";; *) echo "        did not say NO BASELINE ENTRY"; F=$((F+1));; esac

# NEGATIVE (CE_CHANGED): a recorded fingerprint that no longer matches must say CHANGED.
# (Test fix: use a FRESH baseline holding only the doctored line.  Appending it
#  to a file that already had the true entry made `head -1` pick the true one,
#  so the checker correctly said SAME -- the first version of this test was
#  wrong, not the checker.  Worth keeping as a note: a negative test can be
#  wrong in the direction of looking like a bug in the thing under test.)
cp "$GOOD" "$T/other.wasm"
BASE2="$T/base2.txt"
printf '%s\n' "other.wasm magic=0061736d size=1 nonzero=1 sha=deadbeef" > "$BASE2"
OUT=$(bash "$CK" "$T/other.wasm" "$BASE2" 2>&1); rc=$?
ck "CE_CHANGED fingerprint change reports CHANGED" 2 $rc "$OUT"
case "$OUT" in *CHANGED*) echo "        ok: reports change, not a bare failure";; *) echo "        did not say CHANGED"; F=$((F+1));; esac

echo
echo "=== selftest: $P passed, $F failed ==="
rm -rf "$T"
[ "$F" -eq 0 ] || exit 1
exit 0
