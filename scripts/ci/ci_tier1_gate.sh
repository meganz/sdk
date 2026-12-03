#!/bin/bash
# ci_tier1_gate.sh — HR57/HR58 CI-faithful local gate (SDK-5360 fu8 S11).
#
# Runs the WS-upload Tier-1 surface the way Jenkins MR CI runs it — DEFAULT env (no
# MEGA_WS_*/MEGA_BENCH_* knobs), --CI, both the direct and the GTestParallelRunner
# (--INSTANCES) invocation forms — and fails on any FAILED test or any fabricated/mislabeled
# skip verdict. This is the committed, diffable definition of the local pre-push gate; the
# 93360b994d all-platform CI fire escaped because no local sweep ever ran this form
# (see followup8_QA_10/audit/SWEEP_ESCAPE_POSTMORTEM.md).
#
# Usage: ci_tier1_gate.sh <build_dir> [out_dir]
#   build_dir: CMake build tree containing tests/integration/test_integration and
#              environment2.txt (copied from a KEEP dir; builds do not produce it).
#   out_dir:   where to write logs + verdict (default: ./ci_tier1_gate_<timestamp>). Every
#              run_cell cell leaves <label>.log (console) and <label>.rc. Direct-form cells also
#              leave <label>.<pid_dir>.sdklog (the SDK log, where the WS leak-path oracles live)
#              and <label>.xml (gtest). The --INSTANCES cell leaves <label>.workers/ (one SDK
#              log per worker) instead: the parent runner writes no gtest XML and keeps its
#              aggregated log in the build dir, so neither is archived.
#
# Rules enforced (BENCHMARKS.md "Hard rules"):
#   HR58 — every cell must pass or SKIP under DEFAULT env; a default-env failure is never an
#          "invocation-form artifact". Knobs are for bench cells only.
#   HR57 — after any rebase/history rewrite this gate is the MINIMUM pre-push bar (with
#          dev-unix-strict and the conflict-marker sweep).
set -u

BUILD_DIR="${1:?usage: ci_tier1_gate.sh <build_dir> [out_dir]}"
OUT_DIR="${2:-./ci_tier1_gate_$(date +%Y%m%d_%H%M%S)}"
BIN_DIR="$BUILD_DIR/tests/integration"
mkdir -p "$OUT_DIR" || { echo "GATE: cannot create out dir $OUT_DIR"; exit 250; }
# Absolute: the script cd's into BIN_DIR before writing. `cd --` + >/dev/null keep a CDPATH echo
# out of the substitution; a failed cd must not leave OUT_DIR empty (= filesystem root).
OUT_DIR="$(cd -- "$OUT_DIR" >/dev/null && pwd)" || { echo "GATE: cannot resolve out dir"; exit 250; }
FAIL=0

cd "$BIN_DIR" || { echo "GATE: no such dir $BIN_DIR"; exit 250; }
[ -x ./test_integration ] || { echo "GATE: no test_integration in $BIN_DIR"; exit 250; }
[ -f ./environment2.txt ] || { echo "GATE: missing environment2.txt (copy from a KEEP dir)"; exit 250; }
set -a; . ./environment2.txt; set +a

# HR58: scrub every bench/WS knob — Jenkins sets none.
for v in $(env | grep -oE '^(MEGA_WS_|MEGA_BENCH_|MEGA_NET_|MEGA_WSTEST_)[A-Za-z_0-9]*'); do unset "$v"; done
export WORKSPACE="${WORKSPACE:-$HOME/mega_tests}"

UA="--USERAGENT:JenkinsCanSpam-SDK"
{
  echo "gate=ci_tier1_gate  date=$(date -Is)"
  echo "binary=$BIN_DIR/test_integration md5=$(md5sum ./test_integration | cut -d' ' -f1)"
  echo "gitHEAD=$(git -C "$(dirname "$0")/../.." rev-parse --short=12 HEAD 2>/dev/null || echo unknown)"
  echo "scrubbed_env_leftover=$(env | grep -cE '^(MEGA_WS_|MEGA_BENCH_|MEGA_NET_)' || true)"
} > "$OUT_DIR/provenance.txt"

