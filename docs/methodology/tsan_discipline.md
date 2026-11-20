# TSAN discipline

ThreadSanitizer (TSAN) finds data races dynamically. It is the principal
gate against thread-safety regressions on the WS upload surface.

## Where TSAN is available

| OS | Compiler | TSAN preset | Notes |
|---|---|---|---|
| Linux | gcc / clang | `dev-unix-tsan` | Primary platform. |
| macOS | AppleClang | `dev-macos-tsan` | clang's TSAN works natively. |
| Windows | MSVC | **NOT SUPPORTED** | MSVC has no TSAN runtime; clang-cl's is incomplete. |

For Windows, rely on the regular sweep + Linux/macOS TSAN coverage.

## Build

```bash
cmake --preset dev-unix-tsan
cmake --build ~/repo/build-sdk-dev-unix-tsan -j16 --target test_integration test_unit
```

This sets `-DENABLE_TSAN=ON` which adds `-fsanitize=thread` and the
matching link flags.

## Run

```bash
TSAN_OPTIONS='halt_on_error=0:second_deadlock_stack=1:history_size=7:report_thread_leaks=0' \
  ~/repo/build-sdk-dev-unix-tsan/tests/integration/test_integration \
  --USERAGENT:JenkinsCanSpam-SDK --CI --COUT \
  --gtest_filter='SdkWsUploadTest.ActivePoolUsesParallelConnections'
```

Recommended TSAN_OPTIONS (matches the Jenkinsfile lines ~420):

| Option | Why |
|---|---|
| `halt_on_error=0` | Keep running after the first race so we get all of them in one log. |
| `second_deadlock_stack=1` | Capture the second-deadlock stack trace; helps disambiguate lock-cycle races. |
| `history_size=7` | More memory-access history; slower but more diagnostic. |
| `report_thread_leaks=0` | Don't flag worker threads as leaked — known false positives. |

## Surface filter vs full sweep

The full TSAN sweep is expensive. For per-commit gates, use the
15-cell **WS-upload surface filter** (matches the Jenkinsfile
`TSAN_SURFACE_FILTER` — the single source of truth; this list mirrors it):

```
SdkWsUploadTest.ActivePoolUsesParallelConnections            # pool/worker threads
SdkWsUploadTest.InvalidPinnedSessionFallsBackToFreshSession  # session URL fallback
SdkWsUploadTest.OverquotaDuringTransfer                      # legacy OQ path
SdkWsUploadTest.RepeatedPauseResumeMixedPools                # S12 Cluster-B pause/budget
SdkWsUploadTest.AckStallForceReconnectsHungConnection        # S11 watchdog (fu8)
SdkWsUploadTest.TailCompletionWatchdogRecoversDroppedCompletion # S11 watchdog (fu8)
SdkWsUploadTest.QuotaCrossPoolHoldDoesNotBlockOtherPool      # SDK-6298 T3 (quota x engine)
SdkWsUploadTest.QuotaAccountRedOverquotaCoexistsWithPredictiveHolds # SDK-6298 T14 (quota x legacy OQ)
SdkWsUploadTest.LocallogoutCancelsBlackholedHandshake         # SDK-6476 stop-aware handshake at logout
SdkWsUploadTest.LeakedEngineOutlivesCurlGlobalCleanup        # SDK-6515 leaked engine vs curl_global_cleanup at logout
SdkWsUploadTest.QuitWithSendParkedWorkerTwoApis              # SDK-6515 two-MegaApi quit, send-parked worker
SdkWsUploadTest.LocallogoutThenQuitWithSendParkedWorker      # SDK-6515 logout then quit, send-parked worker
SdkWsUploadTest.LeakedReaderDoesNotUseDestroyedClientAtFirstOpen # SDK-6515 leaked reader, first open
SdkWsUploadTest.LeakedReaderDoesNotUseDestroyedClientAtPeriodicStat # SDK-6515 leaked reader, periodic stat
SdkWsUploadTest.LeakedWorkerDoesNotPostToDestroyedClientAfterPinnedUrlFailure # SDK-6515 leaked worker, pinned-URL invalidation
```

