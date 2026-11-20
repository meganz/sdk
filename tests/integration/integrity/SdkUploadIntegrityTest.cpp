/**
 * @file SdkUploadIntegrityTest.cpp
 * @brief Upload integrity core (SDK-6795): every upload made here must end with a node key whose
 * meta-MAC covers every chunk of the file.
 *
 * Strict on purpose. The apps keep the download-side gap tolerance for keys already stored; these
 * tests never rely on it. Each one compares the node's meta-MAC with the local file's, downloads
 * and hashes the file, and fails on any download gap match. A hash check alone cannot see a gap
 * key: the bytes on the server are intact. Random content gives every chunk a distinct MAC.
 *
 * - Triggers: the real paths that built gap keys before SDK-6795 (a lost completion recovered by
 *   the tail watchdog at 13/68/204 chunks, a corrupt completion token, a resume with acks still
 *   pending after the server holds every byte).
 * - Injected gaps: onUploadTokenChunkMacs drops chosen chunk MACs at the first upload token,
 *   the gap an incomplete merge leaves. The upload must notice, start again and end with a full
 *   key. Shapes: the S4 field file (chunks 0 and 12), one chunk at the start, middle or end, every
 *   chunk, a missing tail, holes plus a missing tail, the only chunk of a small file, a 1-byte last
 *   chunk, a large file missing most of its tail, a hole after the condensed prefix of a map with
 *   more than 101 entries, and random shapes.
 * - Background media upload: the app encrypts the file in portions; completing with a saved state
 *   that misses portions must be refused.
 * - Re-acks below the folded MAC prefix (SDK-6820): a 160 MiB upload is resumed after its chunk
 *   MACs were folded, and its re-sent chunks are acked again below the condensed entry. The SDK
 *   thread must never stall and the node's meta-MAC must be the file's.
 * - Storage red mid-upload (S4's open case): the account goes red while the upload is early, half
 *   way and near its end, then recovers. The file must end with a full key. Disabled until a
 *   separate fix: today such an upload never ends (see the test).
 * - A transfer cache written before SDK-6795 (HTTP builds): an upload restored with its token
 *   and a key built without some chunk MACs must upload again instead of creating the node.
 *
 * With MEGA_USE_WSUPLOAD every upload goes through the WS engine; in a build without it the same
 * injected-gap and background cells run through the HTTP upload (TransferSlot). The trigger and
 * storage-red cells drive the WS engine and exist in WS builds only. Every test needs the debug
 * test hooks and skips in hooks-off builds.
 */

#include "api_request_hook.h"
#include "integrity/headers/MetaMacCheck.h"
#include "integrity/headers/UploadIntegrityOracle.h"
#include "mega/scoped_helpers.h"
#include "mega/testhooks.h"
#include "mega/utils.h"
#include "megaapi.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"
#include "test.h"
#ifdef MEGA_USE_WSUPLOAD
#include "wsupload/headers/WsQuotaClientThread.h"
#include "wsupload/headers/WsUploadHelpers.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace mega::test::integrity
{

#ifdef MEGA_USE_WSUPLOAD
class SdkUploadIntegrityTest: public SdkWsUploadTest
{};
#else
class SdkUploadIntegrityTest: public SdkTest
{};
#endif

namespace
{

constexpr size_t kFieldFileSize = 9930566; // 13 chunks: the size of the S4 field file

MegaUploadOptions integrityUploadOptions()
{
    MegaUploadOptions options;
    options.mtime = MegaUploadOptions::INVALID_CUSTOM_MOD_TIME;
    return options;
}

// A random local file in the working directory, removed when the object goes.
class LocalUploadFile
{
public:
    LocalUploadFile(const char* prefix, size_t size):
        mName{std::string{prefix} + std::to_string(size) + "_" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin"}
    {
        sdk_test::createRandomFile(fs::path(mName), size);
        mPath = fs::absolute(u8path_compat(mName));
        mHash = sdk_test::hashFileHex(mPath);
    }

    ~LocalUploadFile()
    {
        std::error_code ignore;
        fs::remove(mPath, ignore);
    }

    LocalUploadFile(const LocalUploadFile&) = delete;
    LocalUploadFile& operator=(const LocalUploadFile&) = delete;

    const std::string& name() const
    {
        return mName;
    }

    const fs::path& path() const
    {
        return mPath;
    }

    const std::string& hash() const
    {
        return mHash;
    }

private:
    std::string mName;
    fs::path mPath;
    std::string mHash;
};

void removeNode(MegaApi& api, MegaNode* node)
{
    if (!node)
    {
        return;
    }
    RequestTracker rt(&api);
    api.remove(node, &rt);
    rt.waitForResult(60);
}

// Uploads into the root folder; nullptr (with a test failure) if it does not complete.
std::unique_ptr<MegaNode> uploadToRoot(MegaApi& api, const LocalUploadFile& file)
{
    std::unique_ptr<MegaNode> root{api.getRootNode()};
    EXPECT_TRUE(root) << "no root node";
    if (!root)
    {
        return nullptr;
    }
    TransferTracker ut(&api);
    auto uploadOptions = integrityUploadOptions();
    api.startUpload(file.name(), root.get(), nullptr, &uploadOptions, &ut);
    const auto result = ut.waitForResult(600);
    EXPECT_EQ(result, API_OK) << "upload of " << file.name() << " did not complete";
    if (result != API_OK)
    {
        return nullptr;
    }
    std::unique_ptr<MegaNode> node(api.getNodeByHandle(ut.resultNodeHandle));
    EXPECT_TRUE(node) << "uploaded node not found";
    return node;
}

#ifdef MEGA_USE_WSUPLOAD
// Drops the first completion frame; the tail-completion watchdog (or the silent-byte-shortfall
// watchdog, when the final ack travelled with the completion) then recovers the upload.
void runLostCompletionRetry(SdkTest& t, size_t fileSize)
{
    ScopedMacGapLogWatch watch;
    MegaApi& api = *t.megaApi[0];
    LocalUploadFile file("integrity_retry_", fileSize);

    auto cleanupTransfers = makeScopedDestructor(
        [&t]()
        {
            (void)t.synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsUploadDropCompletion = nullptr;
            globalMegaTestHooks.onWsTailCompletionRecovery = nullptr;
            globalMegaTestHooks.onWsSilentByteShortfallRecovery = nullptr;
            globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = nullptr;
        });

    // Heap-owned counters captured by value: a hook copy may outlive this frame on a worker.
    auto dropped = std::make_shared<std::atomic<int>>(0);
    auto tailRecoveries = std::make_shared<std::atomic<int>>(0);
    auto shortfallRecoveries = std::make_shared<std::atomic<int>>(0);
    {
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = [](dstime& window)
        {
            window = 50; // 5 s instead of the 60 s default
        };
        globalMegaTestHooks.onWsUploadDropCompletion = [dropped](std::uint32_t)
        {
            int expected = 0;
            return dropped->compare_exchange_strong(expected, 1);
        };
        globalMegaTestHooks.onWsTailCompletionRecovery =
            [tailRecoveries](std::uint32_t, ::mega::ws::WsPool*)
        {
            tailRecoveries->fetch_add(1);
        };
        globalMegaTestHooks.onWsSilentByteShortfallRecovery =
            [shortfallRecoveries](std::uint32_t, ::mega::ws::WsPool*)
        {
            shortfallRecoveries->fetch_add(1);
        };
    }

    auto node = uploadToRoot(api, file);
    ASSERT_TRUE(node);
    EXPECT_EQ(dropped->load(), 1) << "the completion frame was not dropped: repro did not engage";
    EXPECT_GE(tailRecoveries->load() + shortfallRecoveries->load(), 1)
        << "no watchdog recovered the lost completion";

    std::ostringstream summary;
    summary << "cell=LostCompletionRetry size=" << fileSize
            << " tailRecoveries=" << tailRecoveries->load()
            << " shortfallRecoveries=" << shortfallRecoveries->load();
    expectFullMetaMac(api, node.get(), file.path(), file.hash(), watch, summary.str());
    removeNode(api, node.get());
}
#endif

// At the first upload token, drops the MACs of `dropChunks` (chunk indexes): the gap an
// incomplete merge leaves. The upload must notice it (the token gate logs "Upload token with ...
// chunk MACs"), start again, and end with a key over every chunk.
void runInjectedGap(SdkTest& t,
                    size_t fileSize,
                    const std::set<size_t>& dropChunks,
                    const char* shape,
                    int tokensToBreak = 1)
{
    ScopedMacGapLogWatch watch;
    MegaApi& api = *t.megaApi[0];
    LocalUploadFile file("integrity_gap_", fileSize);

    auto cleanupTransfers = makeScopedDestructor(
        [&t]()
        {
            (void)t.synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearHook = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onUploadTokenChunkMacs = nullptr;
        });

    auto dropped = std::make_shared<std::atomic<int>>(-1); // MACs dropped at the first token
    auto tokens = std::make_shared<std::atomic<int>>(0); // upload tokens seen
    {
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onUploadTokenChunkMacs =
            [dropped, tokens, dropChunks, tokensToBreak](m_off_t size, chunkmac_map& macs)
        {
            if (tokens->fetch_add(1) >= tokensToBreak)
            {
                return; // later tokens keep every MAC
            }
            int count = 0;
            size_t index = 0;
            for (m_off_t pos = 0; pos < size; pos = ChunkedHash::chunkceil(pos, size), ++index)
            {
                if (dropChunks.count(index) && macs.dropChunkMacForTesting(pos))
                {
                    ++count;
                }
            }
            int none = -1;
            dropped->compare_exchange_strong(none, count);
        };
    }

    auto node = uploadToRoot(api, file);
    ASSERT_TRUE(node);
    EXPECT_EQ(dropped->load(), static_cast<int>(dropChunks.size()))
        << "the injected gap did not engage (shape " << shape << ")";
    const auto gate = watch.uploadGateLines();
    EXPECT_FALSE(gate.empty())
        << "the injected gap reached the node key without the upload noticing";
    const std::string expectedRuns = std::string{" runs="} + shape + " ";
    EXPECT_TRUE(std::any_of(gate.begin(),
                            gate.end(),
                            [&expectedRuns](const std::string& line)
                            {
                                return line.find(expectedRuns) != std::string::npos;
                            }))
        << "event 800042 did not report the injected runs" << expectedRuns << joinLines(gate);

    std::ostringstream summary;
    summary << "cell=InjectedGap shape=" << shape << " size=" << fileSize
            << " dropped=" << dropped->load();
    expectFullMetaMac(api, node.get(), file.path(), file.hash(), watch, summary.str());
    EXPECT_EQ(tokens->load(), tokensToBreak + 1)
        << "expected " << tokensToBreak << " refused upload token(s), then one accepted";
    removeNode(api, node.get());
}

std::set<size_t> chunkRange(size_t first, size_t end)
{
    std::set<size_t> result;
    for (size_t i = first; i < end; ++i)
    {
        result.insert(i);
    }
    return result;
}

// "first+length,..." for a set of chunk indexes: the run list event 800042 reports.
std::string runsText(const std::set<size_t>& chunks)
{
    std::string out;
    size_t first = 0;
    size_t length = 0;
    auto flush = [&]()
    {
        if (length)
        {
            out += (out.empty() ? "" : ",") + std::to_string(first) + "+" + std::to_string(length);
        }
    };
    for (const auto c: chunks)
    {
        if (length && c == first + length)
        {
            ++length;
            continue;
        }
        flush();
        first = c;
        length = 1;
    }
    flush();
    return out;
}

} // namespace

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
#define INTEGRITY_REQUIRE_TEST_HOOKS() \
    do \
    {} \
    while (0)
#else
#define INTEGRITY_REQUIRE_TEST_HOOKS() GTEST_SKIP() << "Requires MEGASDK_DEBUG_TEST_HOOKS_ENABLED"
#endif

#define INTEGRITY_TEST_PROLOGUE(NAME) \
    LOG_info << "___TEST SdkUploadIntegrityTest." NAME "___"; \
    INTEGRITY_REQUIRE_TEST_HOOKS(); \
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1))

