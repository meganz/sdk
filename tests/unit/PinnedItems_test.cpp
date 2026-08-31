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

#include "mega/megaapp.h"
#include "mega/megaclient.h"
#include "mega/pinned_items.h"
#include "mega/tlv.h"
#include "mega/user.h"
#include "mega/user_attribute.h"
#include "utils.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

using namespace mega;

namespace
{

NodeHandle makeHandle(uint64_t value)
{
    NodeHandle h;
    h.set6byte(value);
    return h;
}

PinnedItem makeItem(uint64_t handle, m_time_t ts, uint32_t position)
{
    PinnedItem item;
    item.handle = makeHandle(handle);
    item.ts = ts;
    item.position = position;
    return item;
}

// Build a record value by hand, so that the tests do not depend on encodeValue() to describe
// what a well-formed or malformed value looks like.
std::string buildValue(const string_map& fields)
{
    string_map copy{fields};
    const auto container = tlv::recordsToContainer(std::move(copy));
    return container ? *container : std::string{};
}

std::string leBytes(uint64_t value, size_t width)
{
    std::string out(width, '\0');
    for (size_t i = 0; i < width; ++i)
    {
        out[i] = static_cast<char>((value >> (8 * i)) & 0xFF);
    }
    return out;
}

std::string encryptPinnedItems(MegaClient& client, const PinnedItem& item)
{
    string_map records;
    records[PinnedItems::encodeKey(item.handle)] = PinnedItems::encodeValue(item);
    const auto container = tlv::recordsToContainer(std::move(records), client.rng, client.key);
    return container ? *container : std::string{};
}

} // namespace

TEST(PinnedItems, MegaClientMemoizesDecodedItemsByAttributeVersion)
{
    MegaApp app;
    const auto client = mt::makeClient(app);
    client->me = 0x1234;
    User* const user = client->finduser(client->me, 1);
    ASSERT_NE(user, nullptr);

    const std::string masterKey(SymmCipher::KEYLENGTH, 'K');
    client->key.setkey(reinterpret_cast<const byte*>(masterKey.data()));

    const PinnedItem first = makeItem(0xAAull, 100, 0);
    const PinnedItem second = makeItem(0xBBull, 200, 0);
    user->setAttribute(ATTR_PINNED_ITEMS, encryptPinnedItems(*client, first), "v1");

    ASSERT_THAT(client->pinnedItems(), testing::NotNull());
    ASSERT_EQ(client->pinnedItems()->items().size(), 1u);
    EXPECT_EQ(client->pinnedItems()->items()[0].handle, first.handle);

    // The decoded copy is keyed by the server version, not by each arrival of the value.
    user->setAttribute(ATTR_PINNED_ITEMS, encryptPinnedItems(*client, second), "v1");
    ASSERT_EQ(client->pinnedItems()->items().size(), 1u);
    EXPECT_EQ(client->pinnedItems()->items()[0].handle, first.handle);

    user->setAttribute(ATTR_PINNED_ITEMS, encryptPinnedItems(*client, second), "v2");
    ASSERT_EQ(client->pinnedItems()->items().size(), 1u);
    EXPECT_EQ(client->pinnedItems()->items()[0].handle, second.handle);

    // An expired attribute has no answer to give, which is not the same as nothing being pinned.
    user->setAttributeExpired(ATTR_PINNED_ITEMS);
    EXPECT_THAT(client->pinnedItems(), testing::IsNull());
}

TEST(PinnedItems, MegaClientTellsUnknownApartFromNothingPinned)
{
    MegaApp app;
    const auto client = mt::makeClient(app);
    client->me = 0x1234;
    User* const user = client->finduser(client->me, 1);
    ASSERT_NE(user, nullptr);

    // Nothing cached at all: the value is fetched elsewhere, so there is no answer to give yet.
    EXPECT_THAT(client->pinnedItems(), testing::IsNull());

    // But with no own user at all there is no account to hold pinned items, and that is settled.
    const handle me = client->me;
    client->me = UNDEF;
    ASSERT_THAT(client->pinnedItems(), testing::NotNull()) << "no own user is not an unknown";
    EXPECT_TRUE(client->pinnedItems()->items().empty());
    client->me = me;

    // The own user caches an absent attribute as "known not to exist" rather than dropping it,
    // and that is a settled answer: nothing is pinned.
    user->removeAttribute(ATTR_PINNED_ITEMS);
    const UserAttribute* const attribute = user->getAttribute(ATTR_PINNED_ITEMS);
    ASSERT_NE(attribute, nullptr);
    ASSERT_TRUE(attribute->isNotExisting());
    ASSERT_THAT(client->pinnedItems(), testing::NotNull());
    EXPECT_TRUE(client->pinnedItems()->items().empty());
}

