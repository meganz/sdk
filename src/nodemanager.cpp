/**
 * @file nodemanager.cpp
 * @brief Client access engine core logic
 *
 * (c) 2013-2023 by Mega Limited, Auckland, New Zealand
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * Applications using the MEGA API must present a valid application key
 * and comply with the rules set forth in the Terms of Service.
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

#include "mega/nodemanager.h"

#include "mega/base64.h"
#include "mega/common/error_or.h"
#include "mega/megaapp.h"
#include "mega/megaclient.h"
#include "mega/share.h"

#include <algorithm>

namespace mega {

using common::ErrorOr;

NodeManager::NoKeyLogger NodeManager::mNoKeyLogger{};

bool NodeSearchFilter::isValidNodeType(const nodetype_t nodeType) const
{
    return mNodeType == nodeType;
}

bool NodeSearchFilter::isValidCreationTime(const int64_t time) const
{
    if (mCreationLowerLimit && time <= mCreationLowerLimit)
        return false;
    if (mCreationUpperLimit && time >= mCreationUpperLimit)
        return false;
    return true;
}

bool NodeSearchFilter::isValidModificationTime(const int64_t time) const
{
    if (mModificationLowerLimit && time <= mModificationLowerLimit)
        return false;
    if (mModificationUpperLimit && (time <= 0 || time >= mModificationUpperLimit))
        return false;
    return true;
}

bool NodeSearchFilter::isValidCategory(const MimeType_t category, const nodetype_t nodeType) const
{
    if (nodeType != FILENODE)
        return false;
    return categoryMatches(mMimeCategory, category);
}

bool NodeSearchFilter::categoryMatches(const MimeType_t category, const MimeType_t t)
{
    if (category == MIME_TYPE_ALL_DOCS && isDocType(t))
        return true;
    if (category == MIME_TYPE_ALL_VISUAL_MEDIA && isVisualMediaType(t))
        return true;
    return t == category;
}

bool NodeSearchFilter::isValidName(const uint8_t* testName) const
{
    const auto& pattern = mNameFilter.getPattern();
    if (pattern.empty() || !testName)
        return true;
    return likeCompare(pattern.c_str(), reinterpret_cast<const char*>(testName));
}

bool NodeSearchFilter::isValidDescription(const uint8_t* testDescription) const
{
    const auto& pattern = mDescriptionFilter.getPattern();
    if (pattern.empty())
        return true;
    return testDescription &&
           likeCompare(pattern.c_str(), reinterpret_cast<const char*>(testDescription));
}

bool NodeSearchFilter::isValidTagSequence(const uint8_t* tagSequence) const
{
    if (!hasTag())
        return true;
    // we know tags can not contain delimiter
    if (!tagSequence || mTagFilterContainsSeparator)
        return false;
    auto tokens = splitString(reinterpret_cast<const char*>(tagSequence), TAG_DELIMITER);
    return getTagPosition(tokens, mTagFilter.getPattern()) != tokens.end();
}

bool NodeSearchFilter::isValidFav(const bool isNodeFav) const
{
    return !hasFav() || (mFavouriteFilterOption == BoolFilter::onlyTrue) == isNodeFav;
}

bool NodeSearchFilter::isValidSensitivity(const bool isNodeSensitive) const
{
    if (!hasSensitive())
        return true;
    if (isNodeSensitive && mExcludeSensitive == BoolFilter::onlyFalse)
        return true;
    if (!isNodeSensitive && mExcludeSensitive == BoolFilter::onlyTrue)
        return true;
    return false;
}

bool NodeSearchFilter::isDocType(const MimeType_t t)
{
    switch (t)
    {
        case MIME_TYPE_DOCUMENT:
        case MIME_TYPE_PDF:
        case MIME_TYPE_PRESENTATION:
        case MIME_TYPE_SPREADSHEET:
            return true;
        default:
            return false;
    }
}

bool NodeSearchFilter::isVisualMediaType(const MimeType_t t)
{
    switch (t)
    {
        case MIME_TYPE_PHOTO:
        case MIME_TYPE_VIDEO:
            return true;
        default:
            return false;
    }
}

// Log the first 256 entries and then every 256 entries
void NodeManager::NoKeyLogger::log(const Node& n) const
{
    auto current = mCount.fetch_add(1);
    if (current <= 256 || (current % 256 == 0))
    {
        LOG_debug << "Storing an encrypted node[" << current << "]: " << n.type << " " << n.size
                  << " " << Base64Str<MegaClient::NODEHANDLE>(n.nodehandle);
    }
}

NodeManager::NodeManager(MegaClient& client)
    : mClient(client)
    , mNodesInRam{0}
{
}

void NodeManager::setTable(DBTableNodes *table)
{
    LockGuard g(mMutex);
    setTable_internal(table);
}

void NodeManager::setTable_internal(DBTableNodes *table)
{
    assert(mMutex.owns_lock());
    mTable = table;
}

void NodeManager::reset()
{
    LockGuard g(mMutex);
    reset_internal();
}

void NodeManager::reset_internal()
{
    assert(mMutex.owns_lock());
    setTable_internal(nullptr);
    cleanNodes_internal();
    mNullRootNodesReported = false;
}

bool NodeManager::setrootnode(std::shared_ptr<Node> node)
{
    LockGuard g(mMutex);
    return setrootnode_internal(node);
}

bool NodeManager::setrootnode_internal(std::shared_ptr<Node> node)
{
    assert(mMutex.owns_lock());
    switch (node->type)
    {
        case ROOTNODE:
            rootnodes.files = node->nodeHandle();
            rootnodes.mRootNodes[ROOTNODE] = node;
            return true;

        case VAULTNODE:
            rootnodes.vault = node->nodeHandle();
            rootnodes.mRootNodes[VAULTNODE] = node;
            return true;

        case RUBBISHNODE:
            rootnodes.rubbish = node->nodeHandle();
            rootnodes.mRootNodes[RUBBISHNODE] = node;
            return true;

        default:
            if (rootnodes.files == node->nodeHandle()) // Folder link
            {
                rootnodes.mRootNodes[ROOTNODE] = node;
                return true;
            }
            else
            {
                assert(false);
            }

            return false;
    }
}

void NodeManager::notifyNode(std::shared_ptr<Node> n, sharedNode_vector* nodesToReport)
{
    LockGuard g(mMutex);
    notifyNode_internal(n, nodesToReport);
}

void NodeManager::notifyNode_internal(std::shared_ptr<Node> n, sharedNode_vector* nodesToReport)
{
    assert(mMutex.owns_lock());
    n->applykey();

    if (!mClient.fetchingnodes)
    {
        if (n->changed.modifiedByThisClient && !n->changed.removed && n->attrstring)
        {
            // report a "NO_KEY" event

            char* buf = new char[n->nodekey().size() * 4 / 3 + 4];
            Base64::btoa((byte*)n->nodekey().data(), n->nodekey().size(), buf);

            int changed = 0;
            changed |= (int)n->changed.removed;
            changed |= n->changed.attrs << 1;
            changed |= n->changed.owner << 2;
            changed |= n->changed.ctime << 3;
            changed |= n->changed.fileattrstring << 4;
            changed |= n->changed.inshare << 5;
            changed |= n->changed.outshares << 6;
            changed |= n->changed.pendingshares << 7;
            changed |= n->changed.parent << 8;
            changed |= n->changed.publiclink << 9;
            changed |= n->changed.newnode << 10;
            changed |= n->changed.name << 11;
            changed |= n->changed.favourite << 12;
            changed |= n->changed.sensitive << 13;
            changed |= n->changed.pwd << 14;

            auto attrlen = n->attrstring->size();
            string base64attrstring;
            base64attrstring.resize(static_cast<size_t>(attrlen * 4 / 3 + 4));
            base64attrstring.resize(Base64::btoa((byte*)n->attrstring->data(),
                                                 n->attrstring->size(),
                                                 (char*)base64attrstring.data()));

            char report[512];
            Base64::btoa((const byte *)&n->nodehandle, MegaClient::NODEHANDLE, report);
            snprintf(report + 8,
                     sizeof(report) - 8,
                     " %d %" PRIu64 " %zu %X %.200s %.200s",
                     n->type,
                     n->size,
                     attrlen,
                     changed,
                     buf,
                     base64attrstring.c_str());

            mClient.reportevent("NK", report, 0);
            mClient.sendevent(99400, report, 0);

            delete [] buf;
        }

    }

    if (!n->notified)
    {
        n->notified = true;
        if (nodesToReport)
        {
            nodesToReport->push_back(n);
        }
        else
        {
            mNodeNotify.push_back(n);
        }
    }
}

bool NodeManager::addNode(std::shared_ptr<Node> node, bool notify, bool isFetching, MissingParentNodes& missingParentNodes)
{
    LockGuard g(mMutex);
    return addNode_internal(node, notify, isFetching, missingParentNodes);
}

bool NodeManager::addNode_internal(std::shared_ptr<Node> node, bool notify, bool isFetching, MissingParentNodes& missingParentNodes)
{
    assert(mMutex.owns_lock());
    // ownership of 'node' is taken by NodeManager::mNodes if node is kept in memory,
    // and by NodeManager::mNodeToWriteInDB if node is only written to DB. In the latter,
    // the 'node' is deleted upon saveNodeInDb()

    // 'isFetching' is true only when CommandFetchNodes is in flight and/or it has been received,
    // but it's been complemented with actionpackets. It's false when loaded from DB.

    // 'notify' is false when loading nodes from API or DB. True when node is received from
    // actionpackets and/or from response of CommandPutnodes

    bool rootNode = isFromRootNodeType(*node.get());

    // getRootNodeFiles() is always set for folder links before adding any node (upon login)
    bool isFolderLink = rootnodes.files == node->nodeHandle();

    bool keepNodeInMemory = rootNode
            || isFolderLink
            || !isFetching
            || notify
            || node->parentHandle() == rootnodes.files; // first level of children for CloudDrive
    // Note: incoming shares are not kept in ram during fetchnodes from API. Instead, they are loaded
    // upon mergenewshares(), when fetchnodes is completed

    if (keepNodeInMemory)
    {
        saveNodeInRAM(node, rootNode || isFolderLink, missingParentNodes);   // takes ownership
    }
    else
    {
        // still keep it in memory temporary, until saveNodeInDb()
        assert(!mNodeToWriteInDb);
        mNodeToWriteInDb = node;

        // when keepNodeInMemory is true, NodeManager::addChild is called by Node::setParent (from NodeManager::saveNodeInRAM)
        auto pair = mNodes.emplace(node->nodeHandle(), NodeManagerNode(*this, node->nodeHandle()));
        // The NodeManagerNode could have been added by NodeManager::addChild() but, in that case, mNode would be invalid
        auto& nodePosition = pair.first;
        nodePosition->second.mAllChildrenHandleLoaded = true; // Receive a new node, children aren't received yet or they are stored in nodesWithMissingParents
        addChild_internal(node->parentHandle(), node->nodeHandle(), nullptr);
    }

    return true;
}

bool NodeManager::updateNode(Node *node)
{
    LockGuard g(mMutex);
    return updateNode_internal(node);
}

bool NodeManager::updateNode_internal(Node *node)
{
    assert(mMutex.owns_lock());

    if (!mTable)
    {
        assert(false);
        return false;
    }

    putNodeInDb(node);

    return true;
}

void NodeManager::reportNullRootNodes(const size_t rootNodesSize)
{
    if (mNullRootNodesReported)
    {
        return;
    }

    rootNodesSize >= rootnodes.MIN_NUM_ROOT_NODES ?
        mClient.sendevent(99490, "Null rootnode/s detected", 0) :
        mClient.sendevent(99491,
                          "Null rootnode/s detected and wrong number of root nodes retrieved",
                          0);
    LOG_err << "getNodeCount_internal: Null rootnode/s detected. Number of root nodes: "
            << rootNodesSize;
    mNullRootNodesReported = true;
    assert(false);
}

std::shared_ptr<Node> NodeManager::getNodeByHandle(NodeHandle handle)
{
    LockGuard g(mMutex);
    return getNodeByHandle_internal(handle);
}

std::shared_ptr<Node> NodeManager::getNodeByHandle_internal(NodeHandle handle)
{
    assert(mMutex.owns_lock());
    if (handle.isUndef()) return nullptr;

    if (mNodes.empty())
    {
        return nullptr;
    }

    std::shared_ptr<Node> node = getNodeInRAM(handle);
    if (!node)
    {
        node = getNodeFromDataBase(handle);
    }

    return node;
}

sharedNode_list NodeManager::getChildren(const Node* parent, CancelToken cancelToken)
{
    LockGuard g(mMutex);
    return getChildren_internal(parent, cancelToken);
}

sharedNode_list NodeManager::getChildren_internal(const Node* parent, CancelToken cancelToken)
{
    assert(mMutex.owns_lock());

    sharedNode_list childrenList;
    if (!parent || !mTable || mNodes.empty())
    {
        return childrenList;
    }

    // if handles of all children are known, load missing child nodes one by one
    if (parent->mNodePosition->second.mAllChildrenHandleLoaded)
    {
        if (!parent->mNodePosition->second.mChildren)
        {
            return childrenList;
        }

        for (const auto &child : *parent->mNodePosition->second.mChildren)
        {
            if (cancelToken.isCancelled())
            {
                childrenList.clear();
                return childrenList;
            }

            if (child.second)
            {
                childrenList.push_back(getNodeFromNodeManagerNode(*child.second));
            }
            else
            {
                shared_ptr<Node> n = getNodeFromDataBase(child.first);
                assert(n && "Node should be present at DB");
                if (n)
                {
                    childrenList.push_back(std::move(n));
                }
            }
        }
    }
    else // get all children from DB directly and load missing ones
    {
        if (parent->mNodePosition->second.mChildren)
        {
            for (const auto& child : *parent->mNodePosition->second.mChildren)
            {
                if (child.second)
                {
                    if (shared_ptr<Node> node = child.second->getNodeInRam())
                    {
                        childrenList.push_back(std::move(node));
                    }
                }
            }
        }

        // Internal traversal contract (pre-Oct-2023 behavior): return every
        // direct child, including version nodes of FILENODE parents. Callers
        // that want version-less results (public MegaApi::getChildren path)
        // go through NodeManager::getChildren(NodeSearchFilter&, ...) which
        // uses the DB default skipVersions=true.
        std::vector<std::pair<NodeHandle, NodeSerialized>> nodesFromTable;
        NodeSearchFilter nf;
        nf.byAncestors({parent->nodehandle, UNDEF, UNDEF});
        mTable->getChildren(nf,
                            0 /*Order none*/,
                            nodesFromTable,
                            cancelToken,
                            NodeSearchPage{0, 0},
                            /*skipVersions*/ false);
        if (cancelToken.isCancelled())
        {
            childrenList.clear();
            return  childrenList;
        }

        if (!nodesFromTable.empty() && !parent->mNodePosition->second.mChildren)
        {
            parent->mNodePosition->second.mChildren = std::make_unique<std::map<NodeHandle, NodeManagerNode*>>();
        }

        for (const auto& [childHandle, childSerialized]: nodesFromTable)
        {
            if (cancelToken.isCancelled())
            {
                childrenList.clear();
                return childrenList;
            }

            auto childIt = parent->mNodePosition->second.mChildren->find(childHandle);
            const bool aliveUnderThisParent =
                childIt != parent->mNodePosition->second.mChildren->end() && childIt->second &&
                childIt->second->getNodeInRam(false) != nullptr;
            if (aliveUnderThisParent)
            {
                continue; // already added at previous loop
            }

            // Skip if the Node is alive under a different parent (in-memory
            // move not yet flushed to DB)
            auto itNode = mNodes.find(childHandle);
            if (itNode != mNodes.end() && itNode->second.getNodeInRam(false))
            {
                assert(getNodeFromNodeManagerNode(itNode->second)->parentHandle() !=
                       parent->nodeHandle());
                continue;
            }

            shared_ptr<Node> n(getNodeFromNodeSerialized(childSerialized));
            if (!n)
            {
                childrenList.clear();
                return childrenList;
            }
            childrenList.push_back(std::move(n));
        }

        parent->mNodePosition->second.mAllChildrenHandleLoaded = true;
    }

    return childrenList;
}