This is the minimum surface that exercises the WS pool + worker thread
+ session URL fallback + watchdog + quota-hold paths where new races
would land. (History: 4-cell through S11; S12 added the watchdog pair;
SDK-6298 added the two quota cells; SDK-6476 the stop-aware handshake cell; SDK-6515 the leaked-engine cell, the two
send-parked quit cells and the three cells that park a leaked worker past the engine's stop check.)

For final session sweeps, extend with the full `SdkWsUploadTest.*`
suite at lower n.

### Unit cells (`TSAN_UNIT_FILTER`)

The sweep also runs the TSAN-built `test_unit` on the cells written for
it (mirrors the Jenkinsfile `TSAN_UNIT_FILTER`):

```
CurlHttpIoConfig.*   # SDK-6476 CurlHttpIO proxy/DNS/user-agent snapshot vs WS handshake readers
```

They are hermetic (no accounts, seconds to run) and any race report
from them fails the stage:

```bash
TSAN_OPTIONS='halt_on_error=0:second_deadlock_stack=1:history_size=7:report_thread_leaks=0' \
  ~/repo/build-sdk-dev-unix-tsan/tests/unit/test_unit --gtest_filter='CurlHttpIoConfig.*'
```

## NEW-vs-develop race classification

Compare TSAN race signatures between the candidate binary and a
baseline binary (typically `origin/develop`). The top-frame signature
is the minimum identity for grouping: two race events are "the same"
if their top frame and second-frame function names match.

- **NEW races** (present on candidate, absent on baseline) are
  blocking — fix before merge.
- **Pre-existing races** (present on both) are enumerated but not
  fixed in the candidate session unless explicitly scoped.

Run both binaries at the same `n` (typically n=2-3 on the surface
filter) on the same OS, same TSAN_OPTIONS, same day. Use
`scripts/ci/compare_tsan.sh` to bucket signatures by top frame.

## Comparison: scripts/ci/compare_tsan.sh

```bash
scripts/ci/compare_tsan.sh tsan_sweep_A.log.gz tsan_sweep_B.log.gz
```

Output buckets race events by top-frame signature, with counts per
input. Lines unique to one input are flagged.

## What NOT to do

- Don't run TSAN on a Release build (defines NDEBUG); TSAN expects
  the test framework's debug-only `globalMegaTestHooks` symbols.
- Don't run TSAN cells in parallel — same reason as regular bench
  (rate-limited accounts, see [feedback_tests_sequential.md]).
- Don't suppress races globally via a `.tsan_suppressions` file
  without explicit team sign-off; per-site `__attribute__((no_sanitize("thread")))`
  is preferred but discouraged for code on the WS-upload surface.

## Coverage today vs expansion ideas

**What the surface filter actually exercises today.** The 15 cells of
`TSAN_SURFACE_FILTER` (`ActivePoolUsesParallelConnections`,
`InvalidPinnedSessionFallsBackToFreshSession`, `OverquotaDuringTransfer`,
`RepeatedPauseResumeMixedPools`, `AckStallForceReconnectsHungConnection`,
`TailCompletionWatchdogRecoversDroppedCompletion`,
`QuotaCrossPoolHoldDoesNotBlockOtherPool`,
`QuotaAccountRedOverquotaCoexistsWithPredictiveHolds`,
`LocallogoutCancelsBlackholedHandshake`,
`LeakedEngineOutlivesCurlGlobalCleanup`,
`QuitWithSendParkedWorkerTwoApis`,
`LocallogoutThenQuitWithSendParkedWorker`,
`LeakedReaderDoesNotUseDestroyedClientAtFirstOpen`,
`LeakedReaderDoesNotUseDestroyedClientAtPeriodicStat`,
`LeakedWorkerDoesNotPostToDestroyedClientAfterPinnedUrlFailure`; the live MR
Jenkinsfiles are the source of truth) together cover the WS pool lifecycle,
worker thread spin-up/tear-down, session URL fallback, pause/resume rotation,
the ack-stall and tail-completion watchdogs, overquota / quota-hold
signalling, and the locallogout quiesce/leak and quit paths (SDK-6476,
SDK-6515) — i.e. the WS **upload** state machine. `B9ClosedThrottleReconnectPacing`
is no longer in the filter (standalone HR43 timing cell). They do NOT exercise:

- Downloads (any code path through `DirectReadSlot` / `MegaFileGet`).
- Sync engine (`SyncDownload_inClient`, `syncinternals/*`).
- File system observers (`Notifier*`, posix/win32 platform code).
- HTTP-layer commands that aren't on the WS code path
  (`CommandPutFile`, `CommandSetAttr`, sync action-packet processing).

**Expansion ideas** (file as candidate tickets):

1. Add a `TSAN_DOWNLOAD_SURFACE_FILTER` with 2-3 cells exercising
   `SdkTest.SdkResumableTrasfers` + `SdkTest.SdkTestTransferStats` so
   download races surface alongside upload ones in the per-MR gate.
2. Add a `TSAN_SYNC_SURFACE_FILTER` with the `BasicSync_*` smoke
   cells. SyncTest cells are slower under TSAN — consider a longer
   `timeout=` budget on the stage.
3. Drop the field-list guard on the Linux Jenkinsfile (`mChunksInFlight`
   etc.) — that whitelist is conservative; once the broader surface
   is enumerated, the gate can fail on **any** race in
   `src/transfer/`, `src/sync.cpp`, `src/syncinternals/`,
   `src/file.cpp`, narrowing-not-broadening over time.
4. Run TSAN in a nightly cron (parallel to MR triggers) over the
   FULL `SdkTest.*` + `SdkWsUploadTest.*` + `SyncTest.*` suite at n=1
   so we accumulate a churn signal independent of per-MR gating.
   Archive race signatures into the bench-trend store so we can
   spot regressions on develop weeks before they're hit on an MR.
- Don't quote TSAN counts from different binaries with different
  `TSAN_OPTIONS` settings; `history_size` affects sensitivity.
