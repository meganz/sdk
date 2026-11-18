/**
 * @file ChunkMacMapFoldHang_test.cpp
 * @brief WS upload chunk MACs acked again at or below the folded macsmac prefix.
 *
 * chunkmac_map::updateMacsmacProgress (src/utils.cpp) folds the contiguous prefix of an upload's
 * chunk MACs into one condensed entry (files over 97.5 MiB). A WS upload can still get acks for
 * chunks of that prefix: a resumed upload re-sends its restored prefix, the silent-byte-shortfall
 * recovery re-queues un-acked chunks, and a storage-red reset or a cached legacy partial re-sends
 * the file from byte 0.
 *
 * Merged as plain entries (finishedUploadChunks), such acks break the fold. The fold loop runs
 * while macsmacSoFarPos + 5 MiB < progresscontiguous && size() > 101 and only acts when begin() is
 * the condensed entry or a finished chunk 0. An entry below the condensed entry with a key other
 * than 0 is neither, so the loop never ends and the client thread spins. A re-acked chunk 0
 * rewinds the fold and folds a wrong condensed MAC; a re-ack at the condensed key overwrites the
 * folded prefix. Debug builds abort on the chunkmac_map asserts first.
 *
 * The cells check that the WS merge (chunkmac_map::finishedWsUploadChunks, called by
 * MegaClient::wsMergeDrainedChunkMacs) ignores those acks, that the fold loop and the cache
 * restore repair a map that already holds such an entry, and that nothing hangs or changes the
 * meta-MAC. Merges run on a watchdog thread, so a spin is reported as a failure.
 *
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 */

#include <gtest/gtest.h>
#include <mega/utils.h>

#ifdef MEGA_USE_WSUPLOAD
#include "utils.h"

#include <mega/file.h>
#include <mega/megaapp.h>
#include <mega/megaclient.h>
#include <mega/transfer.h>
#include <mega/transfer/ws/ws_encryption.h>
#include <mega/transfer/ws/ws_upload_file.h>
#include <mega/wsupload.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{

using ::mega::byte;
using ::mega::ChunkedHash;
using ::mega::chunkmac_map;

using ::mega::SymmCipher;

constexpr m_off_t kMiB = 1024 * 1024;
// Over 101 chunks, so the fold runs (the loop keeps at least 32 * 3 + 5 entries).
constexpr m_off_t kFileSize = 120 * kMiB + 12345;
// Resume head on the chunk lattice: 8 ramp chunks (4.5 MiB) + 107 one-MiB chunks.
constexpr m_off_t kResumeHead = 4 * kMiB + kMiB / 2 + 107 * kMiB;
constexpr int64_t kCtrIv = 0x0123456789abcdefLL;
constexpr auto kWatchdog = std::chrono::seconds(2);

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

// Plaintext of the chunk at pos, padded with zeros to the cipher block (as WsPool::sendChunk does).
std::vector<byte> plainChunk(const m_off_t pos)
{
    const auto len = static_cast<size_t>(chunkLen(pos));
    std::vector<byte> buf(len + SymmCipher::BLOCKSIZE, 0);
    for (size_t i = 0; i < len; i += 4096)
    {
        buf[i] = static_cast<byte>(static_cast<size_t>(pos >> 17) ^ (i >> 12) ^ 0x5a);
    }
    return buf;
}

// The per-chunk MAC map a WS send builds for one chunk (mega::ws::encryptChunk shape:
// ctr_encrypt with finishesChunk = false; finishedUploadChunks marks it finished on merge).
chunkmac_map ackedChunkMacs(SymmCipher& cipher, const m_off_t pos)
{
    auto buf = plainChunk(pos);
    chunkmac_map m;
    m.ctr_encrypt(pos,
                  &cipher,
                  buf.data(),
                  static_cast<unsigned>(chunkLen(pos)),
                  pos,
                  kCtrIv,
                  false);
    return m;
}

std::vector<m_off_t> chunkStarts(const m_off_t from, const m_off_t to)
{
    std::vector<m_off_t> v;
    for (m_off_t p = from; p < to; p = ChunkedHash::chunkceil(p, kFileSize))
    {
        v.push_back(p);
    }
    return v;
}

// The transfer side of a WS upload: Transfer::chunkmacs plus the transfer cipher.
struct UploadMacs
{
    SymmCipher cipher{testKey().data()};
    chunkmac_map macs;
};

// The WS merge is chunkmac_map::finishedWsUploadChunks. It is detected at compile time, so the
// cells also build against a chunkmac_map without it (where the WS merge is finishedUploadChunks)
// and fail there.
template<typename M, typename = void>
struct HasWsMerge: std::false_type
{};

template<typename M>
struct HasWsMerge<
    M,
    std::void_t<decltype(std::declval<M&>().finishedWsUploadChunks(std::declval<M&>()))>>:
    std::true_type
{};

constexpr bool kHasWsMerge = HasWsMerge<chunkmac_map>::value;

// The per-map step of MegaClient::wsMergeDrainedChunkMacs. Returns the entries it ignored
// (always 0 with finishedUploadChunks).
template<typename M>
size_t wsMergeChunks(M& into, M& acked)
{
    if constexpr (HasWsMerge<M>::value)
    {
        return into.finishedWsUploadChunks(acked);
    }
    else
    {
        into.finishedUploadChunks(acked);
        return 0;
    }
}

// MegaClient::wsMergeDrainedChunkMacs for one drain holding the given acked chunks.
size_t mergeDrain(UploadMacs& u, const std::vector<m_off_t>& acked)
{
    size_t ignored = 0;
    for (const m_off_t pos: acked)
    {
        auto m = ackedChunkMacs(u.cipher, pos);
        ignored += wsMergeChunks(u.macs, m);
    }
    u.macs.updateContiguousProgress(kFileSize);
    u.macs.updateMacsmacProgress(&u.cipher);
    return ignored;
}

// One drain per ack, in order, for every chunk in [0, upTo).
void mergeInOrder(UploadMacs& u, const m_off_t upTo)
{
    for (const m_off_t pos: chunkStarts(0, upTo))
    {
        mergeDrain(u, {pos});
    }
}

// Meta-MAC of the whole file without any folding: the reference value.
int64_t referenceMetaMac()
{
    UploadMacs ref;
    for (const m_off_t pos: chunkStarts(0, kFileSize))
    {
        auto m = ackedChunkMacs(ref.cipher, pos);
        ref.macs.finishedUploadChunks(m);
    }
    return ref.macs.macsmac(&ref.cipher);
}

// Key of the first map entry (the condensed entry once folding started), read from the
// serialized form: [count:u16][key:m_off_t][ChunkMAC]...
m_off_t firstKey(const chunkmac_map& m)
{
    std::string blob;
    m.serialize(blob);
    m_off_t key = -1;
    if (blob.size() >= sizeof(unsigned short) + sizeof(m_off_t))
    {
        std::memcpy(&key, blob.data() + sizeof(unsigned short), sizeof(key));
    }
    return key;
}

// Count written by a watchdog worker. Shared, because a timed-out worker is detached and may still
// write after the test frame is gone.
using SharedCount = std::shared_ptr<std::atomic<size_t>>;

