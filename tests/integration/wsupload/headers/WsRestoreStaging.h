/**
 * @file WsRestoreStaging.h
 * @brief SDK-6775 restore staging shared by the restore / growth / admission cells
 *        (WsRestoreCellsA.h) and the silent-server / watchdog / false-fire cells
 *        (WsRestoreCellsB.h).
 *
 *  - Environment and arm helpers: R6775_ARM = a0 | a0r | a1 | a2m | a2 | a2-S1 | a2-S3 | a2-R6-4 |
 *    a2-R6-5 | a2-FB-05 | a2-turn0 | a2-R64 | a2-RC6 | a2-stuck (default a2, the candidate MR CI
 *    runs) selects only the
 * registered outcome of a cell, never its criteria (a2-turn0 runs a2 with the turn limit set to 0
 * by its runner).
 *  - Small API helpers (connections, pause by tag, client-thread barrier, transfer snapshots by
 *    file name, size class of a size).
 *  - TransferRecorder (finishes by file name), ScCatchupHold (holds the sc catch-up so the
 *    transfer restore waits for the cell) and the environment helpers come from
 *    benchmark/headers/RestartResumeBench.h, shared with the HTTP arm of the RR bench family.
 *  - RestoreDriver: session 1 stages files on distinct (or shared, per group) pool URLs at C=1
 *    under a cap with a forced pool refresh per URL group, optionally fills them, pauses some,
 *    hard-quits (no logout), relaunches on the same cache under the held sc catch-up, applies C
 *    and the cap and releases the restore. A split two-process mode writes and reads the stage
 *    state (`stage.txt`, the format of the SDK-6775 URL-age stage cell) and the session in a
 *    dedicated directory, so a second process (or another build) can restore it.
 *
 * Debug (test hooks) builds with MEGA_USE_WSUPLOAD only.
 */

#pragma once

#if defined(MEGA_USE_WSUPLOAD) && !defined(NDEBUG)