TEST(PinnedItems, MegaClientReportsNothingForAnEmptyAttributeValue)
{
    MegaApp app;
    const auto client = mt::makeClient(app);
    client->me = 0x1234;
    User* const user = client->finduser(client->me, 1);
    ASSERT_NE(user, nullptr);

    // An emptied attribute is a value like any other, so it is decoded and remembered as such.
    user->setAttribute(ATTR_PINNED_ITEMS, std::string{}, "v1");
    ASSERT_THAT(client->pinnedItems(), testing::NotNull()) << "an empty value is a settled answer";
    EXPECT_TRUE(client->pinnedItems()->items().empty());
    EXPECT_TRUE(client->pinnedItems()->items().empty()) << "a second read must be just as empty";
    EXPECT_TRUE(user->getAttribute(ATTR_PINNED_ITEMS)->isValid())
        << "an empty value is not a reason to expire the attribute";
}

TEST(PinnedItems, MegaClientExpiresAnUnreadableAttributeValueOnce)
{
    MegaApp app;
    const auto client = mt::makeClient(app);
    client->me = 0x1234;
    User* const user = client->finduser(client->me, 1);
    ASSERT_NE(user, nullptr);

    const std::string masterKey(SymmCipher::KEYLENGTH, 'K');
    client->key.setkey(reinterpret_cast<const byte*>(masterKey.data()));

    // 0x7F is not one of the encryption settings a container can start with.
    user->setAttribute(ATTR_PINNED_ITEMS, std::string("\x7f not a container", 18), "v1");

    // Reporting no answer is the only safe outcome, and the cached value has to be expired as
    // well, or a later write would overwrite records that were never read.
    EXPECT_THAT(client->pinnedItems(), testing::IsNull());
    EXPECT_TRUE(user->getAttribute(ATTR_PINNED_ITEMS)->isExpired())
        << "an unreadable value must be expired so that the next write can replace it";

    // And once is enough: an expired attribute is answered without decoding it again.
    EXPECT_THAT(client->pinnedItems(), testing::IsNull());
}

TEST(PinnedItems, KeyRoundTrip)
{
    const NodeHandle h = makeHandle(0x0102030405ull);
    const std::string key = PinnedItems::encodeKey(h);
    ASSERT_EQ(key.size(), PinnedItems::KEY_LENGTH);

    NodeHandle decoded;
    ASSERT_TRUE(PinnedItems::decodeKey(key, decoded));
    EXPECT_EQ(decoded, h);
}

TEST(PinnedItems, KeyRejectsMalformed)
{
    NodeHandle decoded;
    EXPECT_FALSE(PinnedItems::decodeKey("", decoded)) << "empty key";
    EXPECT_FALSE(PinnedItems::decodeKey("abc", decoded)) << "key too short";
    EXPECT_FALSE(PinnedItems::decodeKey("abcdefghij", decoded)) << "key too long";
    EXPECT_FALSE(PinnedItems::decodeKey(PinnedItems::encodeKey(NodeHandle{}), decoded))
        << "undef handle";
}

TEST(PinnedItems, ValueRoundTrip)
{
    const PinnedItem original = makeItem(0xAABBCCDDEEull, 1771200000, 7);

    PinnedItem decoded;
    ASSERT_TRUE(PinnedItems::decodeValue(PinnedItems::encodeValue(original), decoded));
    EXPECT_EQ(decoded.handle, NodeHandle{}) << "the value carries no handle, the key does";
    EXPECT_EQ(decoded.ts, original.ts);
    EXPECT_EQ(decoded.position, original.position);
}

