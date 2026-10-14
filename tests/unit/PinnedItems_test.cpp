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
#include "megaapi_impl.h"
#include "utils.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
#include <map>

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

// A well-formed record from a client one version ahead. Its fields are the ones this build knows,
// which is what rule 1 at VALUE_VERSION guarantees, so it reads normally.
std::string newerValue(m_time_t ts, uint32_t position)
{
    return buildValue({
        {PinnedItems::TAG_VERSION, std::string(1, char(PinnedItems::VALUE_VERSION + 1))},
        {PinnedItems::TAG_TIMESTAMP,
         leBytes(static_cast<uint64_t>(ts), PinnedItems::TIMESTAMP_WIDTH)},
        {PinnedItems::TAG_POSITION, leBytes(position, PinnedItems::POSITION_WIDTH)},
    });
}

// A record whose value is damaged: the timestamp is the wrong width, so decodeValue reads it as
// 0. Whatever produced it, the rules for reading it are the same, and these tests only need one
// such record rather than a particular cause. The position is intact, so it keeps its place.
std::string damagedValue(uint32_t position)
{
    return buildValue({
        {PinnedItems::TAG_VERSION, std::string(1, char(PinnedItems::VALUE_VERSION))},
        {PinnedItems::TAG_TIMESTAMP, leBytes(100, PinnedItems::TIMESTAMP_WIDTH - 1)},
        {PinnedItems::TAG_POSITION, leBytes(position, PinnedItems::POSITION_WIDTH)},
    });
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

TEST(PinnedItems, ValueReadsADamagedRecordWithDefaults)
{
    // The key names the node, so a damaged value costs the metadata, not the pin. Each default is
    // a constant, so that every client derives the same item from the same bytes.
    const std::string version(1, static_cast<char>(PinnedItems::VALUE_VERSION));
    const uint32_t last = std::numeric_limits<uint32_t>::max();
    const auto repaired = [](const std::string& value, const char* why)
    {
        PinnedItem item;
        item.ts = 77; // anything decodeValue left alone would show up as this
        item.position = 77;
        EXPECT_FALSE(PinnedItems::decodeValue(value, item)) << why;
        return item;
    };

    PinnedItem item = repaired("", "empty container");
    EXPECT_EQ(item.ts, 0);
    EXPECT_EQ(item.position, last);
    EXPECT_TRUE(item.raw.empty());

    item = repaired("not a tlv container at all", "garbage");
    EXPECT_EQ(item.ts, 0);
    EXPECT_EQ(item.position, last);

    item =
        repaired(buildValue({{PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
                             {PinnedItems::TAG_POSITION, leBytes(2, PinnedItems::POSITION_WIDTH)}}),
                 "missing version");
    EXPECT_EQ(item.ts, 1) << "the fields that are intact are read as written";
    EXPECT_EQ(item.position, 2u);
    EXPECT_EQ(item.raw.size(), 2u) << "and kept for the rewrite";

    item =
        repaired(buildValue({{PinnedItems::TAG_VERSION, version},
                             {PinnedItems::TAG_POSITION, leBytes(2, PinnedItems::POSITION_WIDTH)}}),
                 "missing timestamp");
    EXPECT_EQ(item.ts, 0);
    EXPECT_EQ(item.position, 2u);

    item = repaired(buildValue({{PinnedItems::TAG_VERSION, version},
                                {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)}}),
                    "missing position");
    EXPECT_EQ(item.ts, 1);
    EXPECT_EQ(item.position, last) << "an unknown position sorts after every stored one";

    item =
        repaired(buildValue({{PinnedItems::TAG_VERSION, version},
                             {PinnedItems::TAG_TIMESTAMP, leBytes(1, 4)},
                             {PinnedItems::TAG_POSITION, leBytes(2, PinnedItems::POSITION_WIDTH)}}),
                 "truncated timestamp");
    EXPECT_EQ(item.ts, 0) << "a field of the wrong width is not guessed at";
    EXPECT_EQ(item.position, 2u);

    item = repaired(buildValue({{PinnedItems::TAG_VERSION, version},
                                {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
                                {PinnedItems::TAG_POSITION, leBytes(0, 8)}}),
                    "position wider than the field can ever be");
    EXPECT_EQ(item.position, last);

    item = repaired(buildValue({{PinnedItems::TAG_VERSION, version},
                                {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
                                {PinnedItems::TAG_POSITION, ""}}),
                    "empty position");
    EXPECT_EQ(item.position, last);

    item =
        repaired(buildValue({{PinnedItems::TAG_VERSION, ""},
                             {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
                             {PinnedItems::TAG_POSITION, leBytes(2, PinnedItems::POSITION_WIDTH)}}),
                 "empty version");
    EXPECT_EQ(item.ts, 1);
    EXPECT_EQ(item.position, 2u);
}

TEST(PinnedItems, ValueReadsANewerVersion)
{
    // Published fields are frozen, so a record from a newer client still carries the ones this
    // build knows, with the meaning it knows. Refusing it would hide the item for no reason.
    PinnedItem item;
    ASSERT_TRUE(PinnedItems::decodeValue(newerValue(123, 4), item));
    EXPECT_EQ(item.ts, 123);
    EXPECT_EQ(item.position, 4u);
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

TEST(PinnedItems, RebuildDropsARecordWithoutANodeAndRepairsTheRest)
{
    string_map records;
    records[PinnedItems::encodeKey(makeHandle(0xAAull))] =
        PinnedItems::encodeValue(makeItem(0xAAull, 100, 0));
    records["not-a-handle"] = PinnedItems::encodeValue(makeItem(0xBBull, 200, 1));
    records[PinnedItems::encodeKey(makeHandle(0xCCull))] = "garbage value";

    PinnedItems items;
    EXPECT_FALSE(items.decodeFrom(records)) << "must report that not every record was intact";
    ASSERT_EQ(items.items().size(), 2u) << "the key still names the node, so the pin survives";
    EXPECT_EQ(items.items()[0].handle, makeHandle(0xAAull));
    EXPECT_EQ(items.items()[1].handle, makeHandle(0xCCull)) << "an unknown position goes last";
    EXPECT_EQ(items.items()[1].ts, 0);
    EXPECT_EQ(items.items()[1].position, 1u) << "renumbered like any other";
}

TEST(PinnedItems, DecodeSortsARecordWithoutAPositionLast)
{
    // Every client derives the order from the same bytes, so where a record with no readable
    // position goes has to be a rule rather than an accident of map order.
    const std::string version(1, static_cast<char>(PinnedItems::VALUE_VERSION));
    string_map records;
    records[PinnedItems::encodeKey(makeHandle(0xAAull))] =
        PinnedItems::encodeValue(makeItem(0xAAull, 300, 1));
    records[PinnedItems::encodeKey(makeHandle(0xBBull))] =
        PinnedItems::encodeValue(makeItem(0xBBull, 100, 0));
    records[PinnedItems::encodeKey(makeHandle(0x01ull))] =
        buildValue({{PinnedItems::TAG_VERSION, version},
                    {PinnedItems::TAG_TIMESTAMP, leBytes(50, PinnedItems::TIMESTAMP_WIDTH)}});

    const auto [items, intact] = PinnedItems::decode(records);

    EXPECT_FALSE(intact);
    ASSERT_EQ(items.size(), 3u);
    EXPECT_EQ(items[0].handle, makeHandle(0xBBull));
    EXPECT_EQ(items[1].handle, makeHandle(0xAAull));
    EXPECT_EQ(items[2].handle, makeHandle(0x01ull))
        << "last, although its timestamp and its key would both sort it first";
    EXPECT_EQ(items[2].ts, 50) << "the fields that are intact are kept";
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

// Which node a handle amounts to now, undef when there is no such node.
using NodeLookup = std::function<NodeHandle(NodeHandle)>;

// Every handle names a node, and none of them was ever overwritten, so each resolves to itself.
const NodeLookup everythingExists = [](NodeHandle h)
{
    return h;
};

// No handle names anything.
const NodeLookup nothingExists = [](NodeHandle)
{
    return NodeHandle{};
};

// Models overwritten files: the given handles resolve to another node, the way a stored handle
// naming an old version resolves to the current file. Every other handle resolves to itself.
NodeLookup overwrittenAs(std::map<uint64_t, uint64_t> chain)
{
    return [chain = std::move(chain)](NodeHandle h)
    {
        const auto it = chain.find(h.as8byte());
        return it != chain.end() ? makeHandle(it->second) : h;
    };
}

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

error pin(string_map& records, uint64_t h, const NodeLookup& exists = everythingExists)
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
            const NodeLookup& exists = everythingExists)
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

    const auto [items, intact] = PinnedItems::decode(records);
    ASSERT_TRUE(intact);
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

    // Its node was removed, or its share revoked, but the item is still pinned, so pinning it
    // again is the no-op the public interface promises rather than API_ENOENT.
    EXPECT_EQ(pin(records, 0xAAull, nothingExists), API_OK);
    EXPECT_EQ(records, before);
}

TEST(PinnedItems, PinRejectsUnknownAndUndefHandles)
{
    string_map records;
    EXPECT_EQ(pin(records, 0xAAull, nothingExists), API_ENOENT);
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

    const auto [items, intact] = PinnedItems::decode(records);
    ASSERT_TRUE(intact);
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

    const auto [items, intact] = PinnedItems::decode(records);
    ASSERT_TRUE(intact);
    EXPECT_EQ(items[0].ts, 200) << "an item already pinned keeps its timestamp";
    EXPECT_EQ(items[1].ts, 100);
    EXPECT_EQ(items[2].ts, NOW) << "a newly pinned item is stamped now";
}

TEST(PinnedItems, ResetKeepsAnItemWhoseNodeIsGone)
{
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});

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

TEST(PinnedItems, UnpinAcceptsTheHandleTheFileHasNow)
{
    // The record names the node that was pinned; after an overwrite the rest of the SDK reports
    // the new one for that file. Unpinning with it has to remove the record, not silently do
    // nothing, because an app holding the node is the natural place for unpin to be called from.
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});
    const NodeLookup overwritten = overwrittenAs({{0xAAull, 0xCCull}});

    ASSERT_EQ(
        applyPinnedItemsOp(records, PinnedItemsOp::Unpin, {makeHandle(0xCCull)}, overwritten, NOW),
        API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xBBull))
        << "the record for the overwritten file must be gone";
}

