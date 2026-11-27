#!/usr/bin/env bash
# _check_artifact.sh <wasm-path> <baseline-file> [--record]
#
# Artifact fingerprint check with svm-porter's baseline semantics:
#   * no baseline entry      -> RECORD it, no verdict (first run is not a test)
#   * entry exists, same     -> SAME, no alarm
#   * entry exists, differs  -> CHANGED (a change is information, not a failure)
#   * new artifact name      -> NO BASELINE ENTRY (record it; do NOT call it changed)
#   * all-zero / empty/ magic wrong -> HARD FAIL: this is a physical fact, not an
#                                      expectation, so it must never be softened.
#
# Exit: 0 same/recorded, 1 hard-fail(invalid), 2 changed, 3 new-entry.
#
# FINGERPRINT FORMAT NOTE: magic is stored as continuous hex (0061736d), not
# space-separated -- storing "7f 45 4c 46" and then `cut -d' ' -f2` would
# compare only "7f" and report CHANGED on every single run. That exact bug was
# found in a sibling checker by testing it against a known-positive first.
set -u

WASM="${1:-}"; BASE="${2:-}"
ENTRY_NAME="$(basename "$WASM")"

if [ -z "$WASM" ] || [ ! -f "$WASM" ]; then echo "MISSING"; exit 1; fi

MAGIC=$(od -An -tx1 -N4 "$WASM" | tr -d ' \n')
SZ=$(stat -c%s "$WASM")
NONZERO=$(tr -d '\000' < "$WASM" | wc -c | tr -d ' ')
SHA=$(sha256sum "$WASM" | cut -c1-16)

# ---- hard gates: physical facts, never softened -----------------------
if [ "$SZ" -eq 0 ]; then echo "HARD-FAIL: zero-length artifact"; exit 1; fi
if [ "$NONZERO" -eq 0 ]; then echo "HARD-FAIL: ALL-ZERO artifact ($SZ bytes, 0 non-zero)"; exit 1; fi
if [ "$MAGIC" != "0061736d" ]; then echo "HARD-FAIL: bad magic $MAGIC (not a wasm module)"; exit 1; fi

LINE="$ENTRY_NAME magic=$MAGIC size=$SZ nonzero=$NONZERO sha=$SHA"

if [ -z "$BASE" ] || [ ! -f "$BASE" ]; then
  printf '%s\n' "$LINE" > "$BASE" 2>/dev/null || true
  echo "RECORDED (first run -- no assertion): $LINE"
  exit 0
fi

# mode decided ONCE, outside any loop: deciding it per-file makes the first
# file switch behaviour for every later file in the same pass (bug 2).
OLD=$(grep -F "$ENTRY_NAME " "$BASE" 2>/dev/null | head -1)
if [ -z "$OLD" ]; then
  printf '%s\n' "$LINE" >> "$BASE"
  echo "NO BASELINE ENTRY (new artifact -- recorded, not an alarm): $LINE"
  exit 3
fi

if [ "$OLD" = "$LINE" ]; then echo "SAME  $LINE"; exit 0; fi
echo "CHANGED"
echo "  was: ${OLD#* }"
echo "  now: ${LINE#* }"
exit 2
