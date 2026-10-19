/**
 * @file mega/nodemanager.h
 * @brief Client access engine core logic
 *
 * (c) 2013-2023 by Mega Limited, Auckland, New Zealand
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

#include <thread>
#ifndef NODEMANAGER_H
#define NODEMANAGER_H 1

#include "node.h"
#include "types.h"

#include <mega/common/error_or_forward.h>

#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>

namespace mega {

class DBTableNodes;
struct DirectChildCounts;
struct FileFingerprint;
class FingerprintContainer;
class MegaClient;
class NodeSerialized;

class NodeSearchFilter
{
public:
    static constexpr char TAG_DELIMITER = ',';

    enum class BoolFilter
    {
        disabled = 0,
        onlyTrue,
        onlyFalse,
    };

    enum class TextQueryJoiner
    {
        logicalAnd,
        logicalOr,
    };

    void byAncestors(std::vector<handle>&& ancs) { assert(ancs.size() == 3); mLocationHandles.swap(ancs); }
    void setIncludedShares(ShareType_t s) { mIncludedShares = s; }

    void byName(const std::string& name)
    {
        mNameFilter = name;
    }

    void byNodeType(nodetype_t nodeType)
    {
        assert(nodeType >= nodetype_t::TYPE_UNKNOWN && nodeType <= nodetype_t::FOLDERNODE);
        mNodeType = nodeType;
    }

    void byCategory(const MimeType_t category)
    {
        mMimeCategory = category;
    }

    void bySensitivity(BoolFilter boolFilter)
    {
        mExcludeSensitive = boolFilter;
    }

    void byFavourite(const BoolFilter byFav)
    {
        mFavouriteFilterOption = byFav;
    }

    void byLocationHandle(const handle location)
    {
        mLocationHandles = {location, UNDEF, UNDEF};
    }

    void byCreationTimeLowerLimitInSecs(int64_t creationLowerLimit)
    {
        mCreationLowerLimit = creationLowerLimit;
    }

    void byCreationTimeUpperLimitInSecs(int64_t creationUpperLimit)
    {
        mCreationUpperLimit = creationUpperLimit;
    }

    void byModificationTimeLowerLimitInSecs(int64_t modificationLowerLimit)
    {
        mModificationLowerLimit = modificationLowerLimit;
    }

    void byModificationTimeUpperLimitInSecs(int64_t modificationUpperLimit)
    {
        mModificationUpperLimit = modificationUpperLimit;
    }

    void byDescription(const std::string& description)
    {
        mDescriptionFilter = escapeWildCards(description);
    }

    void byTag(const std::string& tag)
    {
        mTagFilter = escapeWildCards(tag);
        mTagFilterContainsSeparator = mTagFilter.getText().find(TAG_DELIMITER) != std::string::npos;
    }

    void useAndForTextQuery(const bool useAnd)
    {
        mUseAndForTextQuery = useAnd;
    }

    const std::string& byName() const
    {
        return mNameFilter.getText();
    }
    nodetype_t byNodeType() const { return mNodeType; }
    MimeType_t byCategory() const { return mMimeCategory; }
    BoolFilter byFavourite() const { return mFavouriteFilterOption; }
    BoolFilter bySensitivity() const { return mExcludeSensitive; }

    // recursive look-ups (searchNodes)
    const std::vector<handle>& byAncestorHandles() const { return mLocationHandles; }
    // non-recursive look-ups (getChildren)
    handle byParentHandle() const { assert(!mLocationHandles.empty()); return mLocationHandles[0]; }

    // recursive look-ups (searchNodes): type of shares to be included when searching;
    // non-recursive look-ups (getChildren): ignored.
    ShareType_t includedShares() const { return mIncludedShares; }

    int64_t byCreationTimeLowerLimit() const { return mCreationLowerLimit; }
    int64_t byCreationTimeUpperLimit() const { return mCreationUpperLimit; }

    int64_t byModificationTimeLowerLimit() const { return mModificationLowerLimit; }

    int64_t byModificationTimeUpperLimit() const
    {
        return mModificationUpperLimit;
    }

    const std::string& byDescription() const
    {
        return mDescriptionFilter.getText();
    }

    const std::string& byTag() const
    {
        return mTagFilter.getText();
    }

    bool useAndForTextQuery() const
    {
        return mUseAndForTextQuery;
    }

    bool hasNodeType() const
    {
        return mNodeType != TYPE_UNKNOWN;
    }

    bool hasCreationTimeLimits() const
    {
        return mCreationLowerLimit || mCreationUpperLimit;
    }

    bool hasModificationTimeLimits() const
    {
        return mModificationLowerLimit || mModificationUpperLimit;
    }

    bool hasCategory() const
    {
        return mMimeCategory != MIME_TYPE_UNKNOWN;
    }

    bool hasName() const
    {
        return !mNameFilter.getText().empty();
    }

    bool hasDescription() const
    {
        return !mDescriptionFilter.getText().empty();
    }

    bool hasTag() const
    {
        return !mTagFilter.getText().empty();
    }

    bool hasFav() const
    {
        return mFavouriteFilterOption != BoolFilter::disabled;
    }

    bool hasSensitive() const
    {
        return mExcludeSensitive != BoolFilter::disabled;
    }

    bool isValidNodeType(const nodetype_t nodeType) const;
    bool isValidCreationTime(const int64_t time) const;
    bool isValidModificationTime(const int64_t time) const;
    bool isValidCategory(const MimeType_t category, const nodetype_t nodeType) const;
    bool isValidName(const uint8_t* testName) const;
    bool isValidDescription(const uint8_t* testDescription) const;
    bool isValidTagSequence(const uint8_t* tagSequence) const;
    bool isValidFav(const bool isNodeFav) const;
    bool isValidSensitivity(const bool isNodeSensitive) const;

    // true if a file of mimetype t belongs to category (exact match or ALL_DOCS/ALL_VISUAL_MEDIA)
    static bool categoryMatches(const MimeType_t category, const MimeType_t t);

private:
    TextPattern mNameFilter;
    nodetype_t mNodeType = TYPE_UNKNOWN;
    MimeType_t mMimeCategory = MIME_TYPE_UNKNOWN;
    BoolFilter mFavouriteFilterOption = BoolFilter::disabled;
    BoolFilter mExcludeSensitive = BoolFilter::disabled;
    std::vector<handle> mLocationHandles {UNDEF, UNDEF, UNDEF}; // always contain 3 items
    ShareType_t mIncludedShares = NO_SHARES;
    int64_t mCreationLowerLimit = 0;
    int64_t mCreationUpperLimit = 0;
    int64_t mModificationLowerLimit = 0;
    int64_t mModificationUpperLimit = 0;
    TextPattern mDescriptionFilter;
    TextPattern mTagFilter;
    bool mTagFilterContainsSeparator{false};
    bool mUseAndForTextQuery{true};

    static bool isDocType(const MimeType_t t);
    static bool isVisualMediaType(const MimeType_t t);
};

class NodeSearchPage
{
public:
    NodeSearchPage(size_t startingOffset, size_t size) : mOffset(startingOffset), mSize(size) {}
    const size_t& startingOffset() const { return mOffset; }
    const size_t& size() const { return mSize; }

private:
    size_t mOffset;
    size_t mSize;
};

struct NodeSearchLexicographicalOffset
{
    std::string mLastName;
    std::optional<handle> mLastHandle;
};

/**
 * @brief Cursor position for stable cursor-based pagination in listAllNodesByPage().
 *
 * Build this from the last Node returned in the previous page.
 * Which optional fields must be populated depends on the sort order:
 *   - ORDER_DEFAULT_ASC / ORDER_DEFAULT_DESC : only mLastName, mLastHandle needed
 *   - ORDER_SIZE_ASC    / ORDER_SIZE_DESC    : also mLastSize
 *   - ORDER_MODIFICATION_ASC / _DESC         : also mLastMtime
 *   - ORDER_LABEL_ASC / ORDER_LABEL_DESC     : also mLastLabel
 *   - ORDER_FAV_ASC   / ORDER_FAV_DESC       : also mLastFav
 *
 * Note on ORDER_FAV_ASC / ORDER_FAV_DESC:
 *   ORDER_FAV_ASC  – favourites appear FIRST  (SQL: ORDER BY fav DESC, name ASC)
 *   ORDER_FAV_DESC – favourites appear LAST   (SQL: ORDER BY fav ASC,  name ASC)
 */
