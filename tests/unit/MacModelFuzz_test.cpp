/**
 * @file MacModelFuzz_test.cpp
 * @brief Model-based property fuzz of WS-upload chunk-MAC bookkeeping.
 *
 * Drives random but realistic WS event sequences (send, server receive, ack opcode 1/2/3/7/4,
 * connection close + requeue, CRC fail, duplicate / out-of-order acks, silent-byte-shortfall
 * gap requeue, tail watchdog, app restart + resume from the transfer cache, pinned-URL
 * invalidation, posted client-thread tasks) against the REAL production pieces:
 *   - chunkmac_map (finishedWsUploadChunks, updateContiguousProgress, updateMacsmacProgress,
 *     serialize / unserialize / calcprogress, coverage, macsmac);
 *   - ws::WsUploadFile (resume ctor, advanceHead, onServerConfirmedBytes, markRangeAcked,
 *     rangeFullyAcked, collectUnackedGapChunks, queue/drainConfirmedChunkMacs,
 *     clearSessionUrlHintAndRestart, shortfall / tail candidate predicates);
 *   - ws::encryptChunk, wsFreshChunkAdvance, chunkSizeAtPosition.
 * The pool / connection / server / client-task glue is a model of WsPool::nextChunk,
 * WsConn::onmessage, retryChunksOnTheWireLocked, retryChunkLocked,
 * purgeQueuedResendForRangeLocked, applyInFlightLocked, WsPoolMgr::checkPools watchdogs,
 * MegaClient::wsMergeDrainedChunkMacs and the SDK-6795 completion gate (comments cite them).
 *
 * Oracle (checked after every client-thread merge, restore and completion): every map entry
 * equals the reference (per-chunk MAC of the file content; the condensed entry equals the
 * reference fold up to its key), the condensed entry is first and unique, no entry at or below
 * it, keys on the chunk lattice, the map stays bounded, and a node key is only built with the
 * reference meta-MAC. Each sequence runs in a forked child, so a hang in updateMacsmacProgress is
 * detected and the campaign continues. Hangs are detected by CPU time (ITIMER_PROF), which a spin
 * burns and a loaded machine does not: per merge 1 s, per sequence kDefaultTimeoutSec. A child
 * that blocks without using CPU is killed by the parent after kWallBackstopSec of wall time.
 *
 * Default (CI) mode: a bounded campaign (kDefaultSequences) with the server model that answers a
 * re-sent frame of a complete slot with a completion, over-credit handled as the whole-file retry
 * production does, and the SDK-6795 coverage gate on. The test fails on any failure signature, on
 * a failed fork, and, for the default campaign itself, when fewer than kMinBelowFoldReacks re-acks
 * at or below the condensed key reached the merge (the campaign must exercise the fold). Every
 * campaign also has a total wall-time budget, shrinks included: when it is spent, the running
 * child is killed, no other one starts, and the test fails.
 *
 * Environment (each variable overrides its default):
 *   MAC_FUZZ_SEQS          number of sequences (default kDefaultSequences)
 *   MAC_FUZZ_SEED          first seed (default 1)
 *   MAC_FUZZ_SECONDS       time box in seconds (default 0 = none)
 *   MAC_FUZZ_BUDGET_SEC    total wall-time budget in seconds (default kWallBudgetSec for each
 *                          kDefaultSequences sequences, plus MAC_FUZZ_SECONDS; 0 = none)
 *   MAC_FUZZ_TIMEOUT       per-sequence CPU-time limit in seconds (default kDefaultTimeoutSec)
 *   MAC_FUZZ_MAX_MIB       largest file (default 300)
 *   MAC_FUZZ_EXPECT_CLEAN  1 = fail the test on any failure signature (default); 0 = report only
 *   MAC_FUZZ_SHRINK        shrink each new failing sequence (default 1); MAC_FUZZ_SHRINK_BUDGET
 *                          caps the replays per shrink (default 150)
 *   MAC_FUZZ_OUT           directory for repro files (default none)
 *   MAC_FUZZ_REPLAY        repro file to replay with a trace
 * Model knobs (see the variables below):
 *   MAC_FUZZ_SERVER_COMPLETE_REANSWERS (default 1), MAC_FUZZ_OVERCREDIT_RETRY (default 1),
 *   MAC_FUZZ_SERVER_FORGETS (default 0), MAC_FUZZ_FORGET_RESETS_COMPLETE (default 0),
 *   MAC_FUZZ_GATE_OFF (default 0).
 * Two signatures are expected outside the default mode and are not MAC-fold failures: with
 * MAC_FUZZ_SERVER_COMPLETE_REANSWERS=0, LIVELOCK_SLOT_ALREADY_COMPLETE(model) (a one-shot
 * completion lost with its connection never comes back in the model); with MAC_FUZZ_GATE_OFF=1,
 * "NODEKEY_WRONG_METAMAC_NO_GATE coverage-missing" (the keys the SDK-6795 gate refuses). Run
 * those modes with MAC_FUZZ_EXPECT_CLEAN=0.
 *
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 */

#include <gtest/gtest.h>

#if defined(MEGA_USE_WSUPLOAD) && defined(__linux__)

#include "utils.h"

#include <mega/file.h>
#include <mega/megaapp.h>
#include <mega/megaclient.h>
#include <mega/transfer.h>
#include <mega/transfer/ws/ws_encryption.h>
#include <mega/transfer/ws/ws_upload_file.h>
#include <mega/utils.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <signal.h>
#include <sstream>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mega
{
namespace ws
{
int chunkSizeAtPosition(m_off_t pos);
m_off_t wsFreshChunkAdvance(m_off_t pos, m_off_t fileSize);
} // namespace ws
} // namespace mega

namespace
{

using ::mega::byte;
using ::mega::ChunkedHash;
using ::mega::chunkmac_map;
using ::mega::SymmCipher;

constexpr m_off_t kMiB = 1024 * 1024;
constexpr int64_t kCtrIv = 0x0123456789abcdefLL;
constexpr size_t kChunkMacBytes = 24; // sizeof(chunkmac_map::ChunkMAC): mac[16], offset, finished
constexpr size_t kFoldKeep = 32 * 3 + 5; // updateMacsmacProgress keeps this many entries

std::array<byte, SymmCipher::KEYLENGTH> testKey()
{
    std::array<byte, SymmCipher::KEYLENGTH> key{};
    for (unsigned i = 0; i < key.size(); ++i)
    {
        key[i] = static_cast<byte>(i * 7 + 3);
    }
    return key;
}

// ---------------------------------------------------------------------------------------------
// Reference: per-chunk MACs of a deterministic file content (content depends on the position
// only, so the MAC of a full lattice chunk is the same for every file size; the final short
// chunk is computed per file).
// ---------------------------------------------------------------------------------------------
using Mac = std::array<byte, SymmCipher::BLOCKSIZE>;

struct Entry
{
    m_off_t key;
    Mac mac;
    unsigned offset;
    bool finished;

    bool condensed() const
    {
        return finished && offset == unsigned(-1);
    }
};

std::vector<Entry> entriesOf(const chunkmac_map& m)
{
    std::string blob;
    m.serialize(blob);
    std::vector<Entry> out;
    unsigned short n = 0;
    std::memcpy(&n, blob.data(), sizeof(n));
    const char* p = blob.data() + sizeof(n);
    const char* end = blob.data() + blob.size();
    while (p + sizeof(m_off_t) + kChunkMacBytes <= end)
    {
        Entry e{};
        std::memcpy(&e.key, p, sizeof(m_off_t));
        p += sizeof(m_off_t);
        std::memcpy(e.mac.data(), p, e.mac.size());
        std::memcpy(&e.offset, p + 16, sizeof(unsigned));
        std::memcpy(&e.finished, p + 20, sizeof(bool));
        p += kChunkMacBytes;
        out.push_back(e);
    }
    return out;
}

std::vector<byte> plainChunk(const m_off_t pos, const m_off_t len)
{
    std::vector<byte> buf(static_cast<size_t>(len) + SymmCipher::BLOCKSIZE, 0);
    for (size_t i = 0; i < static_cast<size_t>(len); i += 4096)
    {
        buf[i] = static_cast<byte>(static_cast<size_t>(pos >> 17) ^ (i >> 12) ^ 0x5a);
        buf[i + 1] = static_cast<byte>(pos >> 9);
    }
    return buf;
}

// The real WS MAC computation (ws_pool.cpp sendChunk -> ws::encryptChunk).
chunkmac_map realEncrypt(const m_off_t pos, const m_off_t len)
{
    auto buf = plainChunk(pos, len);
    return ::mega::ws::encryptChunk(testKey(), kCtrIv, pos, static_cast<int>(len), buf.data());
}

class MacCache
{
public:
    void init(const m_off_t maxSize)
    {
        if (mMax >= maxSize)
        {
            return;
        }
        for (m_off_t p = mFullEnd; p < maxSize;)
        {
            const m_off_t next = ChunkedHash::chunkceil(p);
            mFull.emplace(p, realEncrypt(p, next - p));
            p = next;
            mFullEnd = p;
        }
        mMax = maxSize;
    }

    // The MAC update a WS send of (pos, len) builds. Deterministic, so a resend of the same
    // range builds the same update (re-reading an unchanged file).
    chunkmac_map macsFor(const m_off_t pos, const m_off_t len)
    {
        const m_off_t full = ChunkedHash::chunkceil(pos) - pos;
        if (len == full)
        {
            auto it = mFull.find(pos);
            if (it != mFull.end())
            {
                return it->second;
            }
        }
        auto key = std::make_pair(pos, len);
        auto it = mPartial.find(key);
        if (it == mPartial.end())
        {
            it = mPartial.emplace(key, realEncrypt(pos, len)).first;
        }
        return it->second;
    }

private:
    std::map<m_off_t, chunkmac_map> mFull;
    std::map<std::pair<m_off_t, m_off_t>, chunkmac_map> mPartial;
    m_off_t mFullEnd = 0;
    m_off_t mMax = 0;
};

MacCache& cache()
{
    static MacCache c;
    return c;
}

struct Reference
{
    m_off_t size = 0;
    std::vector<m_off_t> starts; // lattice chunk starts
    std::unordered_map<m_off_t, size_t> index;
    std::vector<Mac> chunkMac;
    std::vector<Mac> fold; // running macsmac fold after chunk i
    int64_t metaMac = 0;