SharedCount sharedCount()
{
    return std::make_shared<std::atomic<size_t>>(0);
}

// Runs f on its own thread. True if it returned within the watchdog. On a timeout the thread is
// detached and keeps spinning; the caller must leak everything f references, and f must not
// reference the caller's stack.
bool returnsWithin(std::function<void()> f, const std::chrono::seconds limit = kWatchdog)
{
    std::promise<void> done;
    auto finished = done.get_future();
    std::thread worker(
        [fn = std::move(f), promise = std::move(done)]() mutable
        {
            fn();
            promise.set_value();
        });
    if (finished.wait_for(limit) == std::future_status::ready)
    {
        worker.join();
        return true;
    }
    worker.detach();
    return false;
}

#ifdef NDEBUG
constexpr bool kChunkMacAsserts = false;
#else
constexpr bool kChunkMacAsserts = true;
#endif

// With finishedWsUploadChunks the below-fold states never form through the WS merge, so the cells
// also run in debug builds; without it the chunkmac_map asserts abort first.
#define SKIP_UNLESS_RELEASE_ASSERTS() \
    do \
    { \
        if (kChunkMacAsserts && !kHasWsMerge) \
        { \
            GTEST_SKIP() << "debug build: chunkmac_map asserts abort first"; \
        } \
    } \
    while (false)
// For cells that insert below the fold through the legacy finishedUploadChunks on purpose.
#define SKIP_IN_DEBUG() \
    do \
    { \
        if (kChunkMacAsserts) \
        { \
            GTEST_SKIP() << "debug build: finishedUploadChunks asserts on a below-fold key"; \
        } \
    } \
    while (false)

} // namespace

// Harness check: an in-order WS merge folds down to 101 entries, the condensed
// entry trails the contiguous head by about 100 MiB (the log shows the same lag), and the
// meta-MAC equals the unfolded reference.
TEST(ChunkMacMapFoldHang, InOrderWsMergeFoldsToSteadyState)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    UploadMacs u;
    mergeInOrder(u, kFileSize);
    std::cout << "[fold] steady state: entries=" << u.macs.size() << " fold=" << firstKey(u.macs)
              << " contiguous=" << kFileSize << " lag=" << (kFileSize - firstKey(u.macs))
              << std::endl;
    EXPECT_EQ(u.macs.size(), 32u * 3u + 5u);
    EXPECT_GT(firstKey(u.macs), 5 * kMiB);
    EXPECT_EQ(u.macs.macsmac(&u.cipher), referenceMetaMac());
}

// One re-acked chunk below the fold, key != 0. The field log shape: the client thread's last line
// is "Upload chunk completed: 786432", below the condensed entry, and it never logs again.
TEST(ChunkMacMapFoldHang, ReackedChunkBelowFoldMustNotHangMerge)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    auto u = std::make_unique<UploadMacs>();
    mergeInOrder(*u, kFileSize);
    const m_off_t fold = firstKey(u->macs);
    ASSERT_GT(fold, 786432);

    UploadMacs* const raw = u.get();
    const bool returned = returnsWithin(
        [raw]
        {
            mergeDrain(*raw, {786432});
        });
    if (!returned)
    {
        u.release(); // the spinning thread still uses it
        std::cout << "[fold] HANG: merge of re-acked chunk 786432 below fold " << fold
                  << " did not return within " << kWatchdog.count() << " s" << std::endl;
    }
    EXPECT_TRUE(returned) << "updateMacsmacProgress never returned (client thread hang)";
}

// Drain 1 holds re-acked chunks 786432, 0 and 131072. Merged as plain entries, begin() is chunk 0,
// so branch 2 rewinds the fold to 0 and branch 1 then folds the re-acked chunks and the old
// condensed MAC as if it were a chunk MAC, skipping the erased chunks in between. That returns,
// with a wrong condensed MAC that the transfer cache commits; drain 2 (393216) then hangs.
TEST(ChunkMacMapFoldHang, ReackedChunkZeroBelowFoldMustKeepMetaMacAndNotHang)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    const int64_t reference = referenceMetaMac();
    auto u = std::make_unique<UploadMacs>();
    mergeInOrder(*u, kFileSize);
    const m_off_t fold = firstKey(u->macs);
    ASSERT_EQ(u->macs.macsmac(&u->cipher), reference);

    UploadMacs* const raw = u.get();
    ASSERT_TRUE(returnsWithin(
        [raw]
        {
            mergeDrain(*raw, {786432, 0, 131072});
        }))
        << "drain 1 was expected to return (chunk 0 takes branch 2)";
    const int64_t afterDrain1 = u->macs.macsmac(&u->cipher);
    std::cout << "[fold] drain 1: fold " << fold << " -> " << firstKey(u->macs)
              << " entries=" << u->macs.size()
              << " metaMacEqualsReference=" << (afterDrain1 == reference)
              << " coversWholeFile(SDK-6795 gate)=" << u->macs.coversWholeFile(kFileSize)
              << std::endl;
    EXPECT_EQ(afterDrain1, reference) << "the folded prefix no longer matches the file's chunks";

    const bool returned = returnsWithin(
        [raw]
        {
            mergeDrain(*raw, {393216});
        });
    if (!returned)
    {
        u.release();
        std::cout << "[fold] HANG: drain 2 (393216) did not return within " << kWatchdog.count()
                  << " s" << std::endl;
    }
    EXPECT_TRUE(returned) << "updateMacsmacProgress never returned (client thread hang)";
}

// ---- Re-acks at and below the condensed key; stale below-fold entries ---------------------------

namespace
{

// Plaintext of the chunk at pos after a local modification (different bytes, same size).
chunkmac_map modifiedChunkMacs(SymmCipher& cipher, const m_off_t pos)
{
    auto buf = plainChunk(pos);
    for (size_t i = 0; i < static_cast<size_t>(chunkLen(pos)); i += 512)
    {
        buf[i] ^= 0xa5;
    }
    chunkmac_map m;
    m.ctr_encrypt(pos,
                  &cipher,
                  buf.data(),
                  static_cast<unsigned>(chunkLen(pos)),
                  pos,
                  kCtrIv,
                  false);
    return m;
}

// Serialized form of `macs` with one extra finished entry for `strayPos` placed first, the way a
// cache written after a below-fold merge would hold it (std::map order: the stray key sorts
// before the condensed key). Format: [count:u16][key:m_off_t][ChunkMAC]...
std::string blobWithStrayEntry(const chunkmac_map& macs, SymmCipher& cipher, const m_off_t strayPos)
{
    std::string blob;
    macs.serialize(blob);
    chunkmac_map single;
    auto acked = ackedChunkMacs(cipher, strayPos);
    single.finishedUploadChunks(acked); // empty target: no fold, no assert
    std::string strayBlob;
    single.serialize(strayBlob);
    unsigned short count = 0;
    std::memcpy(&count, blob.data(), sizeof(count));
    const unsigned short newCount = static_cast<unsigned short>(count + 1);
    std::string out(reinterpret_cast<const char*>(&newCount), sizeof(newCount));
    out += strayBlob.substr(sizeof(unsigned short)); // the stray entry
    out += blob.substr(sizeof(unsigned short)); // condensed entry, then the rest
    return out;
}

} // namespace