struct NodeSearchCursorOffset
{
    std::string mLastName;
    handle mLastHandle = mega::UNDEF;

    std::optional<int64_t> mLastSize; ///< sizeVirtual for SIZE sorts
    std::optional<int64_t> mLastMtime; ///< mtime for MODIFICATION sorts
    std::optional<int> mLastLabel; ///< label value for LABEL_ASC / LABEL_DESC
    std::optional<int> mLastFav; ///< fav flag for FAV_ASC / FAV_DESC
    std::optional<int64_t> mLastMediaTs; ///< mediats for MEDIATS_ASC / MEDIATS_DESC
};

// Mirrors MegaNodeScopeFilter::LOCATION_CLOUD_DRIVE_AND_VAULT (== 1).
// A static_assert in megaapi_impl.cpp enforces the value match.
constexpr int kDefaultListAllLocationScope = 1;

// Mirrors MegaListAllNodesFilter::MAX_LOCATION_HANDLES (== 3).
// The DB layer uses this as the IN-list cap for filesRoots / excludeHandles.
// A static_assert in megaapi_impl.cpp enforces the value match.
constexpr size_t kListAllMaxLocationHandles = 3;

/**
 * @brief Filter inputs shared by listAllNodesByPage (paginated rows) and
 *        groupAllNodesByDate (section aggregates).
 *
 * Root selection (resolved at NodeManager, which owns rootnodes):
 *   - explicitAncestors non-empty → used verbatim as the root set.
 *   - explicitAncestors empty     → locationScope picks among rootnodes:
 *       LOCATION_CLOUD_DRIVE                    → {files}
 *       LOCATION_CLOUD_DRIVE_AND_VAULT          → {files, vault}  (default)
 *       LOCATION_CLOUD_DRIVE_VAULT_AND_RUBBISH  → {files, vault, rubbish}
 *
 * excludeHandles is applied independently: a node is dropped when any handle
 * in the list appears in its ancestor chain (inclusive of the node itself
 * and the matched root).
 *
 * explicitAncestors and excludeHandles are each capped at
 * kListAllMaxLocationHandles.
 */
