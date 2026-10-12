/**
 * @file pinned_items.cpp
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

#include "mega/pinned_items.h"

#include "mega/base64.h"
#include "mega/logging.h"
#include "mega/megaclient.h"
#include "mega/tlv.h"
#include "mega/utils.h"

#include <algorithm>
#include <tuple>

namespace mega
{

// Here rather than in the header, which cannot include megaclient.h: that header includes this
// one. This is what keeps the literal in PinnedItems::KEY_LENGTH honest.
static_assert(PinnedItems::KEY_LENGTH == Base64Str<MegaClient::NODEHANDLE>::STRLEN,
              "Record keys must be Base64-encoded node handles");

namespace
{

// This attribute is shared between clients running on different platforms, so multi-byte fields
// are stored little-endian rather than in host order.
std::string toLittleEndian(uint64_t value, size_t width)
{
    std::string out(width, '\0');
    for (size_t i = 0; i < width; ++i)
    {
        out[i] = static_cast<char>((value >> (8 * i)) & 0xFF);
    }
    return out;
}

// Reads a field of exactly `width` bytes. Any other size means the record was not written by a
// client that agrees with us on the format, so it is rejected rather than guessed.
bool fromLittleEndian(const string_map& records, const char* tag, size_t width, uint64_t& value)
{
    const auto it = records.find(tag);
    if (it == records.end() || it->second.size() != width)
    {
        return false;
    }

    value = 0;
    for (size_t i = 0; i < width; ++i)
    {
        value |= static_cast<uint64_t>(static_cast<unsigned char>(it->second[i])) << (8 * i);
    }
    return true;
}

} // namespace

std::string PinnedItems::encodeKey(NodeHandle h)
{
    return toNodeHandle(h);
}

bool PinnedItems::decodeKey(const std::string& key, NodeHandle& h)
{
    if (key.size() != KEY_LENGTH)
    {
        return false;
    }

    handle raw = 0; // the top 2 bytes are not part of a node handle and must stay clear
    if (Base64::atob(key.c_str(), reinterpret_cast<byte*>(&raw), MegaClient::NODEHANDLE) !=
        MegaClient::NODEHANDLE)
    {
        return false;
    }

    NodeHandle decoded;
    decoded.set6byte(raw);

    // Base64::from64 accepts '+' for '-' and '/' for '_', so more than one key can decode to the
    // same handle. Insisting on the canonical encoding keeps one node to one record.
    if (decoded.isUndef() || encodeKey(decoded) != key)
    {
        return false;
    }

    h = decoded;
    return true;
}

std::string PinnedItems::encodeValue(const PinnedItem& item)
{
    // Start with the complete decoded record, then overwrite the fields managed by this SDK.
    // This preserves unknown fields when an older SDK rewrites the item.
    string_map records{item.raw};
    records[TAG_VERSION] = toLittleEndian(VALUE_VERSION, VERSION_WIDTH);
    records[TAG_TIMESTAMP] = toLittleEndian(static_cast<uint64_t>(item.ts), TIMESTAMP_WIDTH);
    records[TAG_POSITION] = toLittleEndian(item.position, POSITION_WIDTH);

    return std::move(*tlv::recordsToContainer(std::move(records)));
}

bool PinnedItems::decodeValue(const std::string& value, PinnedItem& item)
{
    const std::unique_ptr<string_map> records{tlv::containerToRecords(value)};
    if (!records)
    {
        return false;
    }

    uint64_t version = 0;
    uint64_t ts = 0;
    uint64_t position = 0;
    if (!fromLittleEndian(*records, TAG_VERSION, VERSION_WIDTH, version) ||
        !fromLittleEndian(*records, TAG_TIMESTAMP, TIMESTAMP_WIDTH, ts) ||
        !fromLittleEndian(*records, TAG_POSITION, POSITION_WIDTH, position))
    {
        return false;
    }

    if (version != VALUE_VERSION)
    {
        // 1. version < VALUE_VERSION: an older build wrote this record last. This is where a
        //    later version reconciles -- if this build has a field that depends on an older one,
        //    that field is now stale and has to be recomputed from the one it depends on.
        //    Version 1 has no such field, so there is nothing to do yet.
        // 2. version > VALUE_VERSION: a newer build wrote it. Nothing to do -- rule 1 freezes
        //    every published field, so the ones this build knows still read correctly.
        LOG_debug << "Pinned items: record written at format version " << version
                  << ", this build writes " << static_cast<unsigned>(VALUE_VERSION);
    }

    item.ts = static_cast<m_time_t>(ts);
    item.position = static_cast<uint32_t>(position);
    item.raw = std::move(*records);
    return true;
}

PinnedItems::DecodedRecords PinnedItems::decode(const string_map& records)
{
    DecodedRecords decoded;

    for (const auto& record: records)
    {
        PinnedItem item;
        if (!decodeKey(record.first, item.handle) || !decodeValue(record.second, item))
        {
            LOG_err << "Pinned items: cannot read record with key " << record.first;
            decoded.unreadable.emplace(record);
            continue;
        }

        decoded.items.push_back(std::move(item));
    }

    std::sort(decoded.items.begin(),
              decoded.items.end(),
              [](const PinnedItem& a, const PinnedItem& b)
              {
                  return std::tie(a.position, a.ts, a.handle) <
                         std::tie(b.position, b.ts, b.handle);
              });

    // Stored positions only decide the order; what the caller sees is the index.
    for (size_t i = 0; i < decoded.items.size(); ++i)
    {
        decoded.items[i].position = static_cast<uint32_t>(i);
    }

    return decoded;
}

bool PinnedItems::decodeFrom(const string_map& records, const std::string& version)
{
    // The unreadable records are ignored, which is safe only because this is the read path and it
    // never rewrites the attribute. The write path keeps them - see applyPinnedItemsOp.
    DecodedRecords decoded = decode(records);
    mItems = std::move(decoded.items);
    mAttributeVersion = version;
    return decoded.unreadable.empty();
}

bool PinnedItems::isDecodedFrom(const std::string& version) const
{
    return !version.empty() && version == mAttributeVersion;
}

void PinnedItems::clear()
{
    mItems.clear();
    mAttributeVersion.clear();
}

void PinnedItems::clearFrom(const std::string& version)
{
    mItems.clear();
    mAttributeVersion = version;
}

bool PinnedItems::contains(const NodeHandle h) const
{
    return std::any_of(mItems.begin(),
                       mItems.end(),
                       [h](const PinnedItem& item)
                       {
                           return item.handle == h;
                       });
}

error validatePinnedItemsHandles(const PinnedItemsOp op, const std::vector<NodeHandle>& handles)
{
    switch (op)
    {
        case PinnedItemsOp::Pin:
        case PinnedItemsOp::Unpin:
            return handles.size() == 1 && !handles.front().isUndef() ? API_OK : API_EARGS;

        case PinnedItemsOp::ResolveHandles:
            // It states no nodes of its own, it only restates the ones already stored.
            return handles.empty() ? API_OK : API_EARGS;

        case PinnedItemsOp::ReplaceHandle:
            // It uses the new handle to replace the old one so there must be two handles.
            return handles.size() == 2 && !handles[0].isUndef() && !handles[1].isUndef() &&
                           handles[0] != handles[1] ?
                       API_OK :
                       API_EARGS;

        case PinnedItemsOp::Reset:
            if (handles.size() > PinnedItems::MAX_PIN_ITEMS)
            {
                LOG_err << "Cannot pin more than " << PinnedItems::MAX_PIN_ITEMS << " nodes";
                return API_ETOOMANY;
            }

            for (auto it = handles.begin(); it != handles.end(); ++it)
            {
                if (it->isUndef() || std::find(handles.begin(), it, *it) != it)
                {
                    LOG_err << "Invalid or repeated handle in the pinned items order";
                    return API_EARGS;
                }
            }
            return API_OK;
    }

    return API_EARGS;
}

NormalisedPinnedItems
    normalisePinnedItems(std::vector<PinnedItem> items,
                         const std::function<NodeHandle(NodeHandle)>& resolveHandle,
                         const std::function<bool(NodeHandle)>& handleIsTaken)
{
    NormalisedPinnedItems result;
    result.items.reserve(items.size());

    for (PinnedItem& item: items)
    {
        if (const NodeHandle current = resolveHandle(item.handle);
            !current.isUndef() && current != item.handle)
        {
            item.handle = current;
            result.changed = true;
        }

        const bool taken = (handleIsTaken && handleIsTaken(item.handle)) ||
                           std::any_of(result.items.begin(),
                                       result.items.end(),
                                       [&item](const PinnedItem& kept)
                                       {
                                           return kept.handle == item.handle;
                                       });
        if (taken)
        {
            LOG_warn << "Dropping a repeated pinned-items record for " << toNodeHandle(item.handle);
            result.changed = true;
            continue;
        }

        item.position = static_cast<uint32_t>(result.items.size());
        result.items.push_back(std::move(item));
    }

    return result;
}

error applyPinnedItemsOp(string_map& records,
                         const PinnedItemsOp op,
                         const std::vector<NodeHandle>& handles,
                         const std::function<NodeHandle(NodeHandle)>& resolveHandle,
                         const m_time_t now)
{
    if (const error e = validatePinnedItemsHandles(op, handles); e != API_OK)
    {
        return e;
    }

    PinnedItems::DecodedRecords decoded = PinnedItems::decode(records);
    std::vector<PinnedItem>& updated = decoded.items;
    string_map& unreadableRecords = decoded.unreadable;
    if (!unreadableRecords.empty())
    {
        LOG_warn << "Rewriting pinned items with " << unreadableRecords.size()
                 << " unreadable record(s)";
    }

    // An old and a current version name the same file while the version chain remains in the tree.
    // Undef resolutions match only by literal handle, or every removed node would match.
    const auto sameFile = [&resolveHandle](NodeHandle a, NodeHandle b)
    {
        if (a == b)
            return true;
        const NodeHandle resolved = resolveHandle(a);
        return !resolved.isUndef() && resolved == resolveHandle(b);
    };

    const auto findItem = [&updated, &sameFile](NodeHandle h)
    {
        return std::find_if(updated.begin(),
                            updated.end(),
                            [h, &sameFile](const PinnedItem& item)
                            {
                                return sameFile(item.handle, h);
                            });
    };

    // An unreadable record can still name its node, and that node must not end up with a second
    // record just because this version could not read the first one.
    const auto findUnreadable = [&unreadableRecords, &sameFile](NodeHandle h)
    {
        return std::find_if(unreadableRecords.begin(),
                            unreadableRecords.end(),
                            [h, &sameFile](const string_map::value_type& record)
                            {
                                NodeHandle recorded;
                                return PinnedItems::decodeKey(record.first, recorded) &&
                                       sameFile(recorded, h);
                            });
    };

    switch (op)
    {
        case PinnedItemsOp::Pin:
        {
            const NodeHandle h = handles.front();

            // Whether it is already pinned comes first, so that a node whose record outlived it
            // stays pinned instead of being refused -- including a record this version cannot
            // read, which must not gain a second one for the same node. Reset states the complete
            // list instead, so it is the operation that drops them.
            if (findItem(h) != updated.end() || findUnreadable(h) != unreadableRecords.end())
            {
                return API_OK; // already pinned: leave the existing record alone
            }

            if (resolveHandle(h).isUndef())
            {
                return API_ENOENT;
            }

            if (updated.size() + unreadableRecords.size() >= PinnedItems::MAX_PIN_ITEMS)
            {
                LOG_err << "Cannot pin more than " << PinnedItems::MAX_PIN_ITEMS << " nodes";
                return API_ETOOMANY;
            }

            PinnedItem item;
            item.handle = h;
            item.ts = now;
            updated.push_back(std::move(item));
            break;
        }

        case PinnedItemsOp::Unpin:
        {
            const NodeHandle h = handles.front();
            const size_t recordsBefore = updated.size() + unreadableRecords.size();

            // Other clients may have stored both an old and a current handle for the same file.
            const auto stillPinned = std::remove_if(updated.begin(),
                                                    updated.end(),
                                                    [h, &sameFile](const PinnedItem& item)
                                                    {
                                                        return sameFile(item.handle, h);
                                                    });
            updated.erase(stillPinned, updated.end());

            for (auto it = unreadableRecords.begin(); it != unreadableRecords.end();)
            {
                NodeHandle recorded;
                if (PinnedItems::decodeKey(it->first, recorded) && sameFile(recorded, h))
                {
                    it = unreadableRecords.erase(it); // asked for it to go, unreadable or not
                }
                else
                {
                    ++it;
                }
            }

            if (updated.size() + unreadableRecords.size() == recordsBefore)
            {
                return API_OK; // not pinned
            }
            break;
        }

        case PinnedItemsOp::Reset:
        {
            std::vector<PinnedItem> replacement;
            for (const NodeHandle h: handles)
            {
                // validatePinnedItemsHandles has rejected literally repeated handles already, but
                // two different handles can name the same file, and that is just as much a repeat.
                // Left unchecked the file would take two positions in the order and one of them
                // would be dropped when the records are keyed.
                if (std::find_if(replacement.begin(),
                                 replacement.end(),
                                 [h, &sameFile](const PinnedItem& placed)
                                 {
                                     return sameFile(placed.handle, h);
                                 }) != replacement.end())
                {
                    LOG_err << "Repeated file in the pinned items order: " << toNodeHandle(h);
                    return API_EARGS;
                }

                if (const auto it = findItem(h); it != updated.end())
                {
                    // Already pinned: keep its original timestamp, and keep it even when its node
                    // is gone, so that reordering a list does not drop an inaccessible item.
                    replacement.push_back(*it);
                }
                else if (resolveHandle(h).isUndef())
                {
                    LOG_err << "Cannot pin a node that does not exist: " << toNodeHandle(h);
                    return API_ENOENT;
                }
                else
                {
                    PinnedItem item;
                    item.handle = h;
                    item.ts = now;
                    replacement.push_back(std::move(item));
                }
            }

            // The caller is stating the complete list, and a record this version cannot read
            // cannot be given a position in it, so this is also how those go.
            unreadableRecords.clear();
            updated.swap(replacement);
            break;
        }

        case PinnedItemsOp::ResolveHandles:
            // Nothing to decide: the rewrite below stores the current handle of every item, which
            // is the whole of this operation.
            break;

        case PinnedItemsOp::ReplaceHandle:
        {
            const NodeHandle gone = handles[0];
            const NodeHandle took = handles[1];

            // Matched literally: the deleted node resolves to nothing, so sameFile would match
            // every record whose node is also gone.
            const auto replaced = std::find_if(updated.begin(),
                                               updated.end(),
                                               [gone](const PinnedItem& item)
                                               {
                                                   return item.handle == gone;
                                               });
            if (replaced == updated.end())
            {
                return API_OK; // the file that was overwritten was not pinned
            }

            // The node that took its place can be pinned in its own right, or be named by a
            // record this version cannot read. Either way that record is the one that stands.
            // The record being moved is not one of those: while the version chain is still in
            // the tree both handles name the same file, so it would match itself.
            const auto other =
                std::find_if(updated.begin(),
                             updated.end(),
                             [&sameFile, &replaced, took](const PinnedItem& item)
                             {
                                 return &item != &*replaced && sameFile(item.handle, took);
                             });
            if (other != updated.end() || findUnreadable(took) != unreadableRecords.end())
            {
                return API_OK;
            }

            replaced->handle = took;
            break;
        }
    }

    // Keep a record this version cannot read when it already holds the key. It may carry data
    // this version does not understand, so do not overwrite it.
    const NormalisedPinnedItems normalised =
        normalisePinnedItems(std::move(updated),
                             resolveHandle,
                             [&unreadableRecords](const NodeHandle h)
                             {
                                 return unreadableRecords.count(PinnedItems::encodeKey(h)) != 0;
                             });

    string_map result{std::move(unreadableRecords)};
    for (const PinnedItem& item: normalised.items)
    {
        result.emplace(PinnedItems::encodeKey(item.handle), PinnedItems::encodeValue(item));
    }

    records.swap(result);
    return API_OK;
}

} // namespace mega