TEST(PinnedItems, UnpinRemovesEveryRecordNamingTheFile)
{
    // This version never stores two records for one file, but a client that keys them by handle
    // alone can: pinning an overwritten file under its new handle while the old one is still
    // stored. Removing only the first match would answer API_OK with the file still pinned.
    string_map records = recordsOf({{0xAAull, 100}, {0xCCull, 150}, {0xBBull, 200}});
    const NodeLookup overwritten = overwrittenAs({{0xAAull, 0xCCull}});

    ASSERT_EQ(
        applyPinnedItemsOp(records, PinnedItemsOp::Unpin, {makeHandle(0xCCull)}, overwritten, NOW),
        API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xBBull))
        << "both handles naming the file must go, and nothing else";
}

TEST(PinnedItems, UnpinCurrentHandleRemovesADamagedOldHandleRecord)
{
    const std::string oldHandleKey = PinnedItems::encodeKey(makeHandle(0xAAull));
    string_map records = recordsOf({{0xBBull, 200}});
    records[oldHandleKey] = damagedValue(1);
    const NodeLookup overwritten = overwrittenAs({{0xAAull, 0xCCull}});

    ASSERT_EQ(
        applyPinnedItemsOp(records, PinnedItemsOp::Unpin, {makeHandle(0xCCull)}, overwritten, NOW),
        API_OK);
    EXPECT_EQ(records.count(oldHandleKey), 0u);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xBBull));
}