struct ListAllFilterParams
{
    MimeType_t mimeType = MIME_TYPE_UNKNOWN;

    /// Optional gif/raw sub-filter within MIME_TYPE_PHOTO (FILE_SUBTYPE_NONE = no filter).
    FileSubType_t fileSubType = FILE_SUBTYPE_NONE;

    /// Optional favourite filter. FAVOURITE_FILTER_DISABLED = no filter.
    FavouriteFilter_t favouriteFilter = FAVOURITE_FILTER_DISABLED;

    int order = 0;
    bool excludeSensitive = false;

    /// byLocationHandles — empty means use locationScope.
    std::vector<NodeHandle> explicitAncestors;

    /// byExcludeLocationHandles — empty means disabled.
    std::vector<NodeHandle> excludeHandles;

    /// byLocation — only consulted when explicitAncestors is empty.
    /// Mirrors MegaNodeScopeFilter::LOCATION_*.
    int locationScope = kDefaultListAllLocationScope;
};

/// Granularity for MegaApi::groupAllNodesByDate. Values mirror
/// MegaGroupNodesByDateFilter::SECTION_GRANULARITY_* in megaapi.h
/// (static_asserts in megaapi_impl.cpp keep them in sync).
enum class DateSectionGranularity
{
    Day = 0,
    Month = 1,
    Year = 2,
    Max = Year,
};

/// Parsed timestamp-anchor selector; the SQL layer resolves the column and
/// scales seconds → column units at bind time. Only one bound is used,
/// picked by mOrder (ASC → mStartSeconds; DESC → mEndSeconds); the other is
/// kept for symmetry with MegaDateSection::getStartDate / getEndDate. mOrder
/// is independent of the page-level order used for ORDER BY.
struct TimestampAnchorFilter
{
    int mOrder = 0; ///< OrderByClause value; carries column AND direction
    int64_t mStartSeconds = 0; ///< inclusive lower bound, UTC epoch seconds
    int64_t mEndSeconds = 0; ///< exclusive upper bound, UTC epoch seconds
};

/// Filter + pagination state for listAllNodesByPage (cursor, page size,
/// optional date anchor).
struct ListAllNodesParams: ListAllFilterParams
{
    size_t maxElements = 0;
    std::optional<NodeSearchCursorOffset> cursor;

    /// Optional half-bounded timestamp filter. Bound direction follows the
    /// anchor's own order (see MegaListAllNodesFilter::byTimestampAnchor); the
    /// opposite side is left open so pages walk into adjacent sections.
    std::optional<TimestampAnchorFilter> timestampAnchor;
    int64_t offset = 0; // Rows to skip (offset-based windowing). Mutually exclusive with cursor.
};