#include "../stdfs.h"
#include "benchmark/headers/RestartResumeBench.h"
#include "mega/scoped_helpers.h"
#include "mega/testhooks.h"
#include "megaapi.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"
#include "wsupload/headers/WsRestoreHarness.h"
#include "wsupload/headers/WsUploadTestHelpers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace mega::test::wsupload::restore
{

using Clock = std::chrono::steady_clock;

inline constexpr std::size_t kMiB = 1024 * 1024;

// ---------------------------------------------------------------------------------------------
// Environment and arms
// ---------------------------------------------------------------------------------------------

using ::mega::test::rrbench::envInt;
using ::mega::test::rrbench::envStr;

// Extended-local cells need R6775_EXTENDED=1.
inline bool extendedAllowed()
{
    return envStr("R6775_EXTENDED") == "1";
}

using ::mega::test::rrbench::msSince;
using ::mega::test::rrbench::printLine;

enum class Arm
{
    A0,
    A0r,
    A1,
    A2m, // a2 without the prompt retirement of a finished pinned pool
    A2,
    A2noS1, // a2 without the staging term of the pinned stall clock
    A2noS3, // a2 without the void check at the honour site
    A2noR64, // a2 with the honour's flag cleared before its read (the old order)
    A2noR65, // a2 without the freeze term of the silent-episode step
    A2noFB05, // a2 with the honour's flag cleared before its close (clear, then close)
    A2Turn0, // a2 with the turn limit of an admitted restored upload off (runner: hook value 0)
    // Removal arms (single TU, ws_restore_policy.cpp):
    A2noRev64, // a2-R64: an unhonoured fire releases during a send / after progress (old rule)
    A2noRC6, // a2-RC6: unhonouredReleaseDue never releases (its release term reverted)
    A2noStuck, // a2-stuck: sendStuckYieldDue never yields (the send-stuck yield reverted)
    // r67d: a2 without the stall fire's rate for the connections it left (the bodies of
    // connLeftFromStallFire and rateForStallOfFire reverted), and a2 without the kick's wake of
    // the admission pass (B1).
    A2noRAF,
    A2noB1,
};

inline Arm declaredArm()
{
    const std::string v = envStr("R6775_ARM", "a2");
    if (v == "a0")
        return Arm::A0;
    if (v == "a0r")
        return Arm::A0r;
    if (v == "a1")
        return Arm::A1;
    if (v == "a2m" || v == "a2-")
        return Arm::A2m;
    if (v == "a2-S1" || v == "a2noS1")
        return Arm::A2noS1;
    if (v == "a2-S3" || v == "a2noS3")
        return Arm::A2noS3;
    if (v == "a2-R6-4")
        return Arm::A2noR64;
    if (v == "a2-R6-5")
        return Arm::A2noR65;
    if (v == "a2-FB-05")
        return Arm::A2noFB05;
    if (v == "a2-turn0")
        return Arm::A2Turn0;
    if (v == "a2-R64")
        return Arm::A2noRev64;
    if (v == "a2-RC6")
        return Arm::A2noRC6;
    if (v == "a2-stuck")
        return Arm::A2noStuck;
    if (v == "a2-RAF")
        return Arm::A2noRAF;
    if (v == "a2-B1")
        return Arm::A2noB1;
    return Arm::A2;
}

inline const char* armName(const Arm a)
{
    switch (a)
    {
        case Arm::A0:
            return "a0";
        case Arm::A0r:
            return "a0r";
        case Arm::A1:
            return "a1";
        case Arm::A2m:
            return "a2m";
        case Arm::A2:
            return "a2";
        case Arm::A2noS1:
            return "a2-S1";
        case Arm::A2noS3:
            return "a2-S3";
        case Arm::A2noR64:
            return "a2-R6-4";
        case Arm::A2noR65:
            return "a2-R6-5";
        case Arm::A2noFB05:
            return "a2-FB-05";
        case Arm::A2Turn0:
            return "a2-turn0";
        case Arm::A2noRev64:
            return "a2-R64";
        case Arm::A2noRC6:
            return "a2-RC6";
        case Arm::A2noStuck:
            return "a2-stuck";
        case Arm::A2noRAF:
            return "a2-RAF";
        case Arm::A2noB1:
            return "a2-B1";
    }
    return "?";
}

// Arms that carry the admission commit (E1 admissionVariant must be 1 there).
inline bool armHasAdmission(const Arm a)
{
    return a == Arm::A1 || a == Arm::A2m || a == Arm::A2 || a == Arm::A2noS1 || a == Arm::A2noS3 ||
           a == Arm::A2noR64 || a == Arm::A2noR65 || a == Arm::A2noFB05 || a == Arm::A2Turn0 ||
           a == Arm::A2noRev64 || a == Arm::A2noRC6 || a == Arm::A2noStuck || a == Arm::A2noRAF ||
           a == Arm::A2noB1;
}

// INVALID_NO_ADMISSION: an arm with the admission commit reports admissionVariant 0.
inline std::optional<std::string> noAdmissionReason(const Snapshot& s)
{
    if (armHasAdmission(declaredArm()) && s.found && s.admissionVariant == 0)
    {
        return std::string("E1 admissionVariant=0 on arm ") + armName(declaredArm());
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------------------------
// Small API helpers
// ---------------------------------------------------------------------------------------------

using ::mega::test::rrbench::clientBarrier;
using ::mega::test::rrbench::setMaxConnections;

inline bool pauseByTag(::mega::MegaApi& api, const int tag, const bool pause)
{
    ::RequestTracker rt(&api);
    api.pauseTransferByTag(tag, pause, &rt);
    return rt.waitForResult(60) == ::mega::API_OK;
}

inline std::map<std::string, WsUploadTransferSnapshot>
    snapshotsByName(::mega::MegaApi& api, const int timeoutSeconds = 10)
{
    std::map<std::string, WsUploadTransferSnapshot> out;
    std::vector<WsUploadTransferSnapshot> snaps;
    if (fetchWsUploadTransferSnapshots(api, snaps, timeoutSeconds))
    {
        for (auto& s: snaps)
        {
            out[s.fileName] = std::move(s);
        }
    }
    return out;
}

// Size class of `size` against E1 bounds (the same rule as E1's per-file cls).
inline int classOf(const std::vector<m_off_t>& bounds, const m_off_t size)
{
    for (std::size_t i = 0; i < bounds.size(); ++i)
    {
        if (!bounds[i] || size < bounds[i])
        {
            return static_cast<int>(i);
        }
    }
    return bounds.empty() ? -1 : static_cast<int>(bounds.size() - 1);
}

// Integrity (MO / RO) result of a cell.
struct MoResult
{
    bool ok = true;
    std::vector<std::string> failures;
    std::vector<std::string> notes;

    std::string str() const
    {
        std::string out = ok ? "ok" : "FAILED";
        for (const auto& f: failures)
        {
            out += " | " + f;
        }
        for (const auto& n: notes)
        {
            out += " | note: " + n;
        }
        return out;
    }
};

// Finishes by file name and the held sc catch-up: shared with the HTTP arm of the RR bench family.
using ::mega::test::rrbench::ScCatchupHold;
using ::mega::test::rrbench::TransferRecorder;

// ---------------------------------------------------------------------------------------------
// Restore driver
// ---------------------------------------------------------------------------------------------

struct FileSpec
{
    std::size_t size = 0;
    int group = -1; // files of one group (>= 0, contiguous) share one pool URL; -1 = own URL
    bool pauseBeforeQuit = false;
    // The cell fills this file before the quit (a registered PRE): its session-1 bytes are not
    // bounded by the stage cap, so it does not take part in deriving it (boundSession1).
    bool filledLater = false;
};

struct StagedFile
{
    FileSpec spec;
    std::string name;
    fs::path path;
    std::string url; // the session-1 pool URL (the restored hint)
    std::string urlh;
    int cls = -1; // size class against the bounds given to prepare()
    int tag1 = 0; // session-1 tag
    std::string keyFp1; // E1 at the session-1 pick
    bool keyZero1 = false;
    bool ivZero1 = false;
    m_off_t progressAtQuit = -1;
    // PRE: the restored transfer's progress when waitValid() matched it (its size if it completed
    // first). progressAtQuit is recorded earlier (recordQuitPoint, fill) and can be lower.
    m_off_t preRestored = -1;
    bool filled = false; // fill() raised its confirmed bytes before the quit
    int tag = 0; // tag in the restored session
    std::uint32_t fileno = 0; // fileno in the restored session (E1)
};

struct StageOptions
{
    long long capBps = 100000; // staging cap
    // Also rotate the pool of the last group, so no restored URL is a class pool's current URL
    // when the cell starts fresh uploads after the restore.
    bool rotateAfterLastGroup = false;
    // Derive the cap from the smallest staged file (files filled later excepted) so that session 1
    // grants at most cap x T bytes in all (the upload budget starts at 0 and grants a chunk only
    // once it has accrued it): within the harness's nominal worst-case session 1 (248 s per file +
    // 60 s) that is at most a quarter of that file, so no staged file can finish before the quit.
    bool boundSession1 = false;
};

struct RelaunchOptions
{
    // false: the caller already configured instance 0 (split mode, process 2).
    bool configure = true;
    // Keep the finishes recorded before the quit (else a new recorder starts empty).
    bool keepFinishes = false;
    // Run on the relaunched instance before resumeSession (e.g. route it through a proxy) and
    // after fetchnodes; a fatal failure inside them stops the relaunch.
    std::function<void(::mega::MegaApi&)> beforeResume;
    std::function<void(::mega::MegaApi&)> afterFetch;
};

// Split mode, process 2: the caller already configured instance 0.
inline RelaunchOptions splitRelaunch()
{
    RelaunchOptions opt;
    opt.configure = false;
    return opt;
}

// A forced refresh can re-activate a retired class pool whose worker threads have already exited
// ("retargeting idle pool URL"); the product leaves it without a worker, so it never picks the
// next file of its class. The class pools E1 shows without a worker (not pinned, not retiring,
// targetConns == 0).
inline unsigned threadlessClassPools(::mega::MegaApi& api)
{
    unsigned n = 0;
    Snapshot s;
    if (fetchRestoreSnapshot(api, s, 10) && s.found)
    {
        for (const auto& p: s.pools)
        {
            n += !p.pinned && !p.retiring && p.targetConns == 0 ? 1u : 0u;
        }
    }
    return n;
}

// Re-arms such pools at the engine (rearmEnginePools with the caller's limit `conns`), only when
// E1 shows one, and prints how many there were and how many are left (must be 0) on a `marker`
// line ("[R6775_STAGE]" while staging). Returns the count found before the re-arm. Called on every
// poll of a wait for a file to bind, so a pool that lost its worker is repaired within one poll,
// whichever refresh caused it.
inline unsigned rearmClassPools(::mega::MegaApi& api,
                                const std::string& marker,
                                const std::string& cell,
                                const std::size_t i,
                                const int conns)
{
    const unsigned noWorker = threadlessClassPools(api);
    if (noWorker == 0)
    {
        return 0;
    }
    const bool ok = rearmEnginePools(api, conns);
    const unsigned after = threadlessClassPools(api);
    printLine(marker + " cell=" + cell + " i=" + std::to_string(i) + " re-armed " +
              std::to_string(noWorker) + " class pool(s) a refresh left without a worker" +
              (ok ? "" : " (engine call failed)") + " threadlessAfter=" + std::to_string(after));
    return noWorker;
}

class RestoreDriver
{
public:
    static constexpr long long kStageCapBps = 100000;
    // stage() per file: 60 + 90 s for a pool URL, 30 s for the key record, 4 x (15 + 2) s for the
    // rotation; then the quit point and the quit.
    static constexpr long long kStageStepWorstMs = 248000;
    static constexpr long long kStageTailWorstMs = 60000;

    RestoreDriver(::SdkTest& t, std::string cell, const std::vector<FileSpec>& specs):
        mT(t),
        mCell(std::move(cell)),
        mStamp(std::to_string(Clock::now().time_since_epoch().count()))
    {
        for (std::size_t i = 0; i < specs.size(); ++i)
        {
            StagedFile f;
            f.spec = specs[i];
            f.name = "r6775_" + mCell + "_" + mStamp + "_" + std::to_string(i) + ".bin";
            mFiles.push_back(std::move(f));
        }
    }

    ~RestoreDriver()
    {
        cleanup();
    }

    RestoreDriver(const RestoreDriver&) = delete;
    RestoreDriver& operator=(const RestoreDriver&) = delete;

    ::mega::MegaApi& api()
    {
        return *mT.megaApi[0];
    }

    std::vector<StagedFile>& files()
    {
        return mFiles;
    }

    std::vector<std::string> names() const
    {
        std::vector<std::string> out;
        for (const auto& f: mFiles)
        {
            out.push_back(f.name);
        }
        return out;
    }

    TransferRecorder& finishes()
    {
        return *mFinish;
    }

    ::mega::MegaHandle folder() const
    {
        return mFolder;
    }

    // Keep the cloud folder, the local files and the session (split mode: a later process
    // restores them).
    void keepState()
    {
        mKeepState = true;
    }

    // Local files in `dir` (default: the current directory) and the remote folder; `bounds`
    // (when given) sets each file's size class.
    void prepare(const fs::path& dir = {}, const std::vector<m_off_t>& bounds = {})
    {
        for (auto& f: mFiles)
        {
            f.path = dir.empty() ? fs::absolute(u8path_compat(f.name)) : dir / f.name;
            sdk_test::createRandomFile(f.path, f.spec.size);
            if (!bounds.empty())
            {
                f.cls = classOf(bounds, static_cast<m_off_t>(f.spec.size));
            }
            mLocalCreated = true;
        }
        std::unique_ptr<::mega::MegaNode> root{api().getRootNode()};
        ASSERT_TRUE(root) << "no root node";
        mFolderName = "r6775_" + mCell + "_" + mStamp;
        mFolder = mT.createFolder(0, mFolderName.c_str(), root.get());
        ASSERT_NE(mFolder, ::mega::INVALID_HANDLE) << "remote folder creation failed";
        mFinish = std::make_unique<TransferRecorder>();
        api().addTransferListener(mFinish.get());
    }

    // Session 1: each group (or ungrouped file) on its own pool URL (C=1, capped, one forced
    // refresh per URL group).
    void stage(const StageOptions& opt = {})
    {
        ASSERT_TRUE(setMaxConnections(api(), 1)) << "setMaxConnections(1) failed";
        long long capBps = opt.capBps;
        mStageStartedAt = Clock::now();
        mBoundSession1 = opt.boundSession1 && !mFiles.empty();
        if (mBoundSession1)
        {
            // The smallest file the cap bounds: files filled later (a registered PRE) are not.
            mStageMinSize = 0;
            bool fillLater = false;
            for (const auto& sf: mFiles)
            {
                fillLater = fillLater || sf.spec.filledLater;
                if (!sf.spec.filledLater && (mStageMinSize == 0 || sf.spec.size < mStageMinSize))
                {
                    mStageMinSize = sf.spec.size;
                }
            }
            const long long worstMs =
                static_cast<long long>(mFiles.size()) * kStageStepWorstMs + kStageTailWorstMs;
            if (mStageMinSize > 0)
            {
                const long long derived =
                    static_cast<long long>(mStageMinSize / 4) * 1000 / worstMs;
                capBps = derived < capBps ? derived : capBps;
                capBps = capBps < 1 ? 1 : capBps;
            }
            printLine("[R6775_STAGE] cell=" + mCell + " stageCapBps=" + std::to_string(capBps) +
                      " minSizeB=" + std::to_string(mStageMinSize) +
                      " worstMs=" + std::to_string(worstMs) + (fillLater ? " fill=1" : "") +
                      (mStageMinSize > 0 ? "" : " derived=none"));
        }
        api().setMaxUploadSpeed(capBps);
        mStageCapBps = capBps;
        std::unique_ptr<::mega::MegaNode> folderNode{api().getNodeByHandle(mFolder)};
        ASSERT_TRUE(folderNode);
        auto options = makeDefaultUploadOptions();
        std::map<int, std::string> groupUrl;
        std::set<std::string> seen;
        for (std::size_t i = 0; i < mFiles.size(); ++i)
        {
            StagedFile& f = mFiles[i];
            const bool grouped = f.spec.group >= 0;
            const auto g = grouped ? groupUrl.find(f.spec.group) : groupUrl.end();
            // A pool sends one file at a time: a same-URL sibling is picked only while the
            // group's earlier files are paused (they stay bound to the pool).
            std::vector<int> heldSiblings;
            for (std::size_t j = 0; grouped && j < i; ++j)
            {
                if (mFiles[j].spec.group == f.spec.group)
                {
                    if (!pauseByTag(api(), mFiles[j].tag1, true))
                    {
                        FAIL() << invalidMessage(InvalidCode::Staging,
                                                 "could not pause sibling " + std::to_string(j));
                        return;
                    }
                    heldSiblings.push_back(mFiles[j].tag1);
                }
            }
            (void)rearmClassPools(api(), "[R6775_STAGE]", mCell, i, 1);
            api().startUpload(path_u8string(f.path), folderNode.get(), nullptr, &options, nullptr);
            WsUploadTransferSnapshot snap;
            bool bound = waitForUrl(f.name, 60, snap, i);
            if (!bound && g == groupUrl.end())
            {
                // A file queued just after the class pools were closed as idle can wait for the
                // next refresh: force one (never for a sibling, whose URL must not rotate).
                printLine("[R6775_STAGE] cell=" + mCell + " i=" + std::to_string(i) +
                          " no pool URL after 60 s: forcing a pool refresh");
                (void)forceRefreshPools(api(), 30);
                bound = waitForUrl(f.name, 90, snap, i);
            }
            else if (!bound)
            {
                bound = waitForUrl(f.name, 60, snap, i);
            }
            for (const int tag: heldSiblings)
            {
                if (!pauseByTag(api(), tag, false))
                {
                    FAIL() << invalidMessage(InvalidCode::Staging, "could not resume a sibling");
                    return;
                }
            }
            if (!bound)
            {
                FAIL() << invalidMessage(InvalidCode::Staging,
                                         "file " + std::to_string(i) + " never got a pool URL");
                return;
            }
            if (g == groupUrl.end())
            {
                if (seen.count(snap.serializedWsSessionUrl))
                {
                    FAIL() << invalidMessage(InvalidCode::Staging,
                                             "file " + std::to_string(i) +
                                                 " started on an already used URL");
                    return;
                }
                if (grouped)
                {
                    groupUrl[f.spec.group] = snap.serializedWsSessionUrl;
                }
                seen.insert(snap.serializedWsSessionUrl);
            }
            else if (g->second != snap.serializedWsSessionUrl)
            {
                FAIL() << invalidMessage(InvalidCode::Staging,
                                         "file " + std::to_string(i) +
                                             " did not join its group's URL");
                return;
            }
            f.url = snap.serializedWsSessionUrl;
            f.urlh = urlHash8(f.url);
            f.tag1 = snap.tag;
            recordSession1Key(f);
            const bool last = i + 1 == mFiles.size();
            const bool lastOfGroup = last || !grouped || mFiles[i + 1].spec.group != f.spec.group;
            if (lastOfGroup && (!last || opt.rotateAfterLastGroup) && !rotate(f.url))
            {
                FAIL() << invalidMessage(InvalidCode::Staging,
                                         "the pool of file " + std::to_string(i) +
                                             " never retired after a forced refresh");
                return;
            }
            printLine("[R6775_STAGE] cell=" + mCell + " i=" + std::to_string(i) +
                      " size=" + std::to_string(f.spec.size) + " cls=" + std::to_string(f.cls) +
                      " group=" + std::to_string(f.spec.group) + " urlh=" + f.urlh +
                      " tag1=" + std::to_string(f.tag1) + " keyFp1=" + f.keyFp1);
        }
    }

    // Raises the confirmed bytes of file i to >= minBytes[i] at fillBps, then restores the
    // staging cap and records the progress of every file still listed.
    void fill(const std::map<std::size_t, m_off_t>& minBytes,
              const long long fillBps,
              const long long timeoutMs = 900000)
    {
        if (minBytes.empty())
        {
            return;
        }
        for (const auto& want: minBytes)
        {
            mFiles[want.first].filled = true;
        }
        api().setMaxUploadSpeed(fillBps);
        const auto t0 = Clock::now();
        bool filled = false;
        while (!filled && msSince(t0) < timeoutMs)
        {
            const auto snaps = snapshotsByName(api(), 30);
            filled = true;
            for (const auto& [i, want]: minBytes)
            {
                const auto it = snaps.find(mFiles[i].name);
                if (it == snaps.end())
                {
                    api().setMaxUploadSpeed(mStageCapBps);
                    FAIL() << invalidMessage(InvalidCode::Staging,
                                             "file " + std::to_string(i) +
                                                 " left the transfer list during the fill");
                    return;
                }
                filled = filled && it->second.progressCompleted >= want;
            }
            if (!filled)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
        }
        api().setMaxUploadSpeed(mStageCapBps);
        if (!filled)
        {
            FAIL() << invalidMessage(InvalidCode::Staging, "fill timeout");
            return;
        }
        const auto snaps = snapshotsByName(api(), 30);
        for (auto& f: mFiles)
        {
            const auto it = snaps.find(f.name);
            if (it != snaps.end())
            {
                f.progressAtQuit = it->second.progressCompleted;
            }
        }
    }

    // The same minimum for `which` (default: all files).
    void fill(const long long minBytes,
              const long long fillBps,
              const std::vector<std::size_t>& which = {})
    {
        std::map<std::size_t, m_off_t> want;
        for (std::size_t i = 0; i < mFiles.size(); ++i)
        {
            if (which.empty() || std::find(which.begin(), which.end(), i) != which.end())
            {
                want[i] = static_cast<m_off_t>(minBytes);
            }
        }
        fill(want, fillBps, 600000);
    }

    // Fills each file to its registered quit point T (RestartResumeBench.h quitPointWindow): one
    // file at a time with the others paused. A paused WS file still completes every chunk already
    // handed to its connections, so the file is paused as soon as the bytes handed to its pool
    // (E1: confirmed + the pool's bytes in flight) reach T, then left to settle; it runs at fastBps
    // until kQuitSlowZone below T and at kQuitFillBps after. Every file is then resumed under
    // kQuitCapBps. The HTTP arm of the RR family pauses on its confirmed bytes instead (a paused
    // HTTP upload drops its request in flight).
    void fillToQuitPoint(const m_off_t pre, const long long fastBps)
    {
        using ::mega::test::rrbench::kQuitCapBps;
        using ::mega::test::rrbench::kQuitFillBps;
        using ::mega::test::rrbench::kQuitSlowZone;
        for (auto& f: mFiles)
        {
            f.filled = true; // every file is filled to its quit point (the [R6775_PRE] marker)
        }
        for (const auto& f: mFiles)
        {
            ASSERT_TRUE(pauseByTag(api(), f.tag1, true))
                << invalidMessage(InvalidCode::Staging, "could not pause " + f.name);
        }
        // Bytes in flight on the pools of a URL (a staged pool is retiring after its rotation).
        const auto inFlight = [](const Snapshot& sn, const std::string& urlh)
        {
            std::uint64_t bytes = 0;
            for (const auto& p: sn.pools)
            {
                bytes += p.urlh == urlh ? p.boutBytes : 0;
            }
            return static_cast<m_off_t>(bytes);
        };
        const auto t0 = Clock::now();
        for (std::size_t i = 0; i < mFiles.size(); ++i)
        {
            const StagedFile& f = mFiles[i];
            const auto target =
                ::mega::test::rrbench::quitPointWindow(pre, static_cast<m_off_t>(f.spec.size)).lo;
            m_off_t confirmed = 0;
            while (confirmed < pre)
            {
                if (msSince(t0) > 900000)
                {
                    FAIL() << invalidMessage(InvalidCode::Staging, "fill timeout");
                }
                ASSERT_TRUE(pauseByTag(api(), f.tag1, false))
                    << invalidMessage(InvalidCode::Staging, "could not resume " + f.name);
                long long cap = -1;
                for (bool handedOff = false; !handedOff;)
                {
                    Snapshot sn;
                    if (!fetchRestoreSnapshot(api(), sn, 10) || !sn.found)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        continue;
                    }
                    const auto* ef = findFileByTag(sn, f.tag1);
                    if (!ef)
                    {
                        FAIL() << invalidMessage(InvalidCode::Staging,
                                                 "file " + std::to_string(i) +
                                                     " left the engine during the fill");
                    }
                    const auto handed = ef->confirmed + inFlight(sn, f.urlh);
                    handedOff = handed >= target;
                    const long long want =
                        handed >= target - kQuitSlowZone ? kQuitFillBps : fastBps;
                    if (!handedOff && want != cap)
                    {
                        cap = want;
                        api().setMaxUploadSpeed(cap);
                    }
                    if (!handedOff)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                }
                ASSERT_TRUE(pauseByTag(api(), f.tag1, true))
                    << invalidMessage(InvalidCode::Staging, "could not pause " + f.name);
                printLine("[R6775_STAGE] cell=" + mCell + " i=" + std::to_string(i) +
                          " paused at handed-off target=" + std::to_string(target));
                // Settle: the chunks already handed off are still acked and credited.
                const auto ts = Clock::now();
                for (bool settled = false; !settled && msSince(ts) < 60000;)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                    Snapshot sn;
                    if (fetchRestoreSnapshot(api(), sn, 10) && sn.found)
                    {
                        const auto* ef = findFileByTag(sn, f.tag1);
                        confirmed = ef ? ef->confirmed : confirmed;
                        settled = inFlight(sn, f.urlh) == 0;
                    }
                }
            }
        }
        mStageCapBps = kQuitCapBps;
        api().setMaxUploadSpeed(kQuitCapBps);
        for (const auto& f: mFiles)
        {
            ASSERT_TRUE(pauseByTag(api(), f.tag1, false))
                << invalidMessage(InvalidCode::Staging, "could not resume " + f.name);
        }
        printLine("[R6775_STAGE] cell=" + mCell +
                  " filled to the quit point tMs=" + std::to_string(msSince(t0)));
    }

    // INVALID_STAGING unless every file's quit point is in its window for `pre`.
    void checkQuitPoints(const m_off_t pre)
    {
        for (std::size_t i = 0; i < mFiles.size(); ++i)
        {
            const auto why = ::mega::test::rrbench::quitPointViolation(
                i,
                mFiles[i].progressAtQuit,
                pre,
                static_cast<m_off_t>(mFiles[i].spec.size));
            if (!why.empty())
            {
                FAIL() << invalidMessage(InvalidCode::Staging, why);
            }
        }
    }

    void pauseFlagged()
    {
        for (const auto& f: mFiles)
        {
            if (f.spec.pauseBeforeQuit)
            {
                ASSERT_TRUE(pauseByTag(api(), f.tag1, true)) << "pause of " << f.name << " failed";
            }
        }
    }

    // Progress and URL of every file just before the quit.
    void recordQuitPoint()
    {
        const auto snaps = snapshotsByName(api(), 30);
        for (std::size_t i = 0; i < mFiles.size(); ++i)
        {
            const auto it = snaps.find(mFiles[i].name);
            if (it == snaps.end())
            {
                FAIL() << invalidMessage(InvalidCode::Staging,
                                         "file " + std::to_string(i) +
                                             " finished or left before the quit");
                return;
            }
            if (it->second.serializedWsSessionUrl != mFiles[i].url)
            {
                FAIL() << invalidMessage(InvalidCode::Staging,
                                         "the URL of file " + std::to_string(i) +
                                             " changed before the quit");
                return;
            }
            mFiles[i].progressAtQuit = it->second.progressCompleted;
        }
    }

    // Hard quit (no logout), relaunch on the same cache, resumeSession + fetchnodes under the
    // held sc catch-up. The restore starts at release().
    void quitAndRelaunch(const RelaunchOptions& opt = {})
    {
        std::unique_ptr<char[]> session(mT.dumpSession());
        ASSERT_TRUE(session) << "dumpSession failed";
        ASSERT_TRUE(clientBarrier(api())) << "client thread did not answer before the quit";
        std::this_thread::sleep_for(std::chrono::seconds(2));
        if (mBoundSession1)
        {
            const long long ms = msSince(mStageStartedAt);
            printLine("[R6775_STAGE] cell=" + mCell + " session1Ms=" + std::to_string(ms) +
                      " stageCapBps=" + std::to_string(mStageCapBps) +
                      " grantCeilB=" + std::to_string(mStageCapBps * ms / 1000) +
                      " minSizeB=" + std::to_string(mStageMinSize) +
                      (std::any_of(mFiles.begin(),
                                   mFiles.end(),
                                   [](const StagedFile& f)
                                   {
                                       return f.filled;
                                   }) ?
                           " fill=1" :
                           ""));
        }
        hardQuit();
        ASSERT_NO_FATAL_FAILURE(relaunch(session.get(), opt));
    }

    void hardQuit()
    {
        printLine("[R6775_STAGE] cell=" + mCell + " QUIT");
        if (mFinish && mT.megaApi[0])
        {
            mT.megaApi[0]->removeTransferListener(mFinish.get());
        }
        mHold.reset();
        mT.megaApi[0].reset();
        mT.mApi[0].megaApi = nullptr;
    }

    void relaunch(const char* session, const RelaunchOptions& opt = {})
    {
        if (opt.configure)
        {
            ASSERT_NO_FATAL_FAILURE(
                mT.configureTestInstance(0, mT.mApi[0].email, mT.mApi[0].pwd, false));
        }
        if (!mFinish || !opt.keepFinishes)
        {
            mFinish = std::make_unique<TransferRecorder>();
        }
        api().addTransferListener(mFinish.get());
        mHold = std::make_unique<ScCatchupHold>(api());
        if (opt.beforeResume)
        {
            opt.beforeResume(api());
            if (::testing::Test::HasFatalFailure())
            {
                return;
            }
        }
        mT.mApi[0].resetlastEvent();
        ASSERT_NO_FATAL_FAILURE(mT.resumeSession(session));
        ::RequestTracker fetchTracker(&api());
        api().fetchNodes(&fetchTracker);
        ASSERT_EQ(::mega::API_OK, fetchTracker.waitForResult(300))
            << invalidMessage(InvalidCode::Staging,
                              "fetchnodes did not complete while the sc catch-up was held");
        if (opt.afterFetch)
        {
            opt.afterFetch(api());
            if (::testing::Test::HasFatalFailure())
            {
                return;
            }
        }
        printLine("[R6775_STAGE] cell=" + mCell + " RELAUNCHED");
    }

    void apply(const int conns, const long long capBps = -1)
    {
        ASSERT_TRUE(setMaxConnections(api(), conns)) << "setMaxConnections failed";
        api().setMaxUploadSpeed(capBps);
    }

    // Releases the restore; returns the release time once NODES_CURRENT was reached.
    Clock::time_point release()
    {
        const auto t0 = Clock::now();
        printLine("[R6775_STAGE] cell=" + mCell + " RELEASE");
        if (mHold)
        {
            mHold->release();
        }
        const bool current = ::SdkTest::WaitFor(
            [this]()
            {
                api().retryPendingConnections();
                return mT.mApi[0].lastEventsContain(::mega::MegaEvent::EVENT_NODES_CURRENT);
            },
            120000);
        EXPECT_TRUE(current) << invalidMessage(InvalidCode::Staging,
                                               "NODES_CURRENT not reached within 120 s");
        return t0;
    }

    // Validity gate: every staged file restored on its session-1 URL, or already completed
    // (records the restored tags and filenos). False (with an INVALID failure) on timeout.
    bool waitValid(const int timeoutSeconds = 60)
    {
        // PRE is this restore's: recorded at each file's first match below (a relaunch loop
        // restores the same files again).
        for (auto& f: mFiles)
        {
            f.preRestored = -1;
        }
        const auto t0 = Clock::now();
        std::size_t matched = 0;
        while (msSince(t0) < timeoutSeconds * 1000LL)
        {
            const auto snaps = snapshotsByName(api(), 10);
            matched = 0;
            for (auto& f: mFiles)
            {
                const auto it = snaps.find(f.name);
                if (it != snaps.end() && it->second.serializedWsSessionUrl == f.url)
                {
                    f.tag = it->second.tag;
                    f.fileno = it->second.wsFileno;
                    f.preRestored =
                        f.preRestored < 0 ? it->second.progressCompleted : f.preRestored;
                    ++matched;
                }
                else if (mFinish && mFinish->completedOk(f.name))
                {
                    // Completed before this poll: it was restored (its tag is in the finish).
                    f.tag = mFinish->finish(f.name)->tag;
                    f.preRestored =
                        f.preRestored < 0 ? static_cast<m_off_t>(f.spec.size) : f.preRestored;
                    ++matched;
                }
            }
            if (matched == mFiles.size())
            {
                printLine("[R6775_STAGE] cell=" + mCell +
                          " VALID tMs=" + std::to_string(msSince(t0)));
                // PRE (the confirmed bytes the restored session starts from) per file, for the
                // margin report, with the quit-point record of the staging session. Staging leaves
                // PRE to the staging duration unless the cell fills it (Role::pre).
                for (std::size_t i = 0; i < mFiles.size(); ++i)
                {
                    printLine("[R6775_PRE] cell=" + mCell + " i=" + std::to_string(i) + " urlh=" +
                              mFiles[i].urlh + " preB=" + std::to_string(mFiles[i].preRestored) +
                              " quitRecordB=" + std::to_string(mFiles[i].progressAtQuit) +
                              " sizeB=" + std::to_string(mFiles[i].spec.size) +
                              (mFiles[i].filled ? " filled=1" : ""));
                }
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        ADD_FAILURE() << invalidMessage(InvalidCode::Staging,
                                        "only " + std::to_string(matched) + "/" +
                                            std::to_string(mFiles.size()) +
                                            " files restored on their session-1 URLs");
        return false;
    }

    // ---- Split mode (two processes): stage.txt + session.txt in `dir` ----

    // Writes the state of the staged session (the URL-age stage cell's format, plus `group` /
    // `paused` lines) and the session; the caller then hard-quits.
    void writeStageState(const fs::path& dir)
    {
        std::unique_ptr<char[]> session(mT.dumpSession());
        ASSERT_TRUE(session);
        ASSERT_TRUE(clientBarrier(api()));
        std::this_thread::sleep_for(std::chrono::seconds(2));
        // The quit point as late as possible: an ack still in flight at recordQuitPoint() counts.
        ASSERT_NO_FATAL_FAILURE(recordQuitPoint());
        {
            std::ofstream s(dir / "session.txt", std::ios::trunc);
            s << session.get() << "\n";
        }
        std::error_code ec;
        fs::permissions(dir / "session.txt",
                        fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace,
                        ec);
        std::ofstream o(dir / "stage.txt", std::ios::trunc);
        o << "quitEpoch "
          << std::chrono::duration_cast<std::chrono::seconds>(
                 std::chrono::system_clock::now().time_since_epoch())
                 .count()
          << "\n";
        o << "folder " << mFolderName << "\n";
        o << "n " << mFiles.size() << "\n";
        for (std::size_t i = 0; i < mFiles.size(); ++i)
        {
            const auto& f = mFiles[i];
            o << "file " << i << " " << f.name << " " << f.progressAtQuit << " " << f.spec.size
              << " " << f.url << "\n";
            o << "fileopt " << i << " group=" << f.spec.group
              << " paused=" << (f.spec.pauseBeforeQuit ? 1 : 0) << " keyFp1=" << f.keyFp1 << "\n";
        }
        mKeepState = true;
    }

    // Reads a stage.txt (this driver's or the URL-age stage cell's) of `dir`; local files are
    // in dir/files (URL-age cell) or dir.
    bool readStageState(const fs::path& dir, std::string& session)
    {
        std::ifstream s(dir / "session.txt");
        if (!std::getline(s, session) || session.empty())
        {
            return false;
        }
        std::ifstream in(dir / "stage.txt");
        std::string line;
        mFiles.clear();
        while (std::getline(in, line))
        {
            std::istringstream ls(line);
            std::string key;
            ls >> key;
            if (key == "folder")
            {
                ls >> mFolderName;
            }
            else if (key == "file")
            {
                std::size_t i = 0;
                StagedFile f;
                long long prog = -1;
                ls >> i >> f.name >> prog >> f.spec.size >> f.url;
                f.progressAtQuit = prog;
                f.urlh = urlHash8(f.url);
                f.path = fs::exists(dir / "files" / f.name) ? dir / "files" / f.name : dir / f.name;
                if (mFiles.size() <= i)
                {
                    mFiles.resize(i + 1);
                }
                mFiles[i] = f;
            }
            else if (key == "fileopt")
            {
                std::size_t i = 0;
                ls >> i;
                std::string kv;
                while (i < mFiles.size() && ls >> kv)
                {
                    const auto eq = kv.find('=');
                    const std::string k = kv.substr(0, eq);
                    const std::string v = eq == std::string::npos ? "" : kv.substr(eq + 1);
                    if (k == "group")
                        mFiles[i].spec.group =
                            static_cast<int>(std::strtol(v.c_str(), nullptr, 10));
                    else if (k == "paused")
                        mFiles[i].spec.pauseBeforeQuit = v == "1";
                    else if (k == "keyFp1")
                        mFiles[i].keyFp1 = v;
                }
            }
        }
        mExternalState = true;
        return !mFiles.empty();
    }

    // Split mode, process 2: the folder of the staged session (looked up by name).
    void adoptFolder()
    {
        std::unique_ptr<::mega::MegaNode> root{api().getRootNode()};
        if (!root)
        {
            return;
        }
        std::unique_ptr<::mega::MegaNode> n{api().getChildNode(root.get(), mFolderName.c_str())};
        mFolder = n ? n->getHandle() : ::mega::INVALID_HANDLE;
    }

    void cleanup()
    {
        if (mCleaned)
        {
            return;
        }
        mCleaned = true;
        mHold.reset();
        if (!mT.megaApi.empty() && mT.megaApi[0])
        {
            if (mFinish)
            {
                mT.megaApi[0]->removeTransferListener(mFinish.get());
            }
            if (!mKeepState)
            {
                mT.megaApi[0]->setMaxUploadSpeed(-1);
                (void)mT.synchronousCancelTransfers(0, ::mega::MegaTransfer::TYPE_UPLOAD);
                if (mFolder != ::mega::INVALID_HANDLE)
                {
                    std::unique_ptr<::mega::MegaNode> n{mT.megaApi[0]->getNodeByHandle(mFolder)};
                    if (n)
                    {
                        (void)mT.doDeleteNode(0, n.get());
                    }
                }
            }
        }
        if (mLocalCreated && !mKeepState)
        {
            for (const auto& f: mFiles)
            {
                std::error_code ignore;
                fs::remove(f.path, ignore);
            }
        }
    }

private:
    // Staged file i (stage() runs at 1 connection per pool): every poll also re-arms a class pool
    // a refresh left without a worker (rearmClassPools), whenever that refresh happened.
    bool waitForUrl(const std::string& name,
                    const int timeoutSeconds,
                    WsUploadTransferSnapshot& out,
                    const std::size_t i)
    {
        const auto t0 = Clock::now();
        while (msSince(t0) < timeoutSeconds * 1000LL)
        {
            (void)rearmClassPools(api(), "[R6775_STAGE]", mCell, i, 1);
            const auto snaps = snapshotsByName(api(), 30);
            const auto it = snaps.find(name);
            if (it != snaps.end() && it->second.wsFileno > 0 &&
                !it->second.serializedWsSessionUrl.empty())
            {
                out = it->second;
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        return false;
    }

    void recordSession1Key(StagedFile& f)
    {
        const auto t0 = Clock::now();
        while (msSince(t0) < 30000)
        {
            Snapshot s;
            if (fetchRestoreSnapshot(api(), s, 10) && s.found)
            {
                if (const auto* e = findFileByTag(s, f.tag1); e && e->keySnapshotted)
                {
                    f.keyFp1 = e->keyFp;
                    f.keyZero1 = e->keyZero;
                    f.ivZero1 = e->ivZero;
                    return;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }

    // Forced refresh until the pool of `url` retires (the next file gets a new URL).
    bool rotate(const std::string& url)
    {
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            Snapshot before;
            if (!fetchRestoreSnapshot(api(), before, 30) || !before.found)
            {
                return false;
            }
            (void)forceRefreshPools(api(), 30);
            const auto t0 = Clock::now();
            while (msSince(t0) < 15000)
            {
                Snapshot s;
                if (fetchRestoreSnapshot(api(), s, 30) && s.found &&
                    s.refreshPoolsCount > before.refreshPoolsCount)
                {
                    for (const auto& p: s.pools)
                    {
                        if (p.url == url && p.retiring)
                        {
                            return true;
                        }
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
        return false;
    }

    ::SdkTest& mT;
    std::string mCell;
    std::string mStamp;
    std::vector<StagedFile> mFiles;
    std::string mFolderName;
    ::mega::MegaHandle mFolder = ::mega::INVALID_HANDLE;
    std::unique_ptr<TransferRecorder> mFinish;
    std::unique_ptr<ScCatchupHold> mHold;
    long long mStageCapBps = kStageCapBps;
    Clock::time_point mStageStartedAt{};
    std::size_t mStageMinSize = 0;
    bool mBoundSession1 = false;
    bool mLocalCreated = false;
    bool mKeepState = false;
    bool mExternalState = false;
    bool mCleaned = false;
};

} // namespace mega::test::wsupload::restore

#endif // MEGA_USE_WSUPLOAD && !NDEBUG