// A re-acked chunk whose key EQUALS the condensed key. Merged as a plain entry, it overwrites the
// condensed entry with that chunk's own MAC: no spin (the entry count is unchanged), but macsmac()
// then starts from a raw chunk MAC and drops the [0, fold) prefix, while coverage() still reports
// the file complete, and the next below-fold key hangs. The WS merge ignores keys <= the
// condensed key, so the re-ack is ignored.
TEST(ChunkMacMapFoldHang, ReackedChunkAtFoldKeyMustKeepCondensedEntry)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    const int64_t reference = referenceMetaMac();
    auto u = std::make_unique<UploadMacs>();
    mergeInOrder(*u, kFileSize);
    const m_off_t fold = firstKey(u->macs);
    const size_t entries = u->macs.size();
    ASSERT_EQ(u->macs.macsmac(&u->cipher), reference);

    UploadMacs* const raw = u.get();
    const SharedCount ignored = sharedCount();
    ASSERT_TRUE(returnsWithin(
        [raw, fold, ignored]
        {
            *ignored += mergeDrain(*raw, {fold});
        }))
        << "a re-ack at the fold key does not add an entry, so it was expected to return";
    const int64_t after = u->macs.macsmac(&u->cipher);
    std::cout << "[fold] key==fold re-ack: fold=" << fold << " ignored=" << *ignored << " entries "
              << entries << "->" << u->macs.size() << " firstKey=" << firstKey(u->macs)
              << " metaMacEqualsReference=" << (after == reference)
              << " coversWholeFile(SDK-6795 gate)=" << u->macs.coversWholeFile(kFileSize)
              << std::endl;
    EXPECT_EQ(after, reference) << "the condensed entry was overwritten by a raw chunk MAC";
    EXPECT_EQ(u->macs.size(), entries);

    const bool returned = returnsWithin(
        [raw]
        {
            mergeDrain(*raw, {786432});
        });
    if (!returned)
    {
        u.release();
        std::cout << "[fold] HANG: below-fold re-ack after the key==fold overwrite" << std::endl;
    }
    EXPECT_TRUE(returned) << "updateMacsmacProgress never returned (client thread hang)";
    if (returned)
    {
        std::cout << "[fold] key==fold then below-fold re-ack: metaMacEqualsReference="
                  << (u->macs.macsmac(&u->cipher) == reference)
                  << " coversWholeFile(SDK-6795 gate)=" << u->macs.coversWholeFile(kFileSize)
                  << std::endl;
        EXPECT_EQ(u->macs.macsmac(&u->cipher), reference);
    }
}

// Every chunk at or below the fold re-acked, in one drain and then one per drain (a resumed
// upload re-sends the whole restored prefix, chunk 0 first). A re-sent chunk has the same transfer
// key, CTR IV, offset and bytes (the unchanged-file checks at restore and completion guarantee the
// bytes), so its MAC is the one already inside the condensed prefix and ignoring it loses nothing.
// Meta-MAC, entry count, condensed key and coverage must not change.
TEST(ChunkMacMapFoldHang, WsMergeIgnoresBelowFoldReacksAndKeepsReferenceMetaMac)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    const int64_t reference = referenceMetaMac();
    auto u = std::make_unique<UploadMacs>();
    mergeInOrder(*u, kFileSize);
    const m_off_t fold = firstKey(u->macs);
    const size_t entries = u->macs.size();
    const auto prefix = chunkStarts(0, ChunkedHash::chunkceil(fold, kFileSize)); // [0, fold]

    // The re-acked chunks' MACs are computed first, so that the watchdog times only the merge and
    // the fold (encryption is slow under valgrind).
    auto prefixMacs = std::make_shared<std::vector<chunkmac_map>>();
    for (const m_off_t pos: prefix)
    {
        prefixMacs->push_back(ackedChunkMacs(u->cipher, pos));
    }
    UploadMacs* const raw = u.get();
    const SharedCount ignored = sharedCount();
    bool returned = returnsWithin(
        [raw, prefixMacs, ignored]
        {
            for (auto& m: *prefixMacs)
            {
                *ignored += wsMergeChunks(raw->macs, m);
            }
            raw->macs.updateContiguousProgress(kFileSize);
            raw->macs.updateMacsmacProgress(&raw->cipher);
        });
    if (!returned)
    {
        u.release();
        ADD_FAILURE() << "HANG: one drain holding the whole folded prefix";
        return;
    }
    std::cout << "[fold] prefix re-ack (one drain): chunks=" << prefix.size()
              << " ignored=" << *ignored << " entries " << entries << "->" << u->macs.size()
              << " fold " << fold << "->" << firstKey(u->macs)
              << " metaMacEqualsReference=" << (u->macs.macsmac(&u->cipher) == reference)
              << std::endl;
    EXPECT_EQ(*ignored, prefix.size());
    EXPECT_EQ(u->macs.size(), entries);
    EXPECT_EQ(firstKey(u->macs), fold);
    EXPECT_EQ(u->macs.macsmac(&u->cipher), reference);
    EXPECT_TRUE(u->macs.coversWholeFile(kFileSize));

    for (const m_off_t pos: prefix)
    {
        returned = returnsWithin(
            [raw, pos]
            {
                mergeDrain(*raw, {pos});
            });
        if (!returned)
        {
            u.release();
            ADD_FAILURE() << "HANG: per-drain re-ack of " << pos;
            return;
        }
    }
    EXPECT_EQ(u->macs.size(), entries);
    EXPECT_EQ(firstKey(u->macs), fold);
    EXPECT_EQ(u->macs.macsmac(&u->cipher), reference);
}

// The ignored re-ack carries a different MAC (the local bytes changed between the two reads). The
// WS merge still ignores it and the fold keeps the MAC of the first read: the merge never mixes two
// reads of one chunk. A changed file is the job of the unchanged-file checks (fingerprint at
// restore, wsVerifyUploadUnchanged at completion), not of the MAC merge.
TEST(ChunkMacMapFoldHang, WsMergeKeepsFirstAcceptedMacWhenBelowFoldReackDiffers)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    const int64_t reference = referenceMetaMac();
    auto u = std::make_unique<UploadMacs>();
    mergeInOrder(*u, kFileSize);
    const size_t entries = u->macs.size();

    UploadMacs* const raw = u.get();
    const SharedCount ignored = sharedCount();
    const bool returned = returnsWithin(
        [raw, ignored]
        {
            auto changed = modifiedChunkMacs(raw->cipher, 786432);
            *ignored += wsMergeChunks(raw->macs, changed);
            raw->macs.updateContiguousProgress(kFileSize);
            raw->macs.updateMacsmacProgress(&raw->cipher);
        });
    if (!returned)
    {
        u.release();
        ADD_FAILURE() << "HANG: below-fold re-ack with a different MAC";
        return;
    }
    EXPECT_EQ(*ignored, 1u);
    EXPECT_EQ(u->macs.size(), entries);
    EXPECT_EQ(u->macs.macsmac(&u->cipher), reference);
}