TEST(PinnedItems, ValueIsLittleEndianAndVersioned)
{
    // The attribute is shared between clients on different platforms, so the wire format must
    // not depend on the host byte order.
    PinnedItem item = makeItem(0x01ull, 0x0807060504030201ll, 7);

    const auto records = tlv::containerToRecords(PinnedItems::encodeValue(item));
    ASSERT_TRUE(records);
    EXPECT_EQ(records->at(PinnedItems::TAG_VERSION),
              std::string(1, static_cast<char>(PinnedItems::VALUE_VERSION)));
    EXPECT_EQ(records->at(PinnedItems::TAG_TIMESTAMP), leBytes(0x0807060504030201ull, 8));
    EXPECT_EQ(records->at(PinnedItems::TAG_POSITION), leBytes(7, 1))
        << "a position only ever indexes a list of at most MAX_PIN_ITEMS, so one byte is written";
}

TEST(PinnedItems, ValuePositionIsExactlyOneByte)
{
    // One byte covers every index a list of at most MAX_PIN_ITEMS can have, and anything else means
    // the writer does not agree with us on the format.
    PinnedItem item = makeItem(0x01ull, 100, 7);
    const auto records = tlv::containerToRecords(PinnedItems::encodeValue(item));
    ASSERT_TRUE(records);
    EXPECT_EQ(records->at(PinnedItems::TAG_POSITION), leBytes(7, 1));

    const std::string version(1, static_cast<char>(PinnedItems::VALUE_VERSION));
    for (const size_t width: {size_t{2}, size_t{4}, size_t{8}})
    {
        PinnedItem rejected;
        EXPECT_FALSE(PinnedItems::decodeValue(buildValue({
                                                  {PinnedItems::TAG_VERSION, version},
                                                  {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
                                                  {PinnedItems::TAG_POSITION, leBytes(1, width)},
                                              }),
                                              rejected))
            << "position of " << width << " bytes";
    }
}

TEST(PinnedItems, ValuePreservesUnknownFields)
{
    PinnedItem item = makeItem(0x01ull, 100, 0);
    ASSERT_TRUE(PinnedItems::decodeValue(
        buildValue({
            {PinnedItems::TAG_VERSION, std::string(1, char(PinnedItems::VALUE_VERSION))},
            {PinnedItems::TAG_TIMESTAMP, leBytes(100, 8)},
            {PinnedItems::TAG_POSITION, leBytes(0, 1)},
            {"zz", "future field"},
        }),
        item));
    ASSERT_EQ(item.raw.count("zz"), 1u) << "unknown field must be kept on the item";

    // Rewriting the item, e.g. because the user reordered it, must not drop what a newer client
    // wrote.
    item.position = 3;
    const auto records = tlv::containerToRecords(PinnedItems::encodeValue(item));
    ASSERT_TRUE(records);
    EXPECT_EQ(records->at("zz"), "future field");
    EXPECT_EQ(records->at(PinnedItems::TAG_POSITION), leBytes(3, 1));
}

TEST(PinnedItems, ValueRejectsMalformed)
{
    const std::string version(1, static_cast<char>(PinnedItems::VALUE_VERSION));
    const auto rejects = [](const std::string& value, const char* why)
    {
        PinnedItem item;
        EXPECT_FALSE(PinnedItems::decodeValue(value, item)) << why;
    };

    rejects("", "empty container");
    rejects("not a tlv container at all", "garbage");
    rejects(buildValue({{PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
                        {PinnedItems::TAG_POSITION, leBytes(0, PinnedItems::POSITION_WIDTH)}}),
            "missing version");
    rejects(buildValue({{PinnedItems::TAG_VERSION, version},
                        {PinnedItems::TAG_POSITION, leBytes(0, PinnedItems::POSITION_WIDTH)}}),
            "missing timestamp");
    rejects(buildValue(
                {{PinnedItems::TAG_VERSION, version}, {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)}}),
            "missing position");
    rejects(buildValue({{PinnedItems::TAG_VERSION, version},
                        {PinnedItems::TAG_TIMESTAMP, leBytes(1, 4)},
                        {PinnedItems::TAG_POSITION, leBytes(0, PinnedItems::POSITION_WIDTH)}}),
            "truncated timestamp");
    rejects(buildValue({{PinnedItems::TAG_VERSION, version},
                        {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
                        {PinnedItems::TAG_POSITION, leBytes(0, 8)}}),
            "position wider than the field can ever be");
    rejects(buildValue({{PinnedItems::TAG_VERSION, version},
                        {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
                        {PinnedItems::TAG_POSITION, ""}}),
            "empty position");
    rejects(buildValue({{PinnedItems::TAG_VERSION, ""},
                        {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
                        {PinnedItems::TAG_POSITION, leBytes(0, PinnedItems::POSITION_WIDTH)}}),
            "empty version");
}

TEST(PinnedItems, ValueRejectsNewerVersion)
{
    PinnedItem item;
    EXPECT_FALSE(PinnedItems::decodeValue(
        buildValue({
            {PinnedItems::TAG_VERSION, std::string(1, char(PinnedItems::VALUE_VERSION + 1))},
            {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
            {PinnedItems::TAG_POSITION, leBytes(0, PinnedItems::POSITION_WIDTH)},
        }),
        item))
        << "a record written by a newer client must be skipped, not misparsed";
}

TEST(PinnedItems, RebuildOrdersByPosition)
{
    string_map records;
    records[PinnedItems::encodeKey(makeHandle(0xAAull))] =
        PinnedItems::encodeValue(makeItem(0xAAull, 300, 2));
    records[PinnedItems::encodeKey(makeHandle(0xBBull))] =
        PinnedItems::encodeValue(makeItem(0xBBull, 100, 0));
    records[PinnedItems::encodeKey(makeHandle(0xCCull))] =
        PinnedItems::encodeValue(makeItem(0xCCull, 200, 1));

    PinnedItems items;
    ASSERT_TRUE(items.decodeFrom(records));

    ASSERT_EQ(items.items().size(), 3u);
    EXPECT_EQ(items.items()[0].handle, makeHandle(0xBBull));
    EXPECT_EQ(items.items()[1].handle, makeHandle(0xCCull));
    EXPECT_EQ(items.items()[2].handle, makeHandle(0xAAull));
    EXPECT_EQ(items.items()[0].ts, 100);
    EXPECT_EQ(items.items()[2].position, 2u);
}

TEST(PinnedItems, RebuildBreaksPositionTiesByTimestamp)
{
    string_map records;
    records[PinnedItems::encodeKey(makeHandle(0xAAull))] =
        PinnedItems::encodeValue(makeItem(0xAAull, 300, 0));
    records[PinnedItems::encodeKey(makeHandle(0xBBull))] =
        PinnedItems::encodeValue(makeItem(0xBBull, 100, 0));

    PinnedItems items;
    ASSERT_TRUE(items.decodeFrom(records));
    ASSERT_EQ(items.items().size(), 2u);
    EXPECT_EQ(items.items()[0].handle, makeHandle(0xBBull));
    EXPECT_EQ(items.items()[1].handle, makeHandle(0xAAull));
}

TEST(PinnedItems, RebuildSkipsBadRecordsAndKeepsTheRest)
{
    string_map records;
    records[PinnedItems::encodeKey(makeHandle(0xAAull))] =
        PinnedItems::encodeValue(makeItem(0xAAull, 100, 0));
    records["not-a-handle"] = PinnedItems::encodeValue(makeItem(0xBBull, 200, 1));
    records[PinnedItems::encodeKey(makeHandle(0xCCull))] = "garbage value";

    PinnedItems items;
    EXPECT_FALSE(items.decodeFrom(records)) << "must report that records were skipped";
    ASSERT_EQ(items.items().size(), 1u);
    EXPECT_EQ(items.items()[0].handle, makeHandle(0xAAull));
}

TEST(PinnedItems, DecodeKeepsUnreadableRecordsVerbatim)
{
    // The write path puts these back untouched, so that a record written by a newer client is not
    // destroyed by an older one.
    string_map records;
    records[PinnedItems::encodeKey(makeHandle(0xAAull))] =
        PinnedItems::encodeValue(makeItem(0xAAull, 100, 0));
    records["not-a-handle"] = "whatever";
    records[PinnedItems::encodeKey(makeHandle(0xCCull))] = buildValue({
        {PinnedItems::TAG_VERSION, std::string(1, char(PinnedItems::VALUE_VERSION + 1))},
        {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
        {PinnedItems::TAG_POSITION, leBytes(0, PinnedItems::POSITION_WIDTH)},
    });

    const auto [items, unreadable] = PinnedItems::decode(records);

    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items[0].handle, makeHandle(0xAAull));
    ASSERT_EQ(unreadable.size(), 2u);
    EXPECT_EQ(unreadable.at("not-a-handle"), "whatever");
    EXPECT_EQ(unreadable.at(PinnedItems::encodeKey(makeHandle(0xCCull))),
              records.at(PinnedItems::encodeKey(makeHandle(0xCCull))));
}

TEST(PinnedItems, RebuildReplacesPreviousContents)
{
    string_map first;
    first[PinnedItems::encodeKey(makeHandle(0xAAull))] =
        PinnedItems::encodeValue(makeItem(0xAAull, 100, 0));
    string_map second;
    second[PinnedItems::encodeKey(makeHandle(0xBBull))] =
        PinnedItems::encodeValue(makeItem(0xBBull, 200, 0));

    PinnedItems items;
    ASSERT_TRUE(items.decodeFrom(first));
    ASSERT_TRUE(items.decodeFrom(second));
    ASSERT_EQ(items.items().size(), 1u);
    EXPECT_EQ(items.items()[0].handle, makeHandle(0xBBull));
}

TEST(PinnedItems, RebuildOfEmptyRecordsLeavesNothing)
{
    PinnedItems items;
    EXPECT_TRUE(items.decodeFrom(string_map{}));
    EXPECT_TRUE(items.items().empty());
}

TEST(PinnedItems, Clear)
{
    string_map records;
    records[PinnedItems::encodeKey(makeHandle(0xAAull))] =
        PinnedItems::encodeValue(makeItem(0xAAull, 100, 0));

    PinnedItems items;
    ASSERT_TRUE(items.decodeFrom(records));
    ASSERT_EQ(items.items().size(), 1u);

    items.clear();
    EXPECT_TRUE(items.items().empty());
}

// --- applyPinnedItemsOp

TEST(PinnedItems, ValidatePinAndUnpinHandles)
{
    for (const PinnedItemsOp op: {PinnedItemsOp::Pin, PinnedItemsOp::Unpin})
    {
        EXPECT_EQ(validatePinnedItemsHandles(op, {}), API_EARGS);
        EXPECT_EQ(validatePinnedItemsHandles(op, {NodeHandle{}}), API_EARGS);
        EXPECT_EQ(validatePinnedItemsHandles(op, {makeHandle(0xAAull)}), API_OK);
        EXPECT_EQ(validatePinnedItemsHandles(op, {makeHandle(0xAAull), makeHandle(0xBBull)}),
                  API_EARGS);
    }
}

TEST(PinnedItems, ValidateResetHandles)
{
    EXPECT_EQ(validatePinnedItemsHandles(PinnedItemsOp::Reset, {}), API_OK);
    EXPECT_EQ(validatePinnedItemsHandles(PinnedItemsOp::Reset,
                                         {makeHandle(0xAAull), makeHandle(0xBBull)}),
              API_OK);
    EXPECT_EQ(validatePinnedItemsHandles(PinnedItemsOp::Reset, {makeHandle(0xAAull), NodeHandle{}}),
              API_EARGS);
    EXPECT_EQ(validatePinnedItemsHandles(PinnedItemsOp::Reset,
                                         {makeHandle(0xAAull), makeHandle(0xAAull)}),
              API_EARGS);

    std::vector<NodeHandle> maximum;
    for (uint64_t i = 0; i < PinnedItems::MAX_PIN_ITEMS; ++i)
    {
        maximum.push_back(makeHandle(0x100 + i));
    }
    EXPECT_EQ(validatePinnedItemsHandles(PinnedItemsOp::Reset, maximum), API_OK);

    std::vector<NodeHandle> tooMany{maximum};
    tooMany.push_back(makeHandle(0x200));
    EXPECT_EQ(validatePinnedItemsHandles(PinnedItemsOp::Reset, tooMany), API_ETOOMANY);
}

namespace
{

// Every handle exists unless the test says otherwise.
const auto everythingExists = [](NodeHandle)
{
    return true;
};

constexpr m_time_t NOW = 1771200000;

string_map recordsOf(const std::vector<std::pair<uint64_t, m_time_t>>& items)
{
    string_map records;
    uint32_t position = 0;
    for (const auto& [h, ts]: items)
    {
        records[PinnedItems::encodeKey(makeHandle(h))] =
            PinnedItems::encodeValue(makeItem(h, ts, position++));
    }
    return records;
}

// Handles in stored order, so that a test can state the expected result in one line.
std::vector<uint64_t> orderOf(const string_map& records)
{
    const PinnedItems::DecodedRecords decoded = PinnedItems::decode(records);

    std::vector<uint64_t> handles;
    for (const PinnedItem& item: decoded.items)
    {
        handles.push_back(item.handle.as8byte());
    }
    return handles;
}

error pin(string_map& records, uint64_t h, const std::function<bool(NodeHandle)>& exists)
{
    return applyPinnedItemsOp(records, PinnedItemsOp::Pin, {makeHandle(h)}, exists, NOW);
}

error unpin(string_map& records, uint64_t h)
{
    return applyPinnedItemsOp(records,
                              PinnedItemsOp::Unpin,
                              {makeHandle(h)},
                              everythingExists,
                              NOW);
}

error reset(string_map& records,
            const std::vector<uint64_t>& order,
            const std::function<bool(NodeHandle)>& exists = everythingExists)
{
    std::vector<NodeHandle> handles;
    for (const uint64_t h: order)
    {
        handles.push_back(makeHandle(h));
    }
    return applyPinnedItemsOp(records, PinnedItemsOp::Reset, handles, exists, NOW);
}

} // namespace

TEST(PinnedItems, ValidateRejectsAnUnknownOperation)
{
    const auto unknown = static_cast<PinnedItemsOp>(99);
    EXPECT_EQ(validatePinnedItemsHandles(unknown, {makeHandle(0xAAull)}), API_EARGS);

    string_map records = recordsOf({{0xAAull, 100}});
    const string_map before = records;
    EXPECT_EQ(applyPinnedItemsOp(records, unknown, {makeHandle(0xBBull)}, everythingExists, NOW),
              API_EARGS);
    EXPECT_EQ(records, before);
}

TEST(PinnedItems, PinAppendsAndStampsTheItem)
{
    string_map records;
    ASSERT_EQ(pin(records, 0xAAull, everythingExists), API_OK);
    ASSERT_EQ(pin(records, 0xBBull, everythingExists), API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xAAull, 0xBBull));

    const auto [items, unreadable] = PinnedItems::decode(records);
    ASSERT_TRUE(unreadable.empty());
    EXPECT_EQ(items[0].ts, NOW);
    EXPECT_EQ(items[0].position, 0u);
    EXPECT_EQ(items[1].position, 1u);
}

TEST(PinnedItems, PinIsIdempotentAndLeavesTheRecordsAlone)
{
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});
    const string_map before = records;

    EXPECT_EQ(pin(records, 0xAAull, everythingExists), API_OK);
    EXPECT_EQ(records, before) << "an already pinned node must not cause a write";
}

TEST(PinnedItems, PinOfAnAlreadyPinnedItemIsIdempotentEvenIfItsNodeIsGone)
{
    string_map records = recordsOf({{0xAAull, 100}});
    const string_map before = records;
    const auto nothingExists = [](NodeHandle)
    {
        return false;
    };

    // Its node was removed, or its share revoked, but the item is still pinned, so pinning it
    // again is the no-op the public interface promises rather than API_ENOENT.
    EXPECT_EQ(pin(records, 0xAAull, nothingExists), API_OK);
    EXPECT_EQ(records, before);
}

TEST(PinnedItems, PinRejectsUnknownAndUndefHandles)
{
    string_map records;
    EXPECT_EQ(pin(records,
                  0xAAull,
                  [](NodeHandle)
                  {
                      return false;
                  }),
              API_ENOENT);
    EXPECT_TRUE(records.empty());

    EXPECT_EQ(applyPinnedItemsOp(records, PinnedItemsOp::Pin, {}, everythingExists, NOW), API_EARGS)
        << "Pin needs exactly one handle";
    EXPECT_EQ(
        applyPinnedItemsOp(records, PinnedItemsOp::Pin, {NodeHandle{}}, everythingExists, NOW),
        API_EARGS);
}

TEST(PinnedItems, PinStopsAtTheLimit)
{
    string_map records;
    for (uint64_t i = 0; i < PinnedItems::MAX_PIN_ITEMS; ++i)
    {
        ASSERT_EQ(pin(records, 0x100 + i, everythingExists), API_OK) << "item " << i;
    }
    ASSERT_EQ(records.size(), PinnedItems::MAX_PIN_ITEMS);

    const string_map before = records;
    EXPECT_EQ(pin(records, 0x999ull, everythingExists), API_ETOOMANY);
    EXPECT_EQ(records, before) << "a rejected pin must not disturb the stored records";
}

TEST(PinnedItems, UnpinRemovesOneAndRenumbersTheRest)
{
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}, {0xCCull, 300}});

    ASSERT_EQ(unpin(records, 0xBBull), API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xAAull, 0xCCull));

    const auto [items, unreadable] = PinnedItems::decode(records);
    ASSERT_TRUE(unreadable.empty());
    EXPECT_EQ(items[0].position, 0u);
    EXPECT_EQ(items[1].position, 1u) << "positions must close the gap";
    EXPECT_EQ(items[1].ts, 300) << "the surviving item keeps when it was pinned";
}