// ---------------------------------------------------------------------------------------------
// Triggers (WS engine)
// ---------------------------------------------------------------------------------------------

#ifdef MEGA_USE_WSUPLOAD
TEST_F(SdkUploadIntegrityTest, LostCompletionRetry13Chunks)
{
    INTEGRITY_TEST_PROLOGUE("LostCompletionRetry13Chunks");
    ASSERT_NO_FATAL_FAILURE(runLostCompletionRetry(*this, kFieldFileSize));
}

// 64 MiB: a gap this large fails the download (-14) instead of passing the tolerance.
TEST_F(SdkUploadIntegrityTest, LostCompletionRetry68Chunks)
{
    INTEGRITY_TEST_PROLOGUE("LostCompletionRetry68Chunks");
    ASSERT_NO_FATAL_FAILURE(runLostCompletionRetry(*this, 64 * 1024 * 1024));
}

// 200 MiB: the transfer map holds a condensed prefix (more than 101 entries) when the retry clears
// it.
TEST_F(SdkUploadIntegrityTest, LostCompletionRetry204Chunks)
{
    INTEGRITY_TEST_PROLOGUE("LostCompletionRetry204Chunks");
    ASSERT_NO_FATAL_FAILURE(runLostCompletionRetry(*this, 200 * 1024 * 1024));
}

// The first completion carries a token of the wrong length, so the transfer fails for a retry;
// before SDK-6795 the retry went back to the same WS slot, which already held the file.
TEST_F(SdkUploadIntegrityTest, CorruptTokenRetry)
{
    INTEGRITY_TEST_PROLOGUE("CorruptTokenRetry");
    ScopedMacGapLogWatch watch;
    MegaApi& api = *megaApi[0];
    LocalUploadFile file("integrity_token_", kFieldFileSize);

    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearHooks = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsUploadCorruptToken = nullptr;
            globalMegaTestHooks.onWsUploadFailureDetached = nullptr;
        });

    auto corrupted = std::make_shared<std::atomic<int>>(0);
    auto detached = std::make_shared<std::atomic<int>>(0);
    {
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadCorruptToken =
            [corrupted](std::uint32_t, std::string& payload)
        {
            int expected = 0;
            if (!corrupted->compare_exchange_strong(expected, 1))
            {
                return false;
            }
            payload.resize(payload.empty() ? 0 : payload.size() - 1);
            return true;
        };
        globalMegaTestHooks.onWsUploadFailureDetached = [detached](const char*, bool)
        {
            detached->fetch_add(1);
        };
    }

    auto node = uploadToRoot(api, file);
    ASSERT_TRUE(node);
    EXPECT_EQ(corrupted->load(), 1)
        << "the completion token was not corrupted: repro did not engage";
    EXPECT_GE(detached->load(), 1) << "the invalid-token failure path did not run";

    std::ostringstream summary;
    summary << "cell=CorruptTokenRetry size=" << kFieldFileSize << " detached=" << detached->load();
    expectFullMetaMac(api, node.get(), file.path(), file.hash(), watch, summary.str());
    removeNode(api, node.get());
}