// The fold loop alone: below-fold entries that bypassed the WS merge (a map written by a build
// without the WS merge filter; here chunkmac_map::finishedUploadChunksForTesting) are erased by the
// fold loop instead of spinning: those chunks are already inside the condensed MAC.
TEST(ChunkMacMapFoldHang, FoldLoopHealsBelowFoldEntryInsteadOfSpinning)
{
    const int64_t reference = referenceMetaMac();
    auto u = std::make_unique<UploadMacs>();
    mergeInOrder(*u, kFileSize);
    const size_t entries = u->macs.size();
    const m_off_t fold = firstKey(u->macs);

    UploadMacs* const raw = u.get();
    const bool returned = returnsWithin(
        [raw]
        {
            for (const m_off_t pos: {m_off_t{786432}, m_off_t{0}, m_off_t{131072}})
            {
                auto m = ackedChunkMacs(raw->cipher, pos);
                raw->macs.finishedUploadChunksForTesting(m); // no below-fold filter
            }
            raw->macs.updateContiguousProgress(kFileSize);
            raw->macs.updateMacsmacProgress(&raw->cipher);
        });
    if (!returned)
    {
        u.release();
        ADD_FAILURE() << "HANG: fold loop with below-fold entries at begin()";
        return;
    }
    std::cout << "[fold] fold-loop repair: entries " << entries << "->" << u->macs.size()
              << " fold " << fold << "->" << firstKey(u->macs)
              << " metaMacEqualsReference=" << (u->macs.macsmac(&u->cipher) == reference)
              << std::endl;
    EXPECT_EQ(u->macs.size(), entries);
    EXPECT_EQ(firstKey(u->macs), fold);
    EXPECT_EQ(u->macs.macsmac(&u->cipher), reference);
}

// The fold loop when the condensed entry itself was overwritten by a plain chunk MAC (a merge
// without the filter, at the condensed key): the folded prefix is gone, so the map must report it
// as missing (coverage() fails from byte 0, and the SDK-6795 gate refuses the node key) instead of
// building a meta-MAC without it, and later merges must neither spin nor fold again on top of it.
TEST(ChunkMacMapFoldHang, FoldLoopReportsOverwrittenCondensedEntryAsMissing)
{
    auto u = std::make_unique<UploadMacs>();
    mergeInOrder(*u, kResumeHead);
    const m_off_t fold = firstKey(u->macs);
    ASSERT_GT(fold, 0);
    ASSERT_TRUE(u->macs.coversWholeFile(kResumeHead));

    UploadMacs* const raw = u.get();
    bool returned = returnsWithin(
        [raw, fold]
        {
            auto m = ackedChunkMacs(raw->cipher, fold);
            raw->macs.finishedUploadChunksForTesting(m); // overwrites the condensed entry
            raw->macs.updateContiguousProgress(kFileSize);
            raw->macs.updateMacsmacProgress(&raw->cipher);
        });
    if (!returned)
    {
        u.release();
        ADD_FAILURE() << "HANG: fold loop after the condensed entry was overwritten";
        return;
    }
    const auto lost = u->macs.coverage(kResumeHead);
    std::cout << "[fold] condensed entry overwritten at " << fold << ": missing=" << lost.missing
              << " firstMissing=" << lost.firstMissing << " entries=" << u->macs.size()
              << std::endl;
    EXPECT_GT(lost.missing, 0u) << "the lost prefix must not count as covered";
    EXPECT_EQ(lost.firstMissing, 0);

    // The rest of the file is acked through the WS merge: no spin, and the prefix stays missing.
    returned = returnsWithin(
        [raw]
        {
            for (const m_off_t pos: chunkStarts(kResumeHead, kFileSize))
            {
                mergeDrain(*raw, {pos});
            }
        },
        std::chrono::seconds(10));
    if (!returned)
    {
        u.release();
        ADD_FAILURE() << "HANG: merge after the condensed entry was overwritten";
        return;
    }
    EXPECT_FALSE(u->macs.coversWholeFile(kFileSize));
    EXPECT_EQ(u->macs.coverage(kFileSize).firstMissing, 0);
}

// The fold loop with a hole right after the condensed entry while progresscontiguous still says
// the prefix is contiguous: it must stop at the hole instead of folding the next, non-adjacent
// chunk into the condensed MAC. Once the missing chunk is merged, folding goes on and the meta-MAC
// is the reference.
TEST(ChunkMacMapFoldHang, FoldLoopDoesNotFoldPastAHole)
{
    const int64_t reference = referenceMetaMac();
    auto u = std::make_unique<UploadMacs>();
    mergeInOrder(*u, kResumeHead);
    const m_off_t fold = firstKey(u->macs);
    const m_off_t next = ChunkedHash::chunkceil(fold, kFileSize);
    const size_t entries = u->macs.size();
    ASSERT_TRUE(u->macs.dropChunkMacForTesting(next));

    UploadMacs* const raw = u.get();
    bool returned = returnsWithin(
        [raw]
        {
            // Acks past the hole, folding with the progresscontiguous of the full prefix (no
            // updateContiguousProgress): the loop condition holds, the next entry is not adjacent.
            for (const m_off_t pos: chunkStarts(kResumeHead, kResumeHead + 8 * kMiB))
            {
                auto m = ackedChunkMacs(raw->cipher, pos);
                raw->macs.finishedUploadChunksForTesting(m);
                raw->macs.updateMacsmacProgress(&raw->cipher);
            }
        });
    if (!returned)
    {
        u.release();
        ADD_FAILURE() << "HANG: fold loop with a hole after the condensed entry";
        return;
    }
    std::cout << "[fold] hole after the condensed entry at " << next << ": fold " << fold << "->"
              << firstKey(u->macs) << " entries " << entries << "->" << u->macs.size() << std::endl;
    ASSERT_EQ(firstKey(u->macs), fold) << "the fold must stop at the hole";

    returned = returnsWithin(
        [raw, next]
        {
            mergeDrain(*raw, {next});
            for (const m_off_t pos: chunkStarts(kResumeHead + 8 * kMiB, kFileSize))
            {
                mergeDrain(*raw, {pos});
            }
        },
        std::chrono::seconds(10));
    if (!returned)
    {
        u.release();
        ADD_FAILURE() << "HANG: merge after the hole was filled";
        return;
    }
    EXPECT_GT(firstKey(u->macs), next) << "folding goes on once the hole is filled";
    EXPECT_EQ(u->macs.macsmac(&u->cipher), reference);
    EXPECT_TRUE(u->macs.coversWholeFile(kFileSize));
}