/// Parameters for NodeManager::groupAllNodesByDate. Same filter/root logic as
/// ListAllNodesParams (shared base); adds `granularity` and `tzOffsetSeconds`. Callers must set a
/// timestamp `order`; the DB entry point rejects an unsupported one (incl. the
/// inherited default 0).
struct DateSectionParams: ListAllFilterParams
{
    DateSectionGranularity granularity = DateSectionGranularity::Month;
    int64_t tzOffsetSeconds = 0; ///< localTime = UTC + tzOffsetSeconds; 0 == UTC
};

/// One date bucket from NodeManager::groupAllNodesByDate. mStartDate (inclusive
/// lower bound) and mEndDate (exclusive upper bound = next bucket's start) are
/// finalized by the DB layer, so they are already set when the vector reaches
/// MegaApiImpl.
struct DateSection
{
    std::string mGroupId;
    int64_t mStartDate = 0; ///< UTC epoch seconds at the bucket lower bound (inclusive)
    int64_t mEndDate = 0; ///< UTC epoch seconds at the bucket upper bound (exclusive)
    int64_t mCount = 0;
};

/**
 * @brief The NodeManager class
 *
 * This class encapsulates the access to nodes. It hides the details to
 * access to the Node object: in case it's not loaded in RAM, it will
 * load it from the "nodes" DB table.
 *
 * The same DB file is used for the "statecache" and the "nodes" table, and
 * both tables need to follow the same domain for transactions: a commit is
 * triggered by the reception of a sequence-number in the actionpacket (scsn).
 */
class MEGA_API NodeManager
{
public:
    NodeManager(MegaClient& client);

    // set interface to access to "nodes" table
    void setTable(DBTableNodes *table);

    // set interface to access to "nodes" table to nullptr, it's called just after sctable.reset()
    void reset();

    // Take node ownership
    typedef map<NodeHandle,  set<std::shared_ptr<Node>>> MissingParentNodes;
    bool addNode(std::shared_ptr<Node> node, bool notify, bool isFetching, MissingParentNodes& missingParentNodes);
    bool updateNode(Node* node);
    // removeNode() --> it's done through notifypurge()

    // Which of node's children have the specified name?
    auto getChildrenWithName(CancelToken cancelToken,
                             const std::string& name,
                             NodeHandle parentHandle,
                             std::int64_t maxCount = -1) -> common::ErrorOr<sharedNode_list>;

    // if node is not available in memory, it's loaded from DB
    std::shared_ptr<Node> getNodeByHandle(NodeHandle handle);

    // read children from DB and load them in memory
    sharedNode_list getChildren(const Node* parent, CancelToken cancelToken = CancelToken());

    sharedNode_vector getChildren(const NodeSearchFilter& filter, int order, CancelToken cancelFlag, const NodeSearchPage& page);

    // get up to "maxcount" nodes, not older than "since", ordered by creation time
    // Note: nodes are read from DB and loaded in memory
    sharedNode_vector getRecentNodes(unsigned maxcount,
                                     m_time_t since,
                                     bool excludeSensitives = false);

    sharedNode_vector searchNodes(const NodeSearchFilter& filter, int order, CancelToken cancelFlag, const NodeSearchPage& page);

    sharedNode_vector listChildNodesLexicographically(
        const handle parenthandle,
        CancelToken cancelFlag,
        const size_t maxElements,
        const std::optional<NodeSearchLexicographicalOffset>& offset);

    sharedNode_vector listChildNodesLexicographically_internal(
        const handle parentHandle,
        CancelToken cancelFlag,
        const size_t maxElements,
        const std::optional<NodeSearchLexicographicalOffset>& offset);

    /**
     * @brief List one page of nodes for listAllNodesByPage.
     *
     * Flat query over the nodes table; results are restricted to the
     * caller-chosen root set via an EXISTS up-walk (no subtree traversal).
     * Versions are always excluded. Cursor-based pagination guarantees no
     * items are skipped when nodes are deleted between pages.
     *
     * Filter semantics — mime, order, cursor, sensitivity, root selection
     * from explicitAncestors / locationScope, and excludeHandles — are
     * documented on ListAllNodesParams. UNDEF rootnodes (e.g. Vault not
     * provisioned) are skipped during root resolution.
     *
     * @return Matching nodes for this page; empty on DB error, empty
     *         result, no valid root resolved (e.g. rootnodes not yet
     *         populated), or end of pagination.
     */
    sharedNode_vector listAllNodesByPage(const ListAllNodesParams& params, CancelToken cancelFlag);

    /// Resolves roots, then aggregates matching nodes into date buckets.
    /// See DBTableNodes::groupAllNodesByDate.
    std::vector<DateSection> groupAllNodesByDate(const DateSectionParams& params,
                                                 CancelToken cancelFlag);

