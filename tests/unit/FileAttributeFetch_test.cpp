/**
 * (c) 2026 by Mega Limited, New Zealand
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * Applications using the MEGA API must present a valid application key
 * and comply with the the rules set forth in the Terms of Service.
 *
 * The MEGA SDK is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * @copyright Simplified (2-clause) BSD License.
 *
 * You should have received a copy of the license along with this
 * program.
 */

#include "utils.h"

#include <gtest/gtest.h>
#include <mega/fileattributefetch.h>
#include <mega/gfx.h>
#include <mega/megaapp.h>
#include <mega/megaclient.h>

#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace mega;

namespace
{

struct CompletedAttribute
{
    handle nodeHandle;
    std::string data;
};

struct RecordingApp: MegaApp
{
    void fa_complete(handle h, fatype, const char* data, uint32_t len) override
    {
        completed.push_back({h, std::string(data, len)});
    }

    std::vector<CompletedAttribute> completed;
};

class FileAttributeFetchTest: public ::testing::Test
{
protected:
    void TearDown() override
    {
        for (auto& fafs: channel.fafs)
        {
            for (auto& entry: fafs)
            {
                delete entry.second;
            }
            fafs.clear();
        }
    }

    // Register a pending fetch like dispatch() does after it posts the request.
    void addPendingFetch(handle nodeHandle)
    {
        channel.fafs[1][nodeHandle] =
            new FileAttributeFetch(nodeHandle, mNodeKey, GfxProc::THUMBNAIL, 0);
    }

    // Build one record in the same form as the server sends it.
    std::string makeRecord(handle nodeHandle, uint32_t len, const std::string& payload) const
    {
        std::string record(reinterpret_cast<const char*>(&nodeHandle), sizeof(nodeHandle));
        record.append(reinterpret_cast<const char*>(&len), sizeof(len));
        record.append(payload);
        return record;
    }

    std::string encrypt(std::string plain)
    {
        SymmCipher cipher;
        cipher.setkey(&mNodeKey);
        EXPECT_TRUE(cipher.cbc_encrypt(reinterpret_cast<byte*>(plain.data()), plain.size()));
        return plain;
    }

    const std::string mNodeKey = std::string(FOLDERNODEKEYLENGTH, 'k');
    const std::string mPlain = std::string(SymmCipher::BLOCKSIZE * 2, 'a');

    RecordingApp app;
    std::shared_ptr<MegaClient> client = mt::makeClient(app);
    FileAttributeFetchChannel channel{client.get()};
};

} // namespace

TEST_F(FileAttributeFetchTest, ParseDeliversCompleteRecord)
{
    const handle nodeHandle = 0x1122334455667788;
    addPendingFetch(nodeHandle);

    channel.req.in = makeRecord(nodeHandle, static_cast<uint32_t>(mPlain.size()), encrypt(mPlain));
    EXPECT_TRUE(channel.parse(0, true));

    ASSERT_EQ(app.completed.size(), 1u);
    EXPECT_EQ(app.completed[0].nodeHandle, nodeHandle);
    EXPECT_EQ(app.completed[0].data, mPlain);
    EXPECT_TRUE(channel.fafs[1].empty());
}

// The length field comes from the server. A length close to 4 GB used to pass the
// bounds check on 32-bit builds and made cbc_decrypt() write far past the buffer.
TEST_F(FileAttributeFetchTest, ParseRejectsHugeLength)
{
    const handle nodeHandle = 0x1122334455667788;
    addPendingFetch(nodeHandle);

    const uint32_t hugeLength =
        std::numeric_limits<uint32_t>::max() & ~(SymmCipher::BLOCKSIZE - 1u);
    const auto record = makeRecord(nodeHandle, hugeLength, encrypt(mPlain));

    for (bool final: {false, true})
    {
        channel.req.in = record;
        EXPECT_FALSE(channel.parse(0, final)) << "final: " << final;

        EXPECT_TRUE(app.completed.empty()) << "final: " << final;
        EXPECT_EQ(channel.fafs[1].count(nodeHandle), 1u) << "final: " << final;
    }
}

// A length over 16 MB must fail the request at once, not wait for the rest of the record:
// a server that sends it slowly would keep the request alive and the buffer growing.
// The records before it are still delivered.
TEST_F(FileAttributeFetchTest, ParseFailsOnIncompleteRecordOverLimit)
{
    const handle firstHandle = 0x1111111111111111;
    const handle largeHandle = 0x2222222222222222;
    addPendingFetch(firstHandle);
    addPendingFetch(largeHandle);

    const uint32_t overLimitLength = 16 * 1048576 + SymmCipher::BLOCKSIZE;
    const auto first =
        makeRecord(firstHandle, static_cast<uint32_t>(mPlain.size()), encrypt(mPlain));
    const auto large = makeRecord(largeHandle, overLimitLength, encrypt(mPlain));

    channel.req.in = first + large;
    EXPECT_FALSE(channel.parse(0, false));

    ASSERT_EQ(app.completed.size(), 1u);
    EXPECT_EQ(app.completed[0].nodeHandle, firstHandle);
    EXPECT_EQ(channel.fafs[1].count(largeHandle), 1u);
}