TEST(PinnedItems, UnpinOfSomethingNotPinnedChangesNothing)
{
    string_map records = recordsOf({{0xAAull, 100}});
    const string_map before = records;

    EXPECT_EQ(unpin(records, 0xBBull), API_OK);
    EXPECT_EQ(records, before);
}

TEST(PinnedItems, ResetKeepsTimestampsAndAppliesTheGivenOrder)
{
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});

    ASSERT_EQ(reset(records, {0xBBull, 0xAAull, 0xCCull}), API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xBBull, 0xAAull, 0xCCull));

    const auto [items, unreadable] = PinnedItems::decode(records);
    ASSERT_TRUE(unreadable.empty());
    EXPECT_EQ(items[0].ts, 200) << "an item already pinned keeps its timestamp";
    EXPECT_EQ(items[1].ts, 100);
    EXPECT_EQ(items[2].ts, NOW) << "a newly pinned item is stamped now";
}

TEST(PinnedItems, ResetKeepsAnItemWhoseNodeIsGone)
{
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});
    const auto nothingExists = [](NodeHandle)
    {
        return false;
    };

    // Reordering must not cost the user an item just because its node became unreachable.
    ASSERT_EQ(reset(records, {0xBBull, 0xAAull}, nothingExists), API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xBBull, 0xAAull));

    // A handle that was not pinned yet still has to name a node that exists.
    EXPECT_EQ(reset(records, {0xBBull, 0xAAull, 0xCCull}, nothingExists), API_ENOENT);
}

