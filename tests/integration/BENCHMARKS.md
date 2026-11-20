# Integration benchmarks and stress tests

Quick reference for integration tests used to validate WS upload engine, sync engine, and transfer scheduling changes. Extend this file as new scenarios appear.

## Running

```bash
cd <build_dir>/tests/integration            # e.g. ../build-sdk-dev-unix-wsupload
source ./environment2.txt                   # mandatory: sets MEGA_EMAIL etc.
./test_integration --CI --COUT --USERAGENT:<tag> --gtest_filter=<pattern>
```

Test logs land at `${HOME}/mega_tests/pid_<PID>/test_integration.log`. To find the latest run:

```bash
ls -td ${HOME}/mega_tests/pid_* | head -1
```

**Never `cat` a multi-GB log.** Use `grep`, `head`, `tail`, `wc -l` only.

## Core regression targets

Tests whose failure/flake usually indicates a real bug, not infra noise.

| Test | What it exercises | Typical wall-clock | Workload |
| --- | --- | --- | --- |
| `SyncTest.BasicSync_MassNotifyFromLocalFolderTree` | Sync-upload drain of a massive local tree; primary WS-upload livelock regression test | ~6–10 min when passing; hangs indefinitely on livelock | 16 000 × ~17 B files |
| `SdkWsUploadTest.RepeatedPauseResumeMixedPools` | Cross-pool fairness under pause/resume; sensitive to `nextEligible` rotation semantics and preflight retry timing | ~2 min | 4 files, two USC size classes |
| `SdkWsUploadTest.ActivePoolUsesParallelConnections` | Pool/connection fan-out | ~12–15 s | 1 × 12 MB |

- **Timing cell (HR43)** — `SdkWsUploadTest.GoodputGateEngagesRampsToKneeAndTrims` (~3.5 min):
  judges a multi-second gate trajectory across three bounded `second_timer` poll loops, so run it
  ×15 under `taskset -c 0 nice -n 19` and count `[ OK ]` lines per iteration (never the summary).
  It drops server event=5 Distress for its duration — macos_9808 failed (settle 10 vs 11) because a
  genuine Distress rotated the size-class URL mid-ramp, retired the observed pool and silenced the
  gate (`ws_pool_mgr.cpp:390`/`:1174`).
- **Timing cell (HR43)** — `SdkWsUploadTest.EscalationWindowNotPerpetuallyResetByNullCandidate`
  (~4–6 min): judges the sustained-handshake-failure escalation gate across up to 6 gate
  evaluations / 240 s of reconnect backoff, so run it ×15 under `taskset -c 0 nice -n 19` and
  count `[ OK ]` lines per iteration. Like both gate cells it drops server event=5 Distress for
  its duration (`configureSecondaryDrop(5)`) — a genuine Distress rotates the session URL and
  leaves the observed pool `mRetiring` mid-trajectory, failing the cell for a reason unrelated to
  the escalation window it guards.
- **Timing cell (HR43)** — `SdkWsUploadTest.DistressRotationTrimsRetiringPoolToBase` (~4 min,
  worst ~8 min): judges the same gate machinery across bounded `second_timer` poll loops, so run
  it ×15 under `taskset -c 0 nice -n 19` and count `[ OK ]` lines per iteration. Unlike the gate
  cell it **injects its own Distress** — `configureSecondaryDrop(5)` suppresses genuine server
  Distress for the whole cell, then one `configure(Modify, 1 → 5, maxHits 1)` in PHASE 3 forces a
  single admitted refresh (after the 30 s `WS_REFRESH_MIN_INTERVAL` window) and the cell asserts
  the retiring-but-draining pool is clamped back to base within 5 s. Negative control: at a tree
  without the distress-scoped clamp (`ws_pool_mgr.cpp:1252`) it FAILS on the trim assertion —
  `activeThreads` stays above base until the pool drains. Bench-only knob
  `MEGA_BENCH_DISTRESS_TRIM_COMPLETION_S` raises PHASE 6's shared completion budget for
  loss-profile runs (e.g. `1800`); the default stays **600 s** and HR58 is unaffected because
  `ci_tier1_gate.sh` scrubs every `MEGA_BENCH_*` variable, so CI always runs the default.

## Throughput benchmarks

Use for A/B comparison when changing scheduling, preflight, or transfer path.

| Test | Workload | Typical wall-clock (pre-Fix-B baseline) |
| --- | --- | --- |
| `SdkTest.SdkTestMultipleUploads` | 2 parallel: 160 MB + 900 KB | ~13–15 s |
| `SdkTest.SdkTestMultipleUploadsExpanded` | One file per USC size class (up to 160 MB each) | ~16–19 s |
| `SdkTest.SdkTestUploads` | 5 × 160 MB sequential | ~22–28 s |
| `SdkTest.SdkTestBenchmarkManySmallUploads` | 500 × 1 MiB sequentially queued | TBD (first-run benchmark) |
| `SdkBenchmarkTest.QaMixedUpload` | Fixed on-disk dataset (`MEGA_BENCH_UPLOAD_SOURCE_DIR`), **one `startUpload` per file** | dataset-dependent |
| `SdkBenchmarkTest.QaNestedFolderUpload` | The same dataset dir uploaded as **ONE `startUpload(<folder>)`** — recursive folder controller, all subtransfers submitted at once | dataset-dependent |

Per-transfer metrics are logged by `TransferTracker` completion — grep the log for `upload time`, `KB/s`, `mean speed`.

### `SdkBenchmarkTest.QaNestedFolderUpload` (SDK-5360)

The QA reproduction cell. `QaMixedUpload` submits the corpus file by file, which
throttles arrivals and never builds a subtransfer backlog; `QaNestedFolderUpload`
hands the whole tree to a single `MegaApi::startUpload()`, so the recursive folder
controller submits every subtransfer in one go — the only submission shape under
which the app sees a long gap between the "Transferring files" stage and the first
byte of visible progress.

**Measurement cell: no timing assertions.** It asserts only structure (the folder
transfer succeeds, no subtransfer fails, the remote file count matches the local
corpus). Regression gating is `scripts/ci/aggregate_bench.py` over n≥3 runs
(cell key `qanested`, axis groups `latency` / `preflight` alongside the usual ones).

Env knobs:

| Env var | Meaning | Default |
| --- | --- | --- |
| `MEGA_BENCH_UPLOAD_SOURCE_DIR` | Corpus root; the directory that is uploaded | unset ⇒ `GTEST_SKIP` |
| `MEGA_BENCH_UPLOAD_CONNECTIONS` | `setMaxConnections` override | SDK default |
| `MEGA_NET_MAXUPLOAD_KBPS` | Upload cap in **kilobits/s** (iOS Network Link Conditioner units), scoped to the transfer | uncapped |
| `MEGA_BENCH_TIMEOUT_S` | Wall-clock budget; on expiry the cancel token fires and the cell FAILs | `2400` |