    void build(const m_off_t fileSize, SymmCipher& cipher)
    {
        size = fileSize;
        for (m_off_t p = 0; p < fileSize; p = ChunkedHash::chunkceil(p, fileSize))
        {
            index[p] = starts.size();
            starts.push_back(p);
            const auto m = cache().macsFor(p, ChunkedHash::chunkceil(p, fileSize) - p);
            chunkMac.push_back(entriesOf(m).at(0).mac);
        }
        Mac acc{};
        for (const auto& cm: chunkMac)
        {
            SymmCipher::xorblock(cm.data(), acc.data());
            cipher.ecb_encrypt(acc.data());
            fold.push_back(acc);
        }
        // The same finish as chunkmac_map::macsmac.
        chunkmac_map full;
        for (const auto p: starts)
        {
            auto m = cache().macsFor(p, ChunkedHash::chunkceil(p, fileSize) - p);
            full.finishedUploadChunks(m);
        }
        metaMac = full.macsmac(&cipher);
    }
};

// ---------------------------------------------------------------------------------------------
// Shared result page (parent <-> forked child).
// ---------------------------------------------------------------------------------------------
enum Phase : int
{
    PH_MODEL = 1,
    PH_MERGE = 2,
    PH_RESTORE = 3,
    PH_COMPLETE = 4,
};

struct SharedPage
{
    volatile int phase;
    volatile int step;
    volatile int op;
    char mergeCtx[512]; // descriptor written before every merge (survives a kill)
    char sig[160];
    char detail[1536];
    // stats
    volatile long merges;
    volatile long gateRefusals;
    volatile long shortfallFires;
    volatile long tailFires;
    volatile long restarts;
    volatile long invalidates;
    volatile long fullRetries;
    volatile long completed;
    volatile long foldEngaged;
    volatile long overquotas;
    volatile long storageReds;
    volatile long stateLost; // over-credit -> StateLost whole-file retries
    volatile long belowFoldReacks; // merged updates at or below the condensed key
    char violation[160]; // first invariant violation; the sequence keeps running after it
    char violationDetail[1536];
};

SharedPage* gPage = nullptr;

// The counters are volatile so that a child killed by its timer has made every update visible to
// the parent. C++20 deprecates ++ on a volatile object.
void bump(volatile long& counter)
{
    counter = counter + 1;
}

// MAC_FUZZ_SERVER_FORGETS. Server variant seen in field logs: after a resume the server answered
// "ingested" (opcode 1) for restored-prefix chunks. With this set, a resumed slot forgets the
// chunks below the resume head. Default off: the slot keeps everything it ingested.
bool gServerForgetsPrefixOnResume = false;

// MAC_FUZZ_SERVER_COMPLETE_REANSWERS. A slot that already holds every byte answers the next
// re-sent frame with a completion (opcode 4), as the server does for a retry that re-enters a
// complete slot (the SDK-6795 gap keys came from that). Default on. Off: opcode 4 is one-shot and
// a complete slot answers AlreadyOnServer (opcode 2) forever, so a completion lost with its
// connection never comes back (LIVELOCK_SLOT_ALREADY_COMPLETE(model)).
bool gServerCompleteReanswers = true;

// MAC_FUZZ_FORGET_RESETS_COMPLETE=1 clears this. With MAC_FUZZ_SERVER_FORGETS, a resumed slot
// that forgot nothing stays complete; the legacy model reset its completion unconditionally (see
// restart()).
bool gKeepCompleteWhenNothingForgotten = true;

// MAC_FUZZ_GATE_OFF. A build without the SDK-6795 coverage gate (v10.21.x): no coverage() check
// at completion, and Transfer::failed keeps the session URL and fileno, so a whole-file retry
// lands on the SAME server slot from byte 0.
bool gGateOff = false;

// MAC_FUZZ_OVERCREDIT_RETRY. Over-credit is StateLost in production (whole-file retry), not a
// terminal outcome. Default on: the model retries. Off: it is a WS_OVERCREDIT failure.
bool gOvercreditRetry = true;

// The per-map step of MegaClient::wsMergeDrainedChunkMacs. True if something was merged.
bool wsMergeOne(chunkmac_map& into, chunkmac_map& m)
{
    const size_t entries = m.size();
    return into.finishedWsUploadChunks(m) < entries;
}

void setSig(const std::string& sig, const std::string& detail)
{
    if (gPage->sig[0])
    {
        return; // keep the first
    }
    std::snprintf(gPage->sig, sizeof(gPage->sig), "%s", sig.c_str());
    std::snprintf(gPage->detail, sizeof(gPage->detail), "%s", detail.c_str());
}

void violate(const std::string& sig, const std::string& detail)
{
    if (gPage->violation[0])
    {
        return;
    }
    std::snprintf(gPage->violation, sizeof(gPage->violation), "%s", sig.c_str());
    std::snprintf(gPage->violationDetail, sizeof(gPage->violationDetail), "%s", detail.c_str());
}

// ---------------------------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------------------------
enum Op : uint8_t
{
    OP_SEND, // pool worker: nextChunk + sendChunk on conn a
    OP_SRV_RECV, // server ingests the oldest unreceived frame on conn a
    OP_DELIVER, // client receives the oldest response on conn a
    OP_DELIVER_ANY, // client receives response #b on conn a (out-of-order within a conn)
    OP_DUP_DELIVER, // server sends the oldest response on conn a twice
    OP_CRC_NEXT, // the server will CRC-fail the next frame it ingests on conn a
    OP_CLOSE_CONN, // conn a dies: retryChunksOnTheWireLocked
    OP_CLIENT_TASK, // client thread runs the oldest posted task
    OP_WATCHDOG, // WsPoolMgr::checkPools tick (shortfall + tail watchdogs)
    OP_RESTART, // app restart: resume from the last committed transfer-cache state
    OP_INVALIDATE, // pinned session URL invalidated (invalidatePinnedSessionUrl)
    OP_OVERQUOTA, // storage overquota: in-place retry on the same slot (Transfer::failed)
    OP_STORAGE_RED, // storage-RED reset of a sibling WS upload: markFailed(NEVER) only
                    // (wsActivateOverquotaForTransfer), no Transfer::failed; then quota released
    OP_COUNT
};

const char* opName(int op)
{
    static const char* names[] = {"SEND",
                                  "SRV_RECV",
                                  "DELIVER",
                                  "DELIVER_ANY",
                                  "DUP_DELIVER",
                                  "CRC_NEXT",
                                  "CLOSE_CONN",
                                  "CLIENT_TASK",
                                  "WATCHDOG",
                                  "RESTART",
                                  "INVALIDATE",
                                  "OVERQUOTA",
                                  "STORAGE_RED"};
    return (op >= 0 && op < OP_COUNT) ? names[op] : "?";
}

struct Ev
{
    uint8_t op;
    uint16_t a;
    uint16_t b;
};

struct Params
{
    uint64_t seed = 0;
    m_off_t size = 0;
    int conns = 1;
    int depth = 1;
    std::vector<Ev> events;
};

// ---------------------------------------------------------------------------------------------
// Simulation
// ---------------------------------------------------------------------------------------------
enum Origin : uint8_t
{
    O_FRESH,
    O_CLOSE_REQUEUE,
    O_CRC_REQUEUE,
    O_GAP_REQUEUE,
};

const char* originName(int o)
{
    static const char* n[] = {"fresh", "close-requeue", "crc-requeue", "gap-requeue"};
    return n[o];
}

struct Chunk
{
    m_off_t pos;
    int len;
    uint32_t fileno;
    unsigned retry;
    uint8_t origin;
};

struct InFlight
{
    Chunk c{};
    chunkmac_map macs; // ChunkFingerprintMacUpdate
    bool received = false;
    bool crcFail = false;
};

struct Response
{
    int event; // 1, 2, 3, 4, 7
    m_off_t pos;
    uint32_t fileno;
};

struct Conn
{
    std::deque<InFlight> inflight;
    std::deque<Response> responses;
    bool crcNext = false;
};

struct ServerSlot
{
    uint32_t id = 0;
    std::set<m_off_t> held;
    bool eofKnown = false;
    bool completed = false;
};

enum TaskKind : uint8_t
{
    T_DRAIN,
    T_COMPLETE,
    T_FAILED,
    T_CLEAR_INVALIDATE,
    T_SET_URL,
    T_FAILED_INPLACE,
    T_RED_RELEASE,
};

struct Task
{
    TaskKind kind;
    uint32_t url;
};

struct QueuedProvenance
{
    m_off_t pos;
    uint8_t origin;
    uint32_t attempt;
};

class Sim
{
public:
    Sim(::mega::MegaClient& client, const Params& p, bool trace):
        mClient(client),
        mP(p),
        mTrace(trace),
        mCipher(testKey().data())
    {
        mRef.build(p.size, mCipher);
        mFile = std::make_unique<::mega::File>();
        mFile->setLocalname(::mega::LocalPath::fromAbsolutePath("/macfuzz.bin"));
        mFile->size = p.size;
        mFile->mtime = 1700000000;
        mT = std::make_unique<::mega::Transfer>(&client, ::mega::PUT);
        mT->localfilename = mFile->getLocalname();
        mT->size = p.size;
        mT->files.push_back(mFile.get());
        mConns.resize(static_cast<size_t>(p.conns));
        newServerSlot();
        startFreshAttempt();
        commit();
    }

