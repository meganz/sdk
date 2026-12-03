/**
 * @file mega/pinned_items.h
 * @brief Ordered in-memory view of the pinned items user attribute (*!pin)
 *
 * (c) 2013-2026 by Mega Limited, Auckland, New Zealand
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

#ifndef MEGA_PINNED_ITEMS_H
#define MEGA_PINNED_ITEMS_H

#include "mega/types.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mega
{

// One record of the *!pin user attribute: a node the user pinned, plus the order they chose.
struct PinnedItem
{
    NodeHandle handle;
    m_time_t ts = 0; // when the node was pinned, seconds since the epoch
    uint32_t position = 0; // 0-based order chosen by the user

    // Inner TLV as it was decoded, so that fields added by a newer client survive a rewrite
    // performed by this one.
    string_map raw;
};

/**
 * @brief Ordered in-memory view of the *!pin user attribute
 *
 * The attribute is stored as an encrypted TLV container, so decoding it on every access would
 * mean decrypting on every access. An instance holds one decoded, ordered copy together with the
 * attribute version it came from, so that a reader can tell whether the cached value it is looking
 * at has already been decoded. Decoding therefore happens once per version, on first read.
 *
 * Instances are only ever mutated from the client thread.
 */
class PinnedItems
{
public:
    // How many nodes may be pinned. A product-side default, capped at 256 by the position field.
    static constexpr size_t MAX_PIN_ITEMS = 10;

    // Version written into the "v" field of every record value. encodeValue always stamps the
    // writer's own, so "v" says which version last rewrote the record, not which fields it holds
    // -- the inner TLV already answers that by key.
    // The three rules below must be followed when adding a field. They bind every client that
    // writes this attribute, not just this one:
    //
    // 1. Any published field is frozen. Its key, its width and its meaning must never change, so
    //    a record written by any version still reads correctly here.
    // 2. Adding a new field that does not depend on any existing field needs no version bump. A
    //    build that predates it rewrites only the fields it owns and preserves the rest untouched.
    // 3. A new field whose value depends on an existing one needs a version bump. Two cases:
    //    3.1 a replacement for a field, which is how its meaning changes -- for example to store
    //        the pin time in another format, add a field for it and go on writing "t" as it is;
    //    3.2 a field derived from an existing one -- for example a field computed from "p".
    //    Either way an older build rewrites what the new field depends on and preserves the new
    //    field untouched, so it goes stale. The newer build must therefore recompute the new
    //    field from the one it depends on whenever "v" shows an older build wrote it last. see
    //    PinnedItems::decodeValue().
    static constexpr uint8_t VALUE_VERSION = 1;

    // Field keys and widths of the inner (per-record) TLV for version 1.0
    static constexpr char TAG_TIMESTAMP[] = "t";
    static constexpr char TAG_POSITION[] = "p";
    static constexpr char TAG_VERSION[] = "v";

    // Widths of those fields. Frozen once published -- see rule 1 at VALUE_VERSION.
    static constexpr size_t TIMESTAMP_WIDTH = 8;
    static constexpr size_t POSITION_WIDTH = 1;
    static constexpr size_t VERSION_WIDTH = 1;

    static_assert(MAX_PIN_ITEMS <= 1ull << (8 * POSITION_WIDTH),
                  "A position must fit in POSITION_WIDTH bytes");

    // Length of a record key, i.e. of a Base64-encoded node handle. Spelled out rather than
    // derived from Base64Str<MegaClient::NODEHANDLE>, because megaclient.h includes this header;
    // pinned_items.cpp asserts the two agree.
    static constexpr size_t KEY_LENGTH = 8;

    // What an attribute value amounts to. A record whose key is not a node handle is dropped, and
    // one whose value is damaged is read with default metadata (see decodeValue); intact is false
    // when either happened.
    struct DecodedRecords
    {
        std::vector<PinnedItem> items; // ordered by the position the user chose
        bool intact = true;
    };

    /**
     * @brief Turn the records of an attribute value into ordered items
     *
     * The position of each item is renumbered to its index, so that a record set written with
     * gaps, or 1-based, still reads back as 0, 1, 2, ...
     *
     * @param records Records of the decrypted attribute value
     */
    static DecodedRecords decode(const string_map& records);

    /**
     * @brief Replace the contents with the records of one version of the attribute value
     *
     * @param records Records of the decrypted attribute value
     * @param version Attribute version they came from, remembered for isDecodedFrom(). Leaving it
     * out stores the records without a version, which isDecodedFrom() never matches.
     *
     * @return False if a record was dropped or read with default metadata, true if all of them
     * were intact
     */
    bool decodeFrom(const string_map& records, const std::string& version = {});

    // Whether the contents were decoded from this version of the attribute value, and so are
    // still current: the same version always means the same bytes. Never true for an empty
    // version, so a value the API has not versioned is decoded again on every read.
    bool isDecodedFrom(const std::string& version) const;

