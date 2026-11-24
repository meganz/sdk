/**
 * @file UploadIntegrityOracle.h
 * @brief Reusable end-to-end upload integrity oracle for bench runners and integration cells.
 *
 * One oracle instance per run. After each completed upload, verify() checks the node:
 *  - the node exists, is a file, and has the local file's size;
 *  - the node key is a full file key; its CTR IV and its AES key are not all zero, and no other
 *    file verified in this run has the same key or the same IV;
 *  - the meta-MAC stored in the node key equals the meta-MAC of the local file computed with the
 *    node key (strict: gaps are never tolerated; level >= Mac);
 *  - optionally (level Download, capped per run) the node downloads with API_OK (the SDK fails a
 *    download whose MAC does not verify with API_EKEY) and the bytes hash to the local file.
 * Run-wide, it counts the SDK's MAC-gap lines (MacGapLogWatch): "Found mac gaps" / "Download MAC
 * matched with missing chunk MACs" (event 800043), and the "Upload token with missing chunk MACs"
 * events (800042, once per event). Under a clean expectation any gap line fails the run, and so
 * does a number of upload-gate events other than IntegrityConfig::expectedGateEvents (default 0;
 * a cell that removes a chunk MAC on purpose expects the gate to refuse that token).
 *
 * Output: one `[INTEGRITY] cell=... file=f<i> size=... ok=0|1 reason=...` line per file (file
 * names are never logged), and one `[INTEGRITY_SUMMARY] ...` line per run.
 *
 * Level from the environment (bench runners): MEGA_BENCH_INTEGRITY = 0|off, 1|mac, 2|download;
 * MEGA_BENCH_INTEGRITY_DL_CAP = max downloads per run (default 1); MEGA_BENCH_INTEGRITY_MAX_FILES
 * = max files MAC-checked per run (default 0 = all; the rest are sampled out, counted, not failed).
 */

#pragma once