// Kill/restart while chunk acks are pending, after the server holds every byte. Every inbound
// frame after the first six is swallowed, so the acks of the last chunks and the completion never
// reach the client. Once every byte is on the wire the session is logged out locally and resumed;
// the resumed upload goes back to the slot that holds the whole file. One connection keeps the
// frame order deterministic; the watchdog windows are stretched so nothing fires before logout.
TEST_F(SdkUploadIntegrityTest, ResumeWithPendingAcks)
{
    INTEGRITY_TEST_PROLOGUE("ResumeWithPendingAcks");
    ScopedMacGapLogWatch watch;
    constexpr int framesBeforeSwallow = 6;
    LocalUploadFile file("integrity_resume_", kFieldFileSize);

    RequestTracker ct(megaApi[0].get());
    megaApi[0]->setMaxConnections(1, &ct);
    ASSERT_EQ(API_OK, ct.waitForResult(60)) << "setMaxConnections() failed or timed out";

    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    auto clearHooks = makeScopedDestructor(
        []()
        {
            globalMegaTestHooks.wsRecvSwallowHook.reset();
            std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = nullptr;
            globalMegaTestHooks.onWsUploadAckStallTimeoutDs = nullptr;
            globalMegaTestHooks.onWsChunkSent = nullptr;
        });

    auto sentEnd = std::make_shared<std::atomic<long long>>(0);
    {
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = [](dstime& window)
        {
            window = 6000; // 600 s: no tail/shortfall watchdog before the logout
        };
        globalMegaTestHooks.onWsUploadAckStallTimeoutDs = [](dstime& window)
        {
            window = 6000; // 600 s: no ack-stall reconnect before the logout
        };
        globalMegaTestHooks.onWsChunkSent =
            [sentEnd](const std::string&, std::uint32_t, m_off_t pos, int len, const std::string&)
        {
            const long long end = static_cast<long long>(pos) + len;
            long long current = sentEnd->load();
            while (end > current && !sentEnd->compare_exchange_weak(current, end))
            {}
        };
    }
    globalMegaTestHooks.wsRecvSwallowHook.configure(framesBeforeSwallow, 0);

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);
    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = integrityUploadOptions();
    megaApi[0]->startUpload(file.name(), rootnode.get(), nullptr, &uploadOptions, &ut);

    ASSERT_TRUE(WaitFor(
        [&sentEnd, &ut]()
        {
            return sentEnd->load() >= static_cast<long long>(kFieldFileSize) || ut.finished;
        },
        180000))
        << "the whole file was not put on the wire";
    WaitMillisec(3000); // let the last frames reach the server
    const int swallowed = globalMegaTestHooks.wsRecvSwallowHook.getSwallowCount();
    ASSERT_FALSE(ut.finished) << "upload finished before the logout: repro did not engage";
    ASSERT_GE(swallowed, 1) << "no server frame was swallowed: repro did not engage";

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int interrupted = ut.waitForResult();
    globalMegaTestHooks.wsRecvSwallowHook.reset();
    ASSERT_TRUE(interrupted == API_EACCESS || interrupted == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << interrupted;

    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> node;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(300);
    while (std::chrono::steady_clock::now() < deadline)
    {
        node.reset(megaApi[0]->getNodeByPathOfType(file.name().c_str(),
                                                   rootnode.get(),
                                                   MegaNode::TYPE_FILE));
        if (node && node->getSize() == static_cast<long long>(kFieldFileSize))
        {
            break;
        }
        WaitMillisec(500);
    }
    ASSERT_TRUE(node) << "the resumed upload did not complete";
    ASSERT_EQ(node->getSize(), static_cast<long long>(kFieldFileSize));

    std::ostringstream summary;
    summary << "cell=ResumeWithPendingAcks size=" << kFieldFileSize << " swallowed=" << swallowed;
    expectFullMetaMac(*megaApi[0], node.get(), file.path(), file.hash(), watch, summary.str());
    removeNode(*megaApi[0], node.get());
}

// ---------------------------------------------------------------------------------------------
// Re-acks below the folded macsmac prefix (SDK-6820)
// ---------------------------------------------------------------------------------------------

namespace
{

// Watches the SDK thread. MegaApiImpl::loop runs MegaClient::exec under sdkMutex, and
// getTransfers takes sdkMutex, so a probe call that does not return means the client thread is
// stuck inside exec (the fold-loop spin holds sdkMutex forever). A stalled probe never returns and
// the process cannot tear down, so a monitor thread, which never takes sdkMutex, exits the process
// (code 86) once the probe call has been blocked for longer than the limit.
class ClientThreadStallProbe
{
public:
    ClientThreadStallProbe(MegaApi& api, const long long limitMs):
        mApi(api),
        mLimitMs(limitMs),
        mThread(
            [this]()
            {
                run();
            }),
        mMonitor(
            [this]()
            {
                monitor();
            })
    {}

    ~ClientThreadStallProbe()
    {
        mStop = true;
        if (mMonitor.joinable())
        {
            mMonitor.join();
        }
        if (mThread.joinable())
        {
            mThread.join();
        }
    }

    ClientThreadStallProbe(const ClientThreadStallProbe&) = delete;
    ClientThreadStallProbe& operator=(const ClientThreadStallProbe&) = delete;

    // Milliseconds the probe call in progress has been waiting; 0 when none is.
    long long waitingMs() const
    {
        const long long since = mCallStartMs.load();
        return since ? nowMs() - since : 0;
    }

    long long maxLatencyMs() const
    {
        return mMaxLatencyMs.load();
    }

    long long calls() const
    {
        return mCalls.load();
    }

private:
    static long long nowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    void run()
    {
        while (!mStop)
        {
            const long long start = nowMs();
            mCallStartMs = start;
            std::unique_ptr<MegaTransferList> list(mApi.getTransfers(MegaTransfer::TYPE_UPLOAD));
            const long long latency = nowMs() - start;
            mCallStartMs = 0;
            ++mCalls;
            long long current = mMaxLatencyMs.load();
            while (latency > current && !mMaxLatencyMs.compare_exchange_weak(current, latency))
            {}
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }

    // The SDK thread is stuck and no teardown can complete: report it and exit the process.
    void monitor()
    {
        while (!mStop)
        {
            if (const auto waiting = waitingMs(); waiting > mLimitMs)
            {
                std::cout << "[FoldReack] CLIENT THREAD STALL: sdkMutex probe blocked for "
                          << waiting << " ms (calls=" << calls() << ")" << std::endl;
                std::_Exit(86);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }

    MegaApi& mApi;
    const long long mLimitMs;
    std::atomic<bool> mStop{false};
    std::atomic<long long> mCallStartMs{0};
    std::atomic<long long> mMaxLatencyMs{0};
    std::atomic<long long> mCalls{0};
    std::thread mThread;
    std::thread mMonitor;
};

// Records how the upload of one file ended, from the SDK thread. The test thread only reads
// atomics, so it never waits on sdkMutex while the client thread may be stuck.
class UploadFinishListener: public MegaTransferListener
{
public:
    explicit UploadFinishListener(std::string name):
        mName(std::move(name))
    {}

    void onTransferFinish(MegaApi*, MegaTransfer* transfer, MegaError* error) override
    {
        if (transfer->getType() != MegaTransfer::TYPE_UPLOAD || !transfer->getFileName() ||
            mName != transfer->getFileName())
        {
            return;
        }
        mNodeHandle = transfer->getNodeHandle();
        mError = error->getErrorCode();
        mFinished = true;
    }

    bool finished() const
    {
        return mFinished;
    }

    int error() const
    {
        return mError;
    }

    MegaHandle nodeHandle() const
    {
        return mNodeHandle;
    }

private:
    const std::string mName;
    std::atomic<bool> mFinished{false};
    std::atomic<int> mError{API_OK};
    std::atomic<MegaHandle> mNodeHandle{INVALID_HANDLE};
};

constexpr int kWsEventChunkIngested = 1; // ws_conn.cpp WsApiServerEvent::ChunkIngested
constexpr int kWsEventAlreadyOnServer = 2; // ws_conn.cpp WsApiServerEvent::AlreadyOnServer
constexpr long long kStallLimitMs = 60000;

// The AES key and CTR IV of an upload, laid out as in the node key (splitNodeKey).
struct UploadKeyIv
{
    bool found = false;
    std::string aesKey; // 16 bytes
    std::string ctrIv; // 8 bytes
};

// Transfer::transferkey and Transfer::ctriv of the unfinished upload of `size` bytes, read on the
// client thread. found == false if there is none or the client thread did not answer.
UploadKeyIv liveUploadKeyIv(MegaApi& api, const long long size)
{
    UploadKeyIv out;
    const bool ran = ::mega::test::wsupload::runOnClientThreadWithResult<UploadKeyIv>(
        api,
        out,
        30,
        [size](MegaClient* client, std::shared_ptr<std::promise<UploadKeyIv>> promise)
        {
            UploadKeyIv k;
            if (client)
            {
                for (const auto& entry: client->multi_transfers[PUT])
                {
                    const Transfer* const t = entry.second;
                    if (t && !t->finished && t->size == size)
                    {
                        k.found = true;
                        k.aesKey.assign(reinterpret_cast<const char*>(t->transferkey.data()),
                                        t->transferkey.size());
                        const int64_t iv = t->ctriv;
                        k.ctrIv.assign(reinterpret_cast<const char*>(&iv), sizeof(iv));
                        break;
                    }
                }
            }
            promise->set_value(k);
        });
    if (!ran)
    {
        out.found = false;
    }
    return out;
}

// The chunk-MAC map of one upload token as it reached the SDK-6795 gate (onUploadTokenChunkMacs,
// client thread), with the transfer that owns it.
struct TokenMap
{
    size_t missing = 0; // chunks without a MAC: the gate refuses the token if > 0
    bool folded = false; // the map holds a condensed (folded) prefix
    bool owner = false; // the Transfer whose chunkmacs this is was found
    std::uint32_t restarts = 0; // Transfer::uploadRestarts: from-zero retries of this object
    bool restored = false; // Transfer::restoredFromCache
    size_t ignoredBefore = 0; // below-fold re-acks the WS merge had ignored before this token
};

// Records every upload token that reaches the gate. The owning Transfer is looked up by the
// address of its chunkmacs, on the client thread, where the hook runs.
class TokenMapRecorder
{
public:
    TokenMapRecorder(MegaClient* client, std::shared_ptr<std::atomic<size_t>> ignoredFolded):
        mClient(client),
        mIgnoredFolded(std::move(ignoredFolded))
    {}

    void record(const m_off_t fileSize, const chunkmac_map& macs)
    {
        TokenMap m;
        m.missing = macs.coverage(fileSize).missing;
        m.folded = macs.hasCondensedPrefix();
        m.ignoredBefore = mIgnoredFolded->load();
        for (const auto& entry: mClient->multi_transfers[PUT])
        {
            const Transfer* const t = entry.second;
            if (t && &t->chunkmacs == &macs)
            {
                m.owner = true;
                m.restarts = t->uploadRestarts;
                m.restored = t->restoredFromCache;
                break;
            }
        }
        std::lock_guard<std::mutex> g(mMutex);
        mTokens.push_back(m);
    }

    std::vector<TokenMap> tokens() const
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mTokens;
    }

private:
    MegaClient* const mClient;
    const std::shared_ptr<std::atomic<size_t>> mIgnoredFolded;
    mutable std::mutex mMutex;
    std::vector<TokenMap> mTokens;
};

} // namespace

// A 160 MiB WS upload (fold engaged: > ~98.5 MiB contiguous) is quit at ~140 MiB and resumed.
// Phase 1: the first two chunk acks are rewritten to AlreadyOnServer (opcode 2): MAC applied, no
// byte credit, range not acked, and the fold then passes them. Phase 2 (resumed): the first chunk
// ack is rewritten to opcode 2 as well, so the confirmed byte count stays one chunk short while
// every chunk MAC is in the map, and the first completion frame is dropped. The
// silent-byte-shortfall watchdog then re-queues the un-acked gaps; after a resume they include
// the whole restored prefix [0, head), and the re-sent chunks are acked below the condensed
// entry.
//
// Merged as plain entries, the first re-acks below the condensed entry spin the client thread
// forever (or, for chunk 0, fold a wrong condensed MAC); a debug build aborts on the chunkmac_map
// asserts. Gates: the SDK thread never stalls (sdkMutex probe), the file completes, the node's
// meta-MAC equals the local file's (strict, plus download and hash), and the node key holds the
// transfer key and CTR IV the upload had before the quit, both non-zero and different from those
// of another upload.
//
// The cell also proves which chunk-MAC map built the node key. No chunk MAC is ever missing, so
// the SDK-6795 gate has no reason to refuse the token: the map that reaches the gate is the
// restored one plus the phase-2 merges, after the WS merge ignored at least one re-ack below the
// condensed entry (onWsMergeIgnoredFoldedChunkMacs). The cell checks this at the gate
// (onUploadTokenChunkMacs): every token's map is complete and folded, its transfer is the
// restored one and was never restarted from byte 0 (Transfer::uploadRestarts == 0), and no
// "Upload token with missing chunk MACs" event (800042) was logged. A run in which the gate
// refused a token, so that the key came from a from-zero retry, fails and says so.
TEST_F(SdkUploadIntegrityTest, ResumedLargeUploadReacksBelowFoldNeitherStallNorCorrupt)
{
    INTEGRITY_TEST_PROLOGUE("ResumedLargeUploadReacksBelowFoldNeitherStallNorCorrupt");
    ScopedMacGapLogWatch watch;
    constexpr size_t kSize = 160 * 1024 * 1024;
    constexpr long long kQuitAt = 140LL * 1024 * 1024;
    LocalUploadFile file("integrity_foldreack_", kSize);
    MegaApi& api = *megaApi[0];

    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });
    const auto resetHooks = []()
    {
        globalMegaTestHooks.wsUploadServerEventHook.reset();
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = nullptr;
        globalMegaTestHooks.onWsUploadAckStallTimeoutDs = nullptr;
        globalMegaTestHooks.onWsChunkSent = nullptr;
        globalMegaTestHooks.onWsUploadDropCompletion = nullptr;
        globalMegaTestHooks.onWsSilentByteShortfallRecovery = nullptr;
        globalMegaTestHooks.onWsTailCompletionRecovery = nullptr;
        globalMegaTestHooks.onWsMergeIgnoredFoldedChunkMacs = nullptr;
        globalMegaTestHooks.onUploadTokenChunkMacs = nullptr;
    };
    auto clearHooks = makeScopedDestructor(resetHooks);