// Persisted state: a transfer cache that holds a stray entry below the condensed entry (written by
// a build whose WS merge kept such entries) is restored, and the upload goes on to the end of the
// file. The restore or the first fold must drop the stray entry; the meta-MAC must equal the
// reference.
TEST(ChunkMacMapFoldHang, RestoredCacheWithBelowFoldEntryHealsAndKeepsMetaMac)
{
    if (!kHasWsMerge)
    {
        SKIP_IN_DEBUG(); // without the repair, unserialize asserts the condensed entry is first
    }
    const int64_t reference = referenceMetaMac();
    UploadMacs before;
    mergeInOrder(before, kResumeHead);
    const m_off_t fold = firstKey(before.macs);
    ASSERT_GT(fold, 786432);
    const std::string blob = blobWithStrayEntry(before.macs, before.cipher, 786432);

    auto u = std::make_unique<UploadMacs>();
    const char* ptr = blob.data();
    ASSERT_TRUE(u->macs.unserialize(ptr, blob.data() + blob.size()));
    m_off_t pos = 0;
    m_off_t completed = 0;
    u->macs.calcprogress(kFileSize, pos, completed);
    std::cout << "[fold] restored stray: entries=" << u->macs.size()
              << " firstKey=" << firstKey(u->macs) << " fold=" << fold << " pos=" << pos
              << std::endl;
    EXPECT_EQ(pos, kResumeHead);

    UploadMacs* const raw = u.get();
    const bool returned = returnsWithin(
        [raw]
        {
            for (const m_off_t p: chunkStarts(kResumeHead, kFileSize))
            {
                mergeDrain(*raw, {p}); // the resumed attempt sends [head, size)
            }
        },
        std::chrono::seconds(10));
    if (!returned)
    {
        u.release();
        ADD_FAILURE() << "HANG: merge after restoring a cache with a below-fold entry";
        return;
    }
    EXPECT_EQ(u->macs.size(), 32u * 3u + 5u);
    EXPECT_EQ(u->macs.macsmac(&u->cipher), reference);
    EXPECT_TRUE(u->macs.coversWholeFile(kFileSize));
}

#ifdef MEGA_USE_WSUPLOAD

namespace
{

// A PUT transfer restored from the transfer cache with a live WS session URL: chunk MACs for
// [0, resumeHead) as a WS merge left them (folded), serialized and restored the way
// Transfer::unserialize does (unserialize + calcprogress sets pos to the contiguous head).
class RestoredWsUpload
{
public:
    explicit RestoredWsUpload(mega::MegaClient& client):
        mFile(std::make_unique<mega::File>()),
        mTransfer(std::make_unique<mega::Transfer>(&client, mega::PUT))
    {
        const auto path = mega::LocalPath::fromAbsolutePath("foldhang_resumed.bin");
        mFile->setLocalname(path);
        mFile->size = kFileSize;
        mFile->mtime = 1700000000;
        mega::Transfer& t = *mTransfer;
        t.localfilename = path;
        t.size = kFileSize;
        t.files.push_back(mFile.get());
        t.ws_fileno = 7;
        t.ws_session_url = "wss://ws.example/ul/tok";

        UploadMacs before;
        mergeInOrder(before, kResumeHead);
        std::string blob;
        before.macs.serialize(blob);
        const char* ptr = blob.data();
        EXPECT_TRUE(t.chunkmacs.unserialize(ptr, blob.data() + blob.size()));
        m_off_t completed = 0;
        t.chunkmacs.calcprogress(t.size, t.pos, completed);
        t.setProgresscompleted(completed);
    }

    ~RestoredWsUpload()
    {
        mTransfer.reset();
        mFile.reset();
    }

    mega::Transfer& transfer()
    {
        return *mTransfer;
    }

private:
    std::unique_ptr<mega::File> mFile;
    std::unique_ptr<mega::Transfer> mTransfer;
};

} // namespace

// A resumed upload, driven through the engine's own bookkeeping without a network. After a
// restart the WsUploadFile resumes at the restored head with an empty acked-interval set. This
// attempt sends [head, size); every chunk is acked with opcode 1 (MAC merged, range acked, bytes
// credited) except one answered AlreadyOnServer (opcode 2: MAC merged, nothing acked or
// credited). That leaves the silent-byte-shortfall state, and the watchdog's
// collectUnackedGapChunks re-queues the opcode-2 chunk and the whole restored prefix [0, head).
// The re-sent chunks build fresh MAC updates and their acks merge below the condensed entry.
// The cell does not depend on whether the restored prefix is re-queued: it replays the ack of
// EVERY re-queued chunk, in requeue order, and requires that the merge neither hangs nor changes
// the meta-MAC, the fold or the coverage.
TEST(ChunkMacMapFoldHang, ResumedWsGapRequeueOfRestoredPrefixMustNotHangOrCorrupt)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    const int64_t reference = referenceMetaMac();
    mega::MegaApp app;
    auto client = mt::makeClient(app);
    RestoredWsUpload restored(*client);
    mega::Transfer& t = restored.transfer();
    ASSERT_EQ(t.pos, kResumeHead);
    const m_off_t fold = firstKey(t.chunkmacs);
    ASSERT_GT(fold, 0);
    ASSERT_LT(fold + 5 * kMiB, kResumeHead);

    mega::ws::WsUploadFile uf(*client, t, t.ws_fileno);
    ASSERT_EQ(uf.headPos(), kResumeHead);
    ASSERT_EQ(uf.bytesConfirmed(), kResumeHead);

    // Transfer-side copy that the merges run on (a hang must not strand the Transfer).
    auto u = std::make_unique<UploadMacs>();
    u->macs = t.chunkmacs;

    const auto attempt = chunkStarts(kResumeHead, kFileSize);
    ASSERT_GE(attempt.size(), 3u);
    const m_off_t opcode2Chunk = attempt[1];
    for (const m_off_t pos: attempt)
    {
        const int len = static_cast<int>(chunkLen(pos));
        uf.advanceHead(len); // WsPool send path
        auto plain = plainChunk(pos);
        auto macs = mega::ws::encryptChunk(testKey(), kCtrIv, pos, len, plain.data());
        if (pos != opcode2Chunk)
        {
            uf.onServerConfirmedBytes(len); // opcode 1: credit
            uf.markRangeAcked(pos, pos + len); // opcode 1: acked interval
        }
        wsMergeChunks(u->macs, macs); // opcode 1 and opcode 2 both apply the MAC update
        u->macs.updateContiguousProgress(kFileSize);
        u->macs.updateMacsmacProgress(&u->cipher);
    }
    uf.markEOF();
    ASSERT_EQ(uf.headPos(), kFileSize);
    const m_off_t shortfall = kFileSize - uf.bytesConfirmed();
    EXPECT_EQ(shortfall, chunkLen(opcode2Chunk)) << "silent byte-shortfall state";
    const m_off_t foldBeforeRequeue = firstKey(u->macs);
    const size_t entriesBeforeRequeue = u->macs.size();
    ASSERT_EQ(u->macs.macsmac(&u->cipher), reference) << "harness: the resumed attempt itself";

    std::vector<mega::ws::WsChunk> gaps;
    const auto requeued = uf.collectUnackedGapChunks(gaps); // ws_pool_mgr.cpp shortfall recovery
    size_t belowHead = 0;
    size_t belowFold = 0;
    for (const auto& c: gaps)
    {
        belowHead += c.pos < kResumeHead;
        belowFold += c.pos <= foldBeforeRequeue;
    }
    // Informational: the resumed WsUploadFile starts with an empty acked-interval set, so the
    // restored prefix is re-queued too (belowHead > 0). The assertions below do not depend on it.
    std::cout << "[fold] resumed head=" << kResumeHead << " fold=" << foldBeforeRequeue
              << " shortfall=" << shortfall << " re-queued=" << requeued
              << " belowHead=" << belowHead << " belowFold=" << belowFold << std::endl;

    // The acks of every re-queued chunk, one drain each, in requeue order (the first is chunk 0
    // when the prefix is re-queued).
    UploadMacs* const raw = u.get();
    const SharedCount ignored = sharedCount();
    for (const auto& c: gaps)
    {
        const m_off_t pos = c.pos;
        const bool returned = returnsWithin(
            [raw, pos, ignored]
            {
                *ignored += mergeDrain(*raw, {pos});
            });
        if (!returned)
        {
            u.release();
            std::cout << "[fold] HANG: merge of re-acked gap chunk " << pos
                      << " did not return within " << kWatchdog.count() << " s" << std::endl;
            ADD_FAILURE() << "updateMacsmacProgress never returned (client thread hang)";
            return;
        }
    }
    const int64_t after = u->macs.macsmac(&u->cipher);
    std::cout << "[fold] requeue acks merged: ignored=" << *ignored << " entries "
              << entriesBeforeRequeue << "->" << u->macs.size() << " fold " << foldBeforeRequeue
              << "->" << firstKey(u->macs) << " metaMacEqualsReference=" << (after == reference)
              << " coversWholeFile=" << u->macs.coversWholeFile(kFileSize) << std::endl;
    EXPECT_EQ(after, reference) << "the re-sent prefix changed the folded meta-MAC";
    EXPECT_TRUE(u->macs.coversWholeFile(kFileSize));
    EXPECT_EQ(firstKey(u->macs), foldBeforeRequeue);
    EXPECT_EQ(u->macs.size(), entriesBeforeRequeue);
    if (kHasWsMerge)
    {
        EXPECT_EQ(*ignored, belowFold) << "every re-ack at or below the fold must be ignored";
    }
}

