#!/usr/bin/env bash
# ======================================================================
#  verify_all.sh - one-command regression for the NexOS Web Emulator.
#
#  Usage:  bash tools/verify_all.sh          (from webemu/, or give a path)
#          NEXOS_ROOT=/path/to/repo bash tools/verify_all.sh
#
#  PATH STANDARD (project-wide; do not violate in any tools script):
#    repository root = $NEXOS_ROOT if set, else derived from this script's
#                      own location.
#    NEVER hardcode E:/  D:/  /mnt/e/... -- they break elsewhere, and /mnt/e
#    is not even the real mount.  The shared folder is /media/sf_NexOS
#    (maps E:\NexOS, NO /NexOS suffix). JS uses __dirname; shell uses $0.
#
#  GROUP 0 (cheap, runs FIRST): every tools/*.sh must pass bash -n.
#    From a real incident: a script was edited and executed directly; because
#    bash runs line by line it had already executed `rm -f $OUT` before dying
#    on a syntax error 20 lines later -- destroying the only good artifact.
#    Syntax-checking before executing costs milliseconds.
#
#  GROUP 1: artifact validity.  A wasm file of the right LENGTH but all zero
#    bytes is a SILENT failure (rc=0, no error).  Checks magic, non-zero
#    payload, and freshness against the REAL build input (read from build.sh
#    SRC -- single source of truth; do not keep a second list here).
#
#  NOTE: 'reaches the GUI' is deliberately NOT asserted -- M3 fails at the
#  instruction level today (out-of-range fetch silently reads 0xFF).
# ======================================================================
set -u

WEBEMU="$(cd "$(dirname "$0")/.." && pwd)"
REPO="${NEXOS_ROOT:-$(cd "$WEBEMU/.." && pwd)}"
cd "$WEBEMU" || exit 1

now_ms() { python3 -c 'import time;print(int(time.time()*1000))'; }

# Image identity.  A webemu verdict is meaningless without knowing WHICH image was
# booted: an 8-day-old webemu/os_v2.img answered completely differently from the
# current NexOS/build/os_v2.img, and conclusions drawn from one were attributed to
# the other.  Every boot verdict therefore carries path + mtime + size.
img_id() { # img_id <path>
  if [ -f "$1" ]; then
    printf 'image=%s mtime=%s size=%s' "$(basename "$1")" "$(date -r "$1" +%m-%d_%H:%M 2>/dev/null)" "$(stat -c%s "$1")"
  else printf 'image=%s MISSING' "$1"; fi
}

PASS=0; FAIL=0; WARN=0; TOTAL_T0=$(now_ms)
FAILED_ITEMS=()

report() {
  case "$2" in
    1) printf '  PASS  %-20s %7sms   %s\n' "$1" "$3" "$4"; PASS=$((PASS+1));;
    2) printf '  WARN  %-20s %7sms   %s\n' "$1" "$3" "$4"; WARN=$((WARN+1));;
    *) printf '  FAIL  %-20s %7sms   %s\n' "$1" "$3" "$4"; FAIL=$((FAIL+1)); FAILED_ITEMS+=("$1");;
  esac
}

echo "=== NexOS Web Emulator :: verify_all ==="
echo "  WEBEMU = $WEBEMU"
echo "  REPO   = $REPO"
echo