    // ---- Phase 1: fresh upload up to kQuitAt; two early acks become opcode 2. ----
    auto sentEnd = std::make_shared<std::atomic<long long>>(0);
    {
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = [](dstime& window)
        {
            window = 6000; // 600 s: no tail/shortfall watchdog before the quit
        };
        globalMegaTestHooks.onWsUploadAckStallTimeoutDs = [](dstime& window)
        {
            window = 6000;
        };
        globalMegaTestHooks.onWsChunkSent =
            [sentEnd](const std::string&, std::uint32_t, m_off_t pos, int len, const std::string&)
        {
            const long long end = static_cast<long long>(pos) + len;
            long long current = sentEnd->load();
            while (end > current && !sentEnd->compare_exchange_weak(current, end))
            {}
        };
    }
    globalMegaTestHooks.wsUploadServerEventHook.configure(WsUploadServerEventAction::Modify,
                                                          kWsEventChunkIngested,
                                                          kWsEventAlreadyOnServer,
                                                          std::nullopt,
                                                          std::nullopt,
                                                          2);

    std::unique_ptr<MegaNode> rootnode{api.getRootNode()};
    ASSERT_TRUE(rootnode);
    TransferTracker ut(&api);
    auto uploadOptions = integrityUploadOptions();
    // Phase 1 is capped at 2 MB/s so that ~10 s of upload remain after kQuitAt: unthrottled on a
    // fast link, the last 20 MiB go out during the 3 s merge wait below and the upload completes
    // before the quit. The cap is lifted once the quit is confirmed.
    api.setMaxUploadSpeed(2 * 1024 * 1024);
    auto unthrottle = makeScopedDestructor(
        [&api]()
        {
            api.setMaxUploadSpeed(-1);
        });
    api.startUpload(file.name(), rootnode.get(), nullptr, &uploadOptions, &ut);
    // The transfer key and CTR IV are set before the first chunk is encrypted and never change:
    // read them as soon as a chunk is sent, well before the quit window.
    ASSERT_TRUE(WaitFor(
        [&sentEnd, &ut]()
        {
            return sentEnd->load() > 0 || ut.finished;
        },
        300000))
        << "phase 1 sent no chunk";
    const UploadKeyIv beforeQuit = liveUploadKeyIv(api, static_cast<long long>(kSize));
    ASSERT_TRUE(beforeQuit.found) << "no live upload to read the transfer key and CTR IV from";
    ASSERT_TRUE(WaitFor(
        [&sentEnd, &ut]()
        {
            return sentEnd->load() >= kQuitAt || ut.finished;
        },
        900000))
        << "phase 1 did not put " << kQuitAt << " bytes on the wire";
    WaitMillisec(3000); // let the acks of the sent chunks merge (and the fold run)
    const int phase1Opcode2 = globalMegaTestHooks.wsUploadServerEventHook.getHitCount();
    ASSERT_FALSE(ut.finished) << "upload finished before the quit: repro did not engage";
    ASSERT_EQ(phase1Opcode2, 2) << "phase 1 opcode-2 rewrite did not engage";
    globalMegaTestHooks.wsUploadServerEventHook.reset();

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int interrupted = ut.waitForResult();
    ASSERT_TRUE(interrupted == API_EACCESS || interrupted == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << interrupted;
    api.setMaxUploadSpeed(-1); // phase 2 runs unthrottled

    // ---- Phase 2: resume; opcode 2 on the first ack, drop the first completion. ----
    auto wedgeOpcode2 = std::make_shared<std::atomic<int>>(-1);
    auto dropped = std::make_shared<std::atomic<int>>(0);
    auto shortfallRecoveries = std::make_shared<std::atomic<int>>(0);
    auto tailRecoveries = std::make_shared<std::atomic<int>>(0);
    auto ignoredFolded = std::make_shared<std::atomic<size_t>>(0);
    MegaApiImpl* const impl = MegaApiImpl::ImplOf(&api);
    ASSERT_TRUE(impl && impl->getClientForTesting());
    auto tokenMaps = std::make_shared<TokenMapRecorder>(impl->getClientForTesting(), ignoredFolded);
    {
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onWsMergeIgnoredFoldedChunkMacs = [ignoredFolded](size_t ignored)
        {
            *ignoredFolded += ignored;
        };
        globalMegaTestHooks.onUploadTokenChunkMacs =
            [tokenMaps](m_off_t fileSize, chunkmac_map& macs)
        {
            tokenMaps->record(fileSize, macs);
        };
        globalMegaTestHooks.onWsUploadTailCompletionTimeoutDs = [](dstime& window)
        {
            window = 50; // 5 s: the shortfall watchdog shares this window
        };
        globalMegaTestHooks.onWsUploadAckStallTimeoutDs = nullptr;
        globalMegaTestHooks.onWsUploadDropCompletion = [dropped](std::uint32_t)
        {
            int expected = 0;
            return dropped->compare_exchange_strong(expected, 1);
        };
        globalMegaTestHooks.onWsSilentByteShortfallRecovery =
            [shortfallRecoveries, wedgeOpcode2](std::uint32_t, ::mega::ws::WsPool*)
        {
            // The re-queue just ran: record whether the phase-2 rewrite made the shortfall.
            if (shortfallRecoveries->fetch_add(1) == 0)
            {
                *wedgeOpcode2 = globalMegaTestHooks.wsUploadServerEventHook.getHitCount();
            }
        };
        globalMegaTestHooks.onWsTailCompletionRecovery =
            [tailRecoveries](std::uint32_t, ::mega::ws::WsPool*)
        {
            tailRecoveries->fetch_add(1);
        };
    }
    // The first phase-2 chunk ack: MAC applied, no byte credit. Unlike an orphaned ack, it leaves
    // no chunk MAC missing, so the gate never refuses the token (see the comment above the test).
    globalMegaTestHooks.wsUploadServerEventHook.configure(WsUploadServerEventAction::Modify,
                                                          kWsEventChunkIngested,
                                                          kWsEventAlreadyOnServer,
                                                          std::nullopt,
                                                          std::nullopt,
                                                          1);

    UploadFinishListener finish(file.name());
    api.addTransferListener(&finish);
    auto removeListener = makeScopedDestructor(
        [&api, &finish]()
        {
            api.removeTransferListener(&finish);
        });
    ClientThreadStallProbe probe(api, kStallLimitMs);
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    // Wait for the resumed upload to finish without taking sdkMutex here: if the client thread
    // stalls, the probe's monitor ends the process.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(900);
    while (!finish.finished() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    std::unique_ptr<MegaNode> node;
    if (finish.finished() && finish.error() == API_OK)
    {
        node.reset(api.getNodeByHandle(finish.nodeHandle()));
    }

    // Which map reached the gate: FILTERED (every token complete, folded, on the restored transfer
    // never restarted, after an ignored below-fold re-ack) or GATE_RETRY (a token refused).
    const auto tokens = tokenMaps->tokens();
    const size_t gateEvents = MacGapLogWatch::instance().uploadGateEvents();
    const bool tokenRefused = std::any_of(tokens.begin(),
                                          tokens.end(),
                                          [](const TokenMap& m)
                                          {
                                              return m.missing > 0;
                                          });
    const bool filteredMap = !tokens.empty() && !tokenRefused && gateEvents == 0 &&
                             std::all_of(tokens.begin(),
                                         tokens.end(),
                                         [](const TokenMap& m)
                                         {
                                             return m.folded && m.owner && m.restored &&
                                                    m.restarts == 0 && m.ignoredBefore > 0;
                                         });
    std::string mapPath = "UNPROVEN";
    if (filteredMap)
    {
        mapPath = "FILTERED";
    }
    else if (tokenRefused || gateEvents)
    {
        mapPath = "GATE_RETRY";
    }
    std::ostringstream tokenText;
    for (const auto& m: tokens)
    {
        tokenText << " [missing=" << m.missing << " folded=" << m.folded << " owner=" << m.owner
                  << " restored=" << m.restored << " restarts=" << m.restarts
                  << " ignoredBefore=" << m.ignoredBefore << "]";
    }

    const NodeKeyParts nodeKey = splitNodeKey(node ? node->getNodeKey() : nullptr);
    std::ostringstream summary;
    summary << "cell=FoldReack size=" << kSize << " quitAt=" << kQuitAt
            << " phase1Opcode2=" << phase1Opcode2 << " wedgeOpcode2=" << wedgeOpcode2->load()
            << " droppedCompletion=" << dropped->load()
            << " shortfallRecoveries=" << shortfallRecoveries->load()
            << " tailRecoveries=" << tailRecoveries->load()
            << " ignoredFoldedReacks=" << ignoredFolded->load() << " tokens=" << tokens.size()
            << " gateEvents=" << gateEvents << " mapPath=" << mapPath
            << " keyKept=" << (nodeKey.valid && nodeKey.aesKey == beforeQuit.aesKey)
            << " ivKept=" << (nodeKey.valid && nodeKey.ctrIv == beforeQuit.ctrIv)
            << " probeCalls=" << probe.calls() << " probeMaxLatencyMs=" << probe.maxLatencyMs();
    std::cout << "[FoldReack] " << summary.str() << " tokenMaps:" << tokenText.str() << std::endl;
    LOG_warn << "[FoldReack] " << summary.str() << " tokenMaps:" << tokenText.str();

    ASSERT_TRUE(finish.finished()) << "the resumed upload did not finish";
    ASSERT_EQ(finish.error(), API_OK) << "the resumed upload failed";
    ASSERT_TRUE(node) << "no node for the finished upload";
    ASSERT_EQ(node->getSize(), static_cast<long long>(kSize));
    EXPECT_EQ(wedgeOpcode2->load(), 1) << "the phase-2 opcode-2 rewrite did not engage";
    EXPECT_EQ(dropped->load(), 1) << "the completion drop did not engage";
    EXPECT_GE(shortfallRecoveries->load(), 1)
        << "the silent-byte-shortfall re-queue never fired: the below-fold re-send did not engage";
    EXPECT_GE(ignoredFolded->load(), 1u)
        << "no re-ack at or below the condensed entry reached the WS merge";
    EXPECT_FALSE(tokenRefused || gateEvents)
        << "GATE_RETRY: the SDK-6795 gate refused a token (" << gateEvents
        << " events), so the node key came from a from-zero retry, not from the filtered map:"
        << tokenText.str();
    EXPECT_TRUE(filteredMap) << "the node key was not shown to come from the filtered map ("
                             << mapPath << "):" << tokenText.str();

    // The node key is the transfer key and CTR IV the upload had before the quit, both non-zero.
    ASSERT_TRUE(nodeKey.valid) << "the node has no file key";
    EXPECT_FALSE(allZero(nodeKey.aesKey)) << "zero AES key";
    EXPECT_FALSE(allZero(nodeKey.ctrIv)) << "zero CTR IV";
    EXPECT_EQ(nodeKey.aesKey, beforeQuit.aesKey) << "the AES key changed across the resume";
    EXPECT_EQ(nodeKey.ctrIv, beforeQuit.ctrIv) << "the CTR IV changed across the resume";
    expectFullMetaMac(api, node.get(), file.path(), file.hash(), watch, summary.str());

    // Unique: another upload gets another key and IV. It runs without this cell's hooks.
    resetHooks();
    LocalUploadFile other("integrity_foldreack_other_", 1024 * 1024);
    std::unique_ptr<MegaNode> otherNode = uploadToRoot(api, other);
    ASSERT_TRUE(otherNode);
    const NodeKeyParts otherKey = splitNodeKey(otherNode->getNodeKey());
    ASSERT_TRUE(otherKey.valid) << "the other node has no file key";
    EXPECT_NE(otherKey.aesKey, nodeKey.aesKey) << "two uploads share an AES key";
    EXPECT_NE(otherKey.ctrIv, nodeKey.ctrIv) << "two uploads share a CTR IV";
    removeNode(api, otherNode.get());
    removeNode(api, node.get());
}
#endif // MEGA_USE_WSUPLOAD

// ---------------------------------------------------------------------------------------------
// Injected gaps (the S4 shape and the other shapes the mechanisms can leave)
// ---------------------------------------------------------------------------------------------

TEST_F(SdkUploadIntegrityTest, InjectedGapFieldFileChunks0And12)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapFieldFileChunks0And12");
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, kFieldFileSize, {0, 12}, "0+1,12+1"));
}