TEST_F(FileAttributeFetchTest, ParseFailsOnCompleteRecordOverLimit)
{
    const handle nodeHandle = 0x1122334455667788;
    addPendingFetch(nodeHandle);

    const uint32_t overLimitLength = 16 * 1048576 + SymmCipher::BLOCKSIZE;
    channel.req.in = makeRecord(nodeHandle, overLimitLength, std::string(overLimitLength, 'c'));
    EXPECT_FALSE(channel.parse(0, true));

    EXPECT_TRUE(app.completed.empty());
    EXPECT_EQ(channel.fafs[1].count(nodeHandle), 1u);
}

TEST_F(FileAttributeFetchTest, ParseKeepsTruncatedRecordForNextChunk)
{
    const handle firstHandle = 0x1111111111111111;
    const handle secondHandle = 0x2222222222222222;
    addPendingFetch(firstHandle);
    addPendingFetch(secondHandle);

    const auto size = static_cast<uint32_t>(mPlain.size());
    const auto first = makeRecord(firstHandle, size, encrypt(mPlain));
    const auto second = makeRecord(secondHandle, size, encrypt(mPlain));

    // The second record misses its last byte.
    channel.req.in = first + second.substr(0, second.size() - 1);
    EXPECT_TRUE(channel.parse(0, false));

    ASSERT_EQ(app.completed.size(), 1u);
    EXPECT_EQ(app.completed[0].nodeHandle, firstHandle);
    EXPECT_EQ(channel.req.size(), second.size() - 1);
    EXPECT_EQ(channel.fafs[1].count(secondHandle), 1u);
}

TEST_F(FileAttributeFetchTest, ParseIgnoresTruncatedHeader)
{
    const handle nodeHandle = 0x1122334455667788;
    addPendingFetch(nodeHandle);

    const auto record =
        makeRecord(nodeHandle, static_cast<uint32_t>(mPlain.size()), encrypt(mPlain));

    // Less bytes than the header needs.
    channel.req.in = record.substr(0, sizeof(handle) + 1);
    channel.parse(0, true);

    EXPECT_TRUE(app.completed.empty());
    EXPECT_EQ(channel.fafs[1].count(nodeHandle), 1u);
}

// A length that is not a multiple of the cipher block size can't be decrypted. The record
// must be skipped, the fetch must stay pending, and the next record must still be delivered.
TEST_F(FileAttributeFetchTest, ParseSkipsUnalignedLength)
{
    const handle unalignedHandle = 0x1111111111111111;
    const handle nextHandle = 0x2222222222222222;
    addPendingFetch(unalignedHandle);
    addPendingFetch(nextHandle);

    const std::string unalignedPayload(SymmCipher::BLOCKSIZE + 1, 'b');
    const auto unaligned = makeRecord(unalignedHandle,
                                      static_cast<uint32_t>(unalignedPayload.size()),
                                      unalignedPayload);
    const auto next = makeRecord(nextHandle, static_cast<uint32_t>(mPlain.size()), encrypt(mPlain));

    channel.req.in = unaligned + next;
    channel.parse(0, true);

    ASSERT_EQ(app.completed.size(), 1u);
    EXPECT_EQ(app.completed[0].nodeHandle, nextHandle);
    EXPECT_EQ(app.completed[0].data, mPlain);
    EXPECT_EQ(channel.fafs[1].count(unalignedHandle), 1u);
    EXPECT_EQ(channel.fafs[1].count(nextHandle), 0u);
}

// The application can cancel a fetch while the response is on the way. A record for an
// unknown handle must be skipped and the next record must still be delivered.
TEST_F(FileAttributeFetchTest, ParseSkipsUnknownHandle)
{
    const handle unknownHandle = 0x1111111111111111;
    const handle nextHandle = 0x2222222222222222;
    addPendingFetch(nextHandle);

    const auto size = static_cast<uint32_t>(mPlain.size());
    const auto unknown = makeRecord(unknownHandle, size, encrypt(mPlain));
    const auto next = makeRecord(nextHandle, size, encrypt(mPlain));

    channel.req.in = unknown + next;
    channel.parse(0, true);

    ASSERT_EQ(app.completed.size(), 1u);
    EXPECT_EQ(app.completed[0].nodeHandle, nextHandle);
    EXPECT_EQ(app.completed[0].data, mPlain);
    EXPECT_TRUE(channel.fafs[1].empty());
}
