/**
 * @file TransferCacheMacMarker_test.cpp
 * @brief Transfer cache records and the folded chunk-MAC prefix of uploads (SDK-6820).
 *
 * Builds without the SDK-6820 fix could cache an upload whose folded chunk-MAC prefix (the
 * condensed entry of chunkmac_map, files over 97.5 MiB) holds a wrong MAC: a structurally valid map
 * that no later check can tell from a good one. Builds with the fix write transfer records with
 * record version 3 (same fields as version 2). Transfer::unserialize, which MegaClient runs for
 * every cached transfer, restarts from byte 0 an upload whose record is older than version 3 and
 * whose chunk MACs are folded; it keeps the transfer key and CTR IV, so the re-sent ciphertext is
 * identical. Records without a fold, and version-3 records, keep their progress.
 *
 * Older builds read record version 3 as version 2: their Transfer::unserialize takes
 * `version > 1 ? 5 : 3` expansion flags and rejects any other flag set, so a downgrade keeps the
 * cached transfers. A cell checks a version-3 record against that parse rule.
 *
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 */

#include "utils.h"

#include <gtest/gtest.h>
#include <mega/filefingerprint.h>
#include <mega/megaapp.h>
#include <mega/megaclient.h>
#include <mega/transfer.h>
#include <mega/utils.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace
{

using ::mega::byte;
using ::mega::CacheableReader;
using ::mega::ChunkedHash;
using ::mega::chunkmac_map;
using ::mega::SymmCipher;

constexpr m_off_t kMiB = 1024 * 1024;
constexpr m_off_t kFileSize = 120 * kMiB + 12345;
// Heads on the chunk lattice (8 ramp chunks of 4.5 MiB, then 1 MiB chunks): past the fold, and
// below it (48 chunk MACs, no condensed entry).
constexpr m_off_t kFoldedHead = 4 * kMiB + kMiB / 2 + 107 * kMiB;
constexpr m_off_t kUnfoldedHead = 4 * kMiB + kMiB / 2 + 40 * kMiB;
constexpr int64_t kCtrIv = 0x0123456789abcdefLL;
constexpr std::uint32_t kFileNo = 7;
const std::string kSessionUrl = "wss://ws.example/ul/tok";

std::array<byte, SymmCipher::KEYLENGTH> testKey()
{
    std::array<byte, SymmCipher::KEYLENGTH> key{};
    for (unsigned i = 0; i < key.size(); ++i)
    {
        key[i] = static_cast<byte>(i * 7 + 3);
    }
    return key;
}

m_off_t chunkLen(const m_off_t pos)
{
    return ChunkedHash::chunkceil(pos, kFileSize) - pos;
}

// The chunk MAC an upload of the chunk at pos builds (one ctr_encrypt over the whole chunk).
chunkmac_map chunkMacs(SymmCipher& cipher, const m_off_t pos)
{
    const auto len = static_cast<size_t>(chunkLen(pos));
    std::vector<byte> buf(len + SymmCipher::BLOCKSIZE, 0);
    for (size_t i = 0; i < len; i += 4096)
    {
        buf[i] = static_cast<byte>(static_cast<size_t>(pos >> 17) ^ (i >> 12) ^ 0x5a);
    }
    chunkmac_map m;
    m.ctr_encrypt(pos, &cipher, buf.data(), static_cast<unsigned>(len), pos, kCtrIv, false);
    return m;
}

// Every chunk in [0, upTo) merged in order, with the fold an upload runs after each merge.
void mergeInOrder(chunkmac_map& macs, SymmCipher& cipher, const m_off_t upTo)
{
    for (m_off_t pos = 0; pos < upTo; pos = ChunkedHash::chunkceil(pos, kFileSize))
    {
        auto m = chunkMacs(cipher, pos);
        macs.finishedUploadChunks(m);
        macs.updateContiguousProgress(kFileSize);
        macs.updateMacsmacProgress(&cipher);
    }
}

int64_t referenceMetaMac()
{
    SymmCipher cipher(testKey().data());
    chunkmac_map all;
    for (m_off_t pos = 0; pos < kFileSize; pos = ChunkedHash::chunkceil(pos, kFileSize))
    {
        auto m = chunkMacs(cipher, pos);
        all.finishedUploadChunks(m);
    }
    return all.macsmac(&cipher);
}

// The serialized map: [count:u16] then [key:m_off_t][ChunkMAC: mac[16], offset:u32, finished].
constexpr size_t kFirstMacAt = sizeof(unsigned short) + sizeof(m_off_t);

// True if the first entry is the condensed entry (offset == unsigned(-1)).
bool startsWithCondensedEntry(const chunkmac_map& macs)
{
    std::string blob;
    macs.serialize(blob);
    unsigned offset = 0;
    if (blob.size() < kFirstMacAt + SymmCipher::BLOCKSIZE + sizeof(offset))
    {
        return false;
    }
    std::memcpy(&offset, blob.data() + kFirstMacAt + SymmCipher::BLOCKSIZE, sizeof(offset));
    return offset == unsigned(-1);
}

// The record MegaClient's transfer cache holds for a transfer of `type` whose chunk MACs reach
// `head`, as Transfer::serialize writes it; an upload is a WS upload (fileno and session URL). The
// chunk MACs are built the same way for both directions. With `poisonFold`, the condensed MAC is
// wrong but the map is structurally valid: what a build without the fix could cache after a
// below-fold re-ack. `cachedMacs`, if given, receives the chunk MACs written to the record.
std::string cachedRecord(::mega::MegaClient& client,
                         const ::mega::direction_t type,
                         const m_off_t head,
                         const bool poisonFold,
                         chunkmac_map* const cachedMacs = nullptr)
{
    ::mega::Transfer t(&client, type);
    t.filekey.bytes.fill(0); // Transfer leaves filekey unset; serialize() writes it
    t.size = kFileSize;
    t.mtime = 1700000000;
    const auto key = testKey();
    std::copy(key.begin(), key.end(), t.transferkey.begin());
    t.ctriv = kCtrIv;
    if (type == ::mega::PUT)
    {
        t.ws_fileno = kFileNo;
        t.ws_session_url = kSessionUrl;
    }
    t.lastaccesstime = 1700000000;

    SymmCipher cipher(key.data());
    chunkmac_map macs;
    mergeInOrder(macs, cipher, head);
    if (poisonFold)
    {
        std::string blob;
        macs.serialize(blob);
        blob[kFirstMacAt] = static_cast<char>(blob[kFirstMacAt] ^ 0x5a);
        const char* ptr = blob.data();
        chunkmac_map poisoned;
        EXPECT_TRUE(poisoned.unserialize(ptr, blob.data() + blob.size()));
        macs = poisoned;
    }
    t.chunkmacs = macs;
    if (cachedMacs)
    {
        *cachedMacs = macs;
    }

    std::string record;
    EXPECT_TRUE(t.serialize(&record));
    return record;
}

// The record of a WS upload (see cachedRecord).
std::string cachedUpload(::mega::MegaClient& client, const m_off_t head, const bool poisonFold)
{
    return cachedRecord(client, ::mega::PUT, head, poisonFold);
}

// The parse rule of Transfer::unserialize in every build since record version 2 (the SDK-6820
// base, v10.22.1, v10.23.0 and develop), field by field, without the fixed build's checks: the
// record version, then `version > 1 ? 5 : 3` expansion flags, the optional fields they announce,
// and no data left.
struct OlderBuildsParse
{
    bool ok = false;
    int version = -1;
    size_t versionAt = 0;
};

OlderBuildsParse parseAsOlderBuilds(const std::string& record)
{
    OlderBuildsParse result;
    CacheableReader r(record);
    ::mega::direction_t type;
    std::string path;
    std::vector<byte> filekey(sizeof(::mega::Transfer::filekey));
    int64_t ctriv = 0;
    int64_t metamac = 0;
    std::array<byte, SymmCipher::KEYLENGTH> transferkey{};
    chunkmac_map macs;
    ::mega::FileFingerprint fingerprint;
    ::mega::FileFingerprint badfp;
    int64_t lastaccesstime = 0;
    int8_t hasUltoken = 0;
    if (!r.unserializedirection(type) || !r.unserializestring(path) ||
        !r.unserializebinary(filekey.data(), filekey.size()) || !r.unserializei64(ctriv) ||
        !r.unserializei64(metamac) ||
        !r.unserializebinary(transferkey.data(), transferkey.size()) ||
        !r.unserializechunkmacs(macs) || !r.unserializefingerprint(fingerprint) ||
        !r.unserializefingerprint(badfp) || !r.unserializei64(lastaccesstime) ||
        !r.unserializei8(hasUltoken))
    {
        return result;
    }
    std::array<byte, ::mega::UPLOADTOKENLEN> ultoken{};
    std::string urls;
    int8_t state = 0;
    uint64_t priority = 0;
    if ((hasUltoken && !r.unserializebinary(ultoken.data(), ultoken.size())) ||
        !r.unserializestring(urls) || !r.unserializei8(state) || !r.unserializeu64(priority))
    {
        return result;
    }
    result.versionAt = static_cast<size_t>(r.ptr - record.data());
    int8_t version = 0;
    unsigned char flags[8] = {0};
    ::mega::NodeHandle downloadHandle;
    uint8_t discarded = 0;
    uint32_t fileno = 0;
    std::string sessionUrl;
    if (!r.unserializei8(version) ||
        (version > 0 && !r.unserializeexpansionflags(flags, version > 1 ? 5 : 3)) ||
        (flags[0] && !r.unserializeNodeHandle(downloadHandle)) ||
        (flags[1] && !r.unserializeu8(discarded)) || (flags[3] && !r.unserializeu32(fileno)) ||
        (flags[4] && !r.unserializestring(sessionUrl)))
    {
        return result;
    }
    result.version = version;
    result.ok = !r.hasdataleft();
    return result;
}

// The record with its version byte set to `version`.
std::string withVersion(std::string record, const int version)
{
    const auto parsed = parseAsOlderBuilds(record);
    EXPECT_TRUE(parsed.ok);
    record[parsed.versionAt] = static_cast<char>(version);
    return record;
}

// Transfer::unserialize, as MegaClient's transfer cache runs it for a cached record.
std::unique_ptr<::mega::Transfer> restore(::mega::MegaClient& client, std::string record)
{
    ::mega::transfer_multimap cached[2];
    std::unique_ptr<::mega::Transfer> t(::mega::Transfer::unserialize(&client, &record, cached));
    cached[0].clear();
    cached[1].clear();
    return t;
}

bool allZero(const byte* data, const size_t len)
{
    return std::all_of(data,
                       data + len,
                       [](const byte b)
                       {
                           return b == 0;
                       });
}

} // namespace

