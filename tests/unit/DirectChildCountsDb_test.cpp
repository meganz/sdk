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

#include "stdfs.h"
#include "utils.h"

#include <gtest/gtest.h>

#include <mega.h>

#ifdef USE_SQLITE

namespace fs = std::filesystem;
using namespace mega;

namespace
{
const nameid kNameId = AttrMap::string2nameid("n");
const nameid kSenId = AttrMap::string2nameid("sen");

uint64_t byMime(const DirectChildCounts& c, MimeType_t t)
{
    return c.filesByMimetype[static_cast<uint64_t>(t)];
}

class DirectChildCountsDb: public ::testing::Test
{
protected:
    mega::MegaApp mApp;
    NodeManager::MissingParentNodes mMissingParentNodes;
    std::shared_ptr<MegaClient> mClient;
    fs::path mTestDir;
    uint64_t mNextHandle = 1;
    NodeHandle mRootHandle;
    NodeHandle mParentHandle;

    void SetUp() override
    {
        mTestDir = fs::current_path() / "direct_child_counts_test";
        fs::remove_all(mTestDir);
        fs::create_directories(mTestDir);

        auto* dbAccess = new SqliteDbAccess(LocalPath::fromAbsolutePath(path_u8string(mTestDir)));
        mClient = mt::makeClient(mApp, dbAccess);
        mClient->sid =
            "AWA5YAbtb4JO-y2zWxmKZpSe5-6XM7CTEkA-3Nv7J4byQUpOazdfSC1ZUFlS-kah76gPKUEkTF9g7MeE";
        mClient->opensctable();

        mRootHandle = addNode(ROOTNODE, NodeHandle(), "ROOT");
        mParentHandle = addNode(FOLDERNODE, mRootHandle, "Parent");
    }

    void TearDown() override
    {
        mClient.reset();
        fs::remove_all(mTestDir);
    }

    NodeHandle
        addNode(nodetype_t type, NodeHandle parent, const std::string& name, bool sensitive = false)
    {
        auto parentNode =
            parent.isUndef() ? nullptr : mClient->mNodeManager.getNodeByHandle(parent);

        const NodeHandle h = NodeHandle().set6byte(mNextHandle++);
        auto node = mt::makeNode(*mClient, type, h, parentNode.get());
        node->attrs.map[kNameId] = name;
        if (sensitive)
            node->attrs.map[kSenId] = "1";

        mClient->mNodeManager.addNode(node, false, true, mMissingParentNodes);
        mClient->mNodeManager.saveNodeInDb(node.get());

        return h;
    }

    void seedMixedChildren()
    {
        addNode(FILENODE, mParentHandle, "a.jpg");
        addNode(FILENODE, mParentHandle, "b.png");
        addNode(FILENODE, mParentHandle, "c.mp4");
        addNode(FILENODE, mParentHandle, "d.pdf");
        addNode(FILENODE, mParentHandle, "e.aac");
        addNode(FILENODE, mParentHandle, "f.zip");
        addNode(FILENODE, mParentHandle, "g.docx");
        addNode(FILENODE, mParentHandle, "h.pptx");
        addNode(FILENODE, mParentHandle, "i.xlsx");
        addNode(FILENODE, mParentHandle, "j.exe");
        addNode(FILENODE, mParentHandle, "k.json");
        addNode(FILENODE, mParentHandle, "README");
        addNode(FOLDERNODE, mParentHandle, "Sub");
        addNode(FOLDERNODE, mParentHandle, "Holiday.jpg");
    }

    DirectChildCounts query(NodeHandle parent, bool excludeSensitive, bool queryMimeTypeNum)
    {
        DirectChildCounts counts;
        EXPECT_TRUE(mClient->mNodeManager.getDirectChildCounts(parent,
                                                               excludeSensitive,
                                                               queryMimeTypeNum,
                                                               counts));
        return counts;
    }

    bool indexExists(const std::string& name)
    {
        for (const auto& e: fs::directory_iterator(mTestDir))
        {
            if (!e.is_regular_file() || e.path().extension() != ".db" ||
                path_u8string(e.path().stem()).ends_with("_prefs"))
                continue;

            sqlite3* db = nullptr;
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> guard{nullptr, &sqlite3_close};
            if (sqlite3_open_v2(path_u8string(e.path()).c_str(),
                                &db,
                                SQLITE_OPEN_READONLY,
                                nullptr) != SQLITE_OK)
            {
                sqlite3_close(db);
                return false;
            }

            guard.reset(db);

            sqlite3_stmt* stmt = nullptr;
            bool found = false;
            if (sqlite3_prepare_v2(db,
                                   "SELECT 1 FROM sqlite_master WHERE type = 'index' AND name = ?1",
                                   -1,
                                   &stmt,
                                   nullptr) == SQLITE_OK &&
                sqlite3_bind_text(stmt, 1, name.c_str(), -1, nullptr) == SQLITE_OK)
            {
                found = sqlite3_step(stmt) == SQLITE_ROW;
            }

            sqlite3_finalize(stmt);
            return found;
        }

        return false;
    }
};
}