### Upload integrity oracle (`MEGA_BENCH_INTEGRITY*`)

`SdkBenchmarkTest.SingleLargeUpload`, `QaExactSingleFile`, `LargePlusManySmall`,
`ManySmallUploads` and `1kSmallUploads` can check every uploaded file with
`integrity/headers/UploadIntegrityOracle.h` before the remote folder is deleted. The oracle is
off by default: without these variables every cell behaves as before.

| Env var | Meaning | Default |
| --- | --- | --- |
| `MEGA_BENCH_INTEGRITY` | `0`/`off`; `1`/`mac`: node-key checks (CTR IV and AES key not zero, both unique in the run) and the strict meta-MAC against the local file (no network); `2`/`download`: also downloads files with the SDK's MAC check and compares the hash | `off` |
| `MEGA_BENCH_INTEGRITY_DL_CAP` | Most files downloaded per run at level 2 | `1` |
| `MEGA_BENCH_INTEGRITY_MAX_FILES` | Most files MAC-checked per run; the rest are counted as sampled out, not failed | `0` (all) |
| `MEGA_BENCH_LARGE_FILE_SIZE_MIB` | Large-file size of `SingleLargeUpload` and `LargePlusManySmall`, e.g. `160` (past the ~100 MiB macsmac fold) | 10 GiB |
| `MEGA_BENCH_LPMS_SMALL_COUNT` | Small-file count of `LargePlusManySmall` | `500` |

With the oracle on, the cell fails (`EXPECT_TRUE(oracle.runOk())`) on any per-file failure, on
any download MAC-gap match ("Found mac gaps", event 800043) and on any upload-gate event (800042,
counted once per event) during the run. Each file logs one
`[INTEGRITY] cell=… file=f<i> … ok=0|1 reason=…` line, and the run one
`[INTEGRITY_SUMMARY] … runOk=0|1` line. A file that never produced a node is counted as
`missing`, not as an integrity failure. `ci_tier1_gate.sh` scrubs every `MEGA_BENCH_*` variable,
so CI runs with the oracle off. A run with the oracle on is not a bench-proof measurement: its
MAC-gap log watch filters every SDK log line during the measured window. Take throughput, RSS and
CPU numbers from runs with the oracle off.

## Broader sweeps

Use when investigating side effects beyond the immediate fix.

| Filter | Tests | Budget |
| --- | --- | --- |
| `SdkWsUploadTest.*` | 63 (incl. 21 `Quota*`) | ~35–50 min |
| `SyncTest.*Notify*:SyncTest.*Scan*:SdkWsUploadTest.*` | 31 | ~20–25 min |
| `SdkTest.*Sync*:SdkTestSyncRootOperations.*:SdkTestSyncUploadThrottling.*:SdkTestSyncLocalRootChange.*:SdkTestBackupSyncLocalRootChange.*:SdkTestSyncPrevalidation.*:SyncFingerprintCollisionTest.*` | 59 | ~45–90 min |
| `SyncTest.*` | 78 | 60–120+ min; some individual tests exceed 25 min |

## Known-bad / expected failures

Do **not** attribute these to your fix without evidence.

- `SdkTest.SyncImage` — media-related, fails in current test env, pre-existing. Treat as expected.
- `SdkWsUploadTest.OverquotaDuringTransfer` — historically SKIPped ("Could not inject
  overquota…"); since the S11 testhooks window-override work it RUNS and must PASS (it sits in
  the Jenkins `TSAN_SURFACE_FILTER` and the tier-1 gate). A SKIP here is now a regression signal.

## Quota cells (SDK-6298 predictive WS upload-quota)

- **Hook cells** — `SdkWsUploadTest.Quota*` (28 cells, `tests/integration/wsupload/
  SdkWsQuotaTest.cpp`): exercise the tfs ledger through the H1–H4/H6 + M1 seams. They open with
  `WSUPLOAD_REQUIRE_TEST_HOOKS()`, so in hooks-OFF (Release) builds every one must emit a clean
  `[ SKIPPED ]` — a FAIL in a hooks-off run is real. No env knobs (HR58); cells self-configure.
- **Real-path cells** — `SdkWsQuotaRealTest.{ProbeTfsCommandOwnRoot,
  RealFillOwnAccountShortfallIsNotHeld,RealFillOwnAccountQaGeometryIsNotHeld,
  RealFillInshareForeignHold}` (hook-FREE, run in any build): live-server probe + real-fill
  cells. The two own-account cells (SDK-XXXX; they replace `RealFillOwnAccountHoldAndRelease`)
  assert an own-account shortfall is NOT held (the upload streams; the server + legacy RED path
  decide; EVENT_STORAGE RED must reach the app); `RealFillInshareForeignHold` keeps the foreign
  hold discriminator. They run on the MR pipeline surface (user ruling 2026-07-30) and SKIP with
  a precise reason on non-conforming accounts (plan shape / already-full / copies cap). Fill
  targets: 1.5 GiB free (ORANGE-but-insufficient) for the big own cell and T20; the QA-geometry
  cell deliberately leaves the account NEAR-FULL — exactly 8 MiB (8388608 B, by tfs) free for a
  10 MiB upload, the QA reproduction — and a PREMISE fails loudly if the SDK is already RED
  before its upload. The own-account cells restore the account (fill removal, cached-RED
  refresh) and flag a failed restore as `RESTORE:`. Run them LAST: they fill the shared account.
- **Timing subset (HR43)** — `Quota{CrossPoolHoldDoesNotBlockOtherPool,BatchEnqueueCoalescesSingleTfs,
  CompletionDeductionHoldsSubsequentUpload,LateTfsReplyAfterUploadCompleted,
  StaleTfsReplyDiscardedOnUslRace,EnqueueWhileTfsInFlightIssuesFollowUp,
  AccountRedOverquotaCoexistsWithPredictiveHolds,NodeDeletionReleasesHold,
  HeldFileDoesNotStarvePoolUnderCap}`: run ×15 under `taskset -c 0 nice -n 19`, count `[ OK ]`
  lines per iteration (never the last summary).
- **Bad-network assertions**: loss5 (`QuotaManyUploadsGenerousBalanceSoak` +
  `QuotaBatchEnqueueCoalescesSingleTfs` under `netem_profile.sh loss5`) gate on completion +
  ZERO false holds; loss20cap gates on no-false-holds + graceful degradation ONLY (completion
  out-of-envelope per the standing P4 ruling).

## Test-infrastructure quirks