// The compatibility guard for the marker: a version-3 record parses with the rule every older
// build uses (so a downgrade keeps the cached transfers), while a sixth expansion flag, the other
// way to mark a record, makes that rule reject it. Drives the older parse rule on the record that
// Transfer::serialize writes, then the production Transfer::unserialize.
TEST(TransferCacheMacMarker, RecordVersionThreeParsesWithTheOlderBuildsRule)
{
    ::mega::MegaApp app;
    auto client = mt::makeClient(app);
    const auto record = withVersion(cachedUpload(*client, kFoldedHead, false), 3);

    const auto parsed = parseAsOlderBuilds(record);
    EXPECT_TRUE(parsed.ok) << "older builds would drop this record from the transfer cache";
    EXPECT_EQ(parsed.version, 3);

    std::string sixthFlag = withVersion(record, 2);
    sixthFlag[parsed.versionAt + 1 + 5] = 1;
    EXPECT_FALSE(parseAsOlderBuilds(sixthFlag).ok) << "the older rule rejects unknown flags";

    EXPECT_TRUE(restore(*client, record));
}

// Transfer::serialize writes record version 3, and a serialize -> unserialize -> serialize round
// trip keeps it, with the fields of the record.
TEST(TransferCacheMacMarker, RoundTripKeepsRecordVersionThree)
{
    ::mega::MegaApp app;
    auto client = mt::makeClient(app);
    const auto record = cachedUpload(*client, kFoldedHead, false);
    const auto parsed = parseAsOlderBuilds(record);
    ASSERT_TRUE(parsed.ok);
    EXPECT_EQ(parsed.version, 3) << "Transfer::serialize must write record version 3";

    auto t = restore(*client, record);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->pos, kFoldedHead);
    EXPECT_EQ(t->ws_fileno, kFileNo);
    EXPECT_EQ(t->ws_session_url, kSessionUrl);
    std::string again;
    ASSERT_TRUE(t->serialize(&again));
    EXPECT_EQ(again, record);
}