TEST(PinnedItems, PinWithTheHandleTheFileHasNowIsIdempotent)
{
    // Pinning from a file browser passes the current handle. That file is already pinned under an
    // older one, so this must be the no-op the public interface promises rather than a second
    // record for the same file.
    string_map records = recordsOf({{0xAAull, 100}});
    const string_map before = records;
    const NodeLookup overwritten = overwrittenAs({{0xAAull, 0xCCull}});

    ASSERT_EQ(pin(records, 0xCCull, overwritten), API_OK);
    EXPECT_EQ(records, before) << "already pinned, whichever handle names it";
}

TEST(PinnedItems, ItemsWhoseNodesAreAllGoneDoNotMatchEachOther)
{
    // Every gone handle resolves to undef, so matching on the resolved value alone would make any
    // two of them the same file. Unpinning one would then take an unrelated item with it.
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});

    ASSERT_EQ(applyPinnedItemsOp(records,
                                 PinnedItemsOp::Unpin,
                                 {makeHandle(0xAAull)},
                                 nothingExists,
                                 NOW),
              API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xBBull))
        << "only the handle that was asked for may go";
}

TEST(PinnedItems, ResetRejectsTwoHandlesNamingTheSameFile)
{
    // Not a literal repeat, so validatePinnedItemsHandles lets it through, but the file would take
    // two positions in the order and one of them would be lost when the records are keyed.
    string_map records = recordsOf({{0xAAull, 100}});
    const string_map before = records;
    const NodeLookup overwritten = overwrittenAs({{0xAAull, 0xCCull}});

    EXPECT_EQ(reset(records, {0xAAull, 0xCCull}, overwritten), API_EARGS);
    EXPECT_EQ(records, before) << "a rejected order must not disturb the stored records";
}