sharedNode_vector NodeManager::listChildNodesLexicographically(
    const handle parenthandle,
    CancelToken cancelFlag,
    const size_t maxElements,
    const std::optional<NodeSearchLexicographicalOffset>& offset)
{
    LockGuard g(mMutex);
    return listChildNodesLexicographically_internal(parenthandle, cancelFlag, maxElements, offset);
}

sharedNode_vector NodeManager::listChildNodesLexicographically_internal(
    const handle parentHandle,
    CancelToken cancelFlag,
    const size_t maxElements,
    const std::optional<NodeSearchLexicographicalOffset>& offset)
{
    assert(mMutex.owns_lock());

    // validation
    if (parentHandle == UNDEF || !mTable || mNodes.empty())
    {
        assert(parentHandle != UNDEF && mTable && !mNodes.empty());
        return sharedNode_vector();
    }

    // db look-up
    std::vector<std::pair<NodeHandle, NodeSerialized>> nodesFromTable;
    if (!mTable->listChildNodesLexicographically(parentHandle,
                                                 nodesFromTable,
                                                 cancelFlag,
                                                 maxElements,
                                                 offset))
    {
        return sharedNode_vector();
    }

    sharedNode_vector nodes = processUnserializedNodes(nodesFromTable, cancelFlag);

    return nodes;
}

sharedNode_vector NodeManager::getChildren(const NodeSearchFilter& filter, int order, CancelToken cancelFlag, const NodeSearchPage& page)
{
    LockGuard g(mMutex);
    return getChildren_internal(filter, order, cancelFlag, page);
}

sharedNode_vector NodeManager::getChildren_internal(const NodeSearchFilter& filter, int order, CancelToken cancelFlag, const NodeSearchPage& page)
{
    assert(mMutex.owns_lock());

    // validation
    if (filter.byParentHandle() == UNDEF || !mTable || mNodes.empty())
    {
        assert(filter.byParentHandle() != UNDEF && mTable && !mNodes.empty());
        return sharedNode_vector();
    }

    // small optimization to possibly skip the db look-up
    if (filter.bySensitivity() == NodeSearchFilter::BoolFilter::onlyTrue)
    {
        shared_ptr<Node> node = getNodeByHandle_internal(NodeHandle().set6byte(filter.byParentHandle()));
        if (!node || node->isSensitiveInherited())
        {
            return sharedNode_vector();
        }
    }

    // db look-up
    vector<pair<NodeHandle, NodeSerialized>> nodesFromTable;
    if (!mTable->getChildren(filter, order, nodesFromTable, cancelFlag, page))
    {
        return sharedNode_vector();
    }

    sharedNode_vector nodes = processUnserializedNodes(nodesFromTable, cancelFlag);

    return nodes;
}

sharedNode_vector NodeManager::getRecentNodes(unsigned maxcount,
                                              m_time_t since,
                                              bool excludeSensitives)
{
    LockGuard g(mMutex);

    sharedNode_vector result = getRecentNodes_internal(NodeSearchPage{0, maxcount}, since);
    if (!excludeSensitives)
        return result;

    const auto isSensitive = [](const std::shared_ptr<Node>& node) -> bool
    {
        return node && node->isSensitiveInherited();
    };
    const auto filterSensitives = [&isSensitive](sharedNode_vector& v) -> void
    {
        auto it = std::remove_if(std::begin(v), std::end(v), isSensitive);
        v.erase(it, std::end(v));
    };

    filterSensitives(result);
    if (result.size() == maxcount)
        return result;

    // Keep asking for more no sensitive nodes to the db
    unsigned start = maxcount;
    unsigned querySize = maxcount;
    while (true)
    {
        auto moreResults = getRecentNodes_internal(NodeSearchPage{start, querySize}, since);
        if (moreResults.empty()) // No more potential results
            return result;
        filterSensitives(moreResults);
        if (const auto remaining = maxcount - result.size(); moreResults.size() > remaining)
        {
            result.insert(std::end(result),
                          std::begin(moreResults),
                          std::begin(moreResults) + static_cast<long>(remaining));
            return result;
        }
        result.insert(std::end(result), std::begin(moreResults), std::end(moreResults));

        start += querySize;
        constexpr unsigned MAX_QUERY_SIZE = 100000U;
        if (querySize < MAX_QUERY_SIZE)
            querySize *= 2;
    }
}

sharedNode_vector NodeManager::getRecentNodes_internal(const NodeSearchPage& page, m_time_t since)
{
    assert(mMutex.owns_lock());

    if (!mTable || mNodes.empty())
    {
        return sharedNode_vector();
    }

    std::vector<std::pair<NodeHandle, NodeSerialized>> nodesFromTable;
    mTable->getRecentNodes(page, since, nodesFromTable);

    return processUnserializedNodes(nodesFromTable);
}