TEST(PinnedItems, ResetRejectsRepeatedUndefAndTooManyHandles)
{
    string_map records = recordsOf({{0xAAull, 100}});
    const string_map before = records;

    EXPECT_EQ(reset(records, {0xAAull, 0xAAull}), API_EARGS);
    EXPECT_EQ(records, before);

    std::vector<NodeHandle> withUndef{makeHandle(0xAAull), NodeHandle{}};
    EXPECT_EQ(applyPinnedItemsOp(records, PinnedItemsOp::Reset, withUndef, everythingExists, NOW),
              API_EARGS);
    EXPECT_EQ(records, before);

    std::vector<uint64_t> tooMany;
    for (uint64_t i = 0; i <= PinnedItems::MAX_PIN_ITEMS; ++i)
    {
        tooMany.push_back(0x200 + i);
    }
    EXPECT_EQ(reset(records, tooMany), API_ETOOMANY);
    EXPECT_EQ(records, before);
}

TEST(PinnedItems, ResetWithNoHandlesClearsEverything)
{
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});
    ASSERT_EQ(reset(records, {}), API_OK);
    EXPECT_TRUE(records.empty());
}

TEST(PinnedItems, PinAndUnpinKeepRecordsTheyCannotRead)
{
    // A record written by a newer client. Its key is readable, its value is not.
    const std::string futureKey = PinnedItems::encodeKey(makeHandle(0xFFull));
    const std::string futureValue = buildValue({
        {PinnedItems::TAG_VERSION, std::string(1, char(PinnedItems::VALUE_VERSION + 1))},
        {PinnedItems::TAG_TIMESTAMP, leBytes(500, 8)},
        {PinnedItems::TAG_POSITION, leBytes(0, PinnedItems::POSITION_WIDTH)},
    });

    string_map records = recordsOf({{0xAAull, 100}});
    records[futureKey] = futureValue;

    ASSERT_EQ(pin(records, 0xBBull, everythingExists), API_OK);
    EXPECT_EQ(records.at(futureKey), futureValue) << "a record we cannot read must survive a pin";
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xAAull, 0xBBull));

    ASSERT_EQ(unpin(records, 0xAAull), API_OK);
    EXPECT_EQ(records.at(futureKey), futureValue) << "and an unpin of another node";

    // Pinning the very node it names must not produce a second record for that node.
    const string_map before = records;
    EXPECT_EQ(pin(records, 0xFFull, everythingExists), API_OK);
    EXPECT_EQ(records, before) << "it counts as already pinned";

    // Unpinning it is how the user gets rid of it.
    ASSERT_EQ(unpin(records, 0xFFull), API_OK);
    EXPECT_EQ(records.count(futureKey), 0u);
}