- **`--gtest_repeat=N` on tests that create many syncs/nodes** (notably `SyncTest.BasicSync_MassNotifyFromLocalFolderTree` and several `BasicSync_Move*`) can hit `API_ETOOMANY (-13)` after iter 1 because the test account retains state across iterations. The failure appears at sync setup (`Sync_test.cpp:3243` `e == -13 vs API_OK`), not in the upload code. Expected; not a fix regression.
- **Long `test_integration` processes (60+ min, 13+ large SyncTest tests in one invocation)** have been seen to SIGSEGV during later tests' setup (e.g. `BasicSync_ResumeSyncFromSessionAfterClashingLocalAddRemoteDelete`). Cause unclear; likely accumulated process state. Mitigate by running tests in smaller groups.
- **`SdkTestMultipleUploads` iter-3 slowdown under back-to-back runs** is proportional to server-side residual files; not a livelock.

## Metrics worth grepping for upload-path changes

```bash
PID=$(ls -td ${HOME}/mega_tests/pid_* | head -1)
log="$PID/test_integration.log"

# Preflight dynamics (Fix-B-relevant)
grep -c 'preflightStart(f->transfer()) -> return false' "$log"   # timeouts
grep -c 'prepareUploadForWs.*return true' "$log"                 # successes
grep -c 'prepareUploadForWs.*preflight failed' "$log"            # real failures (expect 0)

# Scheduler cost
grep -c 'nextEligible' "$log"                                    # scan volume
grep 'fileList.size=' "$log" | tail -5                           # queue depth peak/tail

# Pool brackets (sanity on applyRefreshedUrls)
grep 'mMinFileSize=' "$log" | head -5

# Transfer rates
grep -E 'mean speed|KB/s|upload time' "$log" | head -20

# Folder-upload starvation window (SdkBenchmarkTest.QaNestedFolderUpload)
grep '\[BenchQaNestedFolderUpload\]' "$log"            # progress lines + final summary
grep '\[BenchQaNestedFolderUpload\] files=' "$log"     # the one summary line
```

The `[BenchQaNestedFolderUpload]` summary line reads:

```
[BenchQaNestedFolderUpload] files=.. bytes=.. stageMs=.. firstProgressAfterStageMs=.. \
  firstFinishAfterStageMs=.. completionMs=.. preflightPeak=.. actionQueuePeak=..
```

- `stageMs` — `startUpload()` → the folder transfer's `STAGE_TRANSFERRING_FILES`
  notification (scan + remote tree creation).
- `firstProgressAfterStageMs` — that stage → the first file subtransfer to report
  `getTransferredBytes() > 0`. **This is the QA-visible freeze.**
- `firstFinishAfterStageMs` — that stage → the first file subtransfer to finish `API_OK`.
- `completionMs` — `startUpload()` → the folder transfer's `onTransferFinish`.
- `preflightPeak` / `actionQueuePeak` — process-lifetime high-water marks of
  outstanding speculative preflight requests and of the client-thread action queue
  (`WsUploadStatsForTesting`). Both `0` on hooks-off builds.

The last four also land in the bench JSONL — see `## Bench-report JSON` below.

## Diagnostic protocol when a test hangs

1. `ps -ef | grep test_integration` — confirm it is still alive.
2. `pstack <pid> > /tmp/pstack.txt` — fast non-destructive snapshot.
3. `gcore -o /tmp/core <pid>` — persist state.
4. `gdb -batch -p <pid> -ex "thread apply all bt 50"` — full thread dump.
5. Look for contention on `UploadEngine::Impl::uploadMutex` and `MegaClient::clientMutex`. A thread blocked inside `std::__future_base::_State_baseV2::wait_for` from `wsPrepareUploadForWsSync` is the classic Fix-B-era livelock signature.

## Reference commands / prior-session artifacts

- Single-test timing: `time ./test_integration --gtest_filter=<test>`.

## Bench-report JSON

The `MEGA_BENCH_FRAMEWORK_ENABLED` CMake option defaults to **OFF** — see the
"Benchmark procedure" section below for the local build that has it ON.
When the binary is built with `-DMEGA_BENCH_FRAMEWORK_ENABLED=ON`, each
`SdkBenchmark*` test emits a JSON cell into the dedicated
`bench_reports/` sub-directory of the per-process folder, separate from
`test_integration.log` so partial-run artifacts survive truncation:

```
${HOME}/mega_tests/pid_<PID>/
├── test_integration.log
└── bench_reports/
    ├── bench_report_<PID>.jsonl    # per-iter stream
    └── bench_report_<PID>.json     # consolidated array (final flush)
```

**`bench_report_<PID>.jsonl`** — JSON Lines stream, one cell per line, appended
synchronously on every `recordCell()` call and flushed to disk immediately. Mid-run
safe: if the process is killed (throttle storm, SIGKILL, crash) the lines completed
so far are durable on disk. Consume with `jq -s` or any JSONL reader.

**`bench_report_<PID>.json`** — consolidated array, only written on explicit
`flush()` at test tear-down. Identical cell schema, wrapped in a top-level
`{ "schema_version": 3, "session_pid": <PID>, "cells": [ ... ] }` object. Use
this when post-processing tooling expects a single document.

Each cell (whether a JSONL line or an entry in the consolidated `cells` array)
has the shape:

```json
{
  "name": "SdkBenchmarkTest.SingleLargeUpload",
  "direction": "upload",
  "file_size_mib": 1024,
  "connections": 8,
  "duration_ms": 87234,
  "aggregate_kbps": 12345,
  "first_byte_ms": 234,
  "last_byte_ms": 87100,
  "rss_delta_kb": 42000,
  "user_cpu_ms": 12300,
  "sys_cpu_ms": 4500,
  "chunk_ms_min": 10,
  "chunk_ms_max": 250,
  "chunk_ms_mean": 47,
  "chunk_ms_median": 42,
  "chunk_ms_p95": 95,
  "chunk_n": 1024,
  "first_progress_after_stage_ms": 0,
  "first_finish_after_stage_ms": 0,
  "preflight_peak": 0,
  "action_queue_peak": 0
}
```

**Schema 3** (SDK-5360 followup9.1) added the last four keys and put a
`"schema_version"` field on the **per-line JSONL** form as well (it previously only
appeared on the consolidated document) — a JSONL line without that field predates
schema 3 and carries none of the four keys, which `aggregate_bench.py` reports as an
explicit "axis missing" reason rather than a TBD. Only
`SdkBenchmarkTest.QaNestedFolderUpload` measures them: `0` means *"this cell does not
measure this axis"*, `-1` means *"the cell ran but the callback never arrived"* (a
broken premise — the runner also fails an `EXPECT`), and `preflight_peak` /
`action_queue_peak` are `0` on hooks-off builds.