TEST_F(SdkUploadIntegrityTest, InjectedGapFirstChunk)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapFirstChunk");
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, kFieldFileSize, {0}, "0+1"));
}

TEST_F(SdkUploadIntegrityTest, InjectedGapMiddleChunk)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapMiddleChunk");
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, kFieldFileSize, {6}, "6+1"));
}

TEST_F(SdkUploadIntegrityTest, InjectedGapLastChunk)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapLastChunk");
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, kFieldFileSize, {12}, "12+1"));
}

// Resume with pending acks: the chunks not acked yet are missing.
TEST_F(SdkUploadIntegrityTest, InjectedGapMissingTail)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapMissingTail");
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, kFieldFileSize, chunkRange(9, 13), "9+4"));
}

// Retry onto a finished slot: the first chunks sent, minus two still in flight on other
// connections (the three-run shape the current download tolerance cannot match).
TEST_F(SdkUploadIntegrityTest, InjectedGapTwoHolesAndMissingTail)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapTwoHolesAndMissingTail");
    ASSERT_NO_FATAL_FAILURE(
        runInjectedGap(*this, kFieldFileSize, {3, 5, 10, 11, 12}, "3+1,5+1,10+3"));
}

// No chunk MAC at all: the key would be the fold of an empty map.
TEST_F(SdkUploadIntegrityTest, InjectedGapEveryChunk)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapEveryChunk");
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, kFieldFileSize, chunkRange(0, 13), "0+13"));
}

