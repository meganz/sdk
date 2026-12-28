/**
 * (c) 2026 by Mega Limited, Wellsford, New Zealand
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

#include <gtest/gtest.h>

#include <mega.h>
#include <memory>

using namespace mega;

namespace
{

constexpr handle parentHandle = 0x112233445566;
constexpr handle fileHandle = 0x665544332211;

// The cache record of a public upload with one file and no folders, as
// UserAlerts::unserializeAlert() gives it to PublicUpload::unserialize(): without the alert type
string serializedPublicUpload()
{
    UserAlert::PublicUpload alert(parentHandle, 1700000000, 1, {fileHandle}, {});
    string data;
    EXPECT_TRUE(alert.serialize(&data));

    CacheableReader r(data);
    uint64_t type = 0;
    EXPECT_TRUE(r.unserializecompressedu64(type));
    EXPECT_EQ(type, name_id::puu);
    r.eraseused(data);
    return data;
}

// The record without its part after the parent handle, which has the handle counts
string recordUpToCounts()
{
    string tail;
    CacheableWriter w(tail);
    w.serializecompressedu64(1);
    w.serializehandle(fileHandle);
    w.serializecompressedu64(0);
    w.serializeexpansionflags();

    string data = serializedPublicUpload();
    EXPECT_GT(data.size(), tail.size());
    EXPECT_EQ(data.substr(data.size() - tail.size()), tail);
    return data.substr(0, data.size() - tail.size());
}

} // namespace

TEST(UserAlerts, PublicUploadCacheRoundTrip)
{
    string data = serializedPublicUpload();
    const std::unique_ptr<UserAlert::PublicUpload> alert(
        UserAlert::PublicUpload::unserialize(&data, 1));
    ASSERT_NE(alert, nullptr);
    EXPECT_EQ(alert->parentHandle, parentHandle);
    EXPECT_EQ(alert->fileNodeHandles, vector<handle>{fileHandle});
    EXPECT_TRUE(alert->folderNodeHandles.empty());
}

// The count of handles comes from the cache. A damaged record with a huge count must be rejected
// without trying to allocate memory for it.
TEST(UserAlerts, PublicUploadCacheHugeHandleCountIsRejected)
{
    string data = recordUpToCounts();
    CacheableWriter w(data);
    w.serializecompressedu64(uint64_t(1) << 40);
    w.serializehandle(fileHandle);

    std::unique_ptr<UserAlert::PublicUpload> alert;
    EXPECT_NO_THROW(alert.reset(UserAlert::PublicUpload::unserialize(&data, 1)));
    EXPECT_EQ(alert, nullptr);
}

// A count that is larger than the handles in the record is rejected as well
TEST(UserAlerts, PublicUploadCacheMissingHandlesAreRejected)
{
    string data = recordUpToCounts();
    CacheableWriter w(data);
    w.serializecompressedu64(2);
    w.serializehandle(fileHandle);

    const std::unique_ptr<UserAlert::PublicUpload> alert(
        UserAlert::PublicUpload::unserialize(&data, 1));
    EXPECT_EQ(alert, nullptr);
}