TEST(PinnedItems, RecordsThatCannotBeReadStillTakeUpRoom)
{
    string_map records;
    for (uint64_t i = 0; i < PinnedItems::MAX_PIN_ITEMS - 1; ++i)
    {
        ASSERT_EQ(pin(records, 0x300 + i, everythingExists), API_OK);
    }
    records["not-a-handle"] = "unreadable";

    EXPECT_EQ(pin(records, 0x999ull, everythingExists), API_ETOOMANY)
        << "the limit is about stored records, not just the ones we can show";

    // Stating the complete list is the way out.
    ASSERT_EQ(reset(records, {0x300ull}), API_OK);
    EXPECT_EQ(records.count("not-a-handle"), 0u) << "Reset clears what it cannot read";
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0x300ull));
}

TEST(PinnedItems, DecodeRenumbersPositions)
{
    // Positions written with gaps, or 1-based, still read back as 0, 1, 2, ...
    string_map records;
    records[PinnedItems::encodeKey(makeHandle(0xAAull))] =
        PinnedItems::encodeValue(makeItem(0xAAull, 100, 5));
    records[PinnedItems::encodeKey(makeHandle(0xBBull))] =
        PinnedItems::encodeValue(makeItem(0xBBull, 200, 9));

    PinnedItems items;
    ASSERT_TRUE(items.decodeFrom(records));
    ASSERT_EQ(items.items().size(), 2u);
    EXPECT_EQ(items.items()[0].position, 0u);
    EXPECT_EQ(items.items()[1].position, 1u);

    // A position that could leak out as a negative index does not even get in: the field is one
    // byte, so a wider one is an unreadable record rather than a value to be sanitised.
    string_map hostile;
    hostile[PinnedItems::encodeKey(makeHandle(0xCCull))] = buildValue({
        {PinnedItems::TAG_VERSION, std::string(1, char(PinnedItems::VALUE_VERSION))},
        {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
        {PinnedItems::TAG_POSITION, leBytes(0xFFFFFFFFull, 4)},
    });
    EXPECT_FALSE(items.decodeFrom(hostile));
    EXPECT_TRUE(items.items().empty());

    // And the largest value the field can hold is still just an index after renumbering.
    string_map big;
    big[PinnedItems::encodeKey(makeHandle(0xCCull))] = buildValue({
        {PinnedItems::TAG_VERSION, std::string(1, char(PinnedItems::VALUE_VERSION))},
        {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
        {PinnedItems::TAG_POSITION, leBytes(0xFF, 1)},
    });
    ASSERT_TRUE(items.decodeFrom(big));
    ASSERT_EQ(items.items().size(), 1u);
    EXPECT_EQ(items.items()[0].position, 0u);
}

TEST(PinnedItems, KeyRejectsNonCanonicalEncoding)
{
    // Base64::from64 accepts '+' for '-' and '/' for '_', so two spellings of the same handle
    // would otherwise both decode and the same node could end up with two records.
    NodeHandle decoded;
    ASSERT_TRUE(PinnedItems::decodeKey("AAAAAA-A", decoded));
    EXPECT_FALSE(PinnedItems::decodeKey("AAAAAA+A", decoded))
        << "only the canonical spelling of a handle is a valid key";

    string_map records;
    records["AAAAAA-A"] = PinnedItems::encodeValue(makeItem(0x01ull, 100, 0));
    records["AAAAAA+A"] = PinnedItems::encodeValue(makeItem(0x01ull, 200, 1));

    const auto [items, unreadable] = PinnedItems::decode(records);
    ASSERT_EQ(items.size(), 1u) << "one node, one item";
    EXPECT_EQ(unreadable.size(), 1u) << "the non-canonical record is kept, not acted on";
}