    // Returns true if the upload completed (node key built).
    bool run()
    {
        int step = 0;
        for (const auto& ev: mP.events)
        {
            gPage->step = step++;
            gPage->op = ev.op;
            apply(ev);
            if (mDone || gPage->sig[0])
            {
                return mDone;
            }
        }
        // Liveness phase: fair scheduling, no faults.
        const int rounds = static_cast<int>(mRef.starts.size()) * 6 + 400;
        for (int r = 0; r < rounds && !mDone && !gPage->sig[0]; ++r)
        {
            gPage->step = step++;
            fairRound();
        }
        if (!mDone && !gPage->sig[0])
        {
            std::ostringstream d;
            d << "no completion after the fair phase: " << stateLine();
            setSig(livelockSig(), d.str());
        }
        return mDone;
    }

private:
    // ----- helpers --------------------------------------------------------------------------
    std::string livelockSig() const
    {
        if (mSlot.completed)
        {
            // Depends on the server model: opcode 4 is one-shot and is not re-sent to a resumed
            // or re-sent upload of an already complete slot.
            return "LIVELOCK_SLOT_ALREADY_COMPLETE(model)";
        }
        if (mShortfallFiresThisAttempt >= 3)
        {
            return "LIVELOCK_SHORTFALL_REQUEUE_LOOP";
        }
        if (mUf && mUf->bytesConfirmed() >= mP.size)
        {
            return "LIVELOCK_CONFIRMED_NO_COMPLETION";
        }
        return "LIVELOCK_OTHER";
    }

    std::string stateLine() const
    {
        std::ostringstream d;
        d << "size=" << mP.size << " head=" << (mUf ? mUf->headPos() : -1)
          << " confirmed=" << (mUf ? mUf->bytesConfirmed() : -1)
          << " eof=" << (mUf ? mUf->eofSet() : 0) << " srvHeld=" << mSlot.held.size() << "/"
          << mRef.starts.size() << " srvCompleted=" << mSlot.completed
          << " resend=" << mResend.size() << " tasks=" << mTasks.size()
          << " shortfallFires=" << mShortfallFiresThisAttempt << " attempt=" << mAttempt
          << " resumed=" << mResumedAttempt << " mapEntries=" << mT->chunkmacs.size();
        return d.str();
    }

    static std::string slotUrl(uint32_t id)
    {
        return "wss://slot/" + std::to_string(id);
    }

    void newServerSlot()
    {
        if (mSlot.id)
        {
            mOldSlots[mSlot.id] = mSlot; // the server keeps it; a cached URL may name it
        }
        mSlot = ServerSlot{};
        mSlot.id = ++mSlotSeq;
        mSlotOfFileno = mSlot.id;
    }

    // Resume on the slot a committed URL names.
    void switchToSlot(uint32_t id)
    {
        if (id == mSlot.id)
        {
            return;
        }
        mOldSlots[mSlot.id] = mSlot;
        mSlot = mOldSlots[id];
        mSlotOfFileno = mSlot.id;
    }

    void resetConns()
    {
        for (auto& c: mConns)
        {
            c = Conn{};
        }
        mResend.clear();
    }

    void startFreshAttempt()
    {
        // Transfer::failed (D): chunkmacs/pos cleared, URL + fileno cleared, new slot.
        mT->ws_session_url.clear();
        mT->ws_fileno = ++mFilenoSeq;
        ++mAttempt;
        mResumedAttempt = false;
        mUf = std::make_unique<::mega::ws::WsUploadFile>(mClient, *mT, mT->ws_fileno);
        mProv.clear();
        mStarted = false;
        mShortfallArmed = mTailArmed = false;
        mShortfallFiresThisAttempt = 0;
        mFailedWaiting = false;
    }

    void commit()
    {
        mCommitted.clear();
        mT->chunkmacs.serialize(mCommitted);
        mCommittedUrl = mT->ws_session_url;
        mCommittedFileno = mT->ws_fileno;
    }

    bool engineActive() const
    {
        return mUf && !mFailedWaiting && !mDone;
    }

    // ----- oracle ---------------------------------------------------------------------------
    bool checkMap(const char* where)
    {
        const auto es = entriesOf(mT->chunkmacs);
        m_off_t fold = -1;
        size_t aboveContig = 0;
        for (size_t i = 0; i < es.size(); ++i)
        {
            const auto& e = es[i];
            std::ostringstream d;
            d << where << ": entry #" << i << " key=" << e.key << " fold=" << fold << " "
              << stateLine() << " lastMerge={" << gPage->mergeCtx << "}";
            if (e.condensed())
            {
                if (i != 0)
                {
                    violate("STATE_CONDENSED_NOT_FIRST", d.str());
                    return false;
                }
                auto it = mRef.index.find(e.key);
                if (it == mRef.index.end())
                {
                    violate("STATE_CONDENSED_OFF_LATTICE", d.str());
                    return false;
                }
                if (e.mac != mRef.fold[it->second])
                {
                    violate("STATE_WRONG_CONDENSED_MAC", d.str());
                    return false;
                }
                fold = e.key;
                gPage->foldEngaged = 1;
                continue;
            }
            if (fold >= 0 && e.key <= fold)
            {
                violate(e.key == 0 ? "STATE_CHUNK0_BELOW_FOLD" : "STATE_ENTRY_BELOW_FOLD", d.str());
                return false;
            }
            auto it = mRef.index.find(e.key);
            if (it == mRef.index.end())
            {
                violate("STATE_KEY_OFF_LATTICE", d.str());
                return false;
            }
            if (!e.finished)
            {
                violate("STATE_UNFINISHED_ENTRY", d.str());
                return false;
            }
            if (e.mac != mRef.chunkMac[it->second])
            {
                violate("STATE_WRONG_CHUNK_MAC", d.str());
                return false;
            }
            if (e.key >= mT->pos)
            {
                ++aboveContig;
            }
        }
        // Coverage never shrinks between clears: chunks folded into the condensed entry plus
        // finished entries above it.
        size_t covered = 0;
        for (const auto& e: es)
        {
            if (e.condensed())
                covered += mRef.index[e.key] + 1;
            else if (e.finished && (fold < 0 || e.key > fold))
                ++covered;
        }
        if (covered < mCoveredPrev)
        {
            std::ostringstream d;
            d << where << ": covered chunks " << mCoveredPrev << " -> " << covered << " "
              << stateLine() << " lastMerge={" << gPage->mergeCtx << "}";
            violate("STATE_COVERAGE_REGRESSED", d.str());
            return false;
        }
        mCoveredPrev = covered;
        if (es.size() > kFoldKeep + aboveContig + 1)
        {
            std::ostringstream d;
            d << where << ": entries=" << es.size() << " aboveContiguous=" << aboveContig << " "
              << stateLine();
            violate("STATE_MAP_UNBOUNDED", d.str());
            return false;
        }
        return true;
    }

    // MegaClient::wsMergeDrainedChunkMacs.
    void mergeDrained()
    {
        std::vector<chunkmac_map> updates;
        mUf->drainConfirmedChunkMacs(updates);
        std::vector<QueuedProvenance> prov;
        prov.swap(mProv);
        if (updates.empty())
        {
            return;
        }
        // Descriptor first: if the merge never returns the parent still knows what it held.
        const auto before = entriesOf(mT->chunkmacs);
        m_off_t fold = (!before.empty() && before[0].condensed()) ? before[0].key : -1;
        std::ostringstream ctx;
        bool pendingClear = false;
        for (const auto& task: mTasks)
        {
            pendingClear |= task.kind == T_CLEAR_INVALIDATE;
        }
        ctx << "pendingInvalidateClear=" << pendingClear << " afterStorageRed=" << mAfterStorageRed
            << " fold=" << fold << " entries=" << before.size() << " contiguous=" << mT->pos
            << " attempt=" << mAttempt << " resumed=" << mResumedAttempt << " keys=";
        int belowFold = 0;
        bool zero = false;
        bool atFold = false;
        std::set<std::string> origins;
        for (size_t i = 0; i < prov.size(); ++i)
        {
            const auto& q = prov[i];
            if (i < 12)
            {
                ctx << q.pos << "/" << originName(q.origin) << ",";
            }
            if (fold >= 0 && q.pos <= fold)
            {
                ++belowFold;
                zero |= q.pos == 0;
                atFold |= q.pos == fold;
                origins.insert(originName(q.origin));
            }
        }
        gPage->belowFoldReacks = gPage->belowFoldReacks + belowFold;
        ctx << " n=" << prov.size() << " belowFold=" << belowFold << " hasZero=" << zero
            << " atFold=" << atFold << " belowFoldOrigins=";
        for (const auto& o: origins)
        {
            ctx << o << ";";
        }
        std::snprintf(gPage->mergeCtx, sizeof(gPage->mergeCtx), "%s", ctx.str().c_str());

        gPage->phase = PH_MERGE;
        itimerval saved{};
        itimerval fast{};
        fast.it_value.tv_sec = 1; // CPU time; a real merge takes microseconds
        setitimer(ITIMER_PROF, &fast, &saved);
        bool merged = false;
        for (auto& m: updates)
        {
            if (m.size())
            {
                merged |= wsMergeOne(mT->chunkmacs, m);
            }
        }
        if (merged)
        {
            mT->pos = mT->chunkmacs.updateContiguousProgress(mT->size);
            mT->chunkmacs.updateMacsmacProgress(&mCipher);
        }
        setitimer(ITIMER_PROF, &saved, nullptr);
        gPage->phase = PH_MODEL;
        bump(gPage->merges);
        if (mTrace)
        {
            std::cout << "    merge {" << gPage->mergeCtx << "}" << std::endl;
        }
        checkMap("after-merge");
    }

    void post(TaskKind k, uint32_t url = 0)
    {
        mTasks.push_back(Task{k, url});
    }