TEST(PinnedItems, ResetKeepsTheTimestampWhenGivenTheHandleTheFileHasNow)
{
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});
    const NodeLookup overwritten = overwrittenAs({{0xAAull, 0xCCull}});

    // Reordering with the handle the SDK now reports must find the existing record, so the moment
    // the file was pinned survives instead of being reset to now.
    ASSERT_EQ(reset(records, {0xBBull, 0xCCull}, overwritten), API_OK);
    const PinnedItems::DecodedRecords decoded = PinnedItems::decode(records);
    ASSERT_EQ(decoded.items.size(), 2u);
    EXPECT_EQ(decoded.items[0].handle, makeHandle(0xBBull));
    EXPECT_EQ(decoded.items[1].handle, makeHandle(0xCCull))
        << "a write stores the handle the file has now, not the one the record was made with";
    EXPECT_EQ(decoded.items[1].ts, 100) << "an existing item must not be re-stamped";
}

TEST(PinnedItems, ResolveHandlesReplacesOnlyTheDriftedHandle)
{
    // A record naming a past version is one removed version away from naming nothing, so a write
    // that changes nothing else still has a reason to store the current handle.
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});
    const NodeLookup overwritten = overwrittenAs({{0xAAull, 0xCCull}});

    ASSERT_EQ(applyPinnedItemsOp(records, PinnedItemsOp::ResolveHandles, {}, overwritten, NOW),
              API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xCCull, 0xBBull))
        << "the drifted handle is replaced, the order is untouched";

    const PinnedItems::DecodedRecords decoded = PinnedItems::decode(records);
    ASSERT_EQ(decoded.items.size(), 2u);
    EXPECT_EQ(decoded.items[0].ts, 100) << "the moment it was pinned must survive";
    EXPECT_EQ(decoded.items[1].ts, 200);
}

TEST(PinnedItems, ResolveHandlesKeepsOneRecordPerFile)
{
    // Two records naming the same file, one of them through an older version of it. Keeping both
    // would report the file twice and make the order unsubmittable, since it would repeat a handle.
    string_map records = recordsOf({{0xAAull, 100}, {0xCCull, 200}});
    const NodeLookup overwritten = overwrittenAs({{0xAAull, 0xCCull}});

    ASSERT_EQ(applyPinnedItemsOp(records, PinnedItemsOp::ResolveHandles, {}, overwritten, NOW),
              API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xCCull));

    const PinnedItems::DecodedRecords decoded = PinnedItems::decode(records);
    ASSERT_EQ(decoded.items.size(), 1u);
    EXPECT_EQ(decoded.items[0].ts, 100) << "the record the user put first is the one that stands";
}

TEST(PinnedItems, ResolveHandlesChangesNothingWhenNoHandleDrifted)
{
    // The caller queues it on suspicion, so it has to be free when there is nothing to do:
    // an unchanged record set is what stops the write further up.
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});
    const string_map before = records;

    ASSERT_EQ(applyPinnedItemsOp(records, PinnedItemsOp::ResolveHandles, {}, everythingExists, NOW),
              API_OK);
    EXPECT_EQ(records, before);
}

TEST(PinnedItems, ResolveHandlesRejectsHandleArguments)
{
    string_map records = recordsOf({{0xAAull, 100}});
    const string_map before = records;

    EXPECT_EQ(applyPinnedItemsOp(records,
                                 PinnedItemsOp::ResolveHandles,
                                 {makeHandle(0xAAull)},
                                 everythingExists,
                                 NOW),
              API_EARGS);
    EXPECT_EQ(records, before);
    EXPECT_EQ(validatePinnedItemsHandles(PinnedItemsOp::ResolveHandles, {}), API_OK);
}

