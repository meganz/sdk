/**
 * @file MetaMacCheck.h
 * @brief Strict upload-integrity oracles for the integration tests (SDK-6795).
 *
 * A download plus a hash check cannot see a node key whose meta-MAC misses chunk MACs: the bytes
 * on the server are intact, and the download-side tolerance (`checkMetaMacWithMissingLateEntries`)
 * accepts many such keys, logging only "Found mac gaps". The apps keep that tolerance; our tests do
 * not. A test that uploads checks the node's meta-MAC against the local file's, and fails if the
 * SDK logged a download gap match while it ran. ScopedUploadTokenFoldWatch shows that the key of a
 * large file was built from a folded chunk-MAC map (SDK-6820).
 */

#pragma once

#include "mega/filesystem.h"
#include "mega/logging.h"
#include "mega/testhooks.h"
#include "mega/utils.h"
#include "megaapi.h"
#include "megaapi_impl.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"
#include "stdfs.h"
#include "test.h"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace mega::test::integrity
{

/**
 * @brief Compares the meta-MAC stored in the node key with the meta-MAC of the local file.
 * Never tolerates gaps: any difference is a failure.
 */
inline ::testing::AssertionResult strictMetaMacMatches(::mega::MegaNode* node,
                                                       const fs::path& localPath)
{
    if (!node)
    {
        return ::testing::AssertionFailure() << "strict meta-MAC check: no node";
    }
    const std::string* nodeKey = node->getNodeKey();
    if (!nodeKey || nodeKey->size() != static_cast<size_t>(::mega::FILENODEKEYLENGTH))
    {
        return ::testing::AssertionFailure() << "strict meta-MAC check: node has no file key";
    }

    auto fsa = ::mega::createFSA();
    auto fa = fsa->newfileaccess();
    const auto local = ::mega::LocalPath::fromAbsolutePath(path_u8string(fs::absolute(localPath)));
    if (!fa->fopenForMacRead(local, ::mega::FSLogging::logOnError))
    {
        return ::testing::AssertionFailure()
               << "strict meta-MAC check: cannot open " << path_u8string(localPath);
    }
    const auto [localMac, remoteMac] =
        ::mega::genLocalAndRemoteMetaMac(fa.get(), *nodeKey, ::mega::FILENODE, std::nullopt);
    if (localMac == ::mega::INVALID_META_MAC)
    {
        return ::testing::AssertionFailure()
               << "strict meta-MAC check: local meta-MAC not computed";
    }
    if (localMac != remoteMac)
    {
        std::unique_ptr<char[]> handle(node->getBase64Handle());
        return ::testing::AssertionFailure()
               << "GAP KEY: node " << (handle ? handle.get() : "?") << " stores meta-MAC "
               << remoteMac << " but the local file's meta-MAC is " << localMac;
    }
    return ::testing::AssertionSuccess() << "meta-MAC " << localMac;
}

inline ::testing::AssertionResult strictMetaMacMatches(::mega::MegaApi& api,
                                                       ::mega::MegaHandle nodeHandle,
                                                       const fs::path& localPath)
{
    std::unique_ptr<::mega::MegaNode> node(api.getNodeByHandle(nodeHandle));
    return strictMetaMacMatches(node.get(), localPath);
}

/**
 * @brief Logger that forwards everything to the test logger and keeps the lines that show a gap
 * key: download gap matches ("Found mac gaps", "Download MAC matched with missing chunk MACs") and
 * upload-token gate lines ("Upload token with ... chunk MACs"). One gate event (800042) is logged
 * on several lines (the error itself, the event and its request); uploadGateEvents() counts the
 * error-level lines only, one per event. One instance lives for the whole run (a worker thread
 * may still log just after stop()).
 */
class MacGapLogWatch: public ::mega::Logger
{
public:
    static MacGapLogWatch& instance()
    {
        static auto* watch = new MacGapLogWatch(testOutputLogger());
        return *watch;
    }

    void start()
    {
        {
            std::lock_guard g{mMutex};
            mFoundMacGaps.clear();
            mUploadGateLines.clear();
            mUploadGateEvents = 0;
        }
        ::mega::SimpleLogger::setOutputClass(this);
    }

    void stop()
    {
        ::mega::SimpleLogger::setOutputClass(&mForwardTo);
    }

    void log(const char* time,
             int loglevel,
             const char* source,
             const char* message
#ifdef ENABLE_LOG_PERFORMANCE
             ,
             const char** directMessages,
             size_t* directMessagesSizes,
             unsigned numberMessages
#endif
             ) override
    {
        std::string entry = message ? message : "";
#ifdef ENABLE_LOG_PERFORMANCE
        for (unsigned i = 0; i < numberMessages; ++i)
        {
            entry.append(directMessages[i], directMessagesSizes[i]);
        }
#endif
        if (entry.find("Found mac gaps") != std::string::npos ||
            entry.find("Download MAC matched with missing chunk MACs") != std::string::npos)
        {
            std::lock_guard g{mMutex};
            mFoundMacGaps.push_back(entry);
        }
        else if (entry.find("Upload token with") != std::string::npos &&
                 entry.find("chunk MACs") != std::string::npos)
        {
            std::lock_guard g{mMutex};
            mUploadGateLines.push_back(entry);
            if (loglevel == ::mega::logError)
            {
                ++mUploadGateEvents;
            }
        }

        mForwardTo.log(time,
                       loglevel,
                       source,
                       message
#ifdef ENABLE_LOG_PERFORMANCE
                       ,
                       directMessages,
                       directMessagesSizes,
                       numberMessages
#endif
        );
    }

    std::vector<std::string> foundMacGaps() const
    {
        std::lock_guard g{mMutex};
        return mFoundMacGaps;
    }

    std::vector<std::string> uploadGateLines() const
    {
        std::lock_guard g{mMutex};
        return mUploadGateLines;
    }

    size_t uploadGateEvents() const
    {
        std::lock_guard g{mMutex};
        return mUploadGateEvents;
    }

private:
    explicit MacGapLogWatch(::mega::Logger& forwardTo):
        mForwardTo{forwardTo}
    {}

    ::mega::Logger& mForwardTo;
    mutable std::mutex mMutex;
    std::vector<std::string> mFoundMacGaps;
    std::vector<std::string> mUploadGateLines;
    size_t mUploadGateEvents{0};
};

// Starts the watch for the lifetime of the object (one per test).
class ScopedMacGapLogWatch
{
public:
    ScopedMacGapLogWatch()
    {
        MacGapLogWatch::instance().start();
    }

    ~ScopedMacGapLogWatch()
    {
        MacGapLogWatch::instance().stop();
    }

    ScopedMacGapLogWatch(const ScopedMacGapLogWatch&) = delete;
    ScopedMacGapLogWatch& operator=(const ScopedMacGapLogWatch&) = delete;

    std::vector<std::string> foundMacGaps() const
    {
        return MacGapLogWatch::instance().foundMacGaps();
    }

    std::vector<std::string> uploadGateLines() const
    {
        return MacGapLogWatch::instance().uploadGateLines();
    }
};

/**
 * @brief Records, per file size, the chunk-MAC map of every upload token that reaches the
 * SDK-6795 gate (MegaTestHooks::onUploadTokenChunkMacs, client thread): whether it was complete,
 * whether a prefix of it was folded into the condensed entry (files over ~98.5 MiB), and whether
 * the owning transfer used the WS channel (looked up by the address of its chunkmacs). A complete
 * token is the one the node key is built from, so a test can prove that a folded map built the
 * key of its large file. One per test; it owns the hook while it lives. Builds without
 * MEGASDK_DEBUG_TEST_HOOKS_ENABLED never call the hook: put checks on it under that macro.
 */
class ScopedUploadTokenFoldWatch
{
public:
    explicit ScopedUploadTokenFoldWatch(::mega::MegaApi& api):
        mState{std::make_shared<State>()}
    {
        ::mega::MegaApiImpl* const impl = ::mega::MegaApiImpl::ImplOf(&api);
        ::mega::MegaClient* const client = impl ? impl->getClientForTesting() : nullptr;
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onUploadTokenChunkMacs =
            [state = mState, client](m_off_t fileSize, ::mega::chunkmac_map& macs)
        {
            const bool complete = !macs.coverage(fileSize).missing;
            const bool folded = macs.hasCondensedPrefix();
            bool ws = false;
            bool restarted = false;
            if (client)
            {
                for (const auto& entry: client->multi_transfers[::mega::PUT])
                {
                    const ::mega::Transfer* const t = entry.second;
                    if (t && &t->chunkmacs == &macs)
                    {
                        ws = t->channel == ::mega::Transfer::Channel::WebSocket;
                        restarted = t->uploadRestarts != 0;
                        break;
                    }
                }
            }
            std::lock_guard<std::mutex> lock(state->mutex);
            auto& tokens = state->bySize[fileSize];
            ++tokens.total;
            tokens.foldedComplete += complete && folded ? 1 : 0;
            tokens.ws += ws ? 1 : 0;
            tokens.restarted += restarted ? 1 : 0;
        };
    }

    ~ScopedUploadTokenFoldWatch()
    {
        std::lock_guard<std::mutex> g(::mega::globalMegaTestHooks.mMutex);
        ::mega::globalMegaTestHooks.onUploadTokenChunkMacs = nullptr;
    }

    ScopedUploadTokenFoldWatch(const ScopedUploadTokenFoldWatch&) = delete;
    ScopedUploadTokenFoldWatch& operator=(const ScopedUploadTokenFoldWatch&) = delete;

    // Success if at least one token reached the gate for a file of fileSize bytes and every one
    // of them was complete and folded: no gate refusal (a retry after a refused token fails it).
    // In WS builds, every one also came from a WS transfer. A restart from byte 0 that ends in one
    // good token passes here: use neverRestarted() for that.
    ::testing::AssertionResult foldedKeyFor(const m_off_t fileSize) const
    {
        std::lock_guard<std::mutex> lock(mState->mutex);
        const auto it = mState->bySize.find(fileSize);
        const Tokens tokens = it == mState->bySize.end() ? Tokens{} : it->second;
        bool channelOk = true;
#ifdef MEGA_USE_WSUPLOAD
        channelOk = tokens.ws == tokens.total;
#endif
        if (tokens.total == 0 || tokens.foldedComplete != tokens.total || !channelOk)
        {
            return ::testing::AssertionFailure()
                   << "upload-token gate for the " << fileSize
                   << "-byte file: tokens=" << tokens.total
                   << " completeAndFolded=" << tokens.foldedComplete << " ws=" << tokens.ws
                   << " (want every token complete, folded"
#ifdef MEGA_USE_WSUPLOAD
                   << " and WS"
#endif
                   << ")";
        }
        return ::testing::AssertionSuccess() << "tokens=" << tokens.total;
    }

    // Success if tokens for a file of fileSize bytes reached the gate and none came from a
    // transfer that had restarted from byte 0 (Transfer::uploadRestarts) in this session.
    ::testing::AssertionResult neverRestarted(const m_off_t fileSize) const
    {
        std::lock_guard<std::mutex> lock(mState->mutex);
        const auto it = mState->bySize.find(fileSize);
        const Tokens tokens = it == mState->bySize.end() ? Tokens{} : it->second;
        if (tokens.total == 0 || tokens.restarted != 0)
        {
            return ::testing::AssertionFailure() << "upload-token gate for the " << fileSize
                                                 << "-byte file: tokens=" << tokens.total
                                                 << " fromRestartedTransfer=" << tokens.restarted;
        }
        return ::testing::AssertionSuccess() << "tokens=" << tokens.total;
    }

private:
    struct Tokens
    {
        size_t total = 0;
        size_t foldedComplete = 0;
        size_t ws = 0;
        size_t restarted = 0;
    };

    struct State
    {
        std::mutex mutex;
        std::map<m_off_t, Tokens> bySize;
    };

    std::shared_ptr<State> mState;
};

inline std::string joinLines(const std::vector<std::string>& lines)
{
    std::string out;
    for (const auto& l: lines)
    {
        out += "\n  " + l;
    }
    return out;
}

// Downloads the node and returns {result, sha256 of the downloaded bytes or empty}.
inline std::pair<int, std::string> downloadAndHash(::mega::MegaApi& api,
                                                   ::mega::MegaNode* node,
                                                   const std::string& name)
{
    const fs::path downloadPath = fs::current_path() / ("dl_" + name);
    std::error_code ignore;
    fs::remove(downloadPath, ignore);
    TransferTracker dt(&api);
    api.startDownload(node,
                      path_u8string(downloadPath).c_str(),
                      nullptr,
                      nullptr,
                      false,
                      nullptr,
                      ::mega::MegaTransfer::COLLISION_CHECK_FINGERPRINT,
                      ::mega::MegaTransfer::COLLISION_RESOLUTION_NEW_WITH_N,
                      false,
                      &dt);
    const int result = dt.waitForResult(600);
    std::string hash =
        result == ::mega::API_OK ? sdk_test::hashFileHex(downloadPath) : std::string{};
    fs::remove(downloadPath, ignore);
    return {result, hash};
}

/**
 * @brief The integrity verdict for one uploaded file: strict meta-MAC, download, hash, and no
 * download gap match. Logs one [INTEGRITY] summary line.
 */
inline void expectFullMetaMac(::mega::MegaApi& api,
                              ::mega::MegaNode* node,
                              const fs::path& localPath,
                              const std::string& expectedHash,
                              const ScopedMacGapLogWatch& watch,
                              const std::string& summary)
{
    const auto strict = strictMetaMacMatches(node, localPath);
    const auto [dlRes, dlHash] = downloadAndHash(api, node, path_u8string(localPath.filename()));
    const auto gaps = watch.foundMacGaps();
    const auto gate = watch.uploadGateLines();
    LOG_warn << "[INTEGRITY] " << summary << " strictMac=" << static_cast<bool>(strict)
             << " download=" << dlRes << " hashEqual=" << (dlHash == expectedHash)
             << " foundMacGaps=" << gaps.size() << " uploadGateLines=" << gate.size();
    EXPECT_TRUE(strict);
    EXPECT_EQ(dlRes, ::mega::API_OK) << "download failed (API_EKEY = MAC verification failed)";
    EXPECT_EQ(dlHash, expectedHash) << "downloaded bytes differ from the source";
    EXPECT_TRUE(gaps.empty()) << "the download only verified through the MAC-gap tolerance:"
                              << joinLines(gaps);
}

} // namespace mega::test::integrity