TEST_F(SdkUploadIntegrityTest, InjectedGapOnlyChunkOfSmallFile)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapOnlyChunkOfSmallFile");
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, 100000, {0}, "0+1"));
}

// 4,718,593 bytes: eight growing chunks fill exactly 4,718,592 bytes, so the ninth is 1 byte.
TEST_F(SdkUploadIntegrityTest, InjectedGapOneByteLastChunk)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapOneByteLastChunk");
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, 4718593, {8}, "8+1"));
}

// 64 MiB (68 chunks), the shape of our 64 MiB retry repro: the first 9 chunks minus 4 and 5.
TEST_F(SdkUploadIntegrityTest, InjectedGapLargeFileMissingMostOfItsTail)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapLargeFileMissingMostOfItsTail");
    auto drop = chunkRange(9, 68);
    drop.insert({4, 5});
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, 64 * 1024 * 1024, drop, "4+2,9+59"));
}

// 110 chunks: the upload's map condenses its gap-free prefix once it holds more than 101 entries;
// a hole after that prefix must still be caught.
TEST_F(SdkUploadIntegrityTest, InjectedGapAfterCondensedPrefix)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapAfterCondensedPrefix");
    constexpr size_t fileSize = 4718592 + 102 * 1048576; // 110 chunks
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, fileSize, {105}, "105+1"));
}

// The gap comes back on the first retry as well: the upload must refuse two tokens, then complete.
TEST_F(SdkUploadIntegrityTest, InjectedGapTwiceInARow)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapTwiceInARow");
    ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, kFieldFileSize, {0, 12}, "0+1,12+1", 2));
}

// Random shapes on 13-chunk files: five uploads, each with its own non-empty set of dropped chunk
// MACs (up to seven runs). The seed is logged; MEGA_INTEGRITY_SEED replays a run.
TEST_F(SdkUploadIntegrityTest, InjectedGapRandomShapes)
{
    INTEGRITY_TEST_PROLOGUE("InjectedGapRandomShapes");
    unsigned seed = 6795;
    if (const char* env = std::getenv("MEGA_INTEGRITY_SEED"))
    {
        seed = static_cast<unsigned>(std::strtoul(env, nullptr, 10));
    }
    LOG_info << "[INTEGRITY] random shapes seed=" << seed;
    std::mt19937 rng(seed);
    for (int i = 0; i < 5; ++i)
    {
        const unsigned mask = std::uniform_int_distribution<unsigned>(1, (1u << 13) - 1)(rng);
        std::set<size_t> drop;
        for (size_t c = 0; c < 13; ++c)
        {
            if (mask & (1u << c))
            {
                drop.insert(c);
            }
        }
        const std::string runs = runsText(drop);
        SCOPED_TRACE("seed " + std::to_string(seed) + " runs " + runs);
        ASSERT_NO_FATAL_FAILURE(runInjectedGap(*this, kFieldFileSize, drop, runs.c_str()));
    }
}

// ---------------------------------------------------------------------------------------------
// Background media upload (the app encrypts and uploads; the SDK builds the key from its state)
// ---------------------------------------------------------------------------------------------

// The documented space-saving mode encrypts the file in portions from the end. An app that saves
// the state after the last portion, encrypts the rest, and later completes with that older saved
// state (killed and relaunched, say) holds the MACs of one portion only. The SDK must refuse that
// completion instead of creating a node whose key misses chunk MACs; the full state must succeed.
TEST_F(SdkUploadIntegrityTest, BackgroundMediaUploadRefusesStateMissingPortions)
{
    LOG_info
        << "___TEST SdkUploadIntegrityTest.BackgroundMediaUploadRefusesStateMissingPortions___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedMacGapLogWatch watch;
    MegaApi& api = *megaApi[0];
    LocalUploadFile file("integrity_bgmedia_", 3 * 1048576 + 12345);
    const std::string path = path_u8string(file.path());
    const int64_t fileSize = static_cast<int64_t>(fs::file_size(file.path()));

    std::unique_ptr<MegaBackgroundMediaUpload> state(
        MegaBackgroundMediaUpload::createInstance(&api));
    ASSERT_EQ(API_OK, synchronousMediaUploadRequestURL(0, fileSize, state.get(), nullptr));
    std::unique_ptr<char[]> url(state->getUploadURL());
    ASSERT_TRUE(url && url[0]) << "no media upload URL";

    // Portion boundaries, about 1 MiB each, adjusted to the chunk lattice by the SDK.
    std::vector<int64_t> starts;
    for (int64_t start = 0; start < fileSize;)
    {
        int64_t length = std::min<int64_t>(1048576, fileSize - start);
        std::unique_ptr<char[]> ok(state->encryptFile(path.c_str(), start, &length, nullptr, true));
        ASSERT_TRUE(ok && length > 0) << "cannot size the portion at " << start;
        starts.push_back(start);
        start += length;
    }
    ASSERT_GE(starts.size(), 2u) << "the file must be encrypted in more than one portion";

    // Encrypt from the end; save the state right after the last portion (the "older" state).
    std::vector<std::pair<std::string, fs::path>> portions; // {URL suffix, encrypted file}
    std::unique_ptr<char[]> olderSerialized;
    auto removePortions = makeScopedDestructor(
        [&portions]()
        {
            std::error_code ignore;
            for (const auto& p: portions)
            {
                fs::remove(p.second, ignore);
            }
        });
    for (size_t i = starts.size(); i-- > 0;)
    {
        int64_t length = (i + 1 < starts.size() ? starts[i + 1] : fileSize) - starts[i];
        const fs::path out = fs::absolute(u8path_compat(file.name() + ".enc" + std::to_string(i)));
        std::unique_ptr<char[]> suffix(state->encryptFile(path.c_str(),
                                                          starts[i],
                                                          &length,
                                                          path_u8string(out).c_str(),
                                                          false));
        ASSERT_TRUE(suffix) << "cannot encrypt the portion at " << starts[i];
        portions.emplace_back(suffix.get(), out);
        if (!olderSerialized)
        {
            olderSerialized.reset(state->serialize());
            ASSERT_TRUE(olderSerialized);
        }
    }

    std::string token;
    for (auto it = portions.rbegin(); it != portions.rend(); ++it)
    {
        std::string response;
        synchronousHttpPOSTFile(std::string{url.get()} + it->first,
                                path_u8string(it->second),
                                response);
        if (response.size() == 36)
        {
            token = response;
        }
    }
    ASSERT_EQ(token.size(), 36u) << "no upload token after posting every portion";
    std::unique_ptr<char[]> token64(api.binaryToBase64(token.data(), token.size()));
    std::unique_ptr<char[]> fingerprint(api.getFingerprint(path.c_str()));
    std::unique_ptr<MegaNode> root(api.getRootNode());
    ASSERT_TRUE(root);

    std::unique_ptr<MegaBackgroundMediaUpload> older(
        MegaBackgroundMediaUpload::unserialize(olderSerialized.get(), &api));
    ASSERT_TRUE(older) << "cannot restore the older state";
    EXPECT_EQ(API_EINCOMPLETE,
              synchronousMediaUploadComplete(0,
                                             older.get(),
                                             file.name().c_str(),
                                             root.get(),
                                             fingerprint.get(),
                                             nullptr,
                                             token64.get(),
                                             nullptr))
        << "a node was created from a state that misses the MACs of " << starts.size() - 1 << " of "
        << starts.size() << " portions";
    const auto gate = watch.uploadGateLines();
    EXPECT_TRUE(std::any_of(gate.begin(),
                            gate.end(),
                            [](const std::string& line)
                            {
                                return line.find("path=BACKGROUND") != std::string::npos;
                            }))
        << "event 800042 was not reported for the background upload" << joinLines(gate);

    ASSERT_EQ(API_OK,
              synchronousMediaUploadComplete(0,
                                             state.get(),
                                             file.name().c_str(),
                                             root.get(),
                                             fingerprint.get(),
                                             nullptr,
                                             token64.get(),
                                             nullptr));
    std::unique_ptr<MegaNode> node(
        api.getNodeByPathOfType(file.name().c_str(), root.get(), MegaNode::TYPE_FILE));
    ASSERT_TRUE(node) << "the completed background upload has no node";
    std::ostringstream summary;
    summary << "cell=BackgroundMediaUpload size=" << fileSize << " portions=" << starts.size();
    expectFullMetaMac(api, node.get(), file.path(), file.hash(), watch, summary.str());
    removeNode(api, node.get());
}