#include "integrity/headers/MetaMacCheck.h"
#include "mega/logging.h"
#include "megaapi.h"
#include "sdk_test_utils.h"
#include "stdfs.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace mega::test::integrity
{

enum class IntegrityLevel
{
    Off = 0,
    Mac = 1, // key/IV checks + strict meta-MAC against the local file (no network)
    Download = 2, // Mac + capped download with the SDK's MAC verification + content hash
};

struct IntegrityConfig
{
    IntegrityLevel level = IntegrityLevel::Off;
    int downloadCap = 1;
    int maxMacFiles = 0; // 0 = every file
    bool expectClean = true; // MAC-gap lines and unexpected upload-gate events fail the run
    int expectedGateEvents = 0; // upload-gate (800042) events the cell induces on purpose

    static IntegrityConfig fromEnv(const IntegrityLevel defaultLevel = IntegrityLevel::Off)
    {
        IntegrityConfig c;
        c.level = defaultLevel;
        if (const char* v = std::getenv("MEGA_BENCH_INTEGRITY"))
        {
            const std::string s{v};
            if (s == "0" || s == "off")
                c.level = IntegrityLevel::Off;
            else if (s == "1" || s == "mac")
                c.level = IntegrityLevel::Mac;
            else if (s == "2" || s == "download")
                c.level = IntegrityLevel::Download;
        }
        if (const char* v = std::getenv("MEGA_BENCH_INTEGRITY_DL_CAP"))
            c.downloadCap = std::max(0, std::atoi(v));
        if (const char* v = std::getenv("MEGA_BENCH_INTEGRITY_MAX_FILES"))
            c.maxMacFiles = std::max(0, std::atoi(v));
        return c;
    }

    const char* levelName() const
    {
        switch (level)
        {
            case IntegrityLevel::Off:
                return "off";
            case IntegrityLevel::Mac:
                return "mac";
            case IntegrityLevel::Download:
                return "download";
        }
        return "?";
    }
};

struct IntegrityVerdict
{
    bool ok = false;
    bool sampledOut = false;
    std::string reason;
};

// Node-key layout (FILENODEKEYLENGTH = 32): [0,16) = AES key XOR [16,32); [16,24) = CTR IV;
// [24,32) = meta-MAC.
struct NodeKeyParts
{
    bool valid = false;
    std::string aesKey; // 16 bytes
    std::string ctrIv; // 8 bytes
};

inline NodeKeyParts splitNodeKey(const std::string* nodeKey)
{
    NodeKeyParts p;
    if (!nodeKey || nodeKey->size() != static_cast<size_t>(::mega::FILENODEKEYLENGTH))
        return p;
    p.valid = true;
    p.aesKey.resize(16);
    for (size_t i = 0; i < 16; ++i)
        p.aesKey[i] = static_cast<char>((*nodeKey)[i] ^ (*nodeKey)[i + 16]);
    p.ctrIv = nodeKey->substr(16, 8);
    return p;
}

inline bool allZero(const std::string& s)
{
    return std::all_of(s.begin(),
                       s.end(),
                       [](char c)
                       {
                           return c == 0;
                       });
}

class UploadIntegrityOracle
{
public:
    UploadIntegrityOracle(std::string cell, IntegrityConfig cfg):
        mCell{std::move(cell)},
        mCfg{cfg}
    {
        if (!enabled())
        {
            return;
        }
        MacGapLogWatch::instance().start();
        mWatching = true;
        LOG_info << "[INTEGRITY_CONFIG] cell=" << mCell << " level=" << mCfg.levelName()
                 << " downloadCap=" << mCfg.downloadCap << " maxMacFiles=" << mCfg.maxMacFiles
                 << " expectClean=" << mCfg.expectClean
                 << " expectedGateEvents=" << mCfg.expectedGateEvents;
    }

    ~UploadIntegrityOracle()
    {
        if (mWatching)
            MacGapLogWatch::instance().stop();
    }

    UploadIntegrityOracle(const UploadIntegrityOracle&) = delete;
    UploadIntegrityOracle& operator=(const UploadIntegrityOracle&) = delete;

    bool enabled() const
    {
        return mCfg.level != IntegrityLevel::Off;
    }

    const IntegrityConfig& config() const
    {
        return mCfg;
    }

    // Verifies one uploaded file. `node` may be null (reported as reason=no_node).
    IntegrityVerdict verify(::mega::MegaApi& api, ::mega::MegaNode* node, const fs::path& localPath)
    {
        IntegrityVerdict v;
        if (!enabled())
        {
            v.ok = true;
            v.reason = "disabled";
            return v;
        }
        const size_t idx = mFiles++;
        const auto t0 = std::chrono::steady_clock::now();
        std::error_code ec;
        const auto localSize = static_cast<long long>(fs::file_size(localPath, ec));

        if (mCfg.maxMacFiles > 0 && mMacChecked >= static_cast<size_t>(mCfg.maxMacFiles))
        {
            ++mSampledOut;
            v.ok = true;
            v.sampledOut = true;
            v.reason = "sampled_out";
            logFile(idx, localSize, v, "", 0);
            return v;
        }

        std::string detail;
        v.reason = checkNode(api, node, localPath, localSize, detail);
        v.ok = v.reason == "ok";
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        if (!v.ok)
            ++mFailed;
        logFile(idx, localSize, v, detail, ms);
        return v;
    }

    // Records a file that never produced a node (upload not completed in the window, failed...).
    IntegrityVerdict recordMissing(const fs::path& localPath, const std::string& reason)
    {
        IntegrityVerdict v;
        v.ok = false;
        v.reason = reason;
        if (!enabled())
            return v;
        const size_t idx = mFiles++;
        std::error_code ec;
        const auto localSize = static_cast<long long>(fs::file_size(localPath, ec));
        ++mMissing;
        logFile(idx, localSize, v, "", 0);
        return v;
    }

    size_t gapLines() const
    {
        return MacGapLogWatch::instance().foundMacGaps().size();
    }

    size_t gateLines() const
    {
        return MacGapLogWatch::instance().uploadGateLines().size();
    }

    size_t gateEvents() const
    {
        return MacGapLogWatch::instance().uploadGateEvents();
    }

    // Per-file failures + (clean expectation) any MAC-gap line or a number of upload-gate events
    // other than the expected one. Missing files are reported separately (a timeout is not an
    // integrity verdict).
    bool runOk() const
    {
        if (!enabled())
            return true;
        if (mFailed)
            return false;
        return !mCfg.expectClean ||
               (gapLines() == 0 && gateEvents() == static_cast<size_t>(mCfg.expectedGateEvents));
    }

    size_t failed() const
    {
        return mFailed;
    }

    size_t missing() const
    {
        return mMissing;
    }

    void logSummary() const
    {
        if (!enabled())
            return;
        const auto gaps = MacGapLogWatch::instance().foundMacGaps();
        const auto gate = MacGapLogWatch::instance().uploadGateLines();
        LOG_warn << "[INTEGRITY_SUMMARY] cell=" << mCell << " level=" << mCfg.levelName()
                 << " files=" << mFiles << " macChecked=" << mMacChecked
                 << " sampledOut=" << mSampledOut << " downloaded=" << mDownloaded
                 << " failed=" << mFailed << " missing=" << mMissing
                 << " foundMacGaps=" << gaps.size() << " uploadGateLines=" << gate.size()
                 << " uploadGateEvents=" << gateEvents()
                 << " expectedGateEvents=" << mCfg.expectedGateEvents
                 << " distinctKeys=" << mKeys.size() << " distinctIvs=" << mIvs.size()
                 << " runOk=" << runOk();
        for (const auto& l: gaps)
            LOG_warn << "[INTEGRITY_GAPLINE] " << l;
        for (const auto& l: gate)
            LOG_warn << "[INTEGRITY_GATELINE] " << l;
    }

private:
    std::string checkNode(::mega::MegaApi& api,
                          ::mega::MegaNode* node,
                          const fs::path& localPath,
                          const long long localSize,
                          std::string& detail)
    {
        if (!node)
            return "no_node";
        if (node->getType() != ::mega::MegaNode::TYPE_FILE)
            return "not_a_file";
        if (node->getSize() != localSize)
        {
            detail = "nodeSize=" + std::to_string(node->getSize());
            return "size_mismatch";
        }
        const NodeKeyParts parts = splitNodeKey(node->getNodeKey());
        if (!parts.valid)
            return "no_file_key";
        if (allZero(parts.ctrIv))
            return "iv_zero";
        if (allZero(parts.aesKey))
            return "key_zero";
        if (!mKeys.insert(parts.aesKey).second)
            return "key_reused";
        if (!mIvs.insert(parts.ctrIv).second)
            return "iv_reused";

        ++mMacChecked;
        const auto strict = strictMetaMacMatches(node, localPath);
        if (!strict)
        {
            detail = strict.message();
            if (detail.find("local meta-MAC not computed") != std::string::npos ||
                detail.find("cannot open") != std::string::npos)
                return "local_mac_unavailable";
            return "meta_mac_mismatch";
        }

        if (mCfg.level == IntegrityLevel::Download &&
            mDownloaded < static_cast<size_t>(mCfg.downloadCap))
        {
            ++mDownloaded;
            const auto gapsBefore = MacGapLogWatch::instance().foundMacGaps().size();
            const std::string expected = sdk_test::hashFileHex(localPath);
            const auto [dlRes, dlHash] =
                downloadAndHash(api, node, "integrity_" + std::to_string(mFiles) + ".bin");
            detail = "download=" + std::to_string(dlRes);
            if (dlRes == ::mega::API_EKEY)
                return "download_mac_failed";
            if (dlRes != ::mega::API_OK)
                return "download_failed";
            if (dlHash != expected)
                return "download_hash_mismatch";
            if (MacGapLogWatch::instance().foundMacGaps().size() != gapsBefore)
                return "download_mac_gap_tolerance";
        }
        return "ok";
    }

    void logFile(const size_t idx,
                 const long long size,
                 const IntegrityVerdict& v,
                 const std::string& detail,
                 const long long ms) const
    {
        LOG_warn << "[INTEGRITY] cell=" << mCell << " file=f" << idx << " size=" << size
                 << " ok=" << v.ok << " reason=" << v.reason << " level=" << mCfg.levelName()
                 << " checkMs=" << ms << (detail.empty() ? "" : " detail=") << detail;
    }

    std::string mCell;
    IntegrityConfig mCfg;
    bool mWatching = false;
    size_t mFiles = 0;
    size_t mMacChecked = 0;
    size_t mSampledOut = 0;
    size_t mDownloaded = 0;
    size_t mFailed = 0;
    size_t mMissing = 0;
    std::set<std::string> mKeys;
    std::set<std::string> mIvs;
};

// Convenience for folder-based runners: verifies every local file against the child of
// `folder` with the same name (nodes are looked up by name; missing ones are reported).
inline void verifyFolderUploads(UploadIntegrityOracle& oracle,
                                ::mega::MegaApi& api,
                                ::mega::MegaNode* folder,
                                const std::vector<fs::path>& localPaths)
{
    if (!oracle.enabled())
        return;
    for (const auto& p: localPaths)
    {
        std::unique_ptr<::mega::MegaNode> child;
        if (folder)
            child.reset(api.getChildNode(folder, path_u8string(p.filename()).c_str()));
        if (!child)
            oracle.recordMissing(p, "no_node");
        else
            oracle.verify(api, child.get(), p);
    }
}

} // namespace mega::test::integrity