// No restart needed: a fresh upload whose early chunk 1966080 was answered AlreadyOnServer
// (opcode 2, e.g. a resend after a connection kill) has its MAC merged and folded but never
// enters the acked-interval set. When the shortfall watchdog fires at end of file, the gap
// requeue re-sends it and its ack merges below the condensed entry.
TEST(ChunkMacMapFoldHang, FreshWsUploadOpcode2ChunkRequeueMustNotHangMerge)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    mega::MegaApp app;
    auto client = mt::makeClient(app);
    mega::File file;
    file.setLocalname(mega::LocalPath::fromAbsolutePath("foldhang_fresh.bin"));
    file.size = kFileSize;
    file.mtime = 1700000000;
    auto t = std::make_unique<mega::Transfer>(client.get(), mega::PUT);
    t->localfilename = file.getLocalname();
    t->size = kFileSize;
    t->files.push_back(&file);
    t->ws_fileno = 9;

    mega::ws::WsUploadFile uf(*client, *t, t->ws_fileno);
    ASSERT_EQ(uf.headPos(), 0);

    auto u = std::make_unique<UploadMacs>();
    constexpr m_off_t opcode2Chunk = 1966080;
    for (const m_off_t pos: chunkStarts(0, kFileSize))
    {
        const int len = static_cast<int>(chunkLen(pos));
        uf.advanceHead(len);
        auto plain = plainChunk(pos);
        auto macs = mega::ws::encryptChunk(testKey(), kCtrIv, pos, len, plain.data());
        if (pos != opcode2Chunk)
        {
            uf.onServerConfirmedBytes(len);
            uf.markRangeAcked(pos, pos + len);
        }
        wsMergeChunks(u->macs, macs);
        u->macs.updateContiguousProgress(kFileSize);
        u->macs.updateMacsmacProgress(&u->cipher);
    }
    uf.markEOF();
    ASSERT_GT(firstKey(u->macs), opcode2Chunk) << "the fold must already have passed the chunk";
    ASSERT_EQ(u->macs.macsmac(&u->cipher), referenceMetaMac());

    std::vector<mega::ws::WsChunk> gaps;
    uf.collectUnackedGapChunks(gaps);
    ASSERT_EQ(gaps.size(), 1u);
    ASSERT_EQ(gaps[0].pos, opcode2Chunk);
    std::cout << "[fold] fresh upload: shortfall=" << (kFileSize - uf.bytesConfirmed())
              << " fold=" << firstKey(u->macs) << " re-queued chunk=" << gaps[0].pos << std::endl;

    UploadMacs* const raw = u.get();
    const bool returned = returnsWithin(
        [raw]
        {
            mergeDrain(*raw, {opcode2Chunk});
        });
    if (!returned)
    {
        u.release();
        std::cout << "[fold] HANG: merge of re-acked chunk " << opcode2Chunk << " did not return"
                  << std::endl;
    }
    EXPECT_TRUE(returned) << "updateMacsmacProgress never returned (client thread hang)";
    t.reset(); // before the File it points at
}

// Storage red: MegaClient::wsActivateOverquotaForTransfer calls UploadEngine::markFailed(t, NEVER)
// -> WsUploadFile::markFailedForRetry -> resetAttemptState: the engine restarts the file at byte 0
// with an empty acked set, but Transfer::failed does NOT run, so Transfer::chunkmacs keeps its
// folded prefix. When the account recovers, the re-picked file re-sends every chunk from 0 and
// each ack merges into the folded map. The re-sent chunk MACs equal the folded ones (same transfer
// key, CTR IV, offset and bytes), so ignoring the below-fold ones keeps the meta-MAC.
TEST(ChunkMacMapFoldHang, StorageRedResetResendIntoFoldedMapNeitherHangsNorCorrupts)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    mega::MegaApp app;
    auto client = mt::makeClient(app);
    mega::File file;
    file.setLocalname(mega::LocalPath::fromAbsolutePath("foldhang_storagered.bin"));
    file.size = kFileSize;
    file.mtime = 1700000000;
    auto t = std::make_unique<mega::Transfer>(client.get(), mega::PUT);
    t->localfilename = file.getLocalname();
    t->size = kFileSize;
    t->files.push_back(&file);
    t->ws_fileno = 11;
    mega::ws::WsUploadFile uf(*client, *t, t->ws_fileno);

    const int64_t reference = referenceMetaMac();
    auto u = std::make_unique<UploadMacs>();
    // Storage goes red at ~110 MiB: everything acked so far is merged and folded.
    const m_off_t redAt = kResumeHead;
    const auto send = [&](const m_off_t pos)
    {
        const int len = static_cast<int>(chunkLen(pos));
        uf.advanceHead(len);
        auto plain = plainChunk(pos);
        auto macs = mega::ws::encryptChunk(testKey(), kCtrIv, pos, len, plain.data());
        uf.onServerConfirmedBytes(len);
        uf.markRangeAcked(pos, pos + len);
        return macs;
    };
    for (const m_off_t pos: chunkStarts(0, redAt))
    {
        auto macs = send(pos);
        wsMergeChunks(u->macs, macs);
        u->macs.updateContiguousProgress(kFileSize);
        u->macs.updateMacsmacProgress(&u->cipher);
    }
    const m_off_t fold = firstKey(u->macs);
    ASSERT_GT(fold, 0) << "the map must already be folded when storage goes red";

    // NEVER, as wsActivateOverquotaForTransfer passes it.
    uf.markFailedForRetry(std::numeric_limits<::mega::dstime>::max());
    ASSERT_EQ(uf.headPos(), 0) << "the engine restarts the file at byte 0";

    // Recovered: the file is re-sent from 0; one drain per ack.
    UploadMacs* const raw = u.get();
    const SharedCount ignored = sharedCount();
    for (const m_off_t pos: chunkStarts(0, kFileSize))
    {
        auto macs = send(pos);
        const bool returned = returnsWithin(
            [raw, macs, ignored]() mutable
            {
                *ignored += wsMergeChunks(raw->macs, macs);
                raw->macs.updateContiguousProgress(kFileSize);
                raw->macs.updateMacsmacProgress(&raw->cipher);
            });
        if (!returned)
        {
            u.release();
            std::cout << "[fold] HANG: storage-red re-send, merge of " << pos << " (fold " << fold
                      << ")" << std::endl;
            ADD_FAILURE() << "updateMacsmacProgress never returned (client thread hang)";
            t.reset();
            return;
        }
    }
    uf.markEOF();
    const int64_t after = u->macs.macsmac(&u->cipher);
    std::cout << "[fold] storage-red reset: fold at red=" << fold << " ignored=" << *ignored
              << " entries=" << u->macs.size() << " metaMacEqualsReference=" << (after == reference)
              << " coversWholeFile=" << u->macs.coversWholeFile(kFileSize) << std::endl;
    EXPECT_EQ(after, reference);
    EXPECT_TRUE(u->macs.coversWholeFile(kFileSize));
    EXPECT_EQ(u->macs.size(), 32u * 3u + 5u);
    t.reset(); // before the File it points at
}