TEST(PinnedItems, ResolveHandlesLeavesAHandleThatResolvesToNothing)
{
    // Its node is gone, so there is no current handle to store. Overwriting the record with an
    // undef handle would cost the user the item outright.
    string_map records = recordsOf({{0xAAull, 100}});
    const string_map before = records;

    ASSERT_EQ(applyPinnedItemsOp(records, PinnedItemsOp::ResolveHandles, {}, nothingExists, NOW),
              API_OK);
    EXPECT_EQ(records, before);
}

// A replaced node leaves nothing in the tree that leads to the node that took its place, so these
// cases state both handles. The lookup has the deleted node resolving to nothing, as it does once
// the removal has been reported.
NodeLookup replacedBy(uint64_t gone)
{
    return [gone](NodeHandle h)
    {
        return h.as8byte() == gone ? NodeHandle{} : h;
    };
}

int replaceHandle(string_map& records, uint64_t gone, uint64_t took, const NodeLookup& lookup)
{
    return applyPinnedItemsOp(records,
                              PinnedItemsOp::ReplaceHandle,
                              {makeHandle(gone), makeHandle(took)},
                              lookup,
                              NOW);
}

TEST(PinnedItems, ReplaceHandleMovesTheRecordToTheNodeThatTookItsPlace)
{
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});

    ASSERT_EQ(replaceHandle(records, 0xAAull, 0xCCull, replacedBy(0xAAull)), API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xCCull, 0xBBull))
        << "only the replaced handle changes, and the order does not";

    const PinnedItems::DecodedRecords decoded = PinnedItems::decode(records);
    ASSERT_EQ(decoded.items.size(), 2u);
    EXPECT_EQ(decoded.items[0].ts, 100) << "the moment the file was pinned must survive";
    EXPECT_EQ(decoded.items[1].ts, 200);
}

TEST(PinnedItems, AWriteRepairsADamagedRecord)
{
    const std::string damagedKey = PinnedItems::encodeKey(makeHandle(0xFFull));
    string_map records = recordsOf({{0xAAull, 100}});
    records[damagedKey] = damagedValue(1);
    ASSERT_FALSE(PinnedItems::decode(records).intact);

    ASSERT_EQ(pin(records, 0xBBull, everythingExists), API_OK);

    const auto [items, intact] = PinnedItems::decode(records);
    EXPECT_TRUE(intact) << "the write stored the item whole";
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xAAull, 0xFFull, 0xBBull))
        << "the damaged record kept its place";
    ASSERT_EQ(items.size(), 3u);
    EXPECT_EQ(items[1].ts, 0) << "the default stands in for what could not be read";
}

TEST(PinnedItems, ReplaceHandleChangesNothingWhenTheDeletedNodeWasNotPinned)
{
    string_map records = recordsOf({{0xAAull, 100}});
    const string_map before = records;

    ASSERT_EQ(replaceHandle(records, 0xBBull, 0xCCull, replacedBy(0xBBull)), API_OK);
    EXPECT_EQ(records, before) << "an overwrite of a file that is not pinned must not write";
}

// A file whose version chain is still in the tree: the older handle resolves to the current one.
NodeLookup versionsOf(uint64_t older, uint64_t current)
{
    return [older, current](NodeHandle h)
    {
        return h.as8byte() == older ? makeHandle(current) : h;
    };
}

TEST(PinnedItems, ReplaceHandleMovesWithinAnIntactVersionChain)
{
    // An overwrite with versioning on leaves the replaced node in the tree, so the record and the
    // node that took its place still name the same file and the record would match itself.
    string_map records = recordsOf({{0xAAull, 100}, {0xBBull, 200}});

    ASSERT_EQ(replaceHandle(records, 0xAAull, 0xCCull, versionsOf(0xAAull, 0xCCull)), API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xCCull, 0xBBull))
        << "the record must move to the node that took its place";
}

TEST(PinnedItems, ReplaceHandleDoesNotMergeWithAnExistingRecord)
{
    string_map records = recordsOf({{0xAAull, 100}, {0xCCull, 200}});
    const string_map before = records;

    ASSERT_EQ(replaceHandle(records, 0xAAull, 0xCCull, replacedBy(0xAAull)), API_OK);
    EXPECT_EQ(records, before) << "the node that took its place is already pinned in its own right";
}