    // ----- worker side ----------------------------------------------------------------------
    // WsPool::nextChunk + sendChunk.
    void send(Conn& conn)
    {
        if (!engineActive() || static_cast<int>(conn.inflight.size()) >= mP.depth)
        {
            return;
        }
        Chunk c{};
        bool have = false;
        while (!mResend.empty())
        {
            c = mResend.front();
            mResend.pop_front();
            // stale-entry discard (WsPool::nextChunk)
            if (c.fileno != mUf->fileno() || (c.len && c.pos + c.len > mUf->size()))
            {
                continue;
            }
            have = true;
            break;
        }
        if (!have)
        {
            if (!(mUf->headPos() < mUf->size() || !mUf->eofSet()))
            {
                return;
            }
            c.fileno = mUf->fileno();
            c.retry = 0;
            c.origin = O_FRESH;
            if (mUf->headPos() == mUf->size())
            {
                mUf->markEOF();
                c.pos = mUf->headPos();
                c.len = 0;
            }
            else
            {
                c.pos = mUf->headPos();
                const m_off_t adv = ::mega::ws::wsFreshChunkAdvance(c.pos, mUf->size());
                if (adv < static_cast<m_off_t>(::mega::ws::chunkSizeAtPosition(c.pos)))
                {
                    mUf->markEOF();
                }
                c.len = static_cast<int>(adv);
                mUf->advanceHead(c.len);
            }
        }
        if (!mStarted)
        {
            mStarted = true;
            mUf->setUploadStart(::mega::ws::SteadyTime::ds() | 1);
            // onStart: posted to the client thread on every attempt start.
            post(T_SET_URL, mSlot.id);
        }
        InFlight f;
        f.c = c;
        if (c.len)
        {
            f.macs = cache().macsFor(c.pos, c.len);
        }
        conn.inflight.push_back(std::move(f));
    }

    // Server side: ingest the oldest unreceived frame on this conn.
    void serverRecv(Conn& conn)
    {
        for (auto& f: conn.inflight)
        {
            if (f.received)
            {
                continue;
            }
            f.received = true;
            if (f.c.fileno != mUf->fileno() || mSlotOfFileno != mSlot.id)
            {
                // frame for an older attempt/slot: the server of that slot answers it, but the
                // client has purged it. Model: no answer.
                return;
            }
            if (conn.crcNext)
            {
                conn.crcNext = false;
                conn.responses.push_back(Response{3, f.c.pos, f.c.fileno});
                return;
            }
            if (mSlot.completed && gServerCompleteReanswers)
            {
                // A complete slot answers a re-sent frame with a completion.
                conn.responses.push_back(Response{4, f.c.pos, f.c.fileno});
                return;
            }
            const bool already = f.c.len ? mSlot.held.count(f.c.pos) > 0 : mSlot.eofKnown;
            if (already || mSlot.completed)
            {
                conn.responses.push_back(Response{2, f.c.pos, f.c.fileno});
                return;
            }
            if (f.c.len)
            {
                mSlot.held.insert(f.c.pos);
            }
            if (f.c.len < ::mega::ws::chunkSizeAtPosition(f.c.pos))
            {
                mSlot.eofKnown = true; // short-for-position chunk (or the empty EOF chunk)
            }
            const bool complete = mSlot.eofKnown && mSlot.held.size() == mRef.starts.size();
            if (complete)
            {
                mSlot.completed = true;
                conn.responses.push_back(Response{7, f.c.pos, f.c.fileno});
                conn.responses.push_back(Response{4, f.c.pos, f.c.fileno});
            }
            else
            {
                conn.responses.push_back(Response{1, f.c.pos, f.c.fileno});
            }
            return;
        }
    }

    void queueMacs(InFlight& f)
    {
        if (f.macs.size())
        {
            mProv.push_back(QueuedProvenance{f.c.pos, f.c.origin, mAttempt});
            mUf->queueConfirmedChunkMacs(std::move(f.macs)); // ChunkFingerprintMacUpdate::apply
        }
    }