// ---- Production merge call site ---------------------------------------------------------------
// These drive the PRODUCTION merge call site: MegaClient::wsMergeDrainedChunkMacs
// (megaclient_wsupload.cpp) on a MegaClient whose own WS engine exists, through the engine's
// own drain (UploadEngine::drainConfirmedChunkMacs -> WsUploadFile::drainConfirmedChunkMacs).
// Only the network producer is replaced: WsConn::onmessage applies an ack's MAC update with
// ChunkFingerprintMacUpdate::apply(pos, *uf) under uploadMutex (ws_conn.cpp); the cells call
// that same function on the engine's own WsUploadFile.

namespace
{

// A MegaClient with its OWN WS engine (client->wsEngine() != nullptr), reached the production
// way: a logged-in `me` and MegaClient::reportLoggedInChanges -> maybeStartWsUploadEngine
// (megaclient.cpp, megaclient_wsupload.cpp). The engine is then quiesced like
// mt::wsfileno::makeStartedQuiescedEngine: no pool worker ever connects (the client's HttpIO is a
// stub and its client-thread actions never run).
class ClientWithWsEngine
{
public:
    ClientWithWsEngine():
        mClient(mt::makeClient(mApp))
    {
        mClient->me = 0x0102030405060708ULL; // loggedin() != NOTLOGGEDIN
        mClient->reportLoggedInChanges();
        auto* const engine = mClient->wsEngine();
        if (!engine)
        {
            return;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!engine->managerThreadLive() && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        do
        {
            engine->stop();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        while (engine->managerThreadLive() && std::chrono::steady_clock::now() < deadline);
        mQuiesced = !engine->managerThreadLive();
    }

    mega::MegaClient& client()
    {
        return *mClient;
    }

    mega::ws::UploadEngine* engine()
    {
        return mClient->wsEngine();
    }

    bool quiesced() const
    {
        return mQuiesced;
    }

private:
    mega::MegaApp mApp;
    std::shared_ptr<mega::MegaClient> mClient;
    bool mQuiesced{false};
};

// A PUT transfer with its File and the transfer key the cells' MACs use (so
// Transfer::transfercipher, which the production merge folds with, matches testKey()).
class WsPut
{
public:
    WsPut(mega::MegaClient& client, const std::string& name):
        mFile(std::make_unique<mega::File>()),
        mTransfer(std::make_unique<mega::Transfer>(&client, mega::PUT))
    {
        const auto path = mega::LocalPath::fromAbsolutePath(name);
        mFile->setLocalname(path);
        mFile->size = kFileSize;
        mFile->mtime = 1700000000;
        mega::Transfer& t = *mTransfer;
        t.localfilename = path;
        t.size = kFileSize;
        t.files.push_back(mFile.get());
        const auto key = testKey();
        std::copy(key.begin(), key.end(), t.transferkey.begin());
    }

    ~WsPut()
    {
        mTransfer.reset();
        mFile.reset();
    }

    mega::Transfer& transfer()
    {
        return *mTransfer;
    }

private:
    std::unique_ptr<mega::File> mFile;
    std::unique_ptr<mega::Transfer> mTransfer;
};

// The server acked the chunk at pos (opcode 1, 2 or 7): WsConn::onmessage's MAC apply on the
// engine's own WsUploadFile (UploadEngine::applyConfirmedChunkMacForTesting).
bool ackChunkMacThroughEngine(mega::ws::UploadEngine& engine, mega::Transfer& t, const m_off_t pos)
{
    const int len = static_cast<int>(chunkLen(pos));
    auto plain = plainChunk(pos);
    return engine.applyConfirmedChunkMacForTesting(
        t,
        pos,
        mega::ws::encryptChunk(testKey(), kCtrIv, pos, len, plain.data()));
}

// Production client-thread merge, under the hang watchdog.
bool productionMergeReturns(mega::MegaClient& client, mega::Transfer& t)
{
    mega::MegaClient* const c = &client;
    mega::Transfer* const tp = &t;
    return returnsWithin(
        [c, tp]
        {
            c->wsMergeDrainedChunkMacs(*tp);
        });
}

// Leak everything a spinning merge thread may still touch: the timed-out merge runs on a detached
// thread that still uses the client and the transfer, so freeing them would be a use after free.
void leakOnHang(std::unique_ptr<ClientWithWsEngine>& env, std::unique_ptr<WsPut>& put)
{
    // NOLINTBEGIN(clang-analyzer-cplusplus.NewDeleteLeaks)
    (void)put.release();
    (void)env.release();
    // NOLINTEND(clang-analyzer-cplusplus.NewDeleteLeaks)
}

} // namespace

// Pins the production call site. A fresh WS upload is acked in order through the
// engine and merged by MegaClient::wsMergeDrainedChunkMacs (the fold forms in Transfer::chunkmacs).
// Then four already-folded chunks are re-acked in ONE drain: 786432, 0, 131072 and the condensed
// key itself. The production merge must ignore all four: no hang, same meta-MAC, fold, entry
// count and coverage. With finishedUploadChunks at the call site this fails even with the fold-loop
// repair: the key == fold re-ack overwrites the condensed entry, and the repair can only report the
// prefix as missing.
TEST(ChunkMacMapFoldHang, ProductionWsMergeCallSiteIgnoresBelowFoldReacks)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    const int64_t reference = referenceMetaMac();
    auto env = std::make_unique<ClientWithWsEngine>();
    ASSERT_NE(env->engine(), nullptr) << "harness: MegaClient did not create its WS engine";
    ASSERT_TRUE(env->quiesced()) << "harness: engine manager thread did not stop";
    auto put = std::make_unique<WsPut>(env->client(), "foldhang_callsite.bin");
    mega::Transfer& t = put->transfer();
    t.channel = mega::Transfer::Channel::WebSocket;
    env->engine()->enqueue(t); // TransferList::addtransfer (transfer.cpp)