    /*
     * @brief
     * Get all node tags below a specified node.
     *
     * @param cancelToken
     * A token that can be used to terminate the query's execution prematurely.
     *
     * @param handles
     * A set of handles specifying which nodes we want to list tags below.
     *
     * If undefined, the query will list tags below all root nodes.
     *
     * @param pattern
     * An optional pattern that can be used to filter which tags we list.
     *
     * @returns
     * std::nullopt on failure.
     * std::set<std::string> on success.
     */
    auto getNodeTagsBelow(CancelToken cancelToken,
                          const std::set<NodeHandle>& handles,
                          const std::string& pattern = {}) -> std::optional<std::set<std::string>>;

    /**
     * @brief Retrieves all nodes matching the specified file fingerprint.
     * @param excludeMtime If true, ignores `mtime` when comparing fingerprints.
     * @return A vector of shared pointers to matching `Node` objects.
     */
    sharedNode_vector getNodesByFingerprint(const FileFingerprint& fingerprint,
                                            const bool excludeMtime = false);
    sharedNode_vector getNodesByOrigFingerprint(const std::string& fingerprint, Node *parent);
    std::shared_ptr<Node> getNodeByFingerprint(FileFingerprint &fingerprint);

    // Return a first level child node whose name matches with 'name'
    // Valid values for nodeType: FILENODE, FOLDERNODE
    // Note: if not found among children loaded in RAM (and not all children are loaded), it will search in DB
    // Hint: ensure all children are loaded if this method is called for all children of a folder
    std::shared_ptr<Node> childNodeByNameType(const Node *parent, const std::string& name, nodetype_t nodeType);

    // Returns ROOTNODE, INCOMINGNODE, RUBBISHNODE (In case of logged into folder link returns only ROOTNODE)
    // Load from DB if it's necessary
    sharedNode_vector getRootNodes();

    sharedNode_vector getNodesWithInShares(); // both, top-level and nested ones
    sharedNode_vector getNodesWithOutShares();
    sharedNode_vector getNodesWithPendingOutShares();
    sharedNode_vector getNodesWithLinks();

    std::vector<NodeHandle> getFavouritesNodeHandles(NodeHandle node, uint32_t count);
    size_t getNumberOfChildrenFromNode(NodeHandle parentHandle);

    // Returns the number of children nodes of specific node type with a query to DB
    // Valid types are FILENODE and FOLDERNODE
    size_t getNumberOfChildrenByType(NodeHandle parentHandle, nodetype_t nodeType);

    bool getDirectChildCounts(NodeHandle parentHandle,
                              bool excludeSensitive,
                              bool queryMimeTypeNum,
                              DirectChildCounts& counts);

    // true if 'node' is a child node of 'ancestor', false otherwise.
    bool isAncestor(NodeHandle nodehandle, NodeHandle ancestor, CancelToken cancelFlag);

    // Clean 'changed' flag from all nodes
    void removeChanges();

    // Remove all nodes from all caches
    void cleanNodes();

    // Use blob received as parameter to generate a node
    // Used to generate nodes from old cache
    std::shared_ptr<Node> getNodeFromBlob(const string* nodeSerialized);

    // attempt to apply received keys to decrypt node's keys
    void applyKeys();

    void addNodePendingApplykey(std::shared_ptr<Node> node);

    // add node to the notification queue
    void notifyNode(std::shared_ptr<Node> node, sharedNode_vector* nodesToReport = nullptr);

    // for consistently notifying when updating node counters
    void setNodeCounter(std::shared_ptr<Node> n, const NodeCounter &counter, bool notify, sharedNode_vector* nodesToReport);

    // process notified/changed nodes from 'mNodeNotify': dump changes to DB
    void notifyPurge();

    size_t nodeNotifySize() const;

    // Returns if cache has been loaded
    bool hasCacheLoaded();

    // Load rootnodes (ROOTNODE, INCOMING, RUBBISH), its first-level children
    // and root of incoming shares. Return true if success, false if error
    bool loadNodes();

    // Returns total of nodes in the account (cloud+inbox+rubbish AND inshares), including versions
    uint64_t getNodeCount();

    // return the counter for all root nodes (cloud+inbox+rubbish)
    NodeCounter getCounterOfRootNodes();

    // update the counter of 'n' when its parent is updated (from 'oldParent' to 'n.parent')
    void updateCounter(std::shared_ptr<Node> n, std::shared_ptr<Node> oldParent);

    // true if 'h' is a rootnode: cloud, inbox or rubbish bin
    bool isRootNode(NodeHandle h) const;