uint64_t NodeManager::getNodeCount()
{
    LockGuard g(mMutex);
    return getNodeCount_internal();
}

uint64_t NodeManager::getNodeCount_internal()
{
    assert(mMutex.owns_lock());

    if (mNodes.empty())
    {
        return 0;
    }

    uint64_t count = 0;
    sharedNode_vector roots = getRootNodesAndInshares();

    for (auto& node: roots)
    {
        if (node)
        {
            NodeCounter nc = node->getCounter();
            count += nc.files + nc.folders + nc.versions;
        }
        else
        {
            reportNullRootNodes(roots.size());
        }
    }

    // add roots to the count if logged into account (and fetchnodes is done <- roots are ready)
    if (!mClient.loggedIntoFolder() && roots.size())
    {
        // Root nodes aren't taken into consideration as part of node counters
        if (mClient.isClientType(MegaClient::ClientType::DEFAULT))
        {
            count += 3;
            assert(!rootnodes.files.isUndef() && !rootnodes.vault.isUndef() &&
                   !rootnodes.rubbish.isUndef());
        }
        else if (mClient.isClientType(MegaClient::ClientType::PASSWORD_MANAGER))
        {
            count += 1;
            assert(!rootnodes.vault.isUndef());
        }
        else
        {
            LOG_err << "Unexpected MegaClient type (" << static_cast<int>(mClient.getClientType())
                    << ") requested nodes count";
            assert(false);
        }
    }

#ifndef NDEBUG
    if (mNodes.size())
    {
        uint64_t countDb = mTable ? mTable->getNumberOfNodes() : 0;
        if (!(mTable || count == countDb))
        {
            assert(!mTable || count == countDb);
        }
    }
#endif

    return count;
}

auto NodeManager::getNodeTagsBelow(CancelToken cancelToken,
                                   const std::set<NodeHandle>& handles,
                                   const std::string& pattern)
    -> std::optional<std::set<std::string>>
{
    // Make sure we have exclusive access to the database.
    LockGuard guard(mMutex);

    // Convenience.
    static const auto warning = [](const char* message)
    {
        LOG_warn << "getNodeTagsBelow: " << message;
        return std::nullopt;
    }; // warning

    // Make sure the database is sane and that some nodes exist.
    if (!mTable || mNodes.empty())
        return warning("The database hasn't been opened or there are no nodes present");

    // Make sure the caller isn't trying to filter by multiple tags simultaneously.
    if (pattern.find(MegaClient::TAG_DELIMITER) != std::string::npos)
        return warning("You can't filter by multiple tags at the same time");

    std::optional<std::set<std::string>> accumulatedTags;

    // Try and retrieve the tags below the specified nodes.
    for (const auto& handle: handles)
    {
        // Try and retrieve tags below this node.
        auto tags = mTable->getNodeTagsBelow(cancelToken, handle, pattern);

        // Couldn't get tags.
        if (!tags)
            continue;

        // Merge tags into accumulated result if possible.
        if (accumulatedTags)
            accumulatedTags->merge(*tags);
        else
            accumulatedTags = std::move(tags);
    }

    // Return accumulated tags to caller.
    return accumulatedTags;
}

sharedNode_vector NodeManager::searchNodes(const NodeSearchFilter& filter, int order, CancelToken cancelFlag, const NodeSearchPage& page)
{
    LockGuard g(mMutex);
    return searchNodes_internal(filter, order, cancelFlag, page);
}

sharedNode_vector NodeManager::searchNodes_internal(const NodeSearchFilter& filter,
                                                    int order,
                                                    CancelToken cancelFlag,
                                                    const NodeSearchPage& page)
{
    assert(mMutex.owns_lock());

    // validation
    if (!mTable || mNodes.empty())
    {
        assert(mTable && !mNodes.empty());
        return sharedNode_vector();
    }

    // small optimization to possibly skip the db look-up
    const vector<handle>& ancestors = filter.byAncestorHandles();
    if (filter.bySensitivity() == NodeSearchFilter::BoolFilter::onlyTrue &&
        filter.includedShares() == NO_SHARES &&
        std::all_of(ancestors.begin(),
                    ancestors.end(),
                    [this](handle a)
                    {
                        shared_ptr<Node> node = getNodeByHandle_internal(NodeHandle().set6byte(a));
                        return node && node->isSensitiveInherited();
                    }))
    {
        return sharedNode_vector();
    }

    // db look-up
    vector<pair<NodeHandle, NodeSerialized>> nodesFromTable;
    if (!mTable->searchNodes(filter, order, nodesFromTable, cancelFlag, page))
    {
        return sharedNode_vector();
    }

    sharedNode_vector nodes = processUnserializedNodes(nodesFromTable, cancelFlag);

    return nodes;
}

sharedNode_vector NodeManager::listAllNodesByPage(const ListAllNodesParams& params,
                                                  CancelToken cancelFlag)
{
    LockGuard g(mMutex);

    if (!mTable || mNodes.empty())
    {
        assert(mTable && !mNodes.empty());
        LOG_warn << "listAllNodesByPage: node table not ready (mTable=" << (mTable != nullptr)
                 << ", mNodes.empty=" << mNodes.empty() << "); returning empty";
        return sharedNode_vector();
    }

    const std::vector<NodeHandle> filesRoots = resolveListAllRoots(params);
    if (filesRoots.empty())
    {
        // Either rootnodes not yet populated (login incomplete / folder-link not
        // attached) or caller passed no valid ancestor.
        LOG_warn << "listAllNodesByPage: no valid root resolved (explicitAncestors size="
                 << params.explicitAncestors.size() << ", locationScope=" << params.locationScope
                 << "); returning empty";
        return sharedNode_vector();
    }

    vector<pair<NodeHandle, NodeSerialized>> nodesFromTable;
    if (!mTable->listAllNodesByPage(params, filesRoots, nodesFromTable, cancelFlag))
    {
        return sharedNode_vector();
    }

    return processUnserializedNodes(nodesFromTable, cancelFlag);
}

std::vector<NodeHandle> NodeManager::resolveListAllRoots(const ListAllFilterParams& params) const
{
    assert(mMutex.owns_lock());
    // byLocationHandles wins: explicit ancestor list → use it verbatim.
    if (!params.explicitAncestors.empty())
    {
        return params.explicitAncestors;
    }

    if (params.locationScope < 0 || params.locationScope > 2)
    {
        LOG_warn << "resolveListAllRoots: invalid locationScope " << params.locationScope
                 << "; rejecting request";
        return {};
    }
    std::vector<NodeHandle> roots;
    if (!rootnodes.files.isUndef())
        roots.push_back(rootnodes.files);
    if (params.locationScope >= 1 /* LOCATION_CLOUD_DRIVE_AND_VAULT */
        && !rootnodes.vault.isUndef())
        roots.push_back(rootnodes.vault);
    if (params.locationScope >= 2 /* LOCATION_CLOUD_DRIVE_VAULT_AND_RUBBISH */
        && !rootnodes.rubbish.isUndef())
        roots.push_back(rootnodes.rubbish);
    return roots;
}

std::vector<DateSection> NodeManager::groupAllNodesByDate(const DateSectionParams& params,
                                                          CancelToken cancelFlag)
{
    LockGuard g(mMutex);

    if (!mTable || mNodes.empty())
    {
        assert(mTable && !mNodes.empty());
        LOG_warn << "groupAllNodesByDate: node table not ready (mTable=" << (mTable != nullptr)
                 << ", mNodes.empty=" << mNodes.empty() << "); returning empty";
        return {};
    }

    const std::vector<NodeHandle> filesRoots = resolveListAllRoots(params);
    if (filesRoots.empty())
    {
        LOG_warn << "groupAllNodesByDate: no valid root resolved (explicitAncestors size="
                 << params.explicitAncestors.size() << ", locationScope=" << params.locationScope
                 << "); returning empty";
        return {};
    }

    std::vector<DateSection> out;
    if (!mTable->groupAllNodesByDate(params, filesRoots, out, cancelFlag))
    {
        return {};
    }
    return out;
}

sharedNode_vector NodeManager::getNodesWithInShares()
{
    LockGuard g(mMutex);
    return getNodesWithSharesOrLink_internal(ShareType_t::IN_SHARES);
}

sharedNode_vector NodeManager::getNodesWithOutShares()
{
    LockGuard g(mMutex);
    return getNodesWithSharesOrLink_internal(ShareType_t::OUT_SHARES);
}

sharedNode_vector NodeManager::getNodesWithPendingOutShares()
{
    LockGuard g(mMutex);
    return getNodesWithSharesOrLink_internal(ShareType_t::PENDING_OUTSHARES);
}

sharedNode_vector NodeManager::getNodesWithLinks()
{
    LockGuard g(mMutex);
    return getNodesWithSharesOrLink_internal(ShareType_t::LINK);
}

sharedNode_vector NodeManager::getNodesByFingerprint(const FileFingerprint& fingerprint,
                                                     const bool excludeMtime)
{
    LockGuard g(mMutex);
    return getNodesByFingerprint_internal(fingerprint, excludeMtime);
}