    // Version of the attribute value the contents were decoded from, empty when there is none.
    const std::string& attributeVersion() const
    {
        return mAttributeVersion;
    }

    // Forget the decoded contents, and the version they came from.
    void clear();

    // Become an empty list decoded from this version, as an attribute with an empty value is.
    void clearFrom(const std::string& version);

    // Pinned items, ordered by the position the user chose.
    const std::vector<PinnedItem>& items() const
    {
        return mItems;
    }

    // Whether a decoded item has this exact handle.
    bool contains(NodeHandle h) const;

    // Record key <-> node handle. TLV keys are stored raw, hence the Base64 encoding here.
    // Only the canonical encoding of a handle is accepted, so that one node means one record.
    static std::string encodeKey(NodeHandle h);
    static bool decodeKey(const std::string& key, NodeHandle& h);

    // Item -> record value. Encoding starts from item.raw, so unknown fields are preserved.
    static std::string encodeValue(const PinnedItem& item);

    /**
     * @brief Read a record value into an item, with a default standing in for anything damaged
     *
     * The key already names the node, so a damaged value is no reason to lose the pin. The
     * defaults are constants, because every client must derive the same item from the same
     * bytes. The next write stores the item whole, which is what repairs the record.
     *
     * @return False if a default was substituted, true if every field was read as written
     */
    static bool decodeValue(const std::string& value, PinnedItem& item);

private:
    std::vector<PinnedItem> mItems; // ordered by (position, ts, handle)
    std::string mAttributeVersion; // version of the attribute value mItems was decoded from
};

// What a request is asking to do to the pinned items.
enum class PinnedItemsOp : int
{
    Pin,
    Unpin,
    Reset,
    ResolveHandles, // Walk each node's version chain and update its pinned handle to the latest.
    ReplaceHandle, // When an overwrite replaced a pinned node (e.g. putnodes with versioning off),
                   // replace its pinned handle with the new one.
};

// Validate the handles carried by an operation without consulting the current attribute value.
error validatePinnedItemsHandles(PinnedItemsOp op, const std::vector<NodeHandle>& handles);

// What normalisePinnedItems() made of a list.
struct NormalisedPinnedItems
{
    std::vector<PinnedItem> items; // resolved, one per file, positions renumbered from 0
    bool changed = false; // a handle moved forward, or a record was dropped
};

/**
 * @brief Point each item at the current version of its file, and report each file once
 *
 * The stored and the read side have to agree on this, or a read reports a list that the write
 * path would not store: two records naming two versions of one file would show the file twice,
 * and MegaApi::resetPinnedItems rejects a list that repeats a handle. Sharing the rule is what
 * keeps them from drifting apart.
 *
 * A handle that resolves to nothing is kept as it stands, so that a record whose node is gone
 * still names it, which is what removes the record.
 *
 * @param items Items in the order the user chose
 * @param resolveHandle Returns the current version of the file a handle names, or undef when the
 * node is absent
 */
NormalisedPinnedItems
    normalisePinnedItems(std::vector<PinnedItem> items,
                         const std::function<NodeHandle(NodeHandle)>& resolveHandle);

/**
 * @brief Turn the records of *!pin into what the given operation asks for
 *
 * The records are read as PinnedItems::decode reads them, and stored back from the items. So a
 * record whose value is damaged is stored whole again by the first write that changes anything,
 * and a record whose key is not a node handle is dropped by it.
 *
 * Records are matched by the current file handle they resolve to, or by the stored handle itself
 * when it resolves to nothing. An old and a current version are therefore interchangeable while
 * their version chain remains in the node tree, and a record whose node is gone is still reached
 * by the handle it holds.
 *
 * @param records Records of the decrypted attribute value, replaced by the new ones. Left
 * untouched when the operation asks for something that is already the case.
 * @param op What to do
 * @param handles Exactly the one node for Pin and Unpin, the requested order for Reset, the
 * replaced node then the new one for ReplaceHandle, none for ResolveHandles
 * @param resolveHandle Returns the current version of the file a handle names, or undef when the
 * node is absent. Current versions and nodes without versions resolve to themselves.
 * @param now Timestamp to stamp newly pinned items with
 *
 * @return API_OK, or API_EARGS / API_ENOENT / API_ETOOMANY as documented for MegaApi::pinNode,
 * MegaApi::unpinNode and MegaApi::resetPinnedItems
 */
error applyPinnedItemsOp(string_map& records,
                         PinnedItemsOp op,
                         const std::vector<NodeHandle>& handles,
                         const std::function<NodeHandle(NodeHandle)>& resolveHandle,
                         m_time_t now);

} // namespace mega

#endif // MEGA_PINNED_ITEMS_H