Both files are archived by Jenkins as CI artifacts (glob
`pid_*/bench_reports/bench_report_*.{json,jsonl}`). Use them in preference to
grepping `[WsUploadStats]` from `test_integration.log` for ≥5 % regression
detection — they are small, version-locked, and diffable across runs.

The framework module (`tests/integration/bench_framework/`) provides reusable helpers:
- `mega::bench::BenchSession` — wall-clock lifecycle wrapper.
- `mega::bench::BenchProcessStats` — `getrusage(RUSAGE_SELF)` sample + delta.
- `mega::bench::BenchTransferTiming` — per-transfer timing milestones.
- `mega::bench::BenchSummary` — min/max/median/p95 distribution + aggregate kBps.
- `mega::bench::BenchReportWriter` — singleton JSON emitter.

Future `SdkBenchmarkDownload*` cells can be added with ≤20 LOC of integration by reusing
these helpers; see `tests/integration/benchmark/` for the existing `SdkBenchmark*` patterns.

## Restart-resume (RR) family (SDK-6775)

Restored uploads after an app restart (hard quit with uploads in progress, relaunch on the same
cache) against the same files uploaded fresh. The restore must reach fresh-session WS
performance (far above legacy) with bounded connections: at most one admitted restored file per
size class, no false ack-stall fire, completed pinned pools retired. The cells are the local
growth cells of `SdkWsUploadRestoreTest` (`wsupload/SdkWsUploadRestore_test.cpp`); they need a
Debug build (test hooks) with `MEGA_USE_WSUPLOAD` and skip otherwise. The legacy (HTTP upload)
arm of the `G_Restore` cells is `SdkRrLegacyTest.G_Restore` (`benchmark/SdkRrLegacy_test.cpp`),
which runs only in a Debug build without `MEGA_USE_WSUPLOAD`.

| RR cell | Test | Shape | Network (measured process) | Window |
|---|---|---|---|---|
| `GRestore` (RR-G4) | `G_Restore` | N=25, C=8, S=24 MiB, PRE=5 MiB | netem 20 Mbit/s (`rr20m`) | 480 s |
| `GRestore_C3` (mobile) | `G_Restore` | as `GRestore` at C=3 | `rr20m` | 480 s |
| `G8` | `G_Restore` | N=4, C=8, S=8 MiB, PRE=5 MiB | 1 Mbit/s (`rr1m`) | 480 s |
| `RFast` | `G_Restore` | N=20, C=8, S=20 MiB, PRE=5 MiB | unshaped | 480 s |
| `RSlow` | `G_Restore` | N=20, C=8, S=50 MiB, PRE=5 MiB | 10 Mbit/s (`rr10m`) | 1200 s |
| `GMixed` | `G_Mixed` | 12 restored, 6 per live size class (2 classes), C=8, PRE=2 MiB | `rr20m` | 480 s |
| `BMixclass` | `B_Mixclass` | 6 restored + 6 fresh in one class, S=24 MiB, PRE=5 MiB | `rr20m` | 480 s |
| `Mixed` (RR-Mixed) | `RR_Mixed` | 20 restored (S=24 MiB, PRE=5 MiB) waiting + 1000 × 128 KiB fresh, C=8 | `rr20m` | 1200 s |

`Mixed` (extended-local, `R6775_EXTENDED=1`) checks at steady state and after
`setMaxConnections(4)` and `(8)` that every waiting restored pool holds one parked thread and no
connection (restored pools busy beyond the size classes = no waiting state), and carries the
mixed workload's throughput (restored and small bytes) and the MassNotify-relevant counters
(`preflight_peak`, `action_queue_peak`, `refreshes`) plus `small_*` / `r5_*` fields.

Size classes come from the live USC bounds (5 MiB / 1 TiB on the test account: two usable
classes), never from constants. The `rr*` profiles are network-layer rates in
`scripts/ci/net_profiles.env`; `RR_SHAPE=<profile|none>` overrides a cell's profile.

**Twins.** `restore` (the default) and `fresh`: the same files uploaded fresh in one process under
the same shape, the same-session reference of the restore cell.

**Two-process driver.** `bash tests/integration/run_bench.sh --rr <cell> <n> [restore|fresh] [K=V ...]`
runs `n` samples, strictly one process at a time:

- restore: process 1 (unshaped, `R6775_PHASE=stage`) stages the files on distinct pool URLs at
  C=1 under a cap, fills them to the quit point (below), writes `stage.txt` + `session.txt` into
  a fresh `R6775_DIR` and hard-quits; process 2 (`R6775_PHASE=restore`, under the cell's netem profile)
  relaunches on that cache and is the measured process: `rss_max_kb` is its own peak and
  `rss_delta_kb` / CPU are taken from the release point, so the staging peak and the hard-quit
  leak never reach the row;
- fresh: one process (`R6775_TWIN=fresh`, peak RSS reset at its start through
  `/proc/self/clear_refs`).

**Quit point (every arm).** Confirmed bytes move in whole chunks. T = the first chunk boundary at
or above PRE (5.5 MiB for PRE = 5 MiB). Each staged file is filled alone (the others paused) and
paused at T: an HTTP upload when its confirmed bytes reach T (the pause drops its request in
flight), a WS upload when the bytes handed to its pool (E1 confirmed + bytes in flight) reach T
(a paused WS file still completes the chunks already handed off). Then every file is resumed
under a 16 kB/s cap, so no further chunk completes before the quit. The quit point is read last
thing before the quit and must lie in [T, T + one chunk] (6.5 MiB for PRE = 5 MiB), else
INVALID_STAGING. A WS cell fills at 4 MB/s until 2 MiB below T and at 1 MB/s after; the HTTP arm
at 1 MB/s (its request size follows the measured speed, so a request covers one chunk near T).

The account is env index `R6775_ACCOUNT` (default 2), never the fixture's accounts (their
clean-up purges the cloud drive). `R6775_ARM` (default `a2`) names the build's arm in the row.
`scripts/ci/netem_profile.sh` forwards only `MEGA_*` through sudo, so the driver passes the
cell's `R6775_*` variables as `env` arguments. `K=V` arguments override the cell's shape.

**Rows.** One JSON line per sample in `rr_<cell>_<twin>.jsonl` (`$BENCH_COLLECT_DIR`, default
`$HOME/mega_tests/rr_bench`), and after each sample the consolidated `rr_<cell>_<twin>.json`
(`{"schema_version":3,"cells":[...]}`, the form of `bench_report_<PID>.json`). Name the `.json`
in a manifest: `aggregate_bench.py` and `rss_equiv_check.py` load it at any n, while a one-line
JSONL loads as zero rows. A row:

```json
{"schema_version":3,"name":"RR_GRestore","cell_id":"RR_GRestore:restore","rr_cell":"GRestore",
 "rr_twin":"restore","direction":"upload","file_size_mib":24,"connections":8,
 "duration_ms":190000,"aggregate_kbps":2500.0,"user_cpu_ms":41000,"sys_cpu_ms":9000,
 "rss_delta_kb":30000,"rss_max_kb":180000,"ttfc_ms":15000,"kendall_tau":0.9,"fires":0,
 "completed":25,"activeFilesMax":25,"filesWithProgressMax":2,"connsInUseMax":24,"wsEngine":1,
 "hwmPools":4,"hwmPinnedPools":25,"wsOpenConns":24,"preflight_peak":3,"action_queue_peak":40,
 "bounds":{"found":true,"admissionVariant":1,"classes":2,"hwmAdmittedPerClass":1,
           "hwmHeadsPerClass":2,"hwmPinnedSending":1,"hwmPinnedUrlsWithWork":2,
           "hwmOpenConnsPinned":16,"hwmOpenConnsTotal":24,"hwmPoolsWithOpenConns":3,
           "maxOpenPinnedWaiting":0,"handoffGapMsMedian":900},
 "quit_point_target_bytes":5767168,"quit_point_bytes":[5767168,5767168,...]}
```

- `name` is the same for both twins, so `aggregate_bench.py` pairs a restore cell with its fresh
  twin; `cell_id` (`RR_<cell>:<twin>`) tells them apart, and the driver refuses to append a row
  to a JSONL that holds another cell id.
- Aggregator axes: `duration_ms` (release to the last completion, or the window end),
  `aggregate_kbps` (KiB/s over the bytes uploaded after the quit point), `rss_max_kb`,
  `rss_delta_kb`, `user_cpu_ms`, `sys_cpu_ms`. The row also carries the cell's own fields (TTFC, Kendall tau of completion vs
  queue order, fires, the retirement linger, the MO result).
- Comparable axes, measured the same way on every arm (one client-thread walk per second from
  the release): `activeFilesMax` (uploads in `STATE_ACTIVE`), `filesWithProgressMax` (uploads
  whose confirmed bytes advanced since the previous walk), `connsInUseMax` (the connections of the
  upload TransferSlots plus the OPEN connections of the WS engine's pools).
- `bounds`: the engine high-water marks of the restore (E1) plus `handoffGapMsMedian` (admission
  to the first credit of that file). `found=false` means not measured, never a pass or a failure.
- Legacy rows (`wsEngine:0`, `arm:"legacy"`): the same keys and cell id; every WS axis (`fires`,
  `hwmPools`, `hwmPinnedPools`, `wsOpenConns`, the `bounds` values, `preflight_peak`, ...) is a
  structural 0 (no WS engine), and `bounds.found` is false. The comparable axes are measured.
- `quit_point_bytes`: each staged file's confirmed bytes at the quit, in file order (0 on a fresh
  twin); `quit_point_target_bytes`: T for (PRE, S).

**Comparisons.** Restore cells: candidate rows against the pre-fix arm and legacy (manifest as in
"Benchmarking a branch vs develop"); fresh twin: a second manifest with the candidate's restore
rows as candidate and its fresh rows as a baseline (`"is_develop": false`), throughput only.

**Legacy arm.** Build the same tree with `-DMEGA_USE_WSUPLOAD=OFF` (Debug, bench framework ON)
and point `BENCH_BUILD_DIR` at it: `run_bench.sh --rr <GRestore|GRestore_C3|G8|RFast|RSlow> <n>
[restore|fresh]` then runs `SdkRrLegacyTest.G_Restore` with the same shape, two-process timing
and row (`R6775_ARM` defaults to `legacy`). Staging starts every file at C=1 under the staging cap
and fills it to the quit point (an HTTP upload has its own upload URL, so there is no URL to
rotate; the dispatcher runs only about 30 s of work at the measured speed, which the
one-at-a-time fill also handles); the restore relaunches under the held
sc catch-up, applies C without a cap and is measured from the release; the `[R6775_STAGE] ... VALID` line logs the bytes each restored
transfer kept. MO: strict meta-MAC, key/IV non-zero and unique on every completed file, one
download. The other cells have no legacy arm.

## Extending this file

When a new scenario or test is used for benchmarking:

- Add it to the relevant section (core / throughput / sweep).
- Include workload description, typical wall-clock, and why it exercises what it does.
- If it has known-bad failure modes or infra quirks, document them alongside.

Keep the file short and scannable — the full investigative context should stay in session reports under `~/investigationTests/`, not here.

## Benchmark procedure

Bench cells emit `pid_<PID>/bench_report_<PID>.json` only when the binary is
compiled with `-DMEGA_BENCH_FRAMEWORK_ENABLED=ON`. The default
`dev-unix-wsupload` (and `dev-unix`) preset has the flag **OFF** and is used
for regression-test runs only.

### Build the ON binary

```bash
cmake --preset dev-unix-wsupload-benchOn
cmake --build ../build-sdk-dev-unix-wsupload-benchOn -j16 --target=test_integration
```

`dev-unix-wsupload-benchOn` inherits `dev` + `unix` and sets
`MEGA_BENCH_FRAMEWORK_ENABLED=ON`. Verify:

```bash
grep MEGA_BENCH_FRAMEWORK_ENABLED ../build-sdk-dev-unix-wsupload-benchOn/CMakeCache.txt
# expected: MEGA_BENCH_FRAMEWORK_ENABLED:BOOL=ON
```

### Run a benchmark cell

Use the wrapper `tests/integration/run_bench.sh` — it picks the ON binary,
checks `SdkBenchmark*` cells are registered, sources `environment2.txt`,
and prints the resulting JSON path.

```bash
bash tests/integration/run_bench.sh 'SdkBenchmarkTest.SingleLargeUpload' 1
# … run output …
# Latest bench_report:
#   ${HOME}/mega_tests/pid_<PID>/bench_report_<PID>.json
```

Override the build dir with `BENCH_BUILD_DIR=...` if needed.

### Local layout under `pid_<PID>/`

After a bench run, `pid_<PID>/` should contain:

```
pid_<PID>/
├── bench_reports/                 # BenchReportWriter outputs (ON binary only)
│   ├── bench_report_<PID>.jsonl   #   per-recordCell append; mid-run safe
│   └── bench_report_<PID>.json    #   consolidated array, written at tear-down only
├── bench_staging/            # speculative staging dir; empty for cells that don't stage local files (see BenchmarkRunners)
├── test_integration.log      # gtest stdout + line summaries
└── mega.gfxworker.*.log      # gfx worker logs
```

Notes:

- The empty `bench_staging/` directory is a deliberate, eager creation by
  `tests/integration/bench_framework/BenchmarkRunners.cpp` and can be left
  as-is.