sharedNode_vector NodeManager::getNodesByFingerprint_internal(const FileFingerprint& fingerprint,
                                                              const bool excludeMtime)
{
    assert(mMutex.owns_lock());
    sharedNode_vector nodes;
    if (!mTable || mNodes.empty())
    {
        assert(false);
        return nodes;
    }

    std::set<NodeHandle> fpLoaded;
    std::vector<std::pair<NodeHandle, NodeSerialized>> nodesFromTable;

    // Take first nodes in RAM
    auto p = mFingerPrintsNoMtime.equal_range(&fingerprint);
    for (auto it = p.first; it != p.second; ++it)
    {
        const auto node = static_cast<const Node*>(*it);
        if (excludeMtime || (node->mtime == fingerprint.mtime))
        {
            fpLoaded.emplace(node->nodeHandle());
            std::shared_ptr<Node> sharedNode = node->mNodePosition->second.getNodeInRam();
            assert(sharedNode && "Node loaded at fingerprint map should have a node in RAM ");
            nodes.push_back(std::move(sharedNode));
        }
    }

    // If all fingerprints are loaded at DB, it isn't necessary search in DB
    if (mFingerPrintsNoMtime.allFingerprintsAreLoaded(&fingerprint))
    {
        return nodes;
    }

    // Look for nodes at DB
    std::string fingerprintNoMtimeStr;
    fingerprint.FileFingerprint::serializeExcludingMtime(&fingerprintNoMtimeStr);
    mTable->getNodesByFingerprintNoMtime(fingerprintNoMtimeStr, nodesFromTable);

    /*
     * It’s important to add the `fingerprint` received as param to `mAllFingerprintsLoaded` before
     * processing the retrieved nodes from the DB, as upon node unserialization, the LRU cache will
     * properly manage them by inserting into `mFingerPrintsNoMtime` and removing them from both
     * `mFingerPrintsNoMtime` and `mAllFingerprintsLoaded`.
     */
    mFingerPrintsNoMtime.setAllFingerprintLoaded(&fingerprint);
    if (nodesFromTable.size())
    {
        for (const auto& nodeIt: nodesFromTable)
        {
            // avoid to load already loaded nodes (found at mFingerPrints)
            if (fpLoaded.find(nodeIt.first) == fpLoaded.end())
            {
                std::shared_ptr<Node> node;
                auto it = mNodes.find(nodeIt.first);
                if (it != mNodes.end())
                {
                    node = it->second.getNodeInRam();
                }

                if (!node)
                {
                    node = getNodeFromNodeSerialized(nodeIt.second);
                    if (!node)
                    {
                        nodes.clear();
                        return nodes;
                    }
                }

                if (excludeMtime || node->mtime == fingerprint.mtime)
                {
                    nodes.push_back(std::move(node));
                }
            }
        }
    }
    return nodes;
}

sharedNode_vector NodeManager::getNodesByOrigFingerprint(const std::string &fingerprint, Node *parent)
{
    LockGuard g(mMutex);
    return getNodesByOrigFingerprint_internal(fingerprint, parent);
}

sharedNode_vector NodeManager::getNodesByOrigFingerprint_internal(const std::string &fingerprint, Node *parent)
{
    assert(mMutex.owns_lock());

    sharedNode_vector nodes;
    if (!mTable || mNodes.empty())
    {
        assert(false);
        return nodes;
    }

    std::vector<std::pair<NodeHandle, NodeSerialized>> nodesFromTable;
    mTable->getNodesByOrigFingerprint(fingerprint, nodesFromTable);

    nodes = processUnserializedNodes(nodesFromTable, parent ? parent->nodeHandle() : NodeHandle(), CancelToken());
    return nodes;
}

std::shared_ptr<Node> NodeManager::getNodeByFingerprint(FileFingerprint &fingerprint)
{
    LockGuard g(mMutex);
    return getNodeByFingerprint_internal(fingerprint);
}

std::shared_ptr<Node> NodeManager::getNodeByFingerprint_internal(FileFingerprint &fingerprint)
{
    assert(mMutex.owns_lock());

    if (!mTable || mNodes.empty())
    {
        assert(false);
        return nullptr;
    }

    auto it = mFingerPrintsNoMtime.find(&fingerprint);
    if (it != mFingerPrintsNoMtime.end())
    {
        const auto n = static_cast<const Node*>(*it);
        assert(n);
        return n->mNodePosition->second.getNodeInRam();
    }

    NodeSerialized nodeSerialized;
    std::string fingerprintString;
    fingerprint.FileFingerprint::serialize(&fingerprintString);
    NodeHandle handle;
    mTable->getNodeByFingerprint(fingerprintString, nodeSerialized, handle);
    auto itNode = mNodes.find(handle);
    std::shared_ptr<Node> node = itNode != mNodes.end() ? itNode->second.getNodeInRam() : nullptr;
    if (!node && nodeSerialized.mNode.size()) // nodes with that fingerprint found in DB
    {
        node = getNodeFromNodeSerialized(nodeSerialized);
    }

    return node;
}

void NodeManager::setChildScanDbThreshold(size_t threshold)
{
    LockGuard g(mMutex);
    mChildScanDbThreshold = threshold;
}

size_t NodeManager::getChildScanDbThreshold() const
{
    LockGuard g(mMutex);
    return mChildScanDbThreshold;
}

std::shared_ptr<Node> NodeManager::childNodeByNameType(const Node* parent, const std::string &name, nodetype_t nodeType)
{
    LockGuard g(mMutex);
    return childNodeByNameType_internal(parent, name, nodeType);
}

std::shared_ptr<Node> NodeManager::childNodeByNameType_internal(const Node* parent, const std::string &name, nodetype_t nodeType)
{
    assert(mMutex.owns_lock());

    if (!mTable || mNodes.empty())
    {
        assert(false);
        return nullptr;
    }

    // mAllChildrenHandleLoaded = false -> if not found, need check DB
    // mAllChildrenHandleLoaded = true  -> if all children have a pointer, no need to check DB
    bool allChildrenLoaded = parent->mNodePosition->second.mAllChildrenHandleLoaded;

    if (allChildrenLoaded && !parent->mNodePosition->second.mChildren)
    {
        return nullptr; // valid case
    }

    // Traverse more than mChildScanDbThreshold children would
    // cost more time than query DB. So skip the RAM scan in this case
    const bool skipRamScan =
        parent->mNodePosition->second.mChildren ?
            parent->mNodePosition->second.mChildren->size() > mChildScanDbThreshold :
            false;

    if (!skipRamScan && parent->mNodePosition->second.mChildren)
    {
        for (const auto& itNode : *parent->mNodePosition->second.mChildren)
        {
            if (itNode.second)
            {
                // We don't need to update LRU during traversal
                shared_ptr<Node> node = itNode.second->getNodeInRam(false);
                if (node && node->type == nodeType && name == node->displayname())
                {
                    insertNodeCacheLRU_internal(node);
                    return node;
                }
                else if (!node)
                {
                    // If not all child nodes have been loaded, check the DB
                    allChildrenLoaded = false;
                }
            }
            else
            {
                allChildrenLoaded = false;
            }
        }
    }

    if (allChildrenLoaded && !skipRamScan)
    {
        return nullptr; // There is no match
    }

    std::pair<NodeHandle, NodeSerialized> nodeSerialized;
    if (!mTable->childNodeByNameType(parent->nodeHandle(), name, nodeType, nodeSerialized))
    {
        // The DB only holds committed nodes. When the RAM scan was skipped, a
        // freshly added node that is still pending to be dumped to the DB (in mNodeNotify,
        // not yet purged) is invisible to the query above.
        // Check that pending set so we don't wrongly report the child as missing.
        if (skipRamScan)
        {
            if (shared_ptr<Node> pending = childNodeByNameTypeInNotifyQueue(parent, name, nodeType))
            {
                return pending;
            }
        }
        return nullptr;  // Not found at DB either
    }

    if (skipRamScan)
    {
        if (shared_ptr<Node> inRam = getNodeInRAM(nodeSerialized.first))
        {
            return inRam;
        }
    }
    else
    {
        assert(!getNodeInRAM(nodeSerialized.first)); // not loaded yet
    }
    return getNodeFromNodeSerialized(nodeSerialized.second);
}

std::shared_ptr<Node> NodeManager::childNodeByNameTypeInNotifyQueue(const Node* parent,
                                                                    const std::string& name,
                                                                    nodetype_t nodeType) const
{
    assert(mMutex.owns_lock());

    // Look for a matching child among the nodes pending to be dumped to the DB (mNodeNotify).
    // Note: unlike the other match paths, we intentionally do NOT refresh the node's LRU
    // position here. These nodes were just added to RAM (and to the LRU), and while they sit in
    // mNodeNotify they are strongly referenced, so they cannot be evicted from the LRU anyway.
    // Refreshing their position on this rare lookup adds little value, and skipping it keeps this
    // method read-only.
    for (const auto& n: mNodeNotify)
    {
        if (n && !n->changed.removed && n->type == nodeType &&
            n->parentHandle() == parent->nodeHandle() && name == n->displayname())
        {
            return n;
        }
    }

    return nullptr;
}

sharedNode_vector NodeManager::getRootNodes()
{
    LockGuard g(mMutex);
    return getRootNodes_internal();
}

sharedNode_vector NodeManager::getRootNodes_internal()
{
    assert(mMutex.owns_lock());

    sharedNode_vector nodes;
    if (!mTable)
    {
        assert(false);
        return nodes;
    }

    if (mNodes.size()) // nodes already loaded from DB
    {
        const auto loadVault = [this, &nodes]() -> void
        {
            auto vaultIt = rootnodes.mRootNodes.find(VAULTNODE);
            if (vaultIt != rootnodes.mRootNodes.end() && vaultIt->second)
            {
                nodes.push_back(vaultIt->second);
            }
            else
            {
                LOG_err << "Vault node should be defined (except logged into folder link)";
                mClient.sendevent(800032, "Vault node is not present", 0);
                assert(vaultIt != rootnodes.mRootNodes.end() && "Vault node is not defined");
                assert(vaultIt->second && "Vault node is defined but it is null");
            }
        };

        if (mClient.isClientType(MegaClient::ClientType::DEFAULT))
        {
            auto rootIt = rootnodes.mRootNodes.find(ROOTNODE);
            if (rootIt != rootnodes.mRootNodes.end() && rootIt->second)
            {
                nodes.push_back(rootIt->second);
            }
            else
            {
                LOG_err << "Root node should be defined";
                mClient.sendevent(800031, "Root node is not present", 0);
                assert(rootIt != rootnodes.mRootNodes.end() && "Root node is not defined");
                assert(rootIt->second && "Root node is defined but it is null");
            }

            if (!mClient.loggedIntoFolder())
            {
                loadVault();

                auto rubbishIt = rootnodes.mRootNodes.find(RUBBISHNODE);
                if (rubbishIt != rootnodes.mRootNodes.end() && rubbishIt->second)
                {
                    nodes.push_back(rubbishIt->second);
                }
                else
                {
                    LOG_err << "Rubbishbin node should be defined (except logged into folder link)";
                    mClient.sendevent(800033, "Rubbishbin node is not present", 0);
                    assert(rubbishIt != rootnodes.mRootNodes.end() &&
                           "Rubbishbin node is not defined");
                    assert(rubbishIt->second && "Rubbishbin node is defined but it is null");
                }
            }
        }
        else if (mClient.isClientType(MegaClient::ClientType::PASSWORD_MANAGER))
        {
            loadVault();
        }
        else
        {
            LOG_warn << "Unexpected MegaClient type " << static_cast<int>(mClient.getClientType());
            assert(false);
        }
    }
    else    // nodes not loaded yet
    {
        if (mClient.loggedIntoFolder())
        {
            NodeSerialized nodeSerialized;
            mTable->getNode(rootnodes.files, nodeSerialized);
            std::shared_ptr<Node> n = getNodeFromNodeSerialized(nodeSerialized);
            if (!n)
            {
                return nodes;
            }

            setrootnode_internal(n);
            nodes.push_back(std::move(n));
        }
        else
        {
            std::vector<std::pair<NodeHandle, NodeSerialized>> nodesFromTable;
            mTable->getRootNodes(nodesFromTable);

            for (const auto& nHandleSerialized : nodesFromTable)
            {
                assert(!getNodeInRAM(nHandleSerialized.first));
                std::shared_ptr<Node> n = getNodeFromNodeSerialized(nHandleSerialized.second);
                if (!n)
                {
                    nodes.clear();
                    return nodes;
                }

                setrootnode_internal(n);
                nodes.push_back(std::move(n));

            }
        }
    }

    return nodes;
}