// ---------------------------------------------------------------------------------------------
// A transfer cache written before SDK-6795 (HTTP upload; WS builds upload a restored PUT again)
// ---------------------------------------------------------------------------------------------

#ifndef MEGA_USE_WSUPLOAD
// An older SDK built the node key when the upload token arrived, from whatever chunk MACs it had,
// and cached the transfer with its token, key and MACs. If the app stopped before the node was
// created, the next run completes from that cache. The SDK must not create the node with a key
// that misses chunk MACs: it must upload again.
//
// The cache is made in two steps. The upload runs to its token while the request that creates the
// node (putnodes) is held, so the transfer stays cached with its token; the session is logged out
// locally and resumed. When the restored transfer is about to complete, the hook turns it into
// what an older SDK would have cached: chunks 0 and 12 lose their MACs (the S4 shape) and the key
// is rebuilt, exactly as TransferSlot built it, from the MACs left.
TEST_F(SdkUploadIntegrityTest, RestoredUploadTokenWithGapKeyUploadsAgain)
{
    INTEGRITY_TEST_PROLOGUE("RestoredUploadTokenWithGapKeyUploadsAgain");
    ScopedMacGapLogWatch watch;
    LocalUploadFile file("integrity_restored_", kFieldFileSize);

    struct Hold
    {
        std::atomic<bool> active{true};
        std::atomic<bool> held{false};
    };

    const auto hold = std::make_shared<Hold>();
    const sdk_test::ScopedHttpReqPostHook holdPutnodes{
        [hold](HttpReq* req)
        {
            if (!hold->active.load() || !req || req->type != REQ_JSON || !req->out)
            {
                return false;
            }
            const auto commands = sdk_test::splitApiCommands(*req->out);
            const bool putnodes =
                std::any_of(commands.begin(),
                            commands.end(),
                            [](const std::string& command)
                            {
                                return sdk_test::commandStringArg(command, "a") == "p";
                            });
            if (putnodes)
            {
                hold->held = true;
            }
            return putnodes;
        }};

    auto emulated = std::make_shared<std::atomic<int>>(0);
    auto clearHook = makeScopedDestructor(
        []()
        {
            std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
            globalMegaTestHooks.onPendingUploadCompletion = nullptr;
        });
    auto cleanupTransfers = makeScopedDestructor(
        [this]()
        {
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    ASSERT_TRUE(rootnode);
    TransferTracker ut(megaApi[0].get());
    auto uploadOptions = integrityUploadOptions();
    megaApi[0]->startUpload(file.name(), rootnode.get(), nullptr, &uploadOptions, &ut);
    ASSERT_TRUE(WaitFor(
        [&hold]()
        {
            return hold->held.load();
        },
        180000))
        << "the upload never asked to create its node";
    ASSERT_FALSE(ut.finished) << "the upload finished although its putnodes was held";

    std::unique_ptr<char[]> session(dumpSession());
    ASSERT_NO_FATAL_FAILURE(locallogout());
    const int interrupted = ut.waitForResult();
    ASSERT_TRUE(interrupted == API_EACCESS || interrupted == API_EINCOMPLETE)
        << "Upload interrupted with unexpected code: " << interrupted;
    hold->active = false;

    {
        std::lock_guard<std::mutex> hookGuard(globalMegaTestHooks.mMutex);
        globalMegaTestHooks.onPendingUploadCompletion = [emulated](Transfer& t)
        {
            int expected = 0;
            if (!emulated->compare_exchange_strong(expected, 1))
            {
                return; // once: the restored transfer only
            }
            size_t index = 0;
            for (m_off_t pos = 0; pos < t.size; pos = ChunkedHash::chunkceil(pos, t.size), ++index)
            {
                if ((index == 0 || index == 12) && !t.chunkmacs.dropChunkMacForTesting(pos))
                {
                    emulated->store(-1); // the restored transfer did not hold that MAC
                }
            }
            std::copy(t.transferkey.begin(), t.transferkey.end(), t.filekey.key.begin());
            t.filekey.iv_u64 = static_cast<uint64_t>(t.ctriv);
            t.filekey.crc_u64 = static_cast<uint64_t>(t.chunkmacs.macsmac(t.transfercipher()));
            SymmCipher::xorblock(t.filekey.iv_bytes.data(), t.filekey.key.data());
        };
    }

    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get()));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    rootnode.reset(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootnode);
    std::unique_ptr<MegaNode> node;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(300);
    while (std::chrono::steady_clock::now() < deadline)
    {
        node.reset(megaApi[0]->getNodeByPathOfType(file.name().c_str(),
                                                   rootnode.get(),
                                                   MegaNode::TYPE_FILE));
        if (node && node->getSize() == static_cast<long long>(kFieldFileSize))
        {
            break;
        }
        WaitMillisec(500);
    }
    ASSERT_TRUE(node) << "the restored upload did not complete";
    EXPECT_EQ(emulated->load(), 1) << "the restored transfer was not turned into a pre-fix cache";
    const auto gate = watch.uploadGateLines();
    EXPECT_TRUE(std::any_of(gate.begin(),
                            gate.end(),
                            [](const std::string& line)
                            {
                                return line.find("path=RESTORED") != std::string::npos &&
                                       line.find(" runs=0+1,12+1 ") != std::string::npos;
                            }))
        << "event 800042 was not reported for the restored transfer" << joinLines(gate);

    std::ostringstream summary;
    summary << "cell=RestoredUploadToken size=" << kFieldFileSize
            << " emulated=" << emulated->load();
    expectFullMetaMac(*megaApi[0], node.get(), file.path(), file.hash(), watch, summary.str());
    removeNode(*megaApi[0], node.get());
}
#endif // !MEGA_USE_WSUPLOAD

// ---------------------------------------------------------------------------------------------
// Storage red during an upload (S4's open case)
// ---------------------------------------------------------------------------------------------

#ifdef MEGA_USE_WSUPLOAD
namespace
{
// Runs MegaClient::activateoverquota(0, false) on the client thread: the path a storage overquota
// reported by the API takes. The account goes red and every WS upload is failed in place.
bool activateStorageOverquotaOnClientThread(MegaApi& api)
{
    bool ran = false;
    const bool dispatched = ::mega::test::wsupload::runOnClientThreadWithResult<bool>(
        api,
        ran,
        60,
        [](MegaClient* client, std::shared_ptr<std::promise<bool>> promise)
        {
            if (client)
            {
                client->activateoverquota(0, false);
            }
            promise->set_value(client != nullptr);
        });
    return dispatched && ran;
}
} // namespace