echo "[0] shell syntax (bash -n on every tools/*.sh)"
T0=$(now_ms); BAD=""
for s in tools/*.sh; do bash -n "$s" 2>/dev/null || BAD="$BAD $(basename "$s")"; done
if [ -z "$BAD" ]; then report shell_syntax 1 $(( $(now_ms)-T0 )) "all tools/*.sh parse";
else report shell_syntax 0 $(( $(now_ms)-T0 )) "syntax error in:$BAD"; fi
echo

echo "[1] artifact validity (silent-zero-file guard)"
SRC_REL=$(grep -m1 '^SRC=' tools/build.sh | cut -d= -f2 | tr -d ' \r')
if [ -z "$SRC_REL" ]; then
  report artifact_valid 0 0 "cannot read SRC= from build.sh -- no single source of truth"
else
  T0=$(now_ms); OKE=1; DET=""
  if [ ! -f emu.wasm ]; then OKE=0; DET="emu.wasm missing -- run tools/build.sh"
  else
    MAGIC=$(od -An -tx1 -N4 emu.wasm | tr -d ' \n')
    NONZERO=$(tr -d '\000' < emu.wasm | wc -c)
    SZ=$(stat -c%s emu.wasm)
    if [ "$MAGIC" != "0061736d" ]; then OKE=0; DET="magic=$MAGIC (not wasm) -- likely an lld/vboxsf zero file"
    elif [ "$NONZERO" -lt 1000 ]; then OKE=0; DET="only $NONZERO non-zero bytes of $SZ -- zero-filled"
    else DET="magic ok, $NONZERO non-zero bytes of $SZ"; fi
  fi
  report artifact_valid "$OKE" $(( $(now_ms)-T0 )) "$DET"
  T0=$(now_ms)
  if [ -f "$SRC_REL" ] && [ -f emu.wasm ]; then
    ST=$(stat -c %Y "$SRC_REL"); WT=$(stat -c %Y emu.wasm)
    if [ "$WT" -ge "$ST" ]; then report src_freshness 1 $(( $(now_ms)-T0 )) "emu.wasm newer than $SRC_REL"
    else
      D=$(( ST - WT ))
      report src_freshness 2 $(( $(now_ms)-T0 )) "$SRC_REL is ${D}s NEWER than emu.wasm -- someone may be editing; rebuild before trusting results"
    fi
  else report src_freshness 0 $(( $(now_ms)-T0 )) "missing $SRC_REL or emu.wasm"; fi
fi
echo

if [ "$FAIL" -gt 0 ]; then
  echo "=== artifact unusable -- skipping functional groups ==="
  echo "  FAILED: ${FAILED_ITEMS[*]}"
  echo "  fix the build first (tools/build.sh), then re-run."
  exit 1
fi

echo "[1b] build reproducibility (guards against environment-dependent inputs)"
T0=$(now_ms)
# The invariant is a RELATION, not a constant: same source rebuilt to the same
# path yields the same bytes.  Recording a specific sha would expire the moment
# anyone edits source; recording the relation stays true.
#
# Build TWICE and compare the two FRESH results.  Comparing 'existing file' vs
# 'fresh build' measures STALENESS, not determinism: if the source changed since
# the artifact was last built, the sha legitimately differs, and reporting that
# as 'an environment-dependent input is back' is a false alarm.  Both builds
# below consume the same source, so any difference is genuine non-determinism.
bash tools/build.sh >/dev/null 2>&1; BRC=$?
S_BEFORE=$(sha256sum emu.wasm 2>/dev/null | cut -c1-32)
bash tools/build.sh >/dev/null 2>&1; BRC2=$?
S_AFTER=$(sha256sum emu.wasm 2>/dev/null | cut -c1-32)
PIDN=$(strings emu.wasm 2>/dev/null | grep -cE 'emu_build_[0-9]')
if [ "$BRC" -ne 0 ]; then
  report rebuild_reproducible 0 $(( $(now_ms)-T0 )) "rebuild failed rc=$BRC"
elif [ "$S_BEFORE" != "$S_AFTER" ]; then
  report rebuild_reproducible 0 $(( $(now_ms)-T0 )) "sha changed on identical source ($S_BEFORE -> $S_AFTER): an environment-dependent input is back"
elif [ "$PIDN" -ne 0 ]; then
  report rebuild_reproducible 0 $(( $(now_ms)-T0 )) "$PIDN PID-looking string(s) embedded in the artifact"
else
  report rebuild_reproducible 1 $(( $(now_ms)-T0 )) "byte-identical rebuild, no environment-dependent string"
fi
echo
echo "[2] clean rebuild (_verify.sh)"
# SCOPE CAVEAT (V2 in VERIFY_AUDIT.md): covers the RESULT (imports==0), not the
# PROCESS -- whether _verify.sh actually removed the artifact first.  Delete that
# rm and this group would still pass, so "clean" is partly assumed.
T0=$(now_ms)
if OUT=$(bash tools/_verify.sh 2>&1); then
  case "$OUT" in *"imports: 0"*) report clean_rebuild 1 $(( $(now_ms)-T0 )) "imports=0";;
                 *) report clean_rebuild 0 $(( $(now_ms)-T0 )) "built but imports!=0";; esac
else report clean_rebuild 0 $(( $(now_ms)-T0 )) "_verify.sh failed"; fi
echo

echo "[3] boot chain M1+M2 (_browser_sim.js)"
T0=$(now_ms); OUT=$(node tools/_browser_sim.js 2>&1 || true); MISS=""
for m in "[Stage1] Loading Stage2 from disk..." "[Stage1] Stage2 loaded, jumping..." "[Stage2] Two-stage bootloader -> C++ kernel" "[Stage2] Kernel loaded, switching to 32-bit PM..."; do
  grep -qF "$m" <<<"$OUT" || MISS="$MISS [$m]"
done
IMG3=$(img_id os_v2.img)
if [ -z "$MISS" ]; then report boot_chain_M1M2 1 $(( $(now_ms)-T0 )) "four markers present [$IMG3]";
else report boot_chain_M1M2 0 $(( $(now_ms)-T0 )) "missing:$MISS [$IMG3]"; fi
echo

echo "[4] network closed loops (4 independent)"
# Hardened after VERIFY_AUDIT.md (findings V1/V6):
#   * the bare OK alternative was removed -- it substring-matches "NOT OK", so a
#     failing script could be reported as PASS (a false PASS is worse than a
#     false alarm: it retires the alarm entirely).
#   * each case now requires that script's OWN success banner, EXTRACTED from its
#     source rather than hardcoded here -- hardcoded strings drift away from the
#     thing being judged and then assert the wrong thing confidently.
#   * a negation marker in the output forces FAIL regardless of any banner.
#   * the four cases stay independent so one red does not hide three greens.
# None of these scripts call process.exit, so their rc is always 0 (V6); until that
# is fixed (plan B) text is the only signal available, so it must be read strictly.
for pair in "nettest:_nettest.js" "nic_tx:_tx.js" "nic_rx:_rx2.js" "nic_dma:_dma.js"; do
  name="${pair%%:*}"; script="${pair##*:}"; T0=$(now_ms)
  # Extract the script's own success banner.  Literal form in these files is a
  # quoted string starting with PASS, so this picks it up without hardcoding it
  # here (a hardcoded copy drifts and then asserts the wrong thing confidently).
  EVID=$(grep -oE "PASS[^']*" "tools/$script" 2>/dev/null | head -1)
  # Capture the exit code BEFORE anything else can overwrite it, and do NOT pipe
  # (piping yields the last stage's status -- someone loses that every time).
  OUT=$(node "tools/$script" 2>&1); RC=$?
  # Two independent signals now: the machine-readable rc (added in plan B) and
  # the human-readable evidence.  rc is authoritative; the banner is shown so a
  # reader can see WHAT was verified, not just that something was.
  if [ "$RC" -ne 0 ]; then
    report "net_$name" 0 $(( $(now_ms)-T0 )) "script exited rc=$RC (its own FAIL branch)"
  elif [ -z "$EVID" ]; then
    report "net_$name" 0 $(( $(now_ms)-T0 )) "cannot extract a PASS banner from tools/$script -- refusing to guess"
  elif grep -qE "FAIL|NOT OK|NOT_PASS|^[[:space:]]*(error|ERROR:)" <<<"$OUT"; then
    report "net_$name" 0 $(( $(now_ms)-T0 )) "rc=0 but a negation marker is present -- refusing to pass on a contradiction"
  elif grep -qF "$EVID" <<<"$OUT"; then
    report "net_$name" 1 $(( $(now_ms)-T0 )) "rc=0 evidence: [$EVID]"
  else report "net_$name" 0 $(( $(now_ms)-T0 )) "expected banner missing: [$EVID]"
  fi
done
echo
echo "[4b] tool self-tests (the judges themselves, run every time)"
T0=$(now_ms)
for t in "$REPO/tools/verify/_selftest_artifact_changed.sh"; do
  if [ -f "$t" ]; then
    OUT=$(bash "$t" 2>&1); rc=$?
    nm=$(basename "$t")
    if [ "$rc" -eq 0 ]; then report "selftest_$nm" 1 $(( $(now_ms)-T0 )) "$(grep -c PASS <<<"$OUT") cases passed";
    else report "selftest_$nm" 0 $(( $(now_ms)-T0 )) "self-test failed -- do not trust its verdicts"; fi
  fi
done
OUT=$(bash tools/_selftest_baseline.sh 2>&1); rc=$?
if [ "$rc" -eq 0 ]; then report "selftest_baseline" 1 $(( $(now_ms)-T0 )) "$(grep -c PASS <<<"$OUT") cases passed";
else report "selftest_baseline" 0 $(( $(now_ms)-T0 )) "self-test failed"; fi
OUT=$(bash tools/_selftest_export_assert.sh 2>&1); rc=$?
if [ "$rc" -eq 0 ]; then report "selftest_exports" 1 $(( $(now_ms)-T0 )) "$(grep -c PASS <<<"$OUT") cases passed";
else report "selftest_exports" 0 $(( $(now_ms)-T0 )) "self-test failed"; fi
echo

echo "[5] boot to front-end (_boot_now.js) -- GATED ON IMAGE SYNC"
# SCOPE CAVEAT (V4): a PASS proves the HARNESS RAN, not that the guest booted.
# Guest progress is observed separately in group 7.  Deliberately weak: a strong
# claim here would be a claim about whichever kernel happens to be embedded.
T0=$(now_ms)
IMG5=$(img_id "$REPO/NexOS/build/os_v2.img")
# Rule: any boot verdict about build/os_v2.img requires the image to embed the
# CURRENT kernel.  If build/kernel*.bin is newer than the image, the embedded
# kernel is the OLD one and a boot result answers a question nobody asked --
# 'my change had no effect' is the classic false conclusion from this.
# rc=1 means 'image embeds a different kernel', NOT 'image is broken' -- keep
# those two statements apart.
IMGSYNC="$REPO/NexOS/tools/verify/preflight_image_sync.sh"
if [ -f "$IMGSYNC" ]; then
  # BOUNDED on purpose: this tool reads a 31 MB image over the vboxsf shared
  # folder, which has been observed to stall (>3 timeouts).  A hang would stall
  # the whole regression, so cap it and treat rc=124 as INCONCLUSIVE below --
  # "cannot check" must never be reported as "not synced" NOR as "synced".
  timeout 60 bash "$IMGSYNC" > "/tmp/imgsync_$.out" 2>&1; SYRC=$?
  # Read the tool's own diagnosis instead of discarding it: "KERNEL64_EMBED_DIFFERS
  # at LBA 2048" is what makes the WARN actionable.  Writing the file and never
  # reading it would leave the operator with only a verdict and no attribution.
  SYSUM=$(grep -oE '^[[:space:]]*(STALE|BROKEN)[[:space:]]+[A-Z0-9_]+' "/tmp/imgsync_$$.out" 2>/dev/null | awk '{print $2}' | head -3 | tr '\n' ' ')
else SYRC=3; SYSUM=""; echo "preflight_image_sync.sh not found" > "/tmp/imgsync_$$.out"; fi
if [ "$SYRC" -eq 1 ]; then
  report boot_now 2 $(( $(now_ms)-T0 )) "IMAGE NOT SYNCED (embeds a different kernel than build/kernel*.bin) -- booting would verify the OLD kernel, so no verdict is issued [$IMG5] [${SYSUM:-no detail emitted}]"
elif [ "$SYRC" -eq 124 ]; then
  report boot_now 2 $(( $(now_ms)-T0 )) "image-sync check TIMED OUT (INCONCLUSIVE) -- the tool stalled reading the image over the shared folder; this is NOT a sync verdict [$IMG5]"
elif [ "$SYRC" -ne 0 ]; then
  report boot_now 2 $(( $(now_ms)-T0 )) "image-sync check unavailable rc=$SYRC -- cannot attribute a boot verdict [$IMG5]"
else
  OUT=$(node tools/_boot_now.js 2>&1 || true)
  if grep -qE 'steps=|step ' <<<"$OUT"; then report boot_now 1 $(( $(now_ms)-T0 )) "harness ran [$IMG5]";
  else report boot_now 0 $(( $(now_ms)-T0 )) "no step output [$IMG5]"; fi
fi
rm -f "/tmp/imgsync_$$.out"
echo
echo "[6] browser liveness (_cdp_probe.js; needs a controllable browser)"
T0=$(now_ms)
if [ ! -f tools/_cdp_probe.js ]; then
  report cdp_liveness 2 $(( $(now_ms)-T0 )) "probe absent -- skipped"
else
  # The probe belongs to anim-engineer; we only CALL it.  Its sha goes into the
  # verdict because a tool-side change can change what PASS means, so a bare
  # verdict could not be attributed to a version.
  PSHA=$(sha256sum tools/_cdp_probe.js | cut -c1-8)
  # Deliberately NOT piped: piping node into tail yields TAIL exit code.
  node tools/_cdp_probe.js > "/tmp/cdp_probe_$$.out" 2>&1; CRC=$?
  case "$CRC" in
    0) # TWO content criteria: a live page AND a running status.  Checking only
       # 'LIVENESS OK' could pass while the page reports a different status.
       MISS=""
       grep -q 'LIVENESS OK' "/tmp/cdp_probe_$$.out" || MISS="$MISS LIVENESS_OK"
       grep -qE 'status="?running"?' "/tmp/cdp_probe_$$.out" || MISS="$MISS status_running"
       # Serial non-empty is part of liveness: a page can be 'running' while
       # producing no output, which is not a usable emulator.
       SB=$(grep -oE 'serial_bytes=[0-9]+' "/tmp/cdp_probe_$$.out" | head -1 | cut -d= -f2)
       [ -n "$SB" ] && [ "$SB" -gt 0 ] || MISS="$MISS serial_empty"
       if [ -z "$MISS" ]; then
         report cdp_liveness 1 $(( $(now_ms)-T0 )) "probe@$PSHA $(grep -m1 LIVENESS "/tmp/cdp_probe_$$.out")"
       else report cdp_liveness 0 $(( $(now_ms)-T0 )) "probe@$PSHA missing:$MISS"; fi ;;
    2) report cdp_liveness 2 $(( $(now_ms)-T0 )) "probe@$PSHA cannot drive a browser -- NOT a liveness failure (CI-safe)" ;;
    *) report cdp_liveness 0 $(( $(now_ms)-T0 )) "probe@$PSHA rc=$CRC (page not live)" ;;
  esac
  rm -f "/tmp/cdp_probe_$$.out"
fi
echo
echo "[7] guest progress (IMAGE-DEPENDENT -- informational, never a liveness red light)"
T0=$(now_ms)
# Mechanism (can the tool measure?) and content (how far did the guest get?) are
# two different dimensions.  Mixing them makes a failure unattributable: the old
# webemu/os_v2.img reaches login: (3344+ bytes) while the current
# NexOS/build/os_v2.img halts at ~1532 bytes -- asserting login: would go red on
# the current image for a reason that has nothing to do with liveness.
if [ ! -f tools/_cdp_probe.js ]; then
  report guest_progress 2 $(( $(now_ms)-T0 )) "no probe -- cannot observe guest progress"
else
  if [ ! -f "/tmp/cdp_probe_$$.out" ]; then
    report guest_progress 2 $(( $(now_ms)-T0 )) "unobserved -- no probe output (browser not driven here); NOT a claim about whether the guest reached login"
  else
    SB=$(grep -oE 'serial_bytes=[0-9]+' "/tmp/cdp_probe_$$.out" | head -1 | cut -d= -f2)
    IMGL=$(grep -oE 'IMAGE path=[^ ]+' "/tmp/cdp_probe_$$.out" | head -1)
    LOGIN=no; grep -q 'login:' "/tmp/cdp_probe_$$.out" && LOGIN=yes
    report guest_progress 2 $(( $(now_ms)-T0 )) "informational: serial=${SB:-?} login=$LOGIN ${IMGL:-[image line absent]} -- depends on image content, NOT a liveness verdict"
  fi
fi
echo
echo "=== summary: $PASS passed, $FAIL failed, $WARN warned (~$(( $(now_ms)-TOTAL_T0 )) ms) ==="
if [ "$FAIL" -gt 0 ]; then echo "  failed: ${FAILED_ITEMS[*]}"; exit 1; fi
exit 0