sharedNode_vector NodeManager::getNodesWithSharesOrLink_internal(ShareType_t shareType)
{
    assert(mMutex.owns_lock());

    if (!mTable || mNodes.empty())
    {
        //assert(false);
        return sharedNode_vector();
    }

    std::vector<std::pair<NodeHandle, NodeSerialized>> nodesFromTable;
    mTable->getNodesWithSharesOrLink(nodesFromTable, shareType);

    return processUnserializedNodes(nodesFromTable);
}

shared_ptr<Node> NodeManager::getNodeFromNodeSerialized(const NodeSerialized &nodeSerialized)
{
    assert(mMutex.owns_lock());

    shared_ptr<Node> node = unserializeNode(&nodeSerialized.mNode, false);
    if (!node)
    {
        assert(false);
        LOG_err << "Failed to unserialize node. Notifying the error to user";

        mClient.fatalError(ErrorReason::REASON_ERROR_UNSERIALIZE_NODE);

        return nullptr;
    }

    setNodeCounter(node, NodeCounter(nodeSerialized.mNodeCounter), false, nullptr);
    node->setMediaTs(nodeSerialized.mMediaTs);

    // do not automatically try to reload the account if we can't unserialize.
    // (1) we might go around in circles downloading the account over and over, DDOSing MEGA, because we get the same data back each time
    // (2) this function has no idea what is going on in the rest of the program.
    //     Reloading Nodes may be a terrible idea depending on what operations are in progress and calling this function.
    // (3) Reloading nodes will take a long time, and in the meantime we will be operating without this node anyway.  So, the damage is already done (eg, with syncs) and reloading is adding extra complications to diagnosis
    // (4) There should be an event issued here, so we can gather statistics on whether this happens or not, or how often
    // (5) Likely, reloading from here is completely untested.
    return node;
}

void NodeManager::setNodeCounter(std::shared_ptr<Node> n, const NodeCounter &counter, bool notify, sharedNode_vector* nodesToReport)
{
    assert(mMutex.owns_lock());

    n->setCounter(counter);

    if (notify)
    {
        n->changed.counter = true;
        notifyNode_internal(n, nodesToReport);
    }
}

void NodeManager::updateTreeCounter(std::shared_ptr<Node> origin, NodeCounter nc, OperationType operation, sharedNode_vector* nodesToReport)
{
    assert(mMutex.owns_lock());

    while (origin)
    {
        NodeCounter ancestorCounter = origin->getCounter();
        switch (operation)
        {
        case INCREASE:
            ancestorCounter += nc;
            break;

        case DECREASE:
            ancestorCounter -= nc;
            break;
        }

        setNodeCounter(origin, ancestorCounter, true, nodesToReport);
        origin = origin->parent;
    }
}

NodeCounter NodeManager::calculateNodeCounter(const NodeHandle& nodehandle, nodetype_t parentType, std::shared_ptr<Node> node, bool isInRubbish)
{
    assert(mMutex.owns_lock());

    NodeCounter nc;
    if (!mTable)
    {
        assert(false);
        return nc;
    }

    m_off_t nodeSize = 0u;
    uint64_t flags = 0;
    nodetype_t nodeType = TYPE_UNKNOWN;
    if (node)
    {
        nodeType = node->type;
        nodeSize = node->size;
        flags = node->getDBFlags();
    }
    else
    {
        if (!mTable->getNodeSizeTypeAndFlags(nodehandle, nodeSize, nodeType, flags))
        {
            assert(false);
            return nc;
        }
        std::bitset<Node::FLAGS_SIZE> bitset(flags);
        flags = Node::getDBFlags(flags,
                                 isInRubbish,
                                 parentType == FILENODE,
                                 bitset.test(Node::FLAGS_IS_MARKED_SENSITIVE));
    }

    std::map<NodeHandle, NodeManagerNode*>* children = nullptr;
    auto it = mNodes.find(nodehandle);
    if (it != mNodes.end())
    {
        children = it->second.mChildren.get();
    }

    if (children)
    {
        for (auto& itNode : *children)
        {
            shared_ptr<Node> child = itNode.second ? itNode.second->getNodeInRam() : nullptr;
            nc += calculateNodeCounter(itNode.first, nodeType, child, isInRubbish);
        }
    }

    if (nodeType == FILENODE)
    {
        bool isVersion = parentType == FILENODE;
        if (isVersion)
        {
            nc.versions++;
            nc.versionStorage += nodeSize;
        }
        else
        {
            nc.files++;
            nc.storage += nodeSize;
        }
    }
    else if (nodeType == FOLDERNODE)
    {
        nc.folders++;
    }

    if (node)
    {
        setNodeCounter(node, nc, false, nullptr);
    }

    mTable->updateCounterAndFlags(nodehandle, flags, nc.serialize());

    return nc;
}


std::vector<NodeHandle> NodeManager::getFavouritesNodeHandles(NodeHandle node, uint32_t count)
{
    LockGuard g(mMutex);
    return getFavouritesNodeHandles_internal(node, count);
}

std::vector<NodeHandle> NodeManager::getFavouritesNodeHandles_internal(NodeHandle node, uint32_t count)
{
    assert(mMutex.owns_lock());

    std::vector<NodeHandle> nodeHandles;
    if (!mTable || mNodes.empty())
    {
        assert(false);
        return nodeHandles;
    }

    mTable->getFavouritesHandles(node, count, nodeHandles);
    return nodeHandles;
}

size_t NodeManager::getNumberOfChildrenFromNode(NodeHandle parentHandle)
{
    LockGuard g(mMutex);
    return getNumberOfChildrenFromNode_internal(parentHandle);
}

size_t NodeManager::getNumberOfChildrenFromNode_internal(NodeHandle parentHandle)
{
    assert(mMutex.owns_lock());

    if (!mTable || mNodes.empty())
    {
        assert(false);
        return 0;
    }

    auto parentIt = mNodes.find(parentHandle);
    if (parentIt != mNodes.end() && parentIt->second.mAllChildrenHandleLoaded)
    {
        return parentIt->second.mChildren ? parentIt->second.mChildren->size() : 0;
    }

    return static_cast<size_t>(mTable->getNumberOfChildren(parentHandle));
}

size_t NodeManager::getNumberOfChildrenByType(NodeHandle parentHandle, nodetype_t nodeType)
{
    LockGuard g(mMutex);
    return getNumberOfChildrenByType_internal(parentHandle, nodeType);
}

size_t NodeManager::getNumberOfChildrenByType_internal(NodeHandle parentHandle, nodetype_t nodeType)
{
    assert(mMutex.owns_lock());

    if (!mTable || mNodes.empty())
    {
        assert(false);
        return 0;
    }

    assert(nodeType == FILENODE || nodeType == FOLDERNODE);

    return static_cast<size_t>(mTable->getNumberOfChildrenByType(parentHandle, nodeType));
}

bool NodeManager::getDirectChildCounts(NodeHandle parentHandle,
                                       bool excludeSensitive,
                                       bool queryMimeTypeNum,
                                       DirectChildCounts& counts)
{
    LockGuard g(mMutex);
    if (!mTable || mNodes.empty())
    {
        assert(false);
        counts = DirectChildCounts{};
        return false;
    }

    return mTable->getDirectChildCounts(parentHandle, excludeSensitive, queryMimeTypeNum, counts);
}

bool NodeManager::isAncestor(NodeHandle nodehandle, NodeHandle ancestor, CancelToken cancelFlag)
{
    LockGuard g(mMutex);
    return isAncestor_internal(nodehandle, ancestor, cancelFlag);
}

bool NodeManager::isAncestor_internal(NodeHandle nodehandle, NodeHandle ancestor, CancelToken cancelFlag)
{
    assert(mMutex.owns_lock());

    if (!mTable)
    {
        assert(false);
        return false;
    }

    return mTable->isAncestor(nodehandle, ancestor, cancelFlag);
}

void NodeManager::removeChanges()
{
    LockGuard g(mMutex);
    removeChanges_internal();
}

void NodeManager::removeChanges_internal()
{
    assert(mMutex.owns_lock());

    if (mNodesInRam <= mCacheLRU.size() + rootnodes.mRootNodes.size())
    {
        for (auto& node: mCacheLRU)
        {
            memset(&(node->changed), 0, sizeof node->changed);
        }

        for (auto& [_, node]: rootnodes.mRootNodes)
        {
            memset(&(node->changed), 0, sizeof node->changed);
        }
    }
    else
    {
        for (auto& [_, nodeManagerNode]: mNodes)
        {
            std::shared_ptr<Node> node = nodeManagerNode.getNodeInRam(false);
            if (node)
            {
                memset(&(node->changed), 0, sizeof node->changed);
            }
        }
    }
}

void NodeManager::cleanNodes()
{
    LockGuard g(mMutex);
    cleanNodes_internal();
}

void NodeManager::cleanNodes_internal()
{
    assert(mMutex.owns_lock());

    mFingerPrintsNoMtime.clear();
    mNodes.clear();
    mCacheLRU.clear();
    mNodeToWriteInDb.reset();
    mNodeNotify.clear();
    mNodePendingApplyKeys.clear();

    rootnodes.clear();

    if (mTable) mTable->removeNodes();

    mInitialized = false;

    mAppliedKeyNodeCount = 0;
    mNodesInRam = 0;
}

std::shared_ptr<Node> NodeManager::getNodeFromBlob(const std::string* nodeSerialized)
{
    LockGuard g(mMutex);
    return getNodeFromBlob_internal(nodeSerialized);
}