    // Set values to mClient.rootnodes for ROOTNODE, INBOX and RUBBISH
    bool setrootnode(std::shared_ptr<Node> node);

    // Add fingerprint to mFingerprint. If node isn't going to keep in RAM
    // node isn't added
    FingerprintPosition insertFingerprint(Node* node);
    // Remove fingerprint from mFingerprint
    void removeFingerprint(Node* node, bool unloadNode = false);
    FingerprintPosition invalidFingerprintPos();
    std::list<std::shared_ptr<Node>>::const_iterator invalidCacheLRUPos() const;

    // Node has received last updates and it's ready to store in DB
    void saveNodeInDb(Node *node);

    // write all nodes into DB (used for migration from legacy to NOD DB schema)
    void dumpNodes();

    // This method only can be used in Megacli for testing purposes
    uint64_t getNumberNodesInRam() const;

    // Return number of nodes have had a successful applykey()
    long long getNumNodesKeyApplied() const;

    // Add new relationship between parent and child
    void addChild(NodeHandle parent, NodeHandle child, Node *node);
    // remove relationship between parent and child
    void removeChild(Node *parent, NodeHandle child);

    // Returns the number of versions for a node (including the current version)
    int getNumVersions(NodeHandle nodeHandle);

    NodeHandle getRootNodeFiles() const;
    NodeHandle getRootNodeVault() const;
    NodeHandle getRootNodeRubbish() const;
    void setRootNodeFiles(NodeHandle h);
    void setRootNodeVault(NodeHandle h);
    void setRootNodeRubbish(NodeHandle h);

    // In case of orphans send an event
    void checkOrphanNodes(MissingParentNodes& nodesWithMissingParent);

    // This method is called when initial fetch nodes is finished
    // Initialize node counters and create indexes at DB
    void initCompleted();
    // Drop indexes used for search funtionalities
    // These indexes aren't required in some apps (S4)
    void dropSearchDBIndexes();
    void dropLexicographicDBIndexes();

    std::shared_ptr<Node> getNodeFromNodeManagerNode(NodeManagerNode& nodeManagerNode);

    void insertNodeCacheLRU(std::shared_ptr<Node> node);

    void increaseNumNodesInRam();
    void decreaseNumNodesInRam();

    void increaseNumNodesAppliedKey();
    void decreaseNumNodesAppliedKey();

    uint64_t getCacheLRUMaxSize() const;
    void setCacheLRUMaxSize(uint64_t cacheLRUMaxSize);

    uint64_t getNumNodesAtCacheLRU() const;

    // true when the filesystem has been initialized
    // i.e., when nodes have been fully loaded from a fetchnodes or from cache
    bool ready();

    bool isFromRootNodeType(const Node& node) const;

    void removeNodePendingApplyKeys(const Node* node);

    void setChildScanDbThreshold(size_t threshold);

    size_t getChildScanDbThreshold() const;

private:
    // Resolves params to its non-UNDEF root handles (up to 3): explicitAncestors
    // verbatim when set, otherwise the rootnodes picked by locationScope (Cloud;
    // +Vault if >= 1; +Rubbish if >= 2). Empty result means "no valid root
    // resolvable" — caller must reject. Takes the base so both listAllNodesByPage
    // and groupAllNodesByDate share this resolver.
    std::vector<NodeHandle> resolveListAllRoots(const ListAllFilterParams& params) const;

    class NoKeyLogger
    {
    public:
        void log(const Node& node) const;

    private:
        // How many no key nodes has been counted for logging
        mutable std::atomic_int mCount{1};
    };

    MegaClient& mClient;

#if defined(DEBUG)
    using MutexType = CheckableMutex<std::recursive_mutex>;
#else // DEBUG
    using MutexType = std::recursive_mutex;
#endif // ! DEBUG

    using LockGuard = std::lock_guard<MutexType>;

    mutable MutexType mMutex;

    // interface to handle accesses to "nodes" table
    DBTableNodes* mTable = nullptr;

    // logger with rate limitting for no key
    static NoKeyLogger mNoKeyLogger;

    // root nodes (files, vault, rubbish)
    struct Rootnodes
    {
        NodeHandle files;
        NodeHandle vault;
        NodeHandle rubbish;
        std::map<nodetype_t, std::shared_ptr<Node> > mRootNodes;