- `downfile<N> (M).txt` files inside `pid_<PID>/` (e.g. `downfile1.txt`,
  `downfile1 (1).txt`, …) come from
  `COLLISION_RESOLUTION_NEW_WITH_N` semantics in the SDK download API when
  the same target name is used across iterations. This is the intended
  rename, not a cleanup bug. If a test wants per-iter cleanup, it must
  remove the file between runs explicitly. (A per-iter `deleteFile()`
  was added before the downloads in `SdkTestTransferStats_test.cpp` so
  this specific cell no longer accumulates `(N)` suffixes — generic
  guidance for other tests still applies.)

### Cross-version comparison from the JSON

The consolidated JSON is per-PID and additive (one cell entry per gtest cell).
Compare across versions with `jq`:

```bash
# Compare SingleLargeUpload aggregate_kbps across two PIDs (consolidated form)
jq '.cells[] | select(.name=="SdkBenchmarkTest.SingleLargeUpload") |
    {pid: input_filename, kbps: .aggregate_kbps, duration_ms: .duration_ms,
     rss_delta_kb: .rss_delta_kb}' \
   ${HOME}/mega_tests/pid_AAAA/bench_reports/bench_report_AAAA.json \
   ${HOME}/mega_tests/pid_BBBB/bench_reports/bench_report_BBBB.json

# Same query against the JSONL stream (partial-run-safe form). `jq -s` slurps
# the JSONL lines into an array; the cell schema is identical.
jq -s 'map(select(.name=="SdkBenchmarkTest.SingleLargeUpload")) |
    map({kbps: .aggregate_kbps, duration_ms: .duration_ms,
         rss_delta_kb: .rss_delta_kb})' \
   ${HOME}/mega_tests/pid_AAAA/bench_reports/bench_report_AAAA.jsonl
```

The schema is version-locked (`schema_version` field on the consolidated form);
the same `jq` recipe keeps working across runs.

### Jenkins-side artifacts

MR builds run a separate `${BUILD_DIR}_bench` configured with
`-DMEGA_BENCH_FRAMEWORK_ENABLED=ON` (see `jenkinsfile/Jenkinsfile_MR_linux_cmake`).
After the bench stage the pipeline csplits `bench_sweep.log` into per-cell
logs and packs them into `bench_logs_<BUILD_ID>.tar.gz`; both that tarball
and the raw `bench_report_*.{json,jsonl}` (from the `pid_*/bench_reports/`
sub-directory) are archived via the Jenkins `archiveArtifacts`
glob.

To reproduce the per-cell csplit locally for a sweep that emitted a single
log:

```bash
csplit -k -f bench_logs_local_ -b '%03d.log' "${PID_DIR}/test_integration.log" \
    '/^\[ RUN      \]/' '{*}' 2>/dev/null
tar -czf bench_logs_local.tar.gz bench_logs_local_*.log
```

## Benchmarking a branch vs develop (standard procedure)

End-to-end, tracked-only procedure for proving a feature branch's upload
performance against `develop`. It needs nothing outside this repository: the
`dev-unix-wsupload-benchOn` build, the four `SdkBenchmarkTest` cells, and
`scripts/ci/aggregate_bench.py`. No local post-processing scripts are required
on the candidate side — the bench JSONL is self-describing (each per-iter line
carries `aggregate_kbps`, `rss_max_kb`, `rss_delta_kb`, `user_cpu_ms`,
`sys_cpu_ms`, and chunk stats).

The four bench cells (all uploads):

| Cell | Workload |
| --- | --- |
| `SdkBenchmarkTest.ManySmallUploads` | 500 × 1 MiB |
| `SdkBenchmarkTest.1kSmallUploads` | 1000 × 1 MiB |
| `SdkBenchmarkTest.SingleLargeUpload` | 1 × large (≈1 GiB) |
| `SdkBenchmarkTest.LargePlusManySmall` | 1 large + many small |

### 1. Build the two binaries

**Candidate (your branch)** — bench framework ON:

```bash
cmake --preset dev-unix-wsupload-benchOn
cmake --build ../build-sdk-dev-unix-wsupload-benchOn -j16 --target=test_integration
grep MEGA_BENCH_FRAMEWORK_ENABLED ../build-sdk-dev-unix-wsupload-benchOn/CMakeCache.txt
# expected: MEGA_BENCH_FRAMEWORK_ENABLED:BOOL=ON
```

**develop comparison** — `develop` has no bench framework and no
`SdkBenchmarkTest.*` cells, so it requires a small measurement overlay (next
subsection).

### How the develop side is benched (measurement overlay)

`develop` ships neither `MEGA_BENCH_FRAMEWORK_ENABLED` nor the `SdkBenchmarkTest`
cells, so nothing on `develop` emits a comparable per-iter artifact. The
reproducible way to get a develop baseline is a throwaway measurement overlay
on a clean `develop` checkout:

1. **The four workloads as `SdkTest.SdkTestBenchmark*` cells.** Port the runner
   bodies from `tests/integration/benchmark/BenchmarkRunners.cpp`
   (`runSmallUploadsBenchmark`, `runSingleLargeUploadBenchmark`,
   `runLargePlusManySmallBenchmark`) into develop's
   `tests/integration/SdkTest_test.cpp` as `TEST_F(SdkTest, SdkTestBenchmark*)`,
   dropping the `MEGA_BENCH_FRAMEWORK_ENABLED`-gated `recordBenchCell()` call
   (develop has no `BenchReportWriter`). Each cell logs one greppable summary
   line per iter with at least `aggregateKBps` and `totalMs`.
2. **Per-cell RSS + CPU.** A `[ProcessStats] suite=… name=… rss_max_kb=…
   user_cpu_ms=… sys_cpu_ms=…` line per test from `getrusage(RUSAGE_SELF)` in
   `SdkTest::TearDown()` (one `getrusage` call) supplies the develop-side peak
   RSS the aggregator's RSS gate compares against.

Build the overlay binary as a normal develop integration build, then run the
four cells as `SdkTest.SdkTestBenchmark*`.

**Projecting the develop log into aggregator-shaped JSONL.** The aggregator
consumes per-iter JSONL with `name`, `aggregate_kbps`, `duration_ms`,
`rss_max_kb`, `user_cpu_ms`, `sys_cpu_ms`. The overlay emits these across two log
lines (the per-iter summary + the per-cell `[ProcessStats]` line) in
`test_integration.log`. Produce one JSONL object per iter by pairing, for each
cell, the iter's summary line with that cell's `[ProcessStats]` line, e.g.:

```jsonl
{"name": "SdkTestBenchmarkSingleLargeUpload", "aggregate_kbps": 123456, "duration_ms": 87234, "rss_max_kb": 410000, "user_cpu_ms": 12300, "sys_cpu_ms": 4500}
```