// A version-2 record (what a build without the marker writes) of an upload whose chunk MACs are
// folded, with a wrong condensed MAC: Transfer::unserialize restarts it from byte 0 with the same
// transfer key and CTR IV. Re-sending the whole file then gives the reference meta-MAC.
TEST(TransferCacheMacMarker, UnmarkedFoldedUploadRestartsFromByteZero)
{
    ::mega::MegaApp app;
    auto client = mt::makeClient(app);
    const auto record = withVersion(cachedUpload(*client, kFoldedHead, true), 2);

    auto t = restore(*client, record);
    ASSERT_TRUE(t);
    std::cout << "[cache] unmarked folded upload restored: pos=" << t->pos
              << " entries=" << t->chunkmacs.size() << " fileno=" << t->ws_fileno
              << " url=" << (t->ws_session_url.empty() ? "<none>" : t->ws_session_url) << std::endl;
    ASSERT_EQ(t->pos, 0) << "an unmarked folded upload must restart from byte 0";
    ASSERT_EQ(t->chunkmacs.size(), 0u);
    EXPECT_EQ(t->progresscompleted, 0);
    EXPECT_TRUE(t->ws_session_url.empty()) << "the resume point only exists on that URL";
    EXPECT_FALSE(t->ultoken);

    const auto key = testKey();
    EXPECT_TRUE(std::equal(key.begin(), key.end(), t->transferkey.begin()));
    EXPECT_FALSE(allZero(t->transferkey.data(), t->transferkey.size()));
    EXPECT_EQ(t->ctriv, kCtrIv);
    EXPECT_NE(t->ctriv, 0);

    SymmCipher cipher(t->transferkey.data());
    mergeInOrder(t->chunkmacs, cipher, kFileSize);
    EXPECT_TRUE(t->chunkmacs.coversWholeFile(kFileSize));
    EXPECT_EQ(t->chunkmacs.macsmac(&cipher), referenceMetaMac());
}