        // minimum expected number of root nodes (min num of root nodes may vary depending on
        // client type i.e password manager)
        static constexpr uint8_t MIN_NUM_ROOT_NODES{3};
        // returns true if the 'h' provided matches any of the rootnodes.
        // (when logged into folder links, the handle of the folder is set to 'files')
        bool isRootNode(NodeHandle h) const { return (h == files || h == vault || h == rubbish); }
        void clear();
    } rootnodes;

    class FingerprintContainer: public fingerprintNoMtime_set
    {
    public:
        bool allFingerprintsAreLoaded(const FileFingerprint *fingerprint) const;
        void setAllFingerprintLoaded(const FileFingerprint *fingerprint);
        void removeAllFingerprintLoaded(const FileFingerprint *fingerprint);
        void clear();

    private:
        // it stores all FileFingerprint that have been looked up in DB, so it
        // avoid the DB query for future lookups (includes non-existing (yet) fingerprints)
        std::set<FileFingerprint, FileFingerprintCmpNoMtime> mAllFingerprintsLoaded;
    };

    // Stores nodes that have been loaded in RAM from DB (not necessarily all of them)
    std::map<NodeHandle, NodeManagerNode> mNodes;

    // If the number of children of a node is greater than this threshold, skip the RAM scan
    size_t mChildScanDbThreshold{3000};

    uint64_t mCacheLRUMaxSize = std::numeric_limits<uint64_t>::max();
    std::list<std::shared_ptr<Node> > mCacheLRU;

    std::atomic<uint64_t> mNodesInRam;

    // nodes that have changed and are pending to notify to app and dump to DB
    sharedNode_vector mNodeNotify;

    // Stores nodes pending key application
    std::unordered_map<handle, std::weak_ptr<Node>> mNodePendingApplyKeys;

    // tracks how many nodes have had a successful applykey()
    std::atomic<long long> mAppliedKeyNodeCount{0};

    shared_ptr<Node> getNodeInRAM(NodeHandle handle);
    void saveNodeInRAM(std::shared_ptr<Node> node, bool isRootnode, MissingParentNodes& missingParentNodes);    // takes ownership

    sharedNode_vector getNodesWithSharesOrLink_internal(ShareType_t shareType);

    enum OperationType
    {
        INCREASE = 0,
        DECREASE,
    };

    // Update a node counter for 'origin' and its subtree (recursively)
    // If operationType is INCREASE, nc is added, in other case is decreased (ie. upon deletion)
    void updateTreeCounter(std::shared_ptr<Node> origin, NodeCounter nc, OperationType operation, sharedNode_vector* nodesToReport);

    // returns nullptr if there are unserialization errors. Also triggers a full reload (fetchnodes)
    shared_ptr<Node> getNodeFromNodeSerialized(const NodeSerialized& nodeSerialized);

    // reads from DB and loads the node in memory
    shared_ptr<Node> unserializeNode(const string*, bool fromOldCache);

    // returns the counter for the specified node, calculating it recursively and accessing to DB if it's neccesary
    NodeCounter calculateNodeCounter(const NodeHandle &nodehandle, nodetype_t parentType, std::shared_ptr<Node> node, bool isInRubbish);

    // Container storing FileFingerprint* (Node* in practice) ordered by fingerprint
    FingerprintContainer mFingerPrintsNoMtime;

    // Return a node from Data base, node shouldn't be in RAM previously
    shared_ptr<Node> getNodeFromDataBase(NodeHandle handle);

    // Returns root nodes without nested in-shares
    sharedNode_vector getRootNodesAndInshares();

    // Process unserialized nodes read from DB
    // Avoid loading nodes whose ancestor is not ancestorHandle. If ancestorHandle is undef load all nodes
    // If a valid cancelFlag is passed and takes true value, this method returns without complete operation
    // If a valid object is passed, it must be kept alive until this method returns.
    sharedNode_vector processUnserializedNodes(const std::vector<std::pair<NodeHandle, NodeSerialized>>& nodesFromTable, NodeHandle ancestorHandle = NodeHandle(), CancelToken cancelFlag = CancelToken());

    sharedNode_vector searchNodes_internal(const NodeSearchFilter& filter,
                                           int order,
                                           CancelToken cancelFlag,
                                           const NodeSearchPage& page);
    sharedNode_vector processUnserializedNodes(const std::vector<std::pair<NodeHandle, NodeSerialized>>& nodesFromTable, CancelToken cancelFlag);
    sharedNode_vector getChildren_internal(const NodeSearchFilter& filter, int order, CancelToken cancelFlag, const NodeSearchPage& page);
    sharedNode_vector getRecentNodes_internal(const NodeSearchPage& page, m_time_t since);