`aggregate_bench.py`'s `CELL_ALIASES` canonicalises both the candidate names
(`SingleLargeUpload`, `SdkTestBenchmark*`) and these develop names onto the same
short cell key. A short branch-local grep-to-JSONL script is sufficient; it is
the only develop-side glue and is independent of any candidate-side tooling.

> The candidate side needs **no** such extraction — its JSONL already contains
> `rss_max_kb` directly (emitted by `BenchReportWriter`). The overlay +
> extraction is purely the develop-baseline step, kept small and throwaway.

### 2. Run the four cells, candidate then develop, sequentially

Run at **n=15** in a single process via `--gtest_repeat=15` — one process per
binary. Never spawn multiple `test_integration` processes (they share the
production upload throttle bucket, the test account, and the CPU, which
invalidates the comparison), and run candidate then develop **back-to-back, not
concurrently**. Always pass `--USERAGENT:JenkinsCanSpam-SDK` (the bench cells
call `scopedToPro`, whose admin path is whitelisted only for that user-agent).

Candidate (the tracked wrapper sources `environment2.txt`, logs UTC timestamps,
and prints the produced JSONL path):

```bash
bash tests/integration/run_bench.sh \
  'SdkBenchmarkTest.ManySmallUploads:SdkBenchmarkTest.1kSmallUploads:SdkBenchmarkTest.SingleLargeUpload:SdkBenchmarkTest.LargePlusManySmall' \
  15
# -> prints jsonl: ${HOME}/mega_tests/pid_<CAND_PID>/bench_reports/bench_report_<CAND_PID>.jsonl
# (set BENCH_COLLECT_DIR=<dir> to also copy it to a stable timestamped path)
```

develop overlay (ordinary integration run of the overlaid cells):

```bash
cd ../build-sdk-dev-overlay/tests/integration   # your develop-overlay build dir
source ./environment2.txt
./test_integration --CI --COUT --USERAGENT:JenkinsCanSpam-SDK \
  --gtest_filter='SdkTest.SdkTestBenchmark*' --gtest_repeat=15
# then project test_integration.log -> develop_bench_report.jsonl as described above
```

### 3. Aggregate and read the verdict

Write a manifest `baselines.json`:

```json
{
  "candidate": { "label": "my-branch", "jsonl": "/abs/path/bench_report_<CAND_PID>.jsonl" },
  "baselines": [ { "label": "develop", "is_develop": true, "jsonl": "/abs/path/develop_bench_report.jsonl" } ],
  "rss_paired_allowed": ["manysmall", "1ksmall"]
}
```

- `is_develop: true` marks the baseline so the RSS gate is enforced against it.
- `rss_paired_allowed` (optional) — *short* cell keys (`manysmall`, `1ksmall`,
  `slu`, `largeplusmanysmall`) whose peak-RSS axis may be paired-or-worse vs
  develop instead of strictly lower. Use only for the small-file cells (fixed
  connection-pool overhead the percentage exaggerates against their tiny
  baseline); the large-workload cells (`slu`, `largeplusmanysmall`) are where
  the streaming design must pay off and are NOT eligible. Each entry surfaces as
  `PAIRED-OK-WITH-FOLLOWUP` (a documented caveat, not a win).

```bash
scripts/ci/aggregate_bench.py --manifest baselines.json --output-dir bench_proof_out/
```

Read `bench_proof_out/master_summary.md`:

- **§1** — per-cell × baseline × primary-axis matrix. Primary axes:
  `aggregate_kbps` (higher=better), `rss_max_kb` (iter-end peak RSS, lower=better
  — the streaming-upload memory premise), `user_cpu_ms` (lower=better). Each row
  shows Δ%, a Mann-Whitney p-value, an effect band, and a one-line prose verdict.
- **§5** — the three-dimensional gate: **Throughput** (every cell ≥ develop;
  large negative deltas with p ≥ 0.05 are not-significant, not regressions),
  **Coverage** (every primary axis produced a comparison — a missing `rss_max_kb`
  in either JSONL trips this), and **RSS vs develop** (peak `rss_max_kb` strictly
  lower, Δ% < −2% and p < 0.05, unless the cell is on `rss_paired_allowed`).
- The script prints, and the summary ends with, `BENCH_PROOF_PASS` or
  `BENCH_PROOF_FAIL — …`, and exits non-zero on FAIL.

### Throttle-variance caveat

Production upload throttle varies during the day (the same binary can post a 3×
different wall-time window across runs hours apart). Keep it honest: use
**n ≥ 15** per cell, run candidate and develop the **same day, back-to-back**
(never parallel), and rely on the aggregator's Mann-Whitney significance gating
rather than raw medians. The sibling `throttle_summary_<PID>.jsonl` (emitted next
to the bench JSONL) records each iter's `event=6` throttle exposure;
`master_summary.md` §4 rolls it up per binary so you can confirm the two runs saw
comparable throttle pressure.

## Pre-push strict-warning check

Before pushing wsupload-touching changes, run the `dev-unix-strict` preset on
Linux to catch Win/Mac-only warnings (e.g., MSVC `C4244` narrowing, clang
`-Wmismatched-tags` struct-vs-class) that the regular `dev-unix-wsupload`
preset on gcc misses. Configure once per session, then build the changed
target:

```bash
cmake --preset dev-unix-strict
cmake --build ../build-sdk-dev-unix-strict -j8 --target=SDKlib --target=test_integration
```

The preset is a Debug build (which enables `-Werror` via the project's
existing `target_platform_compile_options`) plus `-Wmismatched-tags` and
`-Wsign-conversion`. Sign-conversion is demoted to a warning via
`-Wno-error=sign-conversion` so the ~19 pre-existing narrowings in unrelated
files (`megaapi_impl.{h,cpp}`, `filefingerprint.cpp` — tracked separately)
don't block compilation. Tag-mismatch stays a hard error since the codebase
is otherwise clean on that axis.

After building, grep the log for warnings touching files in your changeset:

```bash
cmake --build ../build-sdk-dev-unix-strict -j8 --target=SDKlib 2>&1 \
    | tee /tmp/strict_build.log | grep -E "warning:|error:" \
    | grep -E "src/transfer/ws/|include/mega/transfer/ws/|tests/integration/wsupload/"
```

The preset is not committed to any CI stage — it's an author-side gate. Its
presence in `CMakePresets.json` is intentional so all checkouts pick it up;
the individual feature commits should NOT enable the strict flags by default.

## Hooks-off compile gate (post-hook-ABI redesign)

The `dev-unix-hooks-off` preset (Release build → defines `NDEBUG` →
disables `MEGASDK_DEBUG_TEST_HOOKS_ENABLED`) verifies that the WS upload
test fixtures still compile after the hook-ABI redesign
(commits `b1cb43b4b2` + `be84f481dd`) when the hook surface is gone.