run_cell() { # label timeout_s args...
  local label="$1" tmo="$2"; shift 2
  echo "GATE: [$label] $*"
  # S15 (Goal-0 cell-7 committed-defect repair): without --kill-after a SIGTERM-ignoring
  # wedge runs unbounded wall-clock even though the verdict is already FAIL.
  # SDK-6515: the leak path's two product-side oracles (the "intentionally leaking the engine"
  # line and the "curl_global_cleanup() skipped" warning) are written to the SDK log under
  # $WORKSPACE/pid_<pid>/, never to stdout. Snapshot the pid dirs and archive the run's log(s)
  # next to the console, plus (direct form only) gtest's XML for per-test durations: the
  # parallel runner forwards unknown args verbatim to every one-test worker
  # (tests/gtest_common.cpp getArgsForWorker), so all workers would write the same XML path
  # while the parent writes none.
  local -a xmlarg=("--gtest_output=xml:$OUT_DIR/$label.xml")
  local a; for a in "$@"; do case "$a" in --INSTANCES:*) xmlarg=();; esac; done
  local before after newdir newdirs
  before=$(ls -d "$WORKSPACE"/pid_* 2>/dev/null | sort)
  timeout --kill-after=60 "$tmo" ./test_integration --CI "$UA" ${xmlarg[@]+"${xmlarg[@]}"} "$@" \
    > "$OUT_DIR/$label.log" 2>&1
  local rc=$?
  echo "rc=$rc" > "$OUT_DIR/$label.rc"
  after=$(ls -d "$WORKSPACE"/pid_* 2>/dev/null | sort)
  newdirs=$(comm -13 <(printf '%s\n' "$before") <(printf '%s\n' "$after"))
  [ -n "$newdirs" ] || echo "GATE: [$label] WARNING: no new pid dir under $WORKSPACE (pid reuse?) - SDK log not archived"
  while IFS= read -r newdir; do
    [ -n "$newdir" ] || continue
    [ -f "$newdir/test_integration.log" ] && cp "$newdir/test_integration.log" "$OUT_DIR/$label.$(basename "$newdir").sdklog"
    if ls "$newdir"/test_integration.*.log >/dev/null 2>&1; then # --INSTANCES form: per-worker logs
      mkdir -p "$OUT_DIR/$label.workers" && cp "$newdir"/test_integration.*.log "$OUT_DIR/$label.workers/"
    fi
  done <<< "$newdirs"
  # A skip-ending run must exit 0; CRASHED must never appear (fabricated-verdict guard);
  # GTestLogger must never label a kSkip part "Failure".
  if grep -qE "\] .* CRASHED" "$OUT_DIR/$label.log"; then
    echo "GATE: [$label] FABRICATED-CRASH VERDICT DETECTED"; FAIL=1
  fi
  if [ "$rc" -ne 0 ]; then
    echo "GATE: [$label] rc=$rc"; FAIL=1
  fi
  return 0
}

# Cell 1 — the full WS Tier-1 surface, DIRECT form, DEFAULT env (the form CI's main stage
# uses per test; empty-filter-equivalent for the WS surface). Includes the 19 Quota* cells.
run_cell tier1_ws_direct 5400 "--gtest_filter=SdkWsUploadTest.*"

# Cell 1b — SDK-6298 real-path quota probe: makes the SdkWsQuotaRealTest tier-1 escape
# non-silent. Pass-or-clean-SKIP (tfs unavailable in this env => GTEST_SKIP, rc 0).
run_cell quota_real_probe 300 "--gtest_filter=SdkWsQuotaRealTest.ProbeTfsCommandOwnRoot"

# Cell 2 — the skip-prone cells under the PARALLEL runner (the form that fabricated CRASHED
# verdicts pre-F1). Two workers exercise GTestProc line-parsing + tally.
run_cell skiplabel_instances 1200 --INSTANCES:2 \
  "--gtest_filter=SdkWsUploadTest.EscalationWindowNotPerpetuallyResetByNullCandidate:SdkWsUploadTest.QuotaTfsApiErrorFailsOpen:SdkBenchmarkTest.QaMixedUpload"