    for (const m_off_t pos: chunkStarts(0, kFileSize))
    {
        ASSERT_TRUE(ackChunkMacThroughEngine(*env->engine(), t, pos)) << "engine lost the file";
        if (!productionMergeReturns(env->client(), t))
        {
            leakOnHang(env, put);
            FAIL() << "HANG: in-order production merge of " << pos;
        }
    }
    const m_off_t fold = firstKey(t.chunkmacs);
    const size_t entries = t.chunkmacs.size();
    ASSERT_EQ(t.pos, kFileSize) << "production merge did not advance Transfer::pos";
    ASSERT_GT(fold, 786432) << "the production merge must have folded";
    ASSERT_EQ(t.chunkmacs.macsmac(t.transfercipher()), reference) << "harness: in-order upload";

    for (const m_off_t pos: {m_off_t{786432}, m_off_t{0}, m_off_t{131072}, fold})
    {
        ASSERT_TRUE(ackChunkMacThroughEngine(*env->engine(), t, pos));
    }
    if (!productionMergeReturns(env->client(), t))
    {
        leakOnHang(env, put);
        FAIL() << "HANG: production merge of four below-fold re-acks";
    }
    const int64_t after = t.chunkmacs.macsmac(t.transfercipher());
    std::cout << "[fold] call site: fold " << fold << "->" << firstKey(t.chunkmacs) << " entries "
              << entries << "->" << t.chunkmacs.size()
              << " metaMacEqualsReference=" << (after == reference)
              << " coversWholeFile=" << t.chunkmacs.coversWholeFile(kFileSize) << std::endl;
    EXPECT_EQ(after, reference);
    EXPECT_TRUE(t.chunkmacs.coversWholeFile(kFileSize));
    EXPECT_EQ(firstKey(t.chunkmacs), fold);
    EXPECT_EQ(t.chunkmacs.size(), entries);
    env->engine()->remove(t);
}

// A legacy-HTTP partial upload of more than 97.5 MiB is restored from the transfer cache (folded
// chunkmacs, pos = head, no WS URL, fileno 0). Every PUT goes to WS when the engine exists
// (TransferList::addtransfer). UploadEngine::Impl::enqueue gives it a fresh fileno but clears the
// map only when a URL is set, and WsUploadFile takes the non-resume path (no URL hint), so
// the engine sends the file from byte 0 into the folded map. The production merge must neither
// hang nor change the meta-MAC (same key, IV and bytes: the MACs are identical).
TEST(ChunkMacMapFoldHang, LegacyCachedFoldedUploadResentOnWsFromZeroNeitherHangsNorCorrupts)
{
    SKIP_UNLESS_RELEASE_ASSERTS();
    const int64_t reference = referenceMetaMac();
    auto env = std::make_unique<ClientWithWsEngine>();
    ASSERT_NE(env->engine(), nullptr) << "harness: MegaClient did not create its WS engine";
    ASSERT_TRUE(env->quiesced()) << "harness: engine manager thread did not stop";
    auto put = std::make_unique<WsPut>(env->client(), "foldhang_legacy_cached.bin");
    mega::Transfer& t = put->transfer();

    // The legacy HTTP channel's merge (transferslot.cpp: finishedUploadChunks, then
    // updateContiguousProgress + updateMacsmacProgress) up to the cached head, then the
    // transfer-cache round trip (Transfer::unserialize: chunkmacs + calcprogress).
    {
        UploadMacs legacy;
        for (const m_off_t pos: chunkStarts(0, kResumeHead))
        {
            auto m = ackedChunkMacs(legacy.cipher, pos);
            legacy.macs.finishedUploadChunks(m);
            legacy.macs.updateContiguousProgress(kFileSize);
            legacy.macs.updateMacsmacProgress(&legacy.cipher);
        }
        std::string blob;
        legacy.macs.serialize(blob);
        const char* ptr = blob.data();
        ASSERT_TRUE(t.chunkmacs.unserialize(ptr, blob.data() + blob.size()));
        m_off_t completed = 0;
        t.chunkmacs.calcprogress(t.size, t.pos, completed);
        t.setProgresscompleted(completed);
    }
    const m_off_t fold = firstKey(t.chunkmacs);
    ASSERT_EQ(t.pos, kResumeHead);
    ASSERT_GT(fold, 786432) << "the legacy partial must be folded (> 97.5 MiB)";
    ASSERT_EQ(t.ws_fileno, 0u);
    ASSERT_TRUE(t.ws_session_url.empty());

    t.channel = mega::Transfer::Channel::WebSocket; // TransferList::addtransfer
    env->engine()->enqueue(t);
    {
        const m_off_t engineHead = env->engine()->headPosForTesting(t);
        ASSERT_NE(engineHead, -1) << "the engine does not track the transfer";
        std::cout << "[fold] legacy cached partial after enqueue: fileno=" << t.ws_fileno
                  << " url=" << (t.ws_session_url.empty() ? "<none>" : t.ws_session_url)
                  << " pos=" << t.pos << " fold=" << firstKey(t.chunkmacs)
                  << " entries=" << t.chunkmacs.size() << " engineHead=" << engineHead << std::endl;
        // The preconditions, as the production enqueue leaves them.
        ASSERT_NE(t.ws_fileno, 0u) << "enqueue gives a fresh fileno";
        ASSERT_EQ(firstKey(t.chunkmacs), fold) << "enqueue kept the folded map (no URL)";
        ASSERT_EQ(engineHead, 0) << "the engine sends the file from byte 0";
    }

    // The engine sends [0, size); each ack is merged on the client thread by the production code.
    for (const m_off_t pos: chunkStarts(0, kFileSize))
    {
        ASSERT_TRUE(ackChunkMacThroughEngine(*env->engine(), t, pos)) << "engine lost the file";
        if (!productionMergeReturns(env->client(), t))
        {
            leakOnHang(env, put);
            FAIL() << "HANG: production merge of re-sent chunk " << pos << " (legacy fold " << fold
                   << ")";
        }
    }
    const int64_t after = t.chunkmacs.macsmac(t.transfercipher());
    std::cout << "[fold] legacy cached partial re-sent from 0: fold " << fold << "->"
              << firstKey(t.chunkmacs) << " entries=" << t.chunkmacs.size() << " pos=" << t.pos
              << " metaMacEqualsReference=" << (after == reference)
              << " coversWholeFile=" << t.chunkmacs.coversWholeFile(kFileSize) << std::endl;
    EXPECT_EQ(after, reference);
    EXPECT_TRUE(t.chunkmacs.coversWholeFile(kFileSize));
    EXPECT_EQ(t.chunkmacs.size(), 32u * 3u + 5u);
    EXPECT_EQ(t.pos, kFileSize);
    env->engine()->remove(t);
}

#endif // MEGA_USE_WSUPLOAD