    // node temporary in memory, which will be removed upon write to DB
    std::shared_ptr<Node> mNodeToWriteInDb;

    // Stores (or updates) the node in the DB. It also tries to decrypt it for the last time before storing it.
    void putNodeInDb(Node* node) const;

    // true when the NodeManager has been inicialized and contains a valid filesystem
    bool mInitialized = false;

    // flag that determines if null root nodes error has already been reported
    bool mNullRootNodesReported{false};

    // These are all the "internal" versions of the public interfaces.
    // This is to avoid confusion where public functions used to call other public functions
    // but that introudces confusion about where the mutex gets locked.
    // Now the public interfaces lock the mutex once, and call these internal functions
    // which have all the original code in them.
    // Internal functions only call other internal fucntions, and that keeps things simple
    // We would use a non-recursive mutex for more precise control, and to make sure we can unlock
    // it when we need to make callbacks to the app.
    // It's quite a verbose approach, but at least simple, easy to understand, and easy to get right.
    void setTable_internal(DBTableNodes *table);
    void reset_internal();
    bool addNode_internal(std::shared_ptr<Node> node, bool notify, bool isFetching, MissingParentNodes& missingParentNodes);
    bool updateNode_internal(Node* node);

    template<typename Lock>
    auto getChildrenWithName(CancelToken cancelToken,
                             Lock&& lock,
                             std::int64_t maxCount,
                             const std::string& name,
                             NodeHandle parentHandle) -> common::ErrorOr<sharedNode_list>;

    /**
     * @brief Manages null root nodes error server event (just once in NodeManager lifetime)
     * This method sends an event to stats server and prints a log error to inform about this
     * scenario.
     */
    void reportNullRootNodes(const size_t rootNodesSize);

    std::shared_ptr<Node> getNodeByHandle_internal(NodeHandle handle);
    sharedNode_list getChildren_internal(const Node* parent,
                                         CancelToken cancelToken = CancelToken());

    sharedNode_vector getNodesByFingerprint_internal(const FileFingerprint& fingerprint,
                                                     const bool excludeMtime);
    sharedNode_vector getNodesByOrigFingerprint_internal(const std::string& fingerprint, Node *parent);
    std::shared_ptr<Node> getNodeByFingerprint_internal(FileFingerprint &fingerprint);
    std::shared_ptr<Node> childNodeByNameType_internal(const Node *parent, const std::string& name, nodetype_t nodeType);
    std::shared_ptr<Node> childNodeByNameTypeInNotifyQueue(const Node* parent,
                                                           const std::string& name,
                                                           nodetype_t nodeType) const;
    sharedNode_vector getRootNodes_internal();

    std::vector<NodeHandle> getFavouritesNodeHandles_internal(NodeHandle node, uint32_t count);
    size_t getNumberOfChildrenFromNode_internal(NodeHandle parentHandle);
    size_t getNumberOfChildrenByType_internal(NodeHandle parentHandle, nodetype_t nodeType);
    bool isAncestor_internal(NodeHandle nodehandle, NodeHandle ancestor, CancelToken cancelFlag);
    void removeChanges_internal();
    void cleanNodes_internal();
    std::shared_ptr<Node> getNodeFromBlob_internal(const string* nodeSerialized);
    void applyKeys_internal();
    void notifyNode_internal(std::shared_ptr<Node> node, sharedNode_vector* nodesToReport);
    bool loadNodes_internal();
    uint64_t getNodeCount_internal();
    NodeCounter getCounterOfRootNodes_internal();
    void updateCounter_internal(std::shared_ptr<Node> n, std::shared_ptr<Node> oldParent);
    bool setrootnode_internal(std::shared_ptr<Node> node);
    FingerprintPosition insertFingerprint_internal(Node* node);
    void removeFingerprint_internal(Node* node, bool unloadNode);
    void saveNodeInDb_internal(Node *node);
    void dumpNodes_internal();
    void addChild_internal(NodeHandle parent, NodeHandle child, Node *node);
    void removeChild_internal(Node *parent, NodeHandle child);
    void setRootNodeFiles_internal(NodeHandle h);
    void setRootNodeVault_internal(NodeHandle h);
    void setRootNodeRubbish_internal(NodeHandle h);
    void initCompleted_internal();
    void insertNodeCacheLRU_internal(std::shared_ptr<Node> node);
    void unLoadNodeFromCacheLRU();
    void removeNodeCacheLRU_internal(Node* node);
    void removeNodePendingApplyKeys_internal(const Node* node);
};

} // namespace

#endif