std::shared_ptr<Node> NodeManager::getNodeFromBlob_internal(const std::string* nodeSerialized)
{
    assert(mMutex.owns_lock());
    return unserializeNode(nodeSerialized, true);
}

// parse serialized node and return Node object - updates nodes hash and parent
// mismatch vector
shared_ptr<Node> NodeManager::unserializeNode(const std::string *d, bool fromOldCache)
{
    assert(mMutex.owns_lock());

    std::list<std::unique_ptr<NewShare>> ownNewshares;

    if (shared_ptr<Node> n = Node::unserialize(mClient, d, fromOldCache, ownNewshares))
    {

        auto pair = mNodes.emplace(n->nodeHandle(), NodeManagerNode(*this, n->nodeHandle()));
        // The NodeManagerNode could have been added in the initial fetch nodes (without session)
        // Now, the node is loaded from DB, NodeManagerNode is updated with correct values
        auto& nodePosition = pair.first;
        nodePosition->second.setNode(n);
        n->mNodePosition = nodePosition;

        insertNodeCacheLRU_internal(n);

        // setparent() skiping update of node counters, since they are already calculated in DB
        // In DB migration we have to calculate them as they aren't calculated previously
        n->setparent(getNodeByHandle_internal(n->parentHandle()), fromOldCache);

        // recreate node members related to shares (no need to write to DB,
        // since we just loaded the node from DB and has no changes)
        for (auto& share : ownNewshares)
        {
            mClient.mergenewshare(share.get(), false, true);
        }

        return n;
    }
    return nullptr;
}

void NodeManager::applyKeys()
{
    LockGuard g(mMutex);
    applyKeys_internal();
}

void NodeManager::addNodePendingApplykey(std::shared_ptr<Node> node)
{
    LockGuard g(mMutex);
    if (isFromRootNodeType(*node))
    {
        return;
    }

    auto [it, inserted] = mNodePendingApplyKeys.emplace(node->nodehandle, node);
    if (!inserted)
    {
        if (auto existing = it->second.lock())
        {
            // Same handle already tracked; ensure it's the same instance.
            assert(existing.get() == node.get() &&
                   "Same handle with different Node instance in mNodePendingApplyKeys");
        }
        else
        {
            // Expired entry: replace with current node.
            assert(false && "Element removed at ~Node, no empty element should be present");
            it->second = node;
        }
    }
}

void NodeManager::applyKeys_internal()
{
    assert(mMutex.owns_lock());

    for (auto it = mNodePendingApplyKeys.begin(); it != mNodePendingApplyKeys.end();)
    {
        auto& [_, pendingNode] = *it;
        auto currentIt = it;
        ++it;
        if (auto sharedNode = pendingNode.lock())
        {
            if (sharedNode->keyApplied())
            {
                mNodePendingApplyKeys.erase(currentIt);
                continue;
            }

            // Node::applykey already remove element from mNodePendingApplyKeys if key has been
            // applied
            sharedNode->applykey();
        }
        else
        {
            mNodePendingApplyKeys.erase(currentIt);
        }
    }

#ifdef DEBUG
    // In case of folder links, root node is not from type rootnode and it is decryptable
    unsigned rootNodeUndecrypted =
        (!getRootNodeFiles().isUndef() && rootnodes.mRootNodes[ROOTNODE]->type == ROOTNODE) ? 1 : 0;
    unsigned noKeyExpected = rootNodeUndecrypted + (getRootNodeVault().isUndef() ? 0 : 1) +
                             (getRootNodeRubbish().isUndef() ? 0 : 1);

    if (const auto unexpectedCount =
            mNodesInRam - (static_cast<uint64_t>(mAppliedKeyNodeCount) + noKeyExpected) !=
            mNodePendingApplyKeys.size();
        unexpectedCount)
    {
        LOG_warn << "applyKeys_internal: "
                 << " Nodes in Ram: " << mNodesInRam << ", Applied Keys: " << mAppliedKeyNodeCount
                 << ", NoKeys: " << noKeyExpected
                 << ", mNodePendingApplyKeys: " << mNodePendingApplyKeys.size();

        assert(mNodesInRam - (static_cast<uint64_t>(mAppliedKeyNodeCount) + noKeyExpected) ==
                   mNodePendingApplyKeys.size() &&
               "Unexpected num nodes with key pending to be applied in RAM");
    }
#endif
}

void NodeManager::notifyPurge()
{
    mClient.applykeys();

    // only lock to get the nodes to report
    sharedNode_vector nodesToReport;
    {
        LockGuard g(mMutex);
        nodesToReport.swap(mNodeNotify);
    }

    // we do our reporting outside the lock, as it involves callbacks to the client

    if (!nodesToReport.empty())
    {
        if (!mClient.fetchingnodes)
        {
            assert(!mMutex.owns_lock());
            mClient.app->nodes_updated(&nodesToReport, static_cast<int>(nodesToReport.size()));
        }

        // Let the client adapter know that nodes have been updated.
        mClient.mClientAdapter.updated(nodesToReport);
        mClient.mPublicClientAdapter.updated(nodesToReport);

        LockGuard g(mMutex);

        TransferDbCommitter committer(mClient.tctable);

        unsigned removed = 0;
        unsigned added = 0;

        // check all notified nodes for removed status and purge
        for (size_t i = 0; i < nodesToReport.size(); i++)
        {
            std::shared_ptr<Node> n = nodesToReport[i];

            if (n->changed.removed)
            {
                // remove inbound share
                if (n->inshare)
                {
                    n->inshare->user->sharing.erase(n->nodehandle);
                    mClient.notifyuser(n->inshare->user);
                }
            }
            else
            {
                n->notified = false;
                memset(&(n->changed), 0, sizeof(n->changed));
                n->changed.modifiedByThisClient = false;
            }

            if (!mTable)
            {
                assert(false);
                return;
            }

            if (n->changed.removed)
            {
                NodeHandle h = n->nodeHandle();

                // This will also require notifying/updating parents back to the root.  Report and
                // update them in this same operation, to ensure consistency in case of commit
                updateTreeCounter(n->parent, n->getCounter(), DECREASE, &nodesToReport);

                if (n->parent)
                {
                    // optimization: if the parent has already been deleted, the relationship
                    // of children with their parent has been removed by the parent already
                    // so we can avoid lookups for non existing parent handle.
                    removeChild(n->parent.get(), h);
                }
                sharedNode_list children = getChildren_internal(n.get());
                for (auto& child : children)
                {
                    child->parent = nullptr;
                }

                removeFingerprint(n.get());
                removeNodeCacheLRU_internal(n.get());
                mNodes.erase(n->mNodePosition);
                n->mNodePosition = mNodes.end();

                mTable->remove(h);

                removed += 1;
            }
            else
            {
                putNodeInDb(n.get());

                added += 1;
            }
        }

        if (removed)
        {
            LOG_verbose << mClient.clientname << "Removed " << removed << " nodes from database";
        }
        if (added)
        {
            LOG_verbose << mClient.clientname << "Added " << added << " nodes to database";
        }
    }
}

bool NodeManager::hasCacheLoaded()
{
    LockGuard g(mMutex);
    return mNodes.size() > 0;
}

bool NodeManager::loadNodes()
{
    LockGuard g(mMutex);
    return loadNodes_internal();
}

bool NodeManager::loadNodes_internal()
{
    assert(mMutex.owns_lock());

    if (!mTable)
    {
        assert(false);
        return false;
    }

    mTable->createIndexes(mClient.mEnableSearchDBIndexes, mClient.mEnableLexicographicDBIndexes);

    sharedNode_vector allRootNodes = getRootNodes_internal();
    for (const auto& node: allRootNodes)
    {
        getChildren_internal(node.get());
    }

    mInitialized = true;
    return true;
}

shared_ptr<Node> NodeManager::getNodeInRAM(NodeHandle handle)
{
    assert(mMutex.owns_lock());

    auto itNode = mNodes.find(handle);

    if (itNode != mNodes.end())
    {
        std::shared_ptr<Node> node = itNode->second.getNodeInRam();
        return node;
    }

    return nullptr;
}

void NodeManager::saveNodeInRAM(std::shared_ptr<Node> node, bool isRootnode, MissingParentNodes& missingParentNodes)
{
    assert(mMutex.owns_lock());

    auto pair = mNodes.emplace(node->nodeHandle(), NodeManagerNode(*this, node->nodeHandle()));
    // The NodeManagerNode could have been added by NodeManager::addChild() but, in that case, mNode would be invalid
    auto& nodePosition = pair.first;
    nodePosition->second.setNode(node);
    nodePosition->second.mAllChildrenHandleLoaded = true; // Receive a new node, children aren't received yet or they are stored a mNodesWithMissingParents
    node->mNodePosition = nodePosition;

    insertNodeCacheLRU_internal(node);

    // In case of rootnode, no need to add to missingParentNodes
    if (!isRootnode)
    {
        std::shared_ptr<Node> parent;
        if ((parent = getNodeByHandle_internal(node->parentHandle())))
        {
            node->setparent(parent);
        }
        else
        {
            missingParentNodes[node->parentHandle()].insert(node);
        }
    }
    else
    {
        setrootnode_internal(node);
    }

    auto it = missingParentNodes.find(node->nodeHandle());
    if (it != missingParentNodes.end())
    {
        for (auto& n : it->second)
        {
            n->setparent(node);
        }

        missingParentNodes.erase(it);
    }
}

bool NodeManager::isRootNode(NodeHandle h) const
{
    LockGuard g(mMutex);

    return rootnodes.isRootNode(h);
}

int NodeManager::getNumVersions(NodeHandle nodeHandle)
{
    LockGuard g(mMutex);

    Node *node = getNodeByHandle_internal(nodeHandle).get();
    if (!node || node->type != FILENODE)
    {
        return 0;
    }

    return static_cast<int>(node->getCounter().versions) + 1;
}

NodeHandle NodeManager::getRootNodeFiles() const
{
    LockGuard g(mMutex);
    return rootnodes.files;
}
NodeHandle NodeManager::getRootNodeVault() const
{
    LockGuard g(mMutex);
    return rootnodes.vault;
}
NodeHandle NodeManager::getRootNodeRubbish() const
{
    LockGuard g(mMutex);
    return rootnodes.rubbish;
}
void NodeManager::setRootNodeFiles(NodeHandle h)
{
    LockGuard g(mMutex);
    rootnodes.files = h;
}
void NodeManager::setRootNodeVault(NodeHandle h)
{
    LockGuard g(mMutex);
    rootnodes.vault = h;
}
void NodeManager::setRootNodeRubbish(NodeHandle h)
{
    LockGuard g(mMutex);
    rootnodes.rubbish = h;
}