// The account goes red while the upload is early, half way and near its end, then recovers: the
// upload is failed in place and restarts on the same session. The restarted attempt can drop a
// chunk read while it was failed underneath; if that left a MAC missing, the key would have a
// hole anywhere in the file. The upload must end with a full key every time.
//
// Disabled: today the upload never ends. The file failed in place stays its pool's current file,
// WsPool::getWsUploadFile() resumes it without restarting the attempt (setUploadStart), so
// sendChunk() drops every chunk it reads as "failed underneath". No key is built, so it is not a
// MAC gap; the stuck upload is fixed separately, and this test is enabled with that fix.
TEST_F(SdkUploadIntegrityTest, DISABLED_StorageRedMidUploadThenRecovered)
{
    INTEGRITY_TEST_PROLOGUE("StorageRedMidUploadThenRecovered");
    MegaApi& api = *megaApi[0];
    std::unique_ptr<MegaNode> root{api.getRootNode()};
    ASSERT_TRUE(root);

    auto cleanup = makeScopedDestructor(
        [this, &api]()
        {
            (void)::mega::test::wsupload::setStorageStatusOnClientThread(api,
                                                                         ::mega::STORAGE_GREEN);
            api.setMaxUploadSpeed(-1);
            (void)synchronousCancelTransfers(0, MegaTransfer::TYPE_UPLOAD);
        });

    int exercised = 0;
    for (const int percent: {25, 60, 85})
    {
        SCOPED_TRACE("storage red at " + std::to_string(percent) + "%");
        ScopedMacGapLogWatch watch;
        LocalUploadFile file("integrity_red_", kFieldFileSize);
        // 1 MB/s: the 13-chunk file takes about 10 s, so the red state lands where it is aimed.
        api.setMaxUploadSpeed(1024 * 1024);
        TransferTracker tracker(&api);
        auto uploadOptions = integrityUploadOptions();
        api.startUpload(file.name(), root.get(), nullptr, &uploadOptions, &tracker);

        const auto aim = static_cast<long long>(kFieldFileSize) * percent / 100;
        ASSERT_TRUE(WaitFor(
            [&tracker, aim]()
            {
                return tracker.finished || tracker.mTransferredBytes.load() >= aim;
            },
            300000))
            << "the upload made no progress";
        const bool wentRed = !tracker.finished;
        if (wentRed)
        {
            ASSERT_TRUE(activateStorageOverquotaOnClientThread(api))
                << "storage overquota dispatch failed";
            WaitMillisec(3000);
            ASSERT_TRUE(
                ::mega::test::wsupload::setStorageStatusOnClientThread(api, ::mega::STORAGE_GREEN))
                << "storage recovery dispatch failed";
            ++exercised;
        }
        api.setMaxUploadSpeed(-1);
        ASSERT_EQ(tracker.waitForResult(600), API_OK) << "the upload did not complete";

        std::unique_ptr<MegaNode> node(api.getNodeByHandle(tracker.resultNodeHandle));
        ASSERT_TRUE(node) << "uploaded node not found";
        std::ostringstream summary;
        summary << "cell=StorageRed percent=" << percent << " wentRed=" << wentRed;
        expectFullMetaMac(api, node.get(), file.path(), file.hash(), watch, summary.str());
        removeNode(api, node.get());
    }
    if (!exercised)
    {
        GTEST_SKIP() << "every upload finished before storage could go red";
    }
}
#endif // MEGA_USE_WSUPLOAD

// ---------------------------------------------------------------------------------------------
// Testing the tests: a real gap-key node
// ---------------------------------------------------------------------------------------------

// Builds the node the S4 report describes: the S4 field file stored with a key whose meta-MAC
// folds every chunk MAC except those of chunks 0 and 12. MEGAproxy's completeUpload takes the key
// from the caller, so the SDK cannot check it and creates the node as given. The strict check must
// reject that node; the download passes only through the gap tolerance, which must report event
// 800043 with the skipped chunks.
TEST_F(SdkUploadIntegrityTest, GapKeyNodeIsRejectedByTheStrictCheck)
{
    LOG_info << "___TEST SdkUploadIntegrityTest.GapKeyNodeIsRejectedByTheStrictCheck___";
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ScopedMacGapLogWatch watch;
    MegaApi& api = *megaApi[0];
    LocalUploadFile file("integrity_gapkey_", kFieldFileSize);
    const std::string path = path_u8string(file.path());
    const auto fileSize = static_cast<int64_t>(kFieldFileSize);

    std::unique_ptr<MegaBackgroundMediaUpload> state(
        MegaBackgroundMediaUpload::createInstance(&api));
    ASSERT_EQ(API_OK, synchronousMediaUploadRequestURL(0, fileSize, state.get(), nullptr));
    std::unique_ptr<char[]> url(state->getUploadURL());
    ASSERT_TRUE(url && url[0]) << "no media upload URL";

    const fs::path encrypted = fs::absolute(u8path_compat(file.name() + ".enc"));
    auto removeEncrypted = makeScopedDestructor(
        [&encrypted]()
        {
            std::error_code ignore;
            fs::remove(encrypted, ignore);
        });
    int64_t length = -1;
    std::unique_ptr<char[]> suffix(
        state->encryptFile(path.c_str(), 0, &length, path_u8string(encrypted).c_str(), false));
    ASSERT_TRUE(suffix) << "cannot encrypt the file";
    std::string token;
    synchronousHttpPOSTFile(std::string{url.get()} + suffix.get(), path_u8string(encrypted), token);
    ASSERT_EQ(token.size(), 36u) << "no upload token";

    // The gap key: the state's key with the meta-MAC folded without chunks 0 and 12.
    auto& full = *static_cast<MegaBackgroundMediaUploadPrivate*>(state.get());
    chunkmac_map partial = full.chunkmacs;
    size_t index = 0;
    for (m_off_t pos = 0; pos < fileSize; pos = ChunkedHash::chunkceil(pos, fileSize), ++index)
    {
        if (index == 0 || index == 12)
        {
            ASSERT_TRUE(partial.dropChunkMacForTesting(pos)) << "chunk " << index;
        }
    }
    SymmCipher cipher;
    cipher.setkey(full.filekey);
    const int64_t gapMac = partial.macsmac(&cipher);
    ASSERT_NE(gapMac, full.chunkmacs.macsmac(&cipher));
    std::string gapKey(reinterpret_cast<const char*>(full.filekey), FILENODEKEYLENGTH);
    std::memcpy(&gapKey[FILENODEKEYLENGTH - sizeof gapMac], &gapMac, sizeof gapMac);

    std::unique_ptr<char[]> token64(api.binaryToBase64(token.data(), token.size()));
    std::unique_ptr<char[]> key64(api.binaryToBase64(gapKey.data(), gapKey.size()));
    std::unique_ptr<char[]> fingerprint(api.getFingerprint(path.c_str()));
    std::unique_ptr<MegaNode> root(api.getRootNode());
    ASSERT_TRUE(root);
    RequestTracker completion(&api);
    api.completeUpload(file.name().c_str(),
                       root.get(),
                       fingerprint.get(),
                       nullptr,
                       token64.get(),
                       key64.get(),
                       &completion);
    ASSERT_EQ(completion.waitForResult(120), API_OK) << "the gap-key node was not created";
    ASSERT_TRUE(completion.request);
    std::unique_ptr<MegaNode> node(api.getNodeByHandle(completion.request->getNodeHandle()));
    ASSERT_TRUE(node) << "the gap-key node is not in the tree";

    const auto strict = strictMetaMacMatches(node.get(), file.path());
    const auto [dlRes, dlHash] = downloadAndHash(api, node.get(), file.name());
    const auto gaps = watch.foundMacGaps();
    const std::string expectedEvent =
        "Download MAC matched with missing chunk MACs: chunks=13 runs=0+1,12+1";
    const bool reported = std::any_of(gaps.begin(),
                                      gaps.end(),
                                      [&expectedEvent](const std::string& line)
                                      {
                                          return line.find(expectedEvent) != std::string::npos;
                                      });
    LOG_warn << "[INTEGRITY] cell=GapKeyNode strictMac=" << static_cast<bool>(strict)
             << " download=" << dlRes << " hashEqual=" << (dlHash == file.hash())
             << " foundMacGaps=" << gaps.size() << " event800043=" << reported;
    EXPECT_FALSE(strict) << "the strict check accepted a gap key";
    EXPECT_NE(std::string{strict.message()}.find("GAP KEY"), std::string::npos) << strict.message();
    EXPECT_EQ(dlRes, API_OK) << "the download tolerance no longer matches the S4 field shape";
    EXPECT_EQ(dlHash, file.hash()) << "downloaded bytes differ from the source";
    EXPECT_TRUE(reported) << "event 800043 did not name chunks 0 and 12" << joinLines(gaps);
    removeNode(api, node.get());
}

} // namespace mega::test::integrity