TEST(PinnedItems, ReplaceHandleDoesNotMergeWithADamagedRecordAtTheNewHandle)
{
    const std::string newKey = PinnedItems::encodeKey(makeHandle(0xCCull));
    string_map records = recordsOf({{0xAAull, 100}});
    records[newKey] = damagedValue(1);
    const string_map before = records;

    ASSERT_EQ(replaceHandle(records, 0xAAull, 0xCCull, replacedBy(0xAAull)), API_OK);
    EXPECT_EQ(records, before) << "a damaged record is still the record for its node";
}

TEST(PinnedItems, ReplaceHandleRejectsAnythingButTwoDistinctHandles)
{
    string_map records = recordsOf({{0xAAull, 100}});
    const string_map before = records;
    const NodeLookup lookup = replacedBy(0xAAull);

    for (const std::vector<NodeHandle>& bad: {
             std::vector<NodeHandle>{},
             std::vector<NodeHandle>{makeHandle(0xAAull)},
             std::vector<NodeHandle>{makeHandle(0xAAull), makeHandle(0xCCull), makeHandle(0xDDull)},
             std::vector<NodeHandle>{makeHandle(0xAAull), NodeHandle{}},
             std::vector<NodeHandle>{NodeHandle{}, makeHandle(0xCCull)},
             std::vector<NodeHandle>{makeHandle(0xAAull), makeHandle(0xAAull)},
         })
    {
        EXPECT_EQ(applyPinnedItemsOp(records, PinnedItemsOp::ReplaceHandle, bad, lookup, NOW),
                  API_EARGS);
        EXPECT_EQ(records, before);
    }
}

TEST(PinnedItems, PinAndUnpinTreatADamagedRecordAsPinned)
{
    const std::string damagedKey = PinnedItems::encodeKey(makeHandle(0xFFull));
    string_map records = recordsOf({{0xAAull, 100}});
    records[damagedKey] = damagedValue(1);

    // Pinning the very node it names must not produce a second record for that node.
    const string_map before = records;
    EXPECT_EQ(pin(records, 0xFFull, everythingExists), API_OK);
    EXPECT_EQ(records, before) << "it counts as already pinned, and a no-op writes nothing";

    ASSERT_EQ(unpin(records, 0xAAull), API_OK);
    EXPECT_THAT(orderOf(records), testing::ElementsAre(0xFFull))
        << "it survives an unpin of another node";

    ASSERT_EQ(unpin(records, 0xFFull), API_OK);
    EXPECT_EQ(records.count(damagedKey), 0u) << "and goes when asked to";
}

TEST(PinnedItems, ARecordWithoutANodeTakesNoRoomAndGoesWithTheNextWrite)
{
    string_map records;
    for (uint64_t i = 0; i < PinnedItems::MAX_PIN_ITEMS - 1; ++i)
    {
        ASSERT_EQ(pin(records, 0x300 + i, everythingExists), API_OK);
    }
    records["not-a-handle"] = "whatever";

    EXPECT_EQ(pin(records, 0x999ull, everythingExists), API_OK)
        << "nothing identifies a node, so it is not a pin and does not count";
    EXPECT_EQ(records.count("not-a-handle"), 0u) << "and there is nothing in it to keep";
    EXPECT_EQ(orderOf(records).size(), PinnedItems::MAX_PIN_ITEMS);
}

TEST(PinnedItems, ADamagedRecordStillTakesRoom)
{
    // The key names a node, so it is a pin, whatever state its value is in.
    string_map records;
    for (uint64_t i = 0; i < PinnedItems::MAX_PIN_ITEMS - 1; ++i)
    {
        ASSERT_EQ(pin(records, 0x300 + i, everythingExists), API_OK);
    }
    records[PinnedItems::encodeKey(makeHandle(0xFFull))] = damagedValue(9);

    EXPECT_EQ(pin(records, 0x999ull, everythingExists), API_ETOOMANY);
}