// A version-2 record without a fold keeps its progress: nothing in it can hold a wrong condensed
// MAC.
TEST(TransferCacheMacMarker, UnmarkedUploadWithoutFoldKeepsItsProgress)
{
    ::mega::MegaApp app;
    auto client = mt::makeClient(app);
    const auto record = withVersion(cachedUpload(*client, kUnfoldedHead, false), 2);

    auto t = restore(*client, record);
    ASSERT_TRUE(t);
    EXPECT_FALSE(startsWithCondensedEntry(t->chunkmacs));
    EXPECT_EQ(t->pos, kUnfoldedHead);
    EXPECT_EQ(t->ws_fileno, kFileNo);
    EXPECT_EQ(t->ws_session_url, kSessionUrl);
}

// A version-3 record with a fold keeps its progress: a build with the fix folded it.
TEST(TransferCacheMacMarker, MarkedFoldedUploadKeepsItsProgress)
{
    ::mega::MegaApp app;
    auto client = mt::makeClient(app);
    const auto record = withVersion(cachedUpload(*client, kFoldedHead, false), 3);

    auto t = restore(*client, record);
    ASSERT_TRUE(t);
    EXPECT_TRUE(startsWithCondensedEntry(t->chunkmacs));
    EXPECT_EQ(t->pos, kFoldedHead);
    EXPECT_EQ(t->ws_fileno, kFileNo);
    EXPECT_EQ(t->ws_session_url, kSessionUrl);
}

// Downloads never go through the WS merge, so the restart rule is for uploads only: a version-2
// record of a download with folded chunk MACs keeps its progress, its chunk MACs and pos.
TEST(TransferCacheMacMarker, UnmarkedFoldedDownloadKeepsItsProgress)
{
    ::mega::MegaApp app;
    auto client = mt::makeClient(app);
    chunkmac_map cached;
    const auto record =
        withVersion(cachedRecord(*client, ::mega::GET, kFoldedHead, false, &cached), 2);
    ASSERT_TRUE(startsWithCondensedEntry(cached)) << "the cached download must be folded";

    auto t = restore(*client, record);
    ASSERT_TRUE(t);
    EXPECT_EQ(t->type, ::mega::GET);
    EXPECT_TRUE(startsWithCondensedEntry(t->chunkmacs));
    EXPECT_EQ(t->chunkmacs.size(), cached.size());
    SymmCipher cipher(testKey().data());
    EXPECT_EQ(t->chunkmacs.macsmac(&cipher), cached.macsmac(&cipher));
    EXPECT_EQ(t->pos, kFoldedHead);
    EXPECT_EQ(t->progresscompleted, kFoldedHead);
}

// A truncated record is rejected without a crash: Transfer::unserialize returns nullptr for every
// cut point after the local path, for a version-2 record with a fold (the one the restart rule
// rewrites) and for a version-3 one. Cuts start after the local path because Transfer::unserialize
// asserts in debug builds when the record ends within its first two fields.
TEST(TransferCacheMacMarker, TruncatedRecordIsRejected)
{
    ::mega::MegaApp app;
    auto client = mt::makeClient(app);
    const auto marked = cachedUpload(*client, kFoldedHead, false);
    for (const auto& record: {withVersion(marked, 2), marked})
    {
        CacheableReader r(record);
        ::mega::direction_t type{};
        std::string path;
        ASSERT_TRUE(r.unserializedirection(type) && r.unserializestring(path));
        const auto pathEnd = static_cast<size_t>(r.ptr - record.data());
        size_t accepted = 0;
        for (size_t cut = pathEnd; cut < record.size(); ++cut)
        {
            accepted += restore(*client, record.substr(0, cut)) ? 1u : 0u;
        }
        EXPECT_EQ(accepted, 0u) << "cuts at " << pathEnd << ".." << record.size() - 1;
        EXPECT_TRUE(restore(*client, record)) << "the whole record must still restore";
    }
}