# S15 (Goal-0 cell-7 committed-defect repair): --INSTANCES:2 silently degrades to a
# single instance when no multi-account email template is configured. The degrade is now
# LOUD; with GATE_REQUIRE_INSTANCES=1 (hosts provisioned for 2 instances) it hard-fails.
if grep -q "Continuing with sequential run in 1 separate instance" "$OUT_DIR/skiplabel_instances.log"; then
  echo "GATE: [skiplabel_instances] DEGRADED — --INSTANCES:2 ran as 1 instance (no email template)"
  if [ "${GATE_REQUIRE_INSTANCES:-0}" = 1 ]; then
    echo "GATE: [skiplabel_instances] GATE_REQUIRE_INSTANCES=1 — treating degrade as FAIL"; FAIL=1
  fi
fi

# Cell 3 — bench/dataset cells under DEFAULT env: must SKIP cleanly, never crash/fail.
run_cell bench_default_env 900 \
  "--gtest_filter=SdkBenchmarkTest.QaMixedUpload:SdkTest.HarvestQaMixedDataset"

# Cell 4 — win-parity: Harvest with NO HOME must SKIP (USERPROFILE also absent on linux).
echo "GATE: [harvest_nohome] env -u HOME"
env -u HOME timeout --kill-after=60 900 ./test_integration --CI "$UA" \
  "--gtest_filter=SdkTest.HarvestQaMixedDataset" > "$OUT_DIR/harvest_nohome.log" 2>&1
rc=$?
echo "rc=$rc" > "$OUT_DIR/harvest_nohome.rc"
if [ "$rc" -ne 0 ] || ! grep -q "\[  SKIPPED \]" "$OUT_DIR/harvest_nohome.log"; then
  echo "GATE: [harvest_nohome] expected clean SKIP, rc=$rc"; FAIL=1
fi

# Cell 5 — S13 round-3 (Cluster F postmortem): the CI-FAITHFUL provisioned form. Cells 3/4
# only ever asserted the SKIP form, so the gate was structurally blind to the form CI
# actually runs (MEGA_BENCH_UPLOAD_SOURCE_DIR exported, dataset on a persistent agent
# path) — which is exactly where round 3 failed on linux+win. Runs QaMixedUpload against
# the local harvested dataset; the in-test manifest guard catches dataset drift.
QA_DATASET_DIR="${HOME:?}/mega_bench_dataset/qa_mixed"
if [ -d "$QA_DATASET_DIR" ]; then
  echo "GATE: [bench_ci_env] MEGA_BENCH_UPLOAD_SOURCE_DIR=$QA_DATASET_DIR"
  env MEGA_BENCH_UPLOAD_SOURCE_DIR="$QA_DATASET_DIR" timeout --kill-after=60 1800 ./test_integration --CI "$UA" \
    "--gtest_filter=SdkBenchmarkTest.QaMixedUpload" > "$OUT_DIR/bench_ci_env.log" 2>&1
  rc=$?
  echo "rc=$rc" > "$OUT_DIR/bench_ci_env.rc"
  if grep -qE "\] .* CRASHED" "$OUT_DIR/bench_ci_env.log"; then
    echo "GATE: [bench_ci_env] FABRICATED-CRASH VERDICT DETECTED"; FAIL=1
  fi
  if [ "$rc" -ne 0 ]; then
    echo "GATE: [bench_ci_env] rc=$rc"; FAIL=1
  fi
else
  echo "GATE: [bench_ci_env] DATASET MISSING at $QA_DATASET_DIR — run" \
       "SdkTest.HarvestQaMixedDataset once on this host; the CI-faithful form is REQUIRED"
  FAIL=1
fi

if [ "$FAIL" -eq 0 ]; then
  echo "GATE: PASS" | tee "$OUT_DIR/VERDICT.txt"
else
  echo "GATE: FAIL — see $OUT_DIR" | tee "$OUT_DIR/VERDICT.txt"
fi
exit "$FAIL"