TEST(PinnedItems, RepairingADamagedRecordKeepsItsUnknownFields)
{
    const std::string key = PinnedItems::encodeKey(makeHandle(0xFFull));
    string_map records = recordsOf({{0xAAull, 100}});
    records[key] = buildValue({
        {PinnedItems::TAG_VERSION, std::string(1, char(PinnedItems::VALUE_VERSION))},
        {PinnedItems::TAG_TIMESTAMP, leBytes(100, PinnedItems::TIMESTAMP_WIDTH - 1)},
        {PinnedItems::TAG_POSITION, leBytes(1, PinnedItems::POSITION_WIDTH)},
        {"zz", "future field"},
    });

    ASSERT_EQ(pin(records, 0xBBull, everythingExists), API_OK);

    const auto repaired = tlv::containerToRecords(records.at(key));
    ASSERT_TRUE(repaired);
    EXPECT_EQ(repaired->at("zz"), "future field") << "a field this build does not know survives";
    EXPECT_EQ(repaired->at(PinnedItems::TAG_TIMESTAMP).size(), PinnedItems::TIMESTAMP_WIDTH)
        << "the damaged field was written back whole";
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
    // byte, so a wider one is read as unknown, and an unknown position is renumbered like any
    // other.
    string_map hostile;
    hostile[PinnedItems::encodeKey(makeHandle(0xCCull))] = buildValue({
        {PinnedItems::TAG_VERSION, std::string(1, char(PinnedItems::VALUE_VERSION))},
        {PinnedItems::TAG_TIMESTAMP, leBytes(1, 8)},
        {PinnedItems::TAG_POSITION, leBytes(0xFFFFFFFFull, 4)},
    });
    EXPECT_FALSE(items.decodeFrom(hostile));
    ASSERT_EQ(items.items().size(), 1u);
    EXPECT_EQ(items.items()[0].position, 0u);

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

    const auto [items, intact] = PinnedItems::decode(records);
    ASSERT_EQ(items.size(), 1u) << "one node, one item";
    EXPECT_FALSE(intact) << "the non-canonical record is dropped";
}

// --- MegaPinnedItem

namespace
{

// A node with just enough in it to be told apart from another one. The key and the file
// attributes are read through the pointer, so they cannot be left out.
std::unique_ptr<MegaNode> makeNode(uint64_t handle, const char* name)
{
    static const std::string empty;
    return std::make_unique<MegaNodePrivate>(name,
                                             MegaNode::TYPE_FILE,
                                             /* size */ 1,
                                             /* ctime */ 0,
                                             /* mtime */ 0,
                                             makeHandle(handle).as8byte(),
                                             /* nodekey */ &empty,
                                             /* fileattrstring */ &empty,
                                             /* fingerprint */ nullptr,
                                             /* originalFingerprint */ nullptr,
                                             /* owner */ INVALID_HANDLE);
}

} // namespace

TEST(PinnedItems, MegaPinnedItemNodeIsOwnedByTheCaller)
{
    // The node has to survive the item it came from: the bindings hand it to code that outlives
    // the list, and a borrowed pointer would dangle there.
    auto item = std::make_unique<MegaPinnedItemPrivate>(makeItem(0xAAull, 100, 0),
                                                        makeNode(0xBBull, "picture.jpg"),
                                                        true);
    const std::unique_ptr<MegaNode> first{item->getMegaNode()};
    const std::unique_ptr<MegaNode> second{item->getMegaNode()};
    ASSERT_THAT(first, testing::NotNull());
    ASSERT_THAT(second, testing::NotNull());
    EXPECT_NE(first.get(), second.get()) << "each call must hand over its own node";

    item.reset();
    EXPECT_EQ(first->getHandle(), makeHandle(0xBBull).as8byte());
    EXPECT_STREQ(first->getName(), "picture.jpg");
}

TEST(PinnedItems, MegaPinnedItemCopyOutlivesTheOriginal)
{
    // The list hands out pointers into the items it owns, and both the Java and the iOS binding
    // copy an item to keep it past the list. The node snapshot has to be copied with it.
    auto original = std::make_unique<MegaPinnedItemPrivate>(makeItem(0xAAull, 100, 0),
                                                            makeNode(0xBBull, "picture.jpg"),
                                                            true);
    const std::unique_ptr<MegaPinnedItem> copied{original->copy()};
    original.reset();

    const std::unique_ptr<MegaNode> node{copied->getMegaNode()};
    ASSERT_THAT(node, testing::NotNull());
    EXPECT_EQ(node->getHandle(), makeHandle(0xBBull).as8byte());
    EXPECT_STREQ(node->getName(), "picture.jpg");
    EXPECT_TRUE(copied->isAccessible());
}