    // WsConn::onmessage.
    void deliver(Conn& conn, const Response r)
    {
        if (!mUf || mDone || r.fileno != mUf->fileno())
        {
            return; // !uf: file cancelled or moved
        }
        if (r.event == 4 && mCompletionPending)
        {
            return; // the pool already handed the file to the client thread (uf gone)
        }
        Chunk chunk{};
        chunk.pos = -1;
        if (r.event != 4)
        {
            const bool shouldApply = r.event == 1 || r.event == 2 || r.event == 7;
            for (auto it = conn.inflight.begin(); it != conn.inflight.end(); ++it)
            {
                if (it->c.pos == r.pos && it->c.fileno == r.fileno)
                {
                    chunk = it->c;
                    if (shouldApply)
                    {
                        queueMacs(*it);
                    }
                    conn.inflight.erase(it);
                    break;
                }
            }
            if (chunk.pos < 0)
            {
                ++mOrphans;
                return; // "acked chunk not in-flight": no credit
            }
        }
        switch (r.event)
        {
            case 1:
            case 7:
                if (chunk.len)
                {
                    mUf->onServerConfirmedBytes(chunk.len);
                    mUf->markRangeAcked(chunk.pos, chunk.pos + chunk.len);
                    if (mUf->bytesConfirmed() > mUf->size())
                    {
                        if (gOvercreditRetry)
                        {
                            // Production: StateLost -> whole-file retry.
                            bump(gPage->stateLost);
                            failAttempt("state-lost (over-credit)");
                            return;
                        }
                        std::ostringstream d;
                        d << "credit beyond size at pos " << chunk.pos << " " << stateLine();
                        setSig("WS_OVERCREDIT", d.str());
                    }
                }
                post(T_DRAIN); // onProgress (progressReportDue: >= 64 KiB) / opcode 7 always
                break;
            case 2:
                // purgeQueuedResendForRangeLocked: exact (fileno,pos,len)
                for (auto it = mResend.begin(); it != mResend.end();)
                {
                    if (it->fileno == chunk.fileno && it->pos == chunk.pos && it->len == chunk.len)
                    {
                        it = mResend.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
                break;
            case 3:
            {
                Chunk retry = chunk;
                ++retry.retry;
                retry.origin = O_CRC_REQUEUE;
                if (retry.retry > 10)
                {
                    failAttempt("crc-cap");
                    return;
                }
                mResend.push_back(retry);
                break;
            }
            case 4:
                // applyInFlightLocked: apply every in-flight MAC of the file on every conn.
                for (auto& c: mConns)
                {
                    for (auto it = c.inflight.begin(); it != c.inflight.end();)
                    {
                        if (it->c.fileno == r.fileno)
                        {
                            queueMacs(*it);
                            it = c.inflight.erase(it);
                        }
                        else
                        {
                            ++it;
                        }
                    }
                }
                mUf->uploadCompleted(nullptr, 0);
                post(T_COMPLETE);
                mCompletionPending = true;
                break;
            default:
                break;
        }
    }

    // WsPool::retryChunksOnTheWireLocked.
    void closeConn(Conn& conn)
    {
        for (auto& f: conn.inflight)
        {
            if (f.c.len > 0 && mUf && mUf->fileno() == f.c.fileno &&
                mUf->rangeFullyAcked(f.c.pos, f.c.pos + f.c.len))
            {
                continue;
            }
            Chunk c = f.c;
            c.origin = O_CLOSE_REQUEUE;
            mResend.push_back(c);
        }
        conn = Conn{};
    }

    bool fileHasPoolWork() const
    {
        for (const auto& c: mResend)
        {
            if (c.fileno == mUf->fileno())
            {
                return true;
            }
        }
        for (const auto& conn: mConns)
        {
            for (const auto& f: conn.inflight)
            {
                if (f.c.fileno == mUf->fileno())
                {
                    return true;
                }
            }
        }
        return false;
    }

    // WsPoolMgr::checkPools tail-completion + silent-byte-shortfall watchdogs
    // (ws_pool_mgr.cpp:~660-880). One tick arms, the next fires (the window).
    void watchdog()
    {
        if (!engineActive() || mCompletionPending)
        {
            return;
        }
        const bool busy = fileHasPoolWork();
        const bool tail = mUf->completionWedgeCandidateLocked() && !busy;
        if (!tail)
        {
            mTailArmed = false;
        }
        else if (!mTailArmed)
        {
            mTailArmed = true;
        }
        else
        {
            mTailArmed = false;
            bump(gPage->tailFires);
            failAttempt("tail-watchdog");
            return;
        }
        const bool shortfall = mUf->silentByteShortfallCandidateLocked() && !busy;
        if (!shortfall)
        {
            mShortfallArmed = false;
            return;
        }
        if (!mShortfallArmed)
        {
            mShortfallArmed = true;
            return;
        }
        mShortfallArmed = false;
        bump(gPage->shortfallFires);
        ++mShortfallFiresThisAttempt;
        std::vector<::mega::ws::WsChunk> gaps;
        const auto n = mUf->collectUnackedGapChunks(gaps);
        if (mTrace)
        {
            std::cout << "    shortfall fire: re-queued " << n << " " << stateLine() << std::endl;
        }
        if (!n)
        {
            failAttempt("shortfall-fallback");
            return;
        }
        for (const auto& g: gaps)
        {
            mResend.push_back(Chunk{g.pos, g.len, g.fileno, 0u, O_GAP_REQUEUE});
        }
    }

    // markFailedForRetry/uploadFailed + onFail -> posted Transfer::failed.
    void failAttempt(const char* why)
    {
        if (mTrace)
        {
            std::cout << "    fail attempt: " << why << std::endl;
        }
        for (auto& c: mConns)
        {
            for (auto it = c.inflight.begin(); it != c.inflight.end();)
            {
                it = (it->c.fileno == mUf->fileno()) ? c.inflight.erase(it) : std::next(it);
            }
        }
        for (auto it = mResend.begin(); it != mResend.end();)
        {
            it = (it->fileno == mUf->fileno()) ? mResend.erase(it) : std::next(it);
        }
        mUf->markFailedForRetry(0);
        mProv.clear();
        mFailedWaiting = true;
        post(T_FAILED);
    }

    // ----- client thread --------------------------------------------------------------------
    void clientTask()
    {
        if (mTasks.empty())
        {
            return;
        }
        const Task t = mTasks.front();
        mTasks.pop_front();
        switch (t.kind)
        {
            case T_DRAIN:
                if (mUf && !mFailedWaiting)
                {
                    mergeDrained();
                }
                commit(); // transfercacheadd
                break;
            case T_SET_URL:
                // onStart (megaclient_wsupload.cpp): getSessionUrl is read when the task
                // runs; a different non-empty URL on the transfer clears MACs/pos first.
                if (mUf && mStarted && !mFailedWaiting)
                {
                    const std::string url = slotUrl(mSlot.id);
                    if (!mT->ws_session_url.empty() && mT->ws_session_url != url)
                    {
                        mT->chunkmacs.clear();
                        mCoveredPrev = 0;
                        mAfterStorageRed = false;
                        mT->pos = 0;
                        mT->setProgresscompleted(0);
                    }
                    mT->ws_session_url = url;
                }
                commit();
                break;
            case T_CLEAR_INVALIDATE:
            {
                // The posted clear (wsupload_engine.cpp) skips when the transfer moved to a
                // new URL.
                const std::string url = slotUrl(t.url);
                if (!mT->ws_session_url.empty() && mT->ws_session_url != url)
                {
                    break;
                }
                mT->ws_session_url.clear();
                mT->chunkmacs.clear();
                mCoveredPrev = 0;
                mAfterStorageRed = false;
                mT->pos = 0;
                mT->setProgresscompleted(0);
                commit();
                break;
            }
            case T_FAILED:
                // Transfer::failed (transfer.cpp:~600): MACs, pos, URL, fileno cleared; the
                // engine re-enqueues the transfer for a whole-file retry on a fresh slot.
                bump(gPage->fullRetries);
                mT->chunkmacs.clear();
                mCoveredPrev = 0;
                mAfterStorageRed = false;
                mT->pos = 0;
                mT->setProgresscompleted(0);
                if (gGateOff)
                {
                    // No gate: URL + fileno kept, so the retry re-enters the SAME slot at byte 0
                    // (WsUploadFile resume ctor with t.pos = 0, or the unpinned pool under the
                    // same fileno).
                    resetConns();
                    mTasks.clear();
                    mCompletionPending = false;
                    restartOnSameSlot();
                    commit();
                    break;
                }
                newServerSlot();
                mSlotOfFileno = mSlot.id;
                resetConns();
                mTasks.clear();
                mCompletionPending = false;
                startFreshAttempt();
                commit();
                break;
            case T_COMPLETE:
                complete();
                break;
            case T_RED_RELEASE:
                // Storage quota released: the engine re-picks the file (retryUntil reached).
                // Transfer::chunkmacs were never cleared on this path.
                mFailedWaiting = false;
                mStarted = false;
                break;
            case T_FAILED_INPLACE:
                // Transfer::failed(API_EOVERQUOTA) with the file still tracked by the engine:
                // MACs/pos cleared, URL + fileno (the slot) kept.
                mT->chunkmacs.clear();
                mCoveredPrev = 0;
                mAfterStorageRed = false;
                mT->pos = 0;
                mT->setProgresscompleted(0);
                mFailedWaiting = false; // the retry deadline passes; the pool picks it again
                mStarted = false;
                commit();
                break;
        }
    }

    // WS completion on the client thread (megaclient_wsupload.cpp): merge, SDK-6795 coverage
    // gate, node key.
    void complete()
    {
        mCompletionPending = false;
        mergeDrained();
        if (gPage->sig[0])
        {
            return;
        }
        gPage->phase = PH_COMPLETE;
        const auto cov = mT->chunkmacs.coverage(mT->size);
        if (gGateOff)
        {
            // No coverage gate: the node key is built from whatever the map holds.
            const int64_t meta = mT->chunkmacs.macsmac(&mCipher);
            gPage->phase = PH_MODEL;
            if (meta != mRef.metaMac)
            {
                std::ostringstream d;
                d << "node key built with a wrong meta-MAC (no gate); coverageMissing="
                  << cov.missing << " " << stateLine() << " lastMerge={" << gPage->mergeCtx << "}";
                // coverage-missing: the SDK-6795 class (the coverage gate refuses it);
                // coverage-full: gate-blind, the fold class.
                setSig(cov.missing ? "NODEKEY_WRONG_METAMAC_NO_GATE coverage-missing" :
                                     "NODEKEY_WRONG_METAMAC_NO_GATE coverage-full",
                       d.str());
                return;
            }
            bump(gPage->completed);
            mDone = true;
            return;
        }
        if (cov.missing)
        {
            bump(gPage->gateRefusals);
            if (mTrace)
            {
                std::cout << "    gate refusal: missing=" << cov.missing << std::endl;
            }
            gPage->phase = PH_MODEL;
            mFailedWaiting = true;
            post(T_FAILED);
            return;
        }
        const int64_t meta = mT->chunkmacs.macsmac(&mCipher);
        gPage->phase = PH_MODEL;
        if (meta != mRef.metaMac)
        {
            std::ostringstream d;
            d << "node key built with a wrong meta-MAC; coverage gate passed. " << stateLine()
              << " lastMerge={" << gPage->mergeCtx << "}";
            setSig("NODEKEY_WRONG_METAMAC_GATE_BLIND", d.str());
            return;
        }
        bump(gPage->completed);
        mDone = true;
    }

    // App restart: the engine, connections, posted tasks and queued MACs are gone; the transfer
    // comes back from the cache (Transfer::unserialize: chunkmacs + calcprogress) and the WS
    // engine resumes on the saved session URL (the WsUploadFile resume constructor).
    void restart()
    {
        bump(gPage->restarts);
        mTasks.clear();
        resetConns();
        mCompletionPending = false;
        mFailedWaiting = false;
        gPage->phase = PH_RESTORE;
        chunkmac_map restored;
        const char* ptr = mCommitted.data();
        if (!restored.unserialize(ptr, mCommitted.data() + mCommitted.size()))
        {
            setSig("RESTORE_UNSERIALIZE_FAILED", stateLine());
            return;
        }
        m_off_t completed = 0;
        restored.calcprogress(mT->size, mT->pos, completed);
        mT->chunkmacs = restored;
        mCoveredPrev = 0;
        mT->setProgresscompleted(completed);
        mT->ws_session_url = mCommittedUrl;
        mT->ws_fileno = mCommittedFileno;
        gPage->phase = PH_MODEL;
        checkMap("after-restore");
        if (mT->ws_session_url.empty())
        {
            // No resumable slot: a new slot, upload from head 0 with the restored MAC map.
            newServerSlot();
            mSlotOfFileno = mSlot.id;
            startFreshAttemptKeepMap();
            return;
        }
        const uint32_t id =
            static_cast<uint32_t>(std::stoul(mT->ws_session_url.substr(slotUrl(0).size() - 1)));
        switchToSlot(id);
        if (gServerForgetsPrefixOnResume)
        {
            bool forgot = false;
            for (auto it = mSlot.held.begin(); it != mSlot.held.end();)
            {
                forgot |= *it < mT->pos;
                it = (*it < mT->pos) ? mSlot.held.erase(it) : std::next(it);
            }
            // A slot that forgot nothing stays complete. Resetting `completed` unconditionally
            // leaves a slot with every chunk + EOF held that never completes (every re-send is
            // answered with opcode 2): a model artefact, not server behaviour.
            if (forgot || !gKeepCompleteWhenNothingForgotten)
            {
                mSlot.completed = false;
            }
        }
        ++mAttempt;
        mResumedAttempt = true;
        mUf = std::make_unique<::mega::ws::WsUploadFile>(mClient, *mT, mT->ws_fileno);
        mProv.clear();
        mStarted = false;
        mShortfallArmed = mTailArmed = false;
        mShortfallFiresThisAttempt = 0;
        if (mInvalidatedSlots.count(id))
        {
            // The pinned URL is already dead: the resumed attempt is invalidated at once.
            mStarted = true;
            invalidate();
        }
    }

    // Gate off: whole-file retry on the slot the URL / fileno name.
    void restartOnSameSlot()
    {
        ++mAttempt;
        mResumedAttempt = !mT->ws_session_url.empty();
        mUf = std::make_unique<::mega::ws::WsUploadFile>(mClient, *mT, mT->ws_fileno);
        mProv.clear();
        mStarted = false;
        mShortfallArmed = mTailArmed = false;
        mShortfallFiresThisAttempt = 0;
        mFailedWaiting = false;
    }

    void startFreshAttemptKeepMap()
    {
        mT->ws_fileno = ++mFilenoSeq;
        ++mAttempt;
        mResumedAttempt = false;
        mUf = std::make_unique<::mega::ws::WsUploadFile>(mClient, *mT, mT->ws_fileno);
        mProv.clear();
        mStarted = false;
        mShortfallArmed = mTailArmed = false;
        mShortfallFiresThisAttempt = 0;
    }

    // invalidatePinnedSessionUrl (wsupload_engine.cpp): only for a resumed (pinned)
    // attempt. The engine restarts the attempt at once (head 0, acked set and queued MACs
    // cleared, pinned pool retired); the transfer's MAC map is cleared by a posted task.
    void invalidate()
    {
        if (!engineActive() || !mResumedAttempt)
        {
            return;
        }
        bump(gPage->invalidates);
        const uint32_t oldUrl = mSlot.id;
        mInvalidatedSlots.insert(oldUrl);
        mUf->clearSessionUrlHintAndRestart();
        mProv.clear();
        resetConns();
        newServerSlot();
        mSlotOfFileno = mSlot.id;
        mResumedAttempt = false;
        mStarted = false;
        post(T_CLEAR_INVALIDATE, oldUrl);
    }

    // UploadEngine::Impl::markFailed -> markFailedForRetry:
    // resetAttemptState only; no purgeFileLocked, so in-flight and queued resends of the old
    // attempt survive and keep the same fileno.
    void overquota()
    {
        if (!engineActive() || mCompletionPending)
        {
            return;
        }
        bump(gPage->overquotas);
        mUf->markFailedForRetry(0);
        mProv.clear();
        mShortfallArmed = mTailArmed = false;
        mShortfallFiresThisAttempt = 0;
        ++mAttempt;
        mFailedWaiting = true;
        post(T_FAILED_INPLACE);
    }

    // wsActivateOverquotaForTransfer (megaclient_wsupload.cpp): markFailed(NEVER) on
    // the engine (resetAttemptState: head 0, acked set and queued MACs cleared; no purge), state
    // RETRYING, no Transfer::failed: the transfer keeps its (folded) chunk MACs.
    void storageRed()
    {
        if (!engineActive() || mCompletionPending)
        {
            return;
        }
        bump(gPage->storageReds);
        mUf->markFailedForRetry(0);
        mProv.clear();
        mShortfallArmed = mTailArmed = false;
        mShortfallFiresThisAttempt = 0;
        ++mAttempt;
        mFailedWaiting = true;
        mAfterStorageRed = true;
        post(T_RED_RELEASE);
    }

    void fairRound()
    {
        while (!mTasks.empty() && !mDone && !gPage->sig[0])
        {
            clientTask();
        }
        if (mDone || gPage->sig[0])
        {
            return;
        }
        for (auto& c: mConns)
        {
            for (int i = 0; i < mP.depth; ++i)
            {
                send(c);
            }
        }
        for (auto& c: mConns)
        {
            for (size_t i = 0; i < c.inflight.size(); ++i)
            {
                serverRecv(c);
            }
            while (!c.responses.empty() && !mDone)
            {
                const Response r = c.responses.front();
                c.responses.pop_front();
                deliver(c, r);
            }
        }
        watchdog();
    }

    void apply(const Ev& ev)
    {
        Conn& conn = mConns[ev.a % mConns.size()];
        if (mTrace)
        {
            std::cout << "  " << opName(ev.op) << " a=" << ev.a % mConns.size() << " b=" << ev.b
                      << std::endl;
        }
        switch (ev.op)
        {
            case OP_SEND:
                send(conn);
                break;
            case OP_SRV_RECV:
                serverRecv(conn);
                break;
            case OP_DELIVER:
                if (!conn.responses.empty())
                {
                    const Response r = conn.responses.front();
                    conn.responses.pop_front();
                    deliver(conn, r);
                }
                break;
            case OP_DELIVER_ANY:
                if (!conn.responses.empty())
                {
                    const size_t i = ev.b % conn.responses.size();
                    const Response r = conn.responses[i];
                    conn.responses.erase(conn.responses.begin() + static_cast<std::ptrdiff_t>(i));
                    deliver(conn, r);
                }
                break;
            case OP_DUP_DELIVER:
                if (!conn.responses.empty() && conn.responses.front().event != 4)
                {
                    deliver(conn, conn.responses.front());
                }
                break;
            case OP_CRC_NEXT:
                conn.crcNext = true;
                break;
            case OP_CLOSE_CONN:
                closeConn(conn);
                break;
            case OP_CLIENT_TASK:
                clientTask();
                break;
            case OP_WATCHDOG:
                watchdog();
                break;
            case OP_RESTART:
                restart();
                break;
            case OP_INVALIDATE:
                invalidate();
                break;
            case OP_OVERQUOTA:
                overquota();
                break;
            case OP_STORAGE_RED:
                storageRed();
                break;
            default:
                break;
        }
    }

    ::mega::MegaClient& mClient;
    const Params& mP;
    bool mTrace;
    SymmCipher mCipher;
    Reference mRef;
    std::unique_ptr<::mega::File> mFile;
    std::unique_ptr<::mega::Transfer> mT;
    std::unique_ptr<::mega::ws::WsUploadFile> mUf;
    std::vector<Conn> mConns;
    std::deque<Chunk> mResend;
    std::deque<Task> mTasks;
    std::vector<QueuedProvenance> mProv;
    ServerSlot mSlot;
    std::map<uint32_t, ServerSlot> mOldSlots;
    std::set<uint32_t> mInvalidatedSlots;
    uint32_t mSlotSeq = 0;
    uint32_t mSlotOfFileno = 1;
    uint32_t mFilenoSeq = 100;
    uint32_t mAttempt = 0;
    bool mResumedAttempt = false;
    bool mAfterStorageRed = false;
    bool mStarted = false;
    bool mFailedWaiting = false;
    bool mCompletionPending = false;
    bool mDone = false;
    bool mShortfallArmed = false;
    bool mTailArmed = false;
    int mShortfallFiresThisAttempt = 0;
    size_t mCoveredPrev = 0;
    long mOrphans = 0;
    std::string mCommitted;
    std::string mCommittedUrl;
    uint32_t mCommittedFileno = 0;
};

// ---------------------------------------------------------------------------------------------
// Generation
// ---------------------------------------------------------------------------------------------
Params generate(const uint64_t seed, const m_off_t maxSize)
{
    std::mt19937_64 rng(seed * 0x9E3779B97F4A7C15ULL + 12345);
    auto uni = [&](double lo, double hi)
    {
        return std::uniform_real_distribution<double>(lo, hi)(rng);
    };
    auto pick = [&](std::initializer_list<double> v)
    {
        auto it = v.begin();
        std::advance(it, static_cast<long>(rng() % v.size()));
        return *it;
    };
    Params p;
    p.seed = seed;
    const int cls = static_cast<int>(rng() % 100);
    m_off_t s;
    if (cls < 30)
    {
        s = static_cast<m_off_t>(uni(50, static_cast<double>(maxSize / kMiB)) * kMiB);
    }
    else if (cls < 45)
    {
        s = static_cast<m_off_t>(uni(96, 112) * kMiB);
    }
    else if (cls < 55)
    {
        s = static_cast<m_off_t>(uni(97, 100) * kMiB); // fold starts above 97.5 MiB (102 chunks)
    }
    else if (cls < 70)
    {
        s = static_cast<m_off_t>(uni(100, 140) * kMiB);
    }
    else if (cls < 80)
    {
        s = (4 * kMiB + kMiB / 2) + static_cast<m_off_t>(rng() % 250) * kMiB; // on the lattice
    }
    else if (cls < 90)
    {
        s = static_cast<m_off_t>(uni(1, 50) * kMiB);
    }
    else
    {
        s = static_cast<m_off_t>(uni(150, static_cast<double>(maxSize / kMiB)) * kMiB);
    }
    if (cls < 80 && cls >= 70)
    {
        // keep on lattice
    }
    else
    {
        s += static_cast<m_off_t>(rng() % 4096);
    }
    p.size = std::max<m_off_t>(1, std::min<m_off_t>(s, maxSize));
    p.conns = 1 + static_cast<int>(rng() % 8);
    p.depth = 1 + static_cast<int>(rng() % 8);

    const double pClose = pick({0.0, 0.003, 0.01, 0.03});
    const double pCrc = pick({0.0, 0.002, 0.01});
    const double pDup = pick({0.0, 0.01});
    const double pOoo = pick({0.0, 0.05, 0.2});
    const double pRestart = pick({0.0, 0.0, 0.0008, 0.002, 0.005});
    const double pInval = pick({0.0, 0.0, 0.002});
    const double pOverquota = pick({0.0, 0.0, 0.0, 0.001});
    const double pRed = pick({0.0, 0.0, 0.0, 0.001});
    const double pWatch = pick({0.002, 0.01, 0.03});
    const double pClient = pick({0.05, 0.15, 0.4});

    size_t chunks = 0;
    for (m_off_t q = 0; q < p.size; q = ChunkedHash::chunkceil(q, p.size))
    {
        ++chunks;
    }
    const size_t len = chunks * (4 + rng() % 8) + 50;
    p.events.reserve(len);
    for (size_t i = 0; i < len; ++i)
    {
        const double r = uni(0, 1);
        double acc = 0;
        uint8_t op;
        if (r < (acc += pClose))
            op = OP_CLOSE_CONN;
        else if (r < (acc += pCrc))
            op = OP_CRC_NEXT;
        else if (r < (acc += pDup))
            op = OP_DUP_DELIVER;
        else if (r < (acc += pOoo))
            op = OP_DELIVER_ANY;
        else if (r < (acc += pRestart))
            op = OP_RESTART;
        else if (r < (acc += pInval))
            op = OP_INVALIDATE;
        else if (r < (acc += pOverquota))
            op = OP_OVERQUOTA;
        else if (r < (acc += pRed))
            op = OP_STORAGE_RED;
        else if (r < (acc += pWatch))
            op = OP_WATCHDOG;
        else if (r < (acc += pClient))
            op = OP_CLIENT_TASK;
        else
        {
            const int k = static_cast<int>(rng() % 3);
            op = k == 0 ? OP_SEND : (k == 1 ? OP_SRV_RECV : OP_DELIVER);
        }
        p.events.push_back(Ev{op, static_cast<uint16_t>(rng()), static_cast<uint16_t>(rng())});
    }
    return p;
}

std::string serializeParams(const Params& p)
{
    std::ostringstream o;
    o << "seed " << p.seed << "\nsize " << p.size << "\nconns " << p.conns << "\ndepth " << p.depth
      << "\nevents " << p.events.size() << "\n";
    for (const auto& e: p.events)
    {
        o << static_cast<int>(e.op) << " " << e.a << " " << e.b << "\n";
    }
    return o.str();
}

bool parseParams(const std::string& path, Params& p)
{
    std::ifstream in(path);
    std::string k;
    size_t n = 0;
    if (!(in >> k >> p.seed >> k >> p.size >> k >> p.conns >> k >> p.depth >> k >> n))
    {
        return false;
    }
    for (size_t i = 0; i < n; ++i)
    {
        int op, a, b;
        in >> op >> a >> b;
        p.events.push_back(
            Ev{static_cast<uint8_t>(op), static_cast<uint16_t>(a), static_cast<uint16_t>(b)});
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Fork harness
// ---------------------------------------------------------------------------------------------
struct Outcome
{
    std::string sig; // empty = pass
    std::string detail;
    long merges = 0, gate = 0, shortfall = 0, tail = 0, restarts = 0, inval = 0, retries = 0,
         overquota = 0, red = 0, stateLost = 0, belowFold = 0;
    bool fold = false;
};

// Default campaign (see the file header): about 10 s in an NDEBUG build and in a debug build,
// which is about twice as slow per sequence. Longer campaigns go through MAC_FUZZ_SEQS.
#ifdef NDEBUG
constexpr long kDefaultSequences = 600;
#else
constexpr long kDefaultSequences = 300;
#endif
// Per-sequence CPU-time limit. A sequence takes tens of milliseconds of CPU.
constexpr long kDefaultTimeoutSec = 10;
// Wall-time limit for a child that blocks without using CPU.
constexpr long kWallBackstopSec = 120;
// Total wall-time budget of a campaign, shrinks included, for each kDefaultSequences sequences:
// ten times the default campaign in a debug build. Children that block without using CPU cost up
// to kWallBackstopSec each, so a campaign where they are common ends here and fails.
constexpr long kWallBudgetSec = 100;
// Outcome of a sequence that the wall-time budget stopped, or did not let start.
constexpr const char* kBudgetSig = "WALL_BUDGET_EXCEEDED";
// Engagement floor of the default campaign: re-acks at or below the condensed key that reached the
// merge. Measured with the default seeds: 240 for 600 sequences, 88 for 300. The floor is half of
// that, so a model change that loses most of them fails while small drifts do not.
#ifdef NDEBUG
constexpr long kMinBelowFoldReacks = 120;
#else
constexpr long kMinBelowFoldReacks = 44;
#endif

int gTimeoutSec = static_cast<int>(kDefaultTimeoutSec);
// End of the campaign's wall-time budget.
std::chrono::steady_clock::time_point gDeadline = std::chrono::steady_clock::time_point::max();
// Children killed after kWallBackstopSec (blocked without using CPU), in the campaign and shrinks.
long gBlockedChildren = 0;

Outcome classify(Outcome o, int status);

Outcome runIsolated(::mega::MegaClient& client, const Params& p, bool trace = false)
{
    if (std::chrono::steady_clock::now() >= gDeadline)
    {
        Outcome notStarted;
        notStarted.sig = kBudgetSig;
        notStarted.detail = "not started: the wall-time budget is spent";
        return notStarted;
    }
    std::memset(gPage, 0, sizeof(SharedPage));
    std::fflush(stdout);
    std::cout.flush();
    const pid_t pid = fork();
    if (pid < 0)
    {
        Outcome failed;
        failed.sig = "FORK_FAILED";
        failed.detail = std::string("fork: ") + std::strerror(errno);
        return failed;
    }
    if (pid == 0)
    {
        // child
        signal(SIGPROF, SIG_DFL);
        itimerval tv{};
        tv.it_value.tv_sec = gTimeoutSec;
        setitimer(ITIMER_PROF, &tv, nullptr);
        gPage->phase = PH_MODEL;
        {
            Sim sim(client, p, trace);
            sim.run();
        }
        std::cout.flush();
        _exit(gPage->sig[0] ? 1 : 0);
    }
    int status = 0;
    bool wallBackstop = false;
    bool overBudget = false;
    const auto started = std::chrono::steady_clock::now();
    while (waitpid(pid, &status, WNOHANG) == 0)
    {
        const auto now = std::chrono::steady_clock::now();
        wallBackstop = now - started > std::chrono::seconds(kWallBackstopSec);
        overBudget = now >= gDeadline;
        if (wallBackstop || overBudget)
        {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            break;
        }
        usleep(200);
    }
    Outcome o;
    o.merges = gPage->merges;
    o.gate = gPage->gateRefusals;
    o.shortfall = gPage->shortfallFires;
    o.tail = gPage->tailFires;
    o.restarts = gPage->restarts;
    o.inval = gPage->invalidates;
    o.retries = gPage->fullRetries;
    o.fold = gPage->foldEngaged != 0;
    o.overquota = gPage->overquotas;
    o.red = gPage->storageReds;
    o.stateLost = gPage->stateLost;
    o.belowFold = gPage->belowFoldReacks;
    if (wallBackstop)
    {
        ++gBlockedChildren;
        o.sig = "HANG_WALL_BACKSTOP";
        o.detail = "no exit after " + std::to_string(kWallBackstopSec) +
                   " s of wall time: step=" + std::to_string(gPage->step) +
                   " op=" + opName(gPage->op) + " phase=" + std::to_string(gPage->phase);
        return o;
    }
    if (overBudget)
    {
        o.sig = kBudgetSig;
        o.detail =
            "killed when the wall-time budget was spent: step=" + std::to_string(gPage->step) +
            " op=" + opName(gPage->op) + " phase=" + std::to_string(gPage->phase);
        return o;
    }
    o = classify(o, status);
    if (gPage->violation[0])
    {
        // The first invariant violation names the route; the outcome says what it led to.
        o.detail = std::string(gPage->violationDetail) + " || outcome: " +
                   (o.sig.empty() ? std::string("healed (completed with the reference meta-MAC)") :
                                    o.sig + " " + o.detail);
        o.sig = std::string(gPage->violation) + " -> " + (o.sig.empty() ? "HEALED" : o.sig);
    }
    return o;
}

Outcome classify(Outcome o, const int status)
{
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
    {
        return o;
    }
    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGPROF)
    {
        std::string ctx = gPage->mergeCtx;
        if (gPage->phase == PH_MERGE)
        {
            // classify from the descriptor written before the merge
            const bool zero = ctx.find("hasZero=1") != std::string::npos;
            const bool below = ctx.find("belowFold=0") == std::string::npos;
            const bool atFold = ctx.find("atFold=1") != std::string::npos;
            std::string s = "HANG_MERGE";
            s += below ?
                     (zero ? "_BELOW_FOLD_WITH_CHUNK0" : (atFold ? "_AT_FOLD" : "_BELOW_FOLD")) :
                     "_NO_NEW_BELOW_FOLD_KEY";
            o.sig = s;
        }
        else
        {
            o.sig = std::string("HANG_PHASE_") + std::to_string(gPage->phase);
        }
        o.detail = "step=" + std::to_string(gPage->step) + " op=" + opName(gPage->op) + " merge={" +
                   ctx + "}";
        return o;
    }
    if (WIFSIGNALED(status))
    {
        o.sig = std::string("CRASH_SIGNAL_") + std::to_string(WTERMSIG(status));
        o.detail = "step=" + std::to_string(gPage->step) + " op=" + opName(gPage->op) +
                   " phase=" + std::to_string(gPage->phase) + " merge={" + gPage->mergeCtx + "}";
        return o;
    }
    o.sig = gPage->sig;
    o.detail = gPage->detail;
    if (o.sig.empty())
    {
        o.sig = "EXIT_" + std::to_string(WEXITSTATUS(status));
    }
    return o;
}

// Signature refinement: the via/origin of the offending keys distinguishes routes.
std::string fullSig(const Outcome& o)
{
    std::string s = o.sig;
    if (s.find("LIVELOCK") != std::string::npos && o.detail.find("resumed=1") != std::string::npos)
    {
        s += " resumed";
    }
    const auto pos = o.detail.find("belowFoldOrigins=");
    if (pos != std::string::npos &&
        (s.find("HANG") != std::string::npos || s.rfind("STATE", 0) == 0 ||
         s.find("NODEKEY") != std::string::npos))
    {
        auto end = o.detail.find_first_of("} ", pos);
        std::string via = o.detail.substr(pos + 17, end - pos - 17);
        if (!via.empty())
        {
            s += " via=" + via;
        }
        if (o.detail.find("resumed=1") != std::string::npos)
        {
            s += " resumed";
        }
        if (o.detail.find("pendingInvalidateClear=1") != std::string::npos)
        {
            s += " post-invalidate-before-clear";
        }
        if (o.detail.find("afterStorageRed=1") != std::string::npos)
        {
            s += " after-storage-red";
        }
    }
    return s;
}

bool isPlainOp(uint8_t op)
{
    return op == OP_SEND || op == OP_SRV_RECV || op == OP_DELIVER || op == OP_CLIENT_TASK;
}

// Shrink, keeping the same full signature: (1) shortest prefix (the fair phase finishes the
// upload), (2) drop fault events one by one, (3) ddmin over what is left.
Params shrink(::mega::MegaClient& client, const Params& p, const std::string& sig, int budget)
{
    int runs = 0;
    auto same = [&](const Params& c)
    {
        ++runs;
        const auto o = runIsolated(client, c);
        if (o.sig == kBudgetSig)
        {
            runs = budget; // the campaign's wall-time budget is spent: stop shrinking
            return false;
        }
        return fullSig(o) == sig;
    };
    Params best = p;
    // (1) prefix: binary search on the length, then verify.
    {
        size_t lo = 0, hi = best.events.size();
        while (lo < hi && runs < budget)
        {
            const size_t mid = (lo + hi) / 2;
            Params c = best;
            c.events.resize(mid);
            if (same(c))
                hi = mid;
            else
                lo = mid + 1;
        }
        Params c = best;
        c.events.resize(hi);
        if (hi < best.events.size() && same(c))
            best = c;
    }
    // (2) faults one by one (from the end).
    for (size_t i = best.events.size(); i-- > 0 && runs < budget;)
    {
        if (isPlainOp(best.events[i].op))
            continue;
        Params c = best;
        c.events.erase(c.events.begin() + static_cast<std::ptrdiff_t>(i));
        if (same(c))
            best = c;
    }
    // (3) ddmin.
    size_t n = 2;
    while (best.events.size() >= 2 && runs < budget)
    {
        const size_t chunk = std::max<size_t>(1, best.events.size() / n);
        bool reduced = false;
        for (size_t start = 0; start < best.events.size() && runs < budget; start += chunk)
        {
            Params c = best;
            c.events.erase(c.events.begin() + static_cast<std::ptrdiff_t>(start),
                           c.events.begin() + static_cast<std::ptrdiff_t>(
                                                  std::min(best.events.size(), start + chunk)));
            if (same(c))
            {
                best = c;
                n = std::max<size_t>(n - 1, 2);
                reduced = true;
                break;
            }
        }
        if (!reduced)
        {
            if (chunk == 1)
                break;
            n = std::min(best.events.size(), n * 2);
        }
    }
    return best;
}

std::string faultSummary(const Params& p)
{
    std::ostringstream o;
    size_t plain = 0;
    for (size_t i = 0; i < p.events.size(); ++i)
    {
        if (isPlainOp(p.events[i].op))
        {
            ++plain;
            continue;
        }
        o << "#" << i << ":" << opName(p.events[i].op) << "(conn " << p.events[i].a % p.conns
          << ") ";
    }
    o << "+" << plain << " plain";
    return o.str();
}

long envLong(const char* name, long def)
{
    const char* v = std::getenv(name);
    return v && *v ? std::strtol(v, nullptr, 10) : def;
}

} // namespace

TEST(MacModelFuzz, Campaign)
{
    gPage = static_cast<SharedPage*>(mmap(nullptr,
                                          sizeof(SharedPage),
                                          PROT_READ | PROT_WRITE,
                                          MAP_SHARED | MAP_ANONYMOUS,
                                          -1,
                                          0));
    ASSERT_NE(gPage, MAP_FAILED);
    const m_off_t maxSize = envLong("MAC_FUZZ_MAX_MIB", 300) * kMiB;
    gTimeoutSec = static_cast<int>(envLong("MAC_FUZZ_TIMEOUT", kDefaultTimeoutSec));
    gServerForgetsPrefixOnResume = envLong("MAC_FUZZ_SERVER_FORGETS", 0) != 0;
    gServerCompleteReanswers = envLong("MAC_FUZZ_SERVER_COMPLETE_REANSWERS", 1) != 0;
    gGateOff = envLong("MAC_FUZZ_GATE_OFF", 0) != 0;
    gKeepCompleteWhenNothingForgotten = envLong("MAC_FUZZ_FORGET_RESETS_COMPLETE", 0) == 0;
    gOvercreditRetry = envLong("MAC_FUZZ_OVERCREDIT_RETRY", 1) != 0;
    gDeadline = std::chrono::steady_clock::time_point::max();
    gBlockedChildren = 0;
    std::cout << "[MacFuzz] MODEL serverForgets=" << gServerForgetsPrefixOnResume
              << " completeReanswers=" << gServerCompleteReanswers << " gateOff=" << gGateOff
              << " overcreditRetry=" << gOvercreditRetry
              << " keepComplete=" << gKeepCompleteWhenNothingForgotten
#ifdef NDEBUG
              << " NDEBUG=1"
#else
              << " NDEBUG=0"
#endif
              << std::endl;
    cache().init(maxSize + 2 * kMiB);
    // The WS chunk table and the MAC lattice must agree (the fuzz relies on it).
    for (m_off_t q = 0; q < 8 * kMiB; q = ChunkedHash::chunkceil(q))
    {
        ASSERT_EQ(::mega::ws::chunkSizeAtPosition(q), ChunkedHash::chunkceil(q) - q) << q;
    }

    ::mega::MegaApp app;
    auto client = mt::makeClient(app);

    const char* replay = std::getenv("MAC_FUZZ_REPLAY");
    if (replay && *replay)
    {
        Params p;
        ASSERT_TRUE(parseParams(replay, p)) << replay;
        const auto o = runIsolated(*client, p, true);
        std::cout << "[MacFuzz] REPLAY " << replay << " -> "
                  << (o.sig.empty() ? "PASS" : fullSig(o)) << "\n[MacFuzz] detail: " << o.detail
                  << std::endl;
        return;
    }

    const long seqs = envLong("MAC_FUZZ_SEQS", kDefaultSequences);
    const long firstSeed = envLong("MAC_FUZZ_SEED", 1);
    const long seconds = envLong("MAC_FUZZ_SECONDS", 0);
    const bool doShrink = envLong("MAC_FUZZ_SHRINK", 1) != 0;
    const bool expectClean = envLong("MAC_FUZZ_EXPECT_CLEAN", 1) != 0;
    const char* outDir = std::getenv("MAC_FUZZ_OUT");
    // The default campaign is deterministic (fixed seeds, default model), so its engagement can be
    // checked against a floor.
    const bool defaultCampaign = seqs == kDefaultSequences && firstSeed == 1 && !seconds &&
                                 maxSize == 300 * kMiB && gServerCompleteReanswers &&
                                 gOvercreditRetry && !gServerForgetsPrefixOnResume && !gGateOff &&
                                 gKeepCompleteWhenNothingForgotten;
    // kWallBudgetSec for each kDefaultSequences sequences (rounded up), plus the time box.
    const long blocks = std::max(1L, (seqs + kDefaultSequences - 1) / kDefaultSequences);
    const long budgetSec = envLong("MAC_FUZZ_BUDGET_SEC", kWallBudgetSec * blocks + seconds);
    const auto t0 = std::chrono::steady_clock::now();
    if (budgetSec > 0)
    {
        gDeadline = t0 + std::chrono::seconds(budgetSec);
    }

    struct SigStat
    {
        long count = 0;
        std::vector<uint64_t> seeds;
        std::string detail;
    };

    std::map<std::string, SigStat> sigs;
    long run = 0, passed = 0, folded = 0, gate = 0, sf = 0, tail = 0, rs = 0, inv = 0, rt = 0,
         oq = 0, red = 0, stl = 0, belowFold = 0;
    bool overBudget = false;
    std::string budgetStop;
    for (long i = 0; i < seqs; ++i)
    {
        if (seconds && std::chrono::steady_clock::now() - t0 > std::chrono::seconds(seconds))
        {
            break;
        }
        const uint64_t seed = static_cast<uint64_t>(firstSeed + i);
        if (std::chrono::steady_clock::now() >= gDeadline)
        {
            overBudget = true;
            budgetStop = "before seed " + std::to_string(seed);
            break;
        }
        const Params p = generate(seed, maxSize);
        const auto o = runIsolated(*client, p);
        if (o.sig == "FORK_FAILED")
        {
            ADD_FAILURE() << "seed " << seed << ": " << o.detail;
            break;
        }
        if (o.sig == kBudgetSig)
        {
            overBudget = true;
            budgetStop = "seed " + std::to_string(seed) + " " + o.detail;
            break;
        }
        ++run;
        folded += o.fold;
        belowFold += o.belowFold;
        gate += o.gate;
        sf += o.shortfall;
        tail += o.tail;
        rs += o.restarts;
        inv += o.inval;
        oq += o.overquota;
        red += o.red;
        stl += o.stateLost;
        rt += o.retries;
        if (o.sig.empty())
        {
            ++passed;
            continue;
        }
        const std::string s = fullSig(o);
        auto& st = sigs[s];
        if (!st.count)
        {
            st.detail = o.detail;
            std::cout << "[MacFuzz] NEW SIGNATURE " << s << " seed=" << seed << " size=" << p.size
                      << " conns=" << p.conns << " depth=" << p.depth << "\n[MacFuzz]   "
                      << o.detail << std::endl;
            if (doShrink)
            {
                const Params m =
                    shrink(*client, p, s, static_cast<int>(envLong("MAC_FUZZ_SHRINK_BUDGET", 150)));
                const auto mo = runIsolated(*client, m);
                std::cout << "[MacFuzz]   shrunk " << p.events.size() << " -> " << m.events.size()
                          << " events; replay sig=" << fullSig(mo)
                          << "\n[MacFuzz]   minimal: " << faultSummary(m) << std::endl;
                if (outDir && *outDir)
                {
                    std::string name = s;
                    for (auto& ch: name)
                    {
                        if (!std::isalnum(static_cast<unsigned char>(ch)))
                            ch = '_';
                    }
                    std::ofstream(std::string(outDir) + "/repro_" + name + "_seed" +
                                  std::to_string(seed) + ".txt")
                        << serializeParams(m);
                }
            }
        }
        ++st.count;
        if (st.seeds.size() < 10)
        {
            st.seeds.push_back(seed);
        }
    }
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::cout << "[MacFuzz] SUMMARY sequences=" << run << " pass=" << passed
              << " fail=" << (run - passed) << " foldEngaged=" << folded
              << " distinctSignatures=" << sigs.size() << " gateRefusals=" << gate
              << " shortfallFires=" << sf << " tailFires=" << tail << " restarts=" << rs
              << " invalidates=" << inv << " overquotas=" << oq << " storageReds=" << red
              << " fullRetries=" << rt << " stateLostRetries=" << stl
              << " belowFoldReacks=" << belowFold << " wall=" << secs << "s" << std::endl;
    for (const auto& kv: sigs)
    {
        std::cout << "[MacFuzz] SIG " << kv.second.count << "x " << kv.first << " seeds=";
        for (auto s: kv.second.seeds)
        {
            std::cout << s << ",";
        }
        std::cout << "\n[MacFuzz]   e.g. " << kv.second.detail << std::endl;
    }
    if (expectClean)
    {
        EXPECT_TRUE(sigs.empty()) << sigs.size() << " failure signature(s); see [MacFuzz] lines";
    }
    if (overBudget)
    {
        ADD_FAILURE() << "the campaign exceeded its wall-time budget of " << budgetSec
                      << " s (MAC_FUZZ_BUDGET_SEC) after " << secs << " s: " << run << " of "
                      << seqs << " sequences run, " << gBlockedChildren
                      << " children blocked without using CPU (killed after " << kWallBackstopSec
                      << " s each); stopped at " << budgetStop;
    }
    else if (!seconds)
    {
        EXPECT_EQ(run, seqs) << "the campaign stopped early";
    }
    if (defaultCampaign && !overBudget)
    {
        EXPECT_GT(folded, 0) << "no sequence engaged the fold";
        EXPECT_GE(belowFold, kMinBelowFoldReacks)
            << "too few re-acks at or below the condensed key reached the merge";
    }
}

#endif // MEGA_USE_WSUPLOAD && __linux__