```bash
cmake --preset dev-unix-hooks-off
cmake --build ../build-sdk-dev-unix-hooks-off -j8 --target=SDKlib --target=test_integration
```

The `MegaTestHooks` struct, the `globalMegaTestHooks` global, the
`WsUploadDebugHelpers.h` free functions, and the `getClientForTesting()` /
`executeOnThreadForTesting()` accessors are all unconditionally compiled
after the redesign. The `DEBUG_TEST_HOOK_*` macros remain gated and
expand to nothing in NDEBUG, so hook installation at test sites is a
runtime no-op. `WSUPLOAD_REQUIRE_TEST_HOOKS()` from
`tests/integration/wsupload/WsUploadHookGate.h` expands to
`GTEST_SKIP() << "..."` in NDEBUG; tests using it run-skip on the
hooks-off binary.

Run this gate any time changes to remaining hook-gated TEST_F
bodies in `SdkWsUploadTest.cpp` touch new TEST_F bodies, to catch
hooks-OFF compile breakage early.

## Gate-v2 QCT-K knobs (SDK-5360 fu8 S8)

The goodput-saturation gate controller (`WsPool::runGoodputGateLocked`) was redesigned in fu8 S8
("QCT-K": sticky-quorum fast-engage, gain-judged climb with knee memory, exponential failed-probe
backoff, halving trim). All knobs are read-once process statics (set them BEFORE process start;
setenv inside a test is a silent no-op).

| Knob | Default | Range | Meaning |
|---|---|---|---|
| `MEGA_WS_GATE_BP_QUORUM_PCT` | 50 | [1,100] | % of open conns backpressured at a ~2 Hz tick for the tick to count quorum-true. 100 ~= the S7 all-conns predicate. |
| `MEGA_WS_GATE_ENGAGE_WINDOWS` | 2 | [1,60] | Consecutive quorum-true windows to engage from base (anti-stampede debounce). |
| `MEGA_WS_GATE_PROBE_WINDOWS` | 2 | [1,10] | Probe measurement horizon (goodput averaged over it; 1 = S7 single-window judging). |
| `MEGA_WS_GATE_RETREAT_MAX_WINDOWS` | 300 | [5,3000] | Exponential failed-probe backoff cap (base 5 windows = the S7 retreat cooldown). |
| `MEGA_WS_GATE_TRIM_WINDOWS` | 10 | [0,255] | Consecutive quorum-false windows per halving trim toward base; 0 = trim off (S7 never-shrink). |
| `MEGA_WS_GATE_CEILING_MULT` | 4 | [0,32] | Effective ceiling = min(ceiling, base x mult) IN-GATE (desktop 8x4=32 unchanged; mobile 3x4=12). 0 = off. GATE=0 jump path unaffected. |
| `MEGA_WS_CONN_TELEMETRY_MS` | 10000 | 0=off | `[WsConnTelemetry]` per-pool conn-trajectory period, emitted on BOTH gate states (K32 arms + guardrail-killed runs stay scorable). |
| `MEGA_WS_TAIL_COMPLETION_TIMEOUT_MS` | 60000 | >0 (ms) | fu8 S9 tail-completion watchdog window: a file with ALL bytes server-confirmed but no completion frame for longer than this (quiescent or no pool: inflight=0, resend empty) is failed for retry (same recovery as the handshake escalation). Per-FILE clock since fu8 S11 (survives pool retirement — the per-pool clock could never accumulate a window ≥ the 20-30s refresh cadence). Gated by `MEGA_WS_ACKSTALL_WATCHDOG` AND `MEGA_WS_TAILCOMPLETION_WATCHDOG`. The integration tests self-configure 5000 via debug hook (HR58); this env knob still wins when set. |
| `MEGA_WS_TAILCOMPLETION_WATCHDOG` | 1 (on) | "0"=off | fu8 S11: INDEPENDENT enable for the tail-completion watchdog (previously only the shared `MEGA_WS_ACKSTALL_WATCHDOG` gate existed, so the tail net could not be A/B'd or killed alone). ANDed with the shared gate — only ever narrows; `MEGA_WS_ACKSTALL_WATCHDOG=0` / `MEGA_WS_LOSS_RECOVERY=0` still disable BOTH watchdogs byte-identically. |
| `MEGA_TEST_DATA_URL` | Artifactory base URL | URL | fu8 S11 (test-code only): overrides the hardcoded Artifactory base URL in `sdk_test_data_provider.cpp` so firewalled hosts (TCP/443 to internal Artifactory hangs) can point the image/media tests at a local mirror. |
| `MEGA_WSTEST_DEFAULT_WINDOWS` | unset | "1" | fu8 S11 (test-code only): nightly arm — the two watchdog integration tests keep the PRODUCT default windows (45s/60s) instead of self-configuring 5s via debug hook, restoring true default-window coverage (meaningful since the S11 watchdog rework; before it, no default-window run could pass). Budgets self-scale (ackstall observe 120s; tail deadline 360s). |

Pre-S8 knobs (`MEGA_WS_DATASET_CONN_GATE`, `MEGA_WS_GATE_WINDOW_MS`, `MEGA_WS_GATE_GAIN_PCT`,
`MEGA_WS_GATE_STEP`) keep their exact semantics; `GATE=0` remains the byte-identical jump-to-K
A/B arm on every platform.

**"~= gate-v1" bisection recipe** (approximate: per-tick sticky sampling remains):
`MEGA_WS_GATE_BP_QUORUM_PCT=100 MEGA_WS_GATE_ENGAGE_WINDOWS=1 MEGA_WS_GATE_PROBE_WINDOWS=1
MEGA_WS_GATE_RETREAT_MAX_WINDOWS=5 MEGA_WS_GATE_TRIM_WINDOWS=0 MEGA_WS_GATE_CEILING_MULT=0`

### S8 amendments (post-smoke, evidence-driven)
- **A1 evidence floor** — `MEGA_WS_GATE_MIN_EVENTS` (default 8, clamp [1,64]): minimum server-confirm
  events per probe judgment; horizons auto-extend (hard cap 10 windows → FAIL). Kills the lumpy-ack
  zero-baseline vacuous confirms that drove cleanNet8m to the ceiling in the first smoke.
- **A2 judged geometric chain** — each CONFIRMED probe doubles the next chained step (1,2,4,8; cap 8,
  clamped to headroom; reset on fail/trim/disengage). Keeps the lossy-link climb a few judged probes
  instead of many evidence-paced +1s. Caps never grow it (first probe fails there).
- Bisection recipe addendum: add `MEGA_WS_GATE_MIN_EVENTS=1` for the "~= gate-v1" arm.