void NodeManager::checkOrphanNodes(MissingParentNodes& nodesWithMissingParent)
{
    // we don't actually use any members here, so no need to lock.  (well, just mClient, not part of our data structure)
    assert(!mMutex.owns_lock());

    // detect if there's any orphan node and report to API
    for (const auto& it : nodesWithMissingParent)
    {
        for (const auto& orphan : it.second)
        {
            // For inshares, we get sent the inshare node including its parent handle
            // even though we will never actually get that parent node (unless the share is nested)
            // So, don't complain about those ones.  Just about really un-attached subtrees.
            if (!orphan->inshare)
            {
                // At this point, all nodes have been already parsed, so the parent should never arrive.
                // The orphan node won't be reachable anymore, and could have a whole tree inside.
                // This can happen if the local instance of the SDK deletes a folder, receives the response
                // from the server via the cs channel, and after that it receives action packets related to
                // things that happened inside the deleted folder.
                // This race condition should disappear when the local cache is exclusively driven via
                // action packets and Speculative Instant Completion (SIC) is gone.
                TreeProcDel td;
                mClient.proctree(orphan, &td);

                // TODO: Change this warning to an error when Speculative Instant Completion (SIC) is gone
                LOG_warn << mClient.clientname
                         << "Detected orphan node: " << toNodeHandle(orphan->nodehandle)
                         << " Parent: " << toNodeHandle(orphan->parentHandle());

                mClient.sendevent(99455, "Orphan node(s) detected");

                // If we didn't get all the parents of all the (not inshare) nodes,
                // then the API is sending us inconsistent data,
                // or we have a bug processing it.  Please investigate
                assert(false);
            }
        }
    }
}

void NodeManager::initCompleted()
{
    LockGuard g(mMutex);
    initCompleted_internal();
}

void NodeManager::dropSearchDBIndexes()
{
    assert(mNodeNotify.empty());
    if (!mTable || mNodesInRam > 0)
    {
        LOG_err << "DB isn't opened yet or nodes has been already loaded";
        return;
    }

    mTable->dropSearchDBIndexes();
}

void NodeManager::dropLexicographicDBIndexes()
{
    assert(mNodeNotify.empty());
    if (!mTable || mNodesInRam > 0)
    {
        LOG_err << "DB isn't opened yet or nodes has been already loaded";
        return;
    }

    mTable->dropLexicographicDBIndexes();
}

std::shared_ptr<Node> NodeManager::getNodeFromNodeManagerNode(NodeManagerNode& nodeManagerNode)
{
    LockGuard g(mMutex);
    shared_ptr<Node> node = nodeManagerNode.getNodeInRam();
    if (!node)
    {
        node = getNodeFromDataBase(nodeManagerNode.getNodeHandle());
    }

    return node;
}

void NodeManager::insertNodeCacheLRU(std::shared_ptr<Node> node)
{
    LockGuard g(mMutex);
    insertNodeCacheLRU_internal(node);
}

void NodeManager::increaseNumNodesInRam()
{
    ++mNodesInRam;
}

void NodeManager::decreaseNumNodesInRam()
{
    --mNodesInRam;
}

void NodeManager::increaseNumNodesAppliedKey()
{
    ++mAppliedKeyNodeCount;
}

void NodeManager::decreaseNumNodesAppliedKey()
{
    --mAppliedKeyNodeCount;
}

uint64_t NodeManager::getCacheLRUMaxSize() const
{
    return mCacheLRUMaxSize;
}

void NodeManager::setCacheLRUMaxSize(uint64_t cacheLRUMaxSize)
{
    LockGuard g(mMutex);
    mCacheLRUMaxSize = cacheLRUMaxSize;

    unLoadNodeFromCacheLRU(); // check if it's necessary unload nodes
}

uint64_t NodeManager::getNumNodesAtCacheLRU() const
{
    LockGuard g(mMutex);
    return mCacheLRU.size();
}

void NodeManager::initCompleted_internal()
{
    assert(mMutex.owns_lock());

    if (!mTable)
    {
        assert(false);
        return;
    }

    sharedNode_vector rootNodes = getRootNodesAndInshares();
    for (auto& node: rootNodes)
    {
        if (node)
        {
            calculateNodeCounter(node->nodeHandle(), TYPE_UNKNOWN, node, node->type == RUBBISHNODE);
        }
        else
        {
            reportNullRootNodes(rootNodes.size());
        }
    }

    mTable->createIndexes(mClient.mEnableSearchDBIndexes, mClient.mEnableLexicographicDBIndexes);
    mInitialized = true;
}

bool NodeManager::ready()
{
    return mInitialized;
}

bool NodeManager::isFromRootNodeType(const Node& node) const
{
    return node.type == ROOTNODE || node.type == RUBBISHNODE || node.type == VAULTNODE;
}

void NodeManager::removeNodePendingApplyKeys(const Node* node)
{
    LockGuard g(mMutex);
    removeNodePendingApplyKeys_internal(node);
}

void NodeManager::insertNodeCacheLRU_internal(std::shared_ptr<Node> node)
{
    assert(mMutex.owns_lock() && "Mutex should be locked by this thread");
    removeNodeCacheLRU_internal(node.get());
    node->mNodePosition->second.mLRUPosition = mCacheLRU.insert(mCacheLRU.begin(), node);
    unLoadNodeFromCacheLRU(); // check if it's necessary unload nodes
    // setfingerprint again to force to insert into NodeManager::mFingerPrints
    // only nodes in LRU are at NodeManager::mFingerPrints
    if (node->mFingerPrintPosition == invalidFingerprintPos())
    {
        node->setfingerprint();
    }
}

void NodeManager::unLoadNodeFromCacheLRU()
{
    assert(mMutex.owns_lock() && "Mutex should be locked by this thread");
    while (mCacheLRU.size() > mCacheLRUMaxSize)
    {
        std::shared_ptr<Node> node = mCacheLRU.back();
        removeFingerprint(node.get(), true);
        node->mNodePosition->second.mLRUPosition = invalidCacheLRUPos();
        mCacheLRU.pop_back();
    }
}

void NodeManager::removeNodeCacheLRU_internal(Node* node)
{
    assert(mMutex.owns_lock() && "Mutex should be locked by this thread");
    if (!node || node->mNodePosition == mNodes.end() ||
        node->mNodePosition->second.mLRUPosition == mCacheLRU.end())
    {
        return;
    }

    mCacheLRU.erase(node->mNodePosition->second.mLRUPosition);
    node->mNodePosition->second.mLRUPosition = invalidCacheLRUPos();
}

void NodeManager::removeNodePendingApplyKeys_internal(const Node* node)
{
    assert(mMutex.owns_lock() && "Mutex should be locked by this thread");
    mNodePendingApplyKeys.erase(node->nodehandle);
}

NodeCounter NodeManager::getCounterOfRootNodes()
{
    LockGuard g(mMutex);
    return getCounterOfRootNodes_internal();
}

NodeCounter NodeManager::getCounterOfRootNodes_internal()
{
    assert(mMutex.owns_lock());

    NodeCounter c;

    // if not logged in yet, node counters are not available
    if (mNodes.empty())
    {
        assert((rootnodes.files.isUndef()
                && rootnodes.vault.isUndef()
                && rootnodes.rubbish.isUndef())
               || (mClient.loggedIntoFolder()));

        return c;
    }

    sharedNode_vector rootNodes = getRootNodes_internal();
    for (auto& node: rootNodes)
    {
        if (node)
        {
            c += node->getCounter();
        }
        else
        {
            reportNullRootNodes(rootNodes.size());
        }
    }

    return c;
}

void NodeManager::updateCounter(std::shared_ptr<Node> n, std::shared_ptr<Node> oldParent)
{
    LockGuard g(mMutex);
    updateCounter_internal(n, oldParent);
}

void NodeManager::updateCounter_internal(std::shared_ptr<Node> n, std::shared_ptr<Node> oldParent)
{
    assert(mMutex.owns_lock());

    NodeCounter nc = n->getCounter();
    updateTreeCounter(oldParent, nc, DECREASE, nullptr);

    // if node is a new version
    if (n->parent && n->parent->type == FILENODE)
    {
        if (nc.files > 0)
        {
            assert(nc.files == 1);
            // discount the old version, previously counted as file
            nc.files--;
            nc.storage -= n->size;
            nc.versions++;
            nc.versionStorage += n->size;
            setNodeCounter(n, nc, true, nullptr);
        }
    }
    // newest element at chain versions has been removed, the second one element is the newest now. Update node counter properly
    else if (oldParent && oldParent->type == FILENODE && n->parent && n->parent->type != FILENODE)
    {
        nc.files++;
        nc.storage += n->size;
        nc.versions--;
        nc.versionStorage -= n->size;
        setNodeCounter(n, nc, true, nullptr);
    }

    updateTreeCounter(n->parent, nc, INCREASE, nullptr);
}

FingerprintPosition NodeManager::insertFingerprint(Node *node)
{
    LockGuard g(mMutex);
    return insertFingerprint_internal(node);
}

FingerprintPosition NodeManager::insertFingerprint_internal(Node* node)
{
    assert(mMutex.owns_lock());
    assert(node->mFingerPrintPosition == invalidFingerprintPos());

    if (node->type != FILENODE)
    {
        return mFingerPrintsNoMtime.end();
    }

    // Only insert fingerprint for nodes currently cached in LRU, otherwise nodes could be destroyed
    // leaving dangling pointers in `mFingerPrintsNoMtime`
    if (mNodeToWriteInDb.get() == node)
    {
        return mFingerPrintsNoMtime.end();
    }

    if (auto it = mNodes.find(node->nodeHandle());
        it == mNodes.end() || it->second.mLRUPosition == invalidCacheLRUPos())
    {
        return mFingerPrintsNoMtime.end();
    }

    return mFingerPrintsNoMtime.insert(node);
}

void NodeManager::removeFingerprint(Node *node, bool unloadNode)
{
    LockGuard g(mMutex);
    removeFingerprint_internal(node, unloadNode);
}

