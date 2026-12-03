/**
 * @file ChunkMacFoldTestHelpers.h
 * @brief Shared helpers for the SDK-6820 chunk-MAC fold cells (ChunkMacMapFoldHang_test.cpp,
 *        TransferCacheMacMarker_test.cpp, MacModelFuzz_test.cpp): a fixed transfer key and CTR
 *        IV, deterministic chunk plaintext, the per-chunk MAC map an upload builds, in-order
 *        merges with the fold, and the unfolded reference meta-MAC.
 *
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 */

#pragma once

#include <mega/crypto/cryptopp.h>
#include <mega/utils.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace chunkmac_fold_test
{

constexpr m_off_t kMiB = 1024 * 1024;
// Over 101 chunks, so the fold runs (the loop keeps at least 32 * 3 + 5 entries).
constexpr m_off_t kFoldFileSize = 120 * kMiB + 12345;
constexpr int64_t kCtrIv = 0x0123456789abcdefLL;

inline std::array<::mega::byte, ::mega::SymmCipher::KEYLENGTH> testKey()
{
    std::array<::mega::byte, ::mega::SymmCipher::KEYLENGTH> key{};
    for (unsigned i = 0; i < key.size(); ++i)
    {
        key[i] = static_cast<::mega::byte>(i * 7 + 3);
    }
    return key;
}

inline m_off_t chunkLen(const m_off_t pos, const m_off_t fileSize = kFoldFileSize)
{
    return ::mega::ChunkedHash::chunkceil(pos, fileSize) - pos;
}

// Plaintext of the chunk at pos, padded with zeros to the cipher block (as WsPool::sendChunk does).
inline std::vector<::mega::byte> plainChunk(const m_off_t pos,
                                            const m_off_t fileSize = kFoldFileSize)
{
    const auto len = static_cast<size_t>(chunkLen(pos, fileSize));
    std::vector<::mega::byte> buf(len + ::mega::SymmCipher::BLOCKSIZE, 0);
    for (size_t i = 0; i < len; i += 4096)
    {
        buf[i] = static_cast<::mega::byte>(static_cast<size_t>(pos >> 17) ^ (i >> 12) ^ 0x5a);
    }
    return buf;
}

// The per-chunk MAC map an upload builds for the chunk at pos (mega::ws::encryptChunk shape:
// ctr_encrypt over the whole chunk with finishesChunk = false; the merge marks it finished).
inline ::mega::chunkmac_map chunkMacs(::mega::SymmCipher& cipher,
                                      const m_off_t pos,
                                      const m_off_t fileSize = kFoldFileSize)
{
    auto buf = plainChunk(pos, fileSize);
    ::mega::chunkmac_map m;
    m.ctr_encrypt(pos,
                  &cipher,
                  buf.data(),
                  static_cast<unsigned>(chunkLen(pos, fileSize)),
                  pos,
                  kCtrIv,
                  false);
    return m;
}

// Which upload merge an in-order merge uses.
enum class Merge
{
    Http, // chunkmac_map::finishedUploadChunks (legacy HTTP channel)
    Ws, // chunkmac_map::finishedWsUploadChunks (MegaClient::wsMergeDrainedChunkMacs)
};

// Every chunk in [0, upTo) merged in order, one chunk MAC per merge, each followed by the
// contiguous-progress update and the fold an upload runs after a merge.
inline void mergeInOrder(::mega::chunkmac_map& macs,
                         ::mega::SymmCipher& cipher,
                         const m_off_t upTo,
                         const Merge merge,
                         const m_off_t fileSize = kFoldFileSize)
{
    for (m_off_t pos = 0; pos < upTo; pos = ::mega::ChunkedHash::chunkceil(pos, fileSize))
    {
        auto m = chunkMacs(cipher, pos, fileSize);
        if (merge == Merge::Ws)
        {
            macs.finishedWsUploadChunks(m);
        }
        else
        {
            macs.finishedUploadChunks(m);
        }
        macs.updateContiguousProgress(fileSize);
        macs.updateMacsmacProgress(&cipher);
    }
}

// Meta-MAC of the whole file without any folding: the reference value.
inline int64_t referenceMetaMac(const m_off_t fileSize = kFoldFileSize)
{
    const auto key = testKey();
    ::mega::SymmCipher cipher(key.data());
    ::mega::chunkmac_map all;
    for (m_off_t pos = 0; pos < fileSize; pos = ::mega::ChunkedHash::chunkceil(pos, fileSize))
    {
        auto m = chunkMacs(cipher, pos, fileSize);
        all.finishedUploadChunks(m);
    }
    return all.macsmac(&cipher);
}

} // namespace chunkmac_fold_test