TEST_F(DirectChildCountsDb, ByMimeTypeCountsFilesPerMimetypeAndFolders)
{
    seedMixedChildren();

    const auto c = query(mParentHandle, false, true);
    EXPECT_EQ(c.folders, 2u);
    EXPECT_EQ(c.files, 12u);

    EXPECT_EQ(byMime(c, MIME_TYPE_PHOTO), 2u);
    EXPECT_EQ(byMime(c, MIME_TYPE_VIDEO), 1u);
    EXPECT_EQ(byMime(c, MIME_TYPE_PDF), 1u);
    EXPECT_EQ(byMime(c, MIME_TYPE_ARCHIVE), 1u);
    EXPECT_EQ(byMime(c, MIME_TYPE_OTHERS), 1u);
    EXPECT_EQ(byMime(c, MIME_TYPE_AUDIO), 1u);
    EXPECT_EQ(byMime(c, MIME_TYPE_DOCUMENT), 1u);
    EXPECT_EQ(byMime(c, MIME_TYPE_PRESENTATION), 1u);
    EXPECT_EQ(byMime(c, MIME_TYPE_SPREADSHEET), 1u);
    EXPECT_EQ(byMime(c, MIME_TYPE_PROGRAM), 1u);
    EXPECT_EQ(byMime(c, MIME_TYPE_MISC), 1u);
    EXPECT_EQ(byMime(c, MIME_TYPE_UNKNOWN), 0u);
    // aggregates are computed in MegaFolderChildInfoPrivate, never stored per row
    EXPECT_EQ(byMime(c, MIME_TYPE_ALL_DOCS), 0u);
    EXPECT_EQ(byMime(c, MIME_TYPE_ALL_VISUAL_MEDIA), 0u);
}

TEST_F(DirectChildCountsDb, ByTypeShortcutCountsFilesAndFoldersOnly)
{
    seedMixedChildren();
    const auto c = query(mParentHandle, false, false);

    EXPECT_EQ(c.folders, 2u);
    EXPECT_EQ(c.files, 12u);

    for (const auto n: c.filesByMimetype)
        EXPECT_EQ(n, 0);
}

TEST_F(DirectChildCountsDb, ExcludeSensitiveSkipsMarkedChildren)
{
    seedMixedChildren();
    addNode(FILENODE, mParentHandle, "secret.jpg", true);
    addNode(FOLDERNODE, mParentHandle, "SecretFolder", true);

    const auto all = query(mParentHandle, false, false);
    EXPECT_EQ(all.folders, 3u);
    EXPECT_EQ(all.files, 13u);

    const auto byType = query(mParentHandle, true, false);
    EXPECT_EQ(byType.folders, 2u);
    EXPECT_EQ(byType.files, 12u);

    const auto byMimeType = query(mParentHandle, true, true);
    EXPECT_EQ(byMimeType.folders, 2u);
    EXPECT_EQ(byMimeType.files, 12u);
    EXPECT_EQ(byMime(byMimeType, MIME_TYPE_PHOTO), 2u);

    const auto allByMimetype = query(mParentHandle, false, true);
    EXPECT_EQ(byMime(allByMimetype, MIME_TYPE_PHOTO), 3u);
}

TEST_F(DirectChildCountsDb, CountsDirectChildrenOnly)
{
    const NodeHandle sub = addNode(FOLDERNODE, mParentHandle, "Sub");
    addNode(FILENODE, mParentHandle, "top.jpg");
    addNode(FILENODE, sub, "nested.jpg");
    addNode(FOLDERNODE, sub, "NestedFolder");

    for (const bool queryMimeTypeNum: {false, true})
    {
        const auto c = query(mParentHandle, false, queryMimeTypeNum);
        EXPECT_EQ(c.folders, 1u);
        EXPECT_EQ(c.files, 1u);
    }
}

TEST_F(DirectChildCountsDb, CountsIndexFollowsSearchIndexesFlag)
{
    auto* table = dynamic_cast<SqliteAccountState*>(mClient->sctable.get());
    ASSERT_NE(table, nullptr);

    table->commit();

    table->createIndexes(false, false);
    EXPECT_FALSE(indexExists("parenttypemimetypeidx"));

    table->createIndexes(true, false);
    EXPECT_TRUE(indexExists("parenttypemimetypeidx"));

    table->dropSearchDBIndexes();
    EXPECT_FALSE(indexExists("parenttypemimetypeidx"));
}

#endif