void NodeManager::removeFingerprint_internal(Node *node, bool unloadNode)
{
    assert(mMutex.owns_lock());

    if (node->type == FILENODE &&
        node->mFingerPrintPosition != mFingerPrintsNoMtime.end()) // remove from mFingerPrints
    {
        mFingerPrintsNoMtime.erase(node->mFingerPrintPosition);
        node->mFingerPrintPosition = mFingerPrintsNoMtime.end();

        if (unloadNode)
        {
            FileFingerprint fingerPrint = *node;
            mFingerPrintsNoMtime.removeAllFingerprintLoaded(&fingerPrint);
        }
    }
}

FingerprintPosition NodeManager::invalidFingerprintPos()
{
    // no locking for this one, it returns a constant
    return mFingerPrintsNoMtime.end();
}

std::list<std::shared_ptr<Node> >::const_iterator NodeManager::invalidCacheLRUPos() const
{
    // no locking for this one, it returns a constant
    return mCacheLRU.end();
}

void NodeManager::dumpNodes()
{
    LockGuard g(mMutex);
    dumpNodes_internal();
}

void NodeManager::dumpNodes_internal()
{
    assert(mMutex.owns_lock());

    if (!mTable)
    {
        assert(false);
        return;
    }

    for (auto &it : mNodes)
    {
        shared_ptr<Node> node = getNodeFromNodeManagerNode(it.second);
        if (node)
        {
            putNodeInDb(node.get());
        }
    }

    mTable->createIndexes(mClient.mEnableSearchDBIndexes, mClient.mEnableLexicographicDBIndexes);
    mInitialized = true;
}

void NodeManager::saveNodeInDb(Node *node)
{
    LockGuard g(mMutex);
    saveNodeInDb_internal(node);
}

void NodeManager::saveNodeInDb_internal(Node *node)
{
    assert(mMutex.owns_lock());

    if (!mTable)
    {
        assert(false);
        return;
    }

    putNodeInDb(node);

    if (mNodeToWriteInDb)   // not to be kept in memory
    {
        assert(mNodeToWriteInDb.get() == node);
        mNodeToWriteInDb.reset();
    }
}

uint64_t NodeManager::getNumberNodesInRam() const
{
    LockGuard g(mMutex);
    return mNodesInRam;
}

long long NodeManager::getNumNodesKeyApplied() const
{
    LockGuard g(mMutex);
    return mAppliedKeyNodeCount;
}

void NodeManager::addChild(NodeHandle parent, NodeHandle child, Node* node)
{
    LockGuard g(mMutex);
    addChild_internal(parent, child, node);
}

void NodeManager::addChild_internal(NodeHandle parent, NodeHandle child, Node* node)
{
    assert(mMutex.owns_lock());

    auto pair = mNodes.emplace(parent, NodeManagerNode(*this, parent));
    // The NodeManagerNode could have been added in add node, only update the child
    if (!pair.first->second.mChildren)
    {
        pair.first->second.mChildren = std::make_unique<std::map<NodeHandle,  NodeManagerNode*>>();
    }

    NodeManagerNode *nodeManagerNode = nullptr;
    if (node)
    {
        assert(node->mNodePosition != mNodes.end());
        nodeManagerNode = &node->mNodePosition->second;
    }

    (*pair.first->second.mChildren)[child] = nodeManagerNode;
}

void NodeManager::removeChild(Node* parent, NodeHandle child)
{
    LockGuard g(mMutex);
    removeChild_internal(parent, child);
}

void NodeManager::removeChild_internal(Node* parent, NodeHandle child)
{
    assert(mMutex.owns_lock());

    assert(parent->mNodePosition->second.mChildren);
    if (parent->mNodePosition->second.mChildren)
    {
        parent->mNodePosition->second.mChildren->erase(child);
    }
}

shared_ptr<Node> NodeManager::getNodeFromDataBase(NodeHandle handle)
{
    assert(mMutex.owns_lock());

    if (!mTable)
    {
        assert(!mClient.loggedin());
        return nullptr;
    }

    shared_ptr<Node> node = nullptr;
    NodeSerialized nodeSerialized;
    if (mTable->getNode(handle, nodeSerialized))
    {
        node = getNodeFromNodeSerialized(nodeSerialized);
    }

    return node;
}

sharedNode_vector NodeManager::getRootNodesAndInshares()
{
    assert(mMutex.owns_lock());
    sharedNode_vector allRootNodes;

    allRootNodes = getRootNodes_internal();
    if (!mClient.loggedIntoFolder()) // logged into user's account: incoming shared folders
    {
        sharedNode_vector inshares = mClient.getInShares();
        allRootNodes.insert(allRootNodes.end(), inshares.begin(), inshares.end());
    }

    return allRootNodes;
}

sharedNode_vector NodeManager::processUnserializedNodes(const vector<pair<NodeHandle, NodeSerialized>>& nodesFromTable, CancelToken cancelFlag)
{
    assert(mMutex.owns_lock());

    sharedNode_vector nodes;

    for (const auto& nodeIt : nodesFromTable)
    {
        // Check pointer and value
        if (cancelFlag.isCancelled()) break;

        shared_ptr<Node> n = getNodeInRAM(nodeIt.first);
        if (!n)
        {
            n = getNodeFromNodeSerialized(nodeIt.second);
            if (!n)
            {
                nodes.clear();
                return nodes;
            }
        }

        nodes.push_back(n);
    }

    return nodes;
}

sharedNode_vector NodeManager::processUnserializedNodes(const std::vector<std::pair<NodeHandle, NodeSerialized> >& nodesFromTable, NodeHandle ancestorHandle, CancelToken cancelFlag)
{
    assert(mMutex.owns_lock());

    sharedNode_vector nodes;

    for (const auto& nodeIt : nodesFromTable)
    {
        // Check pointer and value
        if (cancelFlag.isCancelled()) break;

        std::shared_ptr<Node> n = getNodeInRAM(nodeIt.first);

        if (!ancestorHandle.isUndef())  // filter results by subtree (nodeHandle)
        {
            bool skip = n ? !n->isAncestor(ancestorHandle)
                          : !mTable->isAncestor(nodeIt.first, ancestorHandle, cancelFlag);

            if (skip) continue;
        }

        if (!n)
        {
            n = std::shared_ptr<Node> (getNodeFromNodeSerialized(nodeIt.second));
            if (!n)
            {
                nodes.clear();
                return nodes;
            }
        }

        nodes.push_back(std::move(n));
    }

    return nodes;
}

void NodeManager::putNodeInDb(Node* node) const
{
    if (!node)
    {
        return;
    }

    if (node->attrstring)
    {
        // Last attempt to decrypt the node before storing it.
        node->applykey();
        node->setattr();

        if (node->attrstring)
        {
            mNoKeyLogger.log(*node);
        }
    }

    // Always recompute mediats before DB write.
    // Covers: ctime-only changes (setattr not called),
    //         old cache migration (createNode bypasses setattr).
    node->updateMediaTs();

    mTable->put(node);
}

size_t NodeManager::nodeNotifySize() const
{
    LockGuard g(mMutex);
    return mNodeNotify.size();
}

bool NodeManager::FingerprintContainer::allFingerprintsAreLoaded(const FileFingerprint *fingerprint) const
{
    return mAllFingerprintsLoaded.find(*fingerprint) != mAllFingerprintsLoaded.end();
}

void NodeManager::FingerprintContainer::setAllFingerprintLoaded(const mega::FileFingerprint *fingerprint)
{
    mAllFingerprintsLoaded.insert(*fingerprint);
}

void NodeManager::FingerprintContainer::removeAllFingerprintLoaded(
    const FileFingerprint* fingerprint)
{
    mAllFingerprintsLoaded.erase(*fingerprint);
}

void NodeManager::FingerprintContainer::clear()
{
    fingerprintNoMtime_set::clear();
    mAllFingerprintsLoaded.clear();
}

void NodeManager::Rootnodes::clear()
{
    mRootNodes.clear();

    files.setUndef();
    rubbish.setUndef();
    vault.setUndef();
}

auto NodeManager::getChildrenWithName(CancelToken cancelToken,
                                      const std::string& name,
                                      NodeHandle parentHandle,
                                      std::int64_t maxCount) -> ErrorOr<sharedNode_list>
{
    // Convenience.
    using common::unexpected;

    // Caller's passed us a valid parent handle.
    if (!parentHandle.isUndef())
        return getChildrenWithName(cancelToken,
                                   std::unique_lock(mMutex),
                                   maxCount,
                                   name,
                                   parentHandle);

    // Caller passed us a bogus parent handle.
    return unexpected(API_ENOENT);
}

template<typename Lock>
auto NodeManager::getChildrenWithName(CancelToken cancelToken,
                                      [[maybe_unused]] Lock&& lock,
                                      std::int64_t maxCount,
                                      const std::string& name,
                                      NodeHandle parentHandle) -> ErrorOr<sharedNode_list>
{
    // Convenience.
    using common::unexpected;

    // Sanity: mutex should be acquired.
    assert(lock.mutex() == &mMutex);
    assert(lock.owns_lock());

    // Make sure our parent's in memory.
    auto parent = getNodeByHandle_internal(parentHandle);

    // Parent doesn't exist.
    if (!parent)
        return unexpected(API_ENOENT);

    // Try and get a list of each child of parent with name.
    auto pending = mTable->getChildrenWithName(cancelToken, maxCount, name, parentHandle);

    // Couldn't get a list of children with name.
    if (!pending)
        return unexpected(pending.error());

    // Simplifies the loop below.
    auto getNodeInMemory = [&](NodeHandle handle) -> std::shared_ptr<Node>
    {
        // Check if the node's partially in memory.
        auto i = mNodes.find(handle);

        // Node's not in memory at all.
        if (i == mNodes.end())
            return nullptr;

        // Return the node if it's in memory.
        return i->second.getNodeInRam(false);
    }; // getNodeInMemory

    // Keeps track of the children we've loaded.
    sharedNode_list children;

    // Bring each child in memory as needed.
    for (auto& [handle, blob]: *pending)
    {
        // Make sure we haven't been cancelled.
        if (cancelToken.isCancelled())
            return {};

        // Child's in memory.
        if (auto child = getNodeInMemory(handle))
        {
            // But is under another parent.
            if (child->parentHandle() != parentHandle)
                continue;

            // Add the child to our list.
            children.emplace_back(std::move(child));

            // Process the next child.
            continue;
        }

        // Try and deserialize the child.
        auto child = getNodeFromNodeSerialized(blob);

        // Couldn't deserialize the child.
        if (!child)
            return unexpected(API_EINTERNAL);

        // Add the child to our list.
        children.emplace_back(std::move(child));
    }

    // Return list of children to our caller.
    return children;
}

} // namespace