TEST(PinnedItems, MegaPinnedItemReportsANodeItCannotReach)
{
    // A node in the rubbish bin, or in a share that was downgraded, is still worth handing over:
    // it is what the app labels an unavailable item with. Only a node that is gone gives null.
    const MegaPinnedItemPrivate unreachable{makeItem(0xAAull, 100, 3),
                                            makeNode(0xBBull, "picture.jpg"),
                                            false};
    EXPECT_FALSE(unreachable.isAccessible());
    const std::unique_ptr<MegaNode> node{unreachable.getMegaNode()};
    ASSERT_THAT(node, testing::NotNull()) << "not reachable is not the same as not there";
    EXPECT_EQ(node->getHandle(), makeHandle(0xBBull).as8byte());
    EXPECT_EQ(unreachable.getNodeHandle(), makeHandle(0xBBull).as8byte())
        << "the handle is the one of the node the item stands for, not the one stored for it";

    const MegaPinnedItemPrivate gone{makeItem(0xAAull, 100, 0), nullptr, false};
    EXPECT_FALSE(gone.isAccessible());
    EXPECT_EQ(gone.getMegaNode(), nullptr);
}

// normalisePinnedItems() is the rule the write path stores by and the read path reports by, so
// these pin down what both of them do with a list.

TEST(PinnedItems, NormaliseMovesEachHandleToTheCurrentVersion)
{
    const NormalisedPinnedItems normalised =
        normalisePinnedItems({makeItem(0xAAull, 100, 0), makeItem(0xBBull, 200, 1)},
                             overwrittenAs({{0xAAull, 0xCCull}}));

    ASSERT_EQ(normalised.items.size(), 2u);
    EXPECT_EQ(normalised.items[0].handle, makeHandle(0xCCull));
    EXPECT_EQ(normalised.items[1].handle, makeHandle(0xBBull)) << "a current handle stands";
    EXPECT_TRUE(normalised.changed) << "a handle moved, so the stored value is behind";
}

TEST(PinnedItems, NormaliseReportsEachFileOnce)
{
    // Two records naming two versions of one file. Reporting both would show the file twice and
    // make the list unsubmittable, since resetPinnedItems rejects a repeated handle.
    const NormalisedPinnedItems normalised =
        normalisePinnedItems({makeItem(0xAAull, 100, 0), makeItem(0xCCull, 200, 1)},
                             overwrittenAs({{0xAAull, 0xCCull}}));

    ASSERT_EQ(normalised.items.size(), 1u) << "one entry per file";
    EXPECT_EQ(normalised.items[0].handle, makeHandle(0xCCull));
    EXPECT_EQ(normalised.items[0].ts, 100) << "the one the user put first is the one that stands";
    EXPECT_TRUE(normalised.changed);
}

TEST(PinnedItems, NormaliseRenumbersPositionsWithoutGaps)
{
    // Dropping the middle record must not leave a hole: the positions are what the order is
    // stored as, and a reader renumbers them anyway, so produce them already contiguous.
    const NormalisedPinnedItems normalised = normalisePinnedItems(
        {makeItem(0xAAull, 100, 0), makeItem(0xBBull, 200, 1), makeItem(0xDDull, 300, 2)},
        overwrittenAs({{0xBBull, 0xAAull}}));

    ASSERT_EQ(normalised.items.size(), 2u);
    EXPECT_EQ(normalised.items[0].position, 0u);
    EXPECT_EQ(normalised.items[1].position, 1u);
    EXPECT_EQ(normalised.items[1].handle, makeHandle(0xDDull));
}

TEST(PinnedItems, NormaliseKeepsAHandleThatResolvesToNothing)
{
    // The node is gone, so there is no current version to move to. The record must keep naming
    // it, because that handle is what the user unpins with.
    const NormalisedPinnedItems normalised = normalisePinnedItems({makeItem(0xAAull, 100, 0)},
                                                                  [](NodeHandle)
                                                                  {
                                                                      return NodeHandle{};
                                                                  });

    ASSERT_EQ(normalised.items.size(), 1u);
    EXPECT_EQ(normalised.items[0].handle, makeHandle(0xAAull));
    EXPECT_FALSE(normalised.changed) << "nothing moved and nothing was dropped";
}

TEST(PinnedItems, NormaliseReportsNoChangeWhenNothingMoved)
{
    const NormalisedPinnedItems normalised =
        normalisePinnedItems({makeItem(0xAAull, 100, 0), makeItem(0xBBull, 200, 1)},
                             overwrittenAs({}));

    ASSERT_EQ(normalised.items.size(), 2u);
    EXPECT_FALSE(normalised.changed)
        << "a read must not queue a repair write when the stored handles are current";
}
