#include "mega/base64.h"
#include "mega/command.h"
#include "mega/db.h"
#include "mega/file.h"
#include "mega/megaapp.h"
#include "mega/megaclient.h"
#include "mega/share.h"
#include "mega/testhooks.h"
#include "mega/transfer.h"
#include "NodeManagerTestBase.h"
#include "sdk_test_utils.h"
#include "utils.h"

#include <gtest/gtest.h>

#include <filesystem>

using namespace mega;
using namespace sdk_test;

namespace
{
class MegaClientTest: public ::testing::Test
{
protected:
    void SetUp() override
    {
        app = std::make_shared<MegaApp>();
        client = mt::makeClient(*app);
    }

    void TearDown() override
    {
        client.reset();
        app.reset();
    }

    std::shared_ptr<MegaApp> app;
    std::shared_ptr<MegaClient> client;
    handle testHandle = 0x1234;

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    HttpReq* setPendingScResponse(const std::string& payload)
    {
        HttpReq* req = new HttpReq;
        req->in = payload;
        req->contentlength = (m_off_t)payload.size();

        globalMegaTestHooks.interceptSCRequest = [payload, req](std::unique_ptr<HttpReq>& pendingsc)
        {
            pendingsc.reset(req);

            globalMegaTestHooks.interceptSCRequest = nullptr;
        };

        return req;
    }

    void setTimedOutPendingScRequest(bool responseStarted)
    {
        HttpReq* req = setPendingScResponse(R"({"a":[{}]})");
        client->chooseScParsingMode();

        req->status = REQ_INFLIGHT;
        req->mResponseStarted = responseStarted;
        req->lastdata = Waiter::ds -
                        (responseStarted ? HttpIO::SCREQUESTTIMEOUT : HttpIO::HEARTBEATTIMEOUT) - 1;
    }
#endif
};

TEST_F(MegaClientTest, isValidLocalSyncRoot_OK)
{
    const fs::path dirPath = fs::current_path() / "megaclient_test_valid_local_sync_root";
    LocalTempDir tempDir(dirPath);
    LocalPath localPath = LocalPath::fromAbsolutePath(path_u8string(dirPath));
    const auto [err, sErr, sWarn] = client->isValidLocalSyncRoot(localPath, testHandle);
    EXPECT_EQ(err, API_OK);
    EXPECT_EQ(sErr, NO_SYNC_ERROR);
    EXPECT_EQ(sWarn, NO_SYNC_WARNING);
}

TEST_F(MegaClientTest, isValidLocalSyncRoot_NotAbsolutePath)
{
    const fs::path relPath = fs::path("relative") / "path" / "to" / "dir";
    LocalPath localPath = LocalPath::fromRelativePath(path_u8string(relPath));
    const auto [err, sErr, sWarn] = client->isValidLocalSyncRoot(localPath, testHandle);
    EXPECT_EQ(err, API_EARGS);
    EXPECT_EQ(sErr, NO_SYNC_ERROR);
    EXPECT_EQ(sWarn, NO_SYNC_WARNING);
}

TEST_F(MegaClientTest, isValidLocalSyncRoot_NonExistentPath)
{
    const fs::path dirPath = fs::current_path() / "megaclient_test_non_existent_path";
    LocalPath localPath = LocalPath::fromAbsolutePath(path_u8string(dirPath));
    const auto [err, sErr, sWarn] = client->isValidLocalSyncRoot(localPath, testHandle);
    EXPECT_EQ(err, API_ENOENT);
    EXPECT_EQ(sErr, LOCAL_PATH_UNAVAILABLE);
    EXPECT_EQ(sWarn, NO_SYNC_WARNING);
}

TEST_F(MegaClientTest, isValidLocalSyncRoot_NotAFolder)
{
    const fs::path filePath = fs::current_path() / "megaclient_test_not_a_folder.txt";
    LocalTempFile tempFile(filePath, "Temporary file content");
    LocalPath localPath = LocalPath::fromAbsolutePath(path_u8string(filePath));
    const auto [err, sErr, sWarn] = client->isValidLocalSyncRoot(localPath, testHandle);
    EXPECT_EQ(err, API_EACCESS);
    EXPECT_EQ(sErr, INVALID_LOCAL_TYPE);
    EXPECT_EQ(sWarn, NO_SYNC_WARNING);
}

TEST_F(MegaClientTest, setMaxConnectionsAndPersistRejectsZero)
{
    EXPECT_EQ(client->setmaxconnectionsandpersist(GET, uint8_t{0}), API_EARGS);
    EXPECT_EQ(client->setmaxconnectionsandpersist(uint8_t{0}), API_EARGS);
}

TEST(FormatReqstatOpcode, PrintableAndNonPrintable)
{
    // The opcode (first letter of the API command) is surfaced verbatim rather
    // than mapped to a description, since the command set is a moving target
    // (SDK-6296). Printable bytes are shown as a quoted character.
    EXPECT_EQ(MegaClient::formatReqstatOpcode('p'), "'p'");
    EXPECT_EQ(MegaClient::formatReqstatOpcode('d'), "'d'");
    EXPECT_EQ(MegaClient::formatReqstatOpcode('m'), "'m'");

    // Non-printable bytes fall back to hex.
    EXPECT_EQ(MegaClient::formatReqstatOpcode('\x01'), "0x01");
    EXPECT_EQ(MegaClient::formatReqstatOpcode('\xff'), "0xff");
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
TEST_F(MegaClientTest, chooseScParsingMode_EnableAndDisableStreaming)
{
    // Default: disabled
    ASSERT_FALSE(client->isStreamingEnabled());

    // Enable streaming
    HttpReq* pendingScHolder = setPendingScResponse(R"({"apm":0,"a":[{}]})");
    client->chooseScParsingMode();

    EXPECT_TRUE(client->isStreamingEnabled());
    EXPECT_TRUE(pendingScHolder->mChunked);

    // Disable streaming
    pendingScHolder = setPendingScResponse(R"({"apm":1,"a":[{}]})");
    client->chooseScParsingMode();

    EXPECT_FALSE(client->isStreamingEnabled());
    EXPECT_FALSE(pendingScHolder->mChunked);
}

TEST_F(MegaClientTest, chooseScParsingMode_EnableStreamingWhenNoApm)
{
    // Default: disabled
    ASSERT_FALSE(client->isStreamingEnabled());

    // Enable streaming
    HttpReq* pendingScHolder = setPendingScResponse(R"({"a":[{}]})");
    client->chooseScParsingMode();

    EXPECT_TRUE(client->isStreamingEnabled());
    EXPECT_TRUE(pendingScHolder->mChunked);
}

TEST_F(MegaClientTest, chooseScParsingMode_DoesNothingForNonStartPayload)
{
    // Default: disabled
    ASSERT_FALSE(client->isStreamingEnabled());

    // Enable streaming
    HttpReq* pendingScHolder = setPendingScResponse(R"(["a":[{}]])");
    client->chooseScParsingMode();

    // No change
    EXPECT_FALSE(client->isStreamingEnabled());
    EXPECT_FALSE(pendingScHolder->mChunked);
}

TEST_F(MegaClientTest, chooseScParsingMode_DoesNothingForShortPayload)
{
    // Default: disabled
    ASSERT_FALSE(client->isStreamingEnabled());

    // Enable streaming
    HttpReq* pendingScHolder = setPendingScResponse(R"({"apm":)");
    client->chooseScParsingMode();

    // No change
    EXPECT_FALSE(client->isStreamingEnabled());
    EXPECT_FALSE(pendingScHolder->mChunked);
}

TEST_F(MegaClientTest, handleScTimeoutInFlightState_PreResponseTimeoutIsRetryable)
{
    setTimedOutPendingScRequest(false);
    EXPECT_TRUE(client->handleScTimeoutInFlightState());

    setTimedOutPendingScRequest(false);
    EXPECT_TRUE(client->handleScTimeoutInFlightState())
        << "pre-response heartbeat timeouts must not leave the SC timeout latch set";
}

TEST_F(MegaClientTest, handleScTimeoutInFlightState_PostResponseTimeoutLatches)
{
    setTimedOutPendingScRequest(true);
    EXPECT_TRUE(client->handleScTimeoutInFlightState());

    setTimedOutPendingScRequest(true);
    EXPECT_FALSE(client->handleScTimeoutInFlightState())
        << "post-response timeouts must set the SC timeout latch to break an endless "
           "request loop (until the next REQ_SUCCESS clears it)";
}
#endif

// Reproduction: UAF in TransferList::nexttransfers when a transfer callback re-enters a
// transfers-list getter. file_removed() stands in for the app re-entering getTransfers():
// it tombstones the deque front and calls size() -> applyErase() frees the block the
// nexttransfers iterator points into. Run under ASan (-DENABLE_ASAN=ON);
class ReentrantCompactApp: public MegaApp
{
public:
    MegaClient* client = nullptr;
    bool done = false;

    void file_removed(File*, const Error&) override
    {
        if (done || !client)
        {
            return;
        }
        done = true;

        auto& dq = client->transferlist.transfers[GET];

        // Tombstone the front of the deque. This is the exact same call the SDK makes in
        // production: TransferList::removetransfer() -> transfers[type].erase(it)
        // (transfer.cpp), reached via Transfer::removeAndDeleteSelf() when a cancelled transfer
        // is cleaned up inside this very nexttransfers() loop. erase() only sets the erased flag
        // + bumps nErased; it does not modify the deque structure, so the iterator used here
        // stays valid until the size() below flushes it.
        std::size_t n = 0;
        for (auto i = dq.begin(/*canHandleErasedElements*/ true);
             i != dq.end(/*canHandleErasedElements*/ true) && n < 1000;
             ++i, ++n)
        {
            dq.erase(i);
        }

        // Trigger the compaction the way getTransfers()/getNumPendingDownloads() do.
        // applyErase() pop_front-frees the now-empty front blocks, invalidating the iterator
        // nexttransfers is currently holding.
        (void)dq.size();
    }
};

TEST(TransferListReentrancy, nexttransfers_UAF_when_getter_compacts_deque_in_callback)
{
    auto app = std::make_shared<ReentrantCompactApp>();
    auto client = mt::makeClient(*app);
    app->client = client.get();

    std::vector<Transfer*> transfers;
    std::vector<File*> files;

    // Enough transfers to span several libc++ deque blocks, so the pop_front compaction
    // actually frees the block the iterator points into (a single-block deque would only read
    // shifted-but-valid memory and might not fault under ASan).
    constexpr int kCount = 1024;
    for (int i = 0; i < kCount; ++i)
    {
        Transfer* t = new Transfer(client.get(), GET);
        transfers.push_back(t);
        client->transferlist.transfers[GET].push_back(t);

        // Every transfer keeps one non-cancelled file so it is never emptied, and therefore
        // never removeAndDeleteSelf()'d during the loop (which would delete it out from under
        // the teardown below). This isolates the iterator bug from the transfer-deletion path.
        File* keep = new File();
        keep->transfer = t;
        keep->file_it = t->files.insert(t->files.end(), keep);
        files.push_back(keep);
    }

    // The first transfer additionally carries a cancelled file, so removeCancelledTransferFiles()
    // removes it and fires file_removed() -> our stand-in for the app's re-entrant getTransfers().
    // Its surviving 'keep' file means t0 itself is not emptied.
    Transfer* t0 = transfers.front();
    File* cancelled = new File();
    cancelled->transfer = t0;
    cancelled->cancelToken = CancelToken(true); // cancelled
    cancelled->file_it = t0->files.insert(t0->files.begin(), cancelled); // processed first
    files.push_back(cancelled);

    std::function<bool(Transfer*)> cont = [](Transfer*)
    {
        return false;
    };
    std::function<bool(direction_t)> dirCont = [](direction_t)
    {
        return true;
    };
    TransferDbCommitter committer(client->tctable);

    // The nexttransfers iterates a copy of the pointers, so the compaction is
    // harmless and this returns normally.
    client->transferlist.nexttransfers(cont, dirCont, committer);

    // Clear the deque first so ~Transfer's removetransfer() is a no-op (transfers_it is already
    // end() from the ctor, slot is null, finished is false -> ~Transfer is otherwise safe).
    client->transferlist.transfers[GET].clear();
    for (Transfer* t: transfers)
    {
        delete t;
    }
    for (File* f: files)
    {
        delete f;
    }
}

// a writable link is backed by a share, and only folders get one. Asking the API for a
// writable link on a file makes it answer the 'l' command with an error code in the 'w' field,
// which used to be stored as if it were the auth key.
TEST_F(MegaClientTest, ExportNodeRejectsWritableLinkForFileNode)
{
    std::shared_ptr<Node> file = mt::makeNode(*client, FILENODE, NodeHandle().set6byte(42));

    bool completionCalled = false;
    auto completion = [&completionCalled](Error, handle, handle, std::string&&)
    {
        completionCalled = true;
    };

    EXPECT_EQ(API_EARGS, client->exportnode(file, 0, 0, true /*writable*/, false, 1, completion));
    EXPECT_FALSE(completionCalled);

    // the guard is limited to writable links: a plain export gets as far as the access check
    EXPECT_EQ(API_EACCESS, client->exportnode(file, 0, 0, false, false, 1, completion));
    EXPECT_FALSE(completionCalled);
}

// an auth key implies a writable link, so a file node must never keep one, no matter
// where it comes from (action packet, fetchnodes or a local DB written by an older build).
TEST_F(MegaClientTest, SetPublicLinkDiscardsAuthKeyOfFileNode)
{
    std::shared_ptr<Node> file = mt::makeNode(*client, FILENODE, NodeHandle().set6byte(43));
    file->setpubliclink(1, 2, 3, false, "-11");
    ASSERT_NE(nullptr, file->plink);
    EXPECT_TRUE(file->plink->mAuthKey.empty());

    // update of an existing link must not reintroduce it either
    file->setpubliclink(1, 2, 3, false, "someAuthKey");
    EXPECT_TRUE(file->plink->mAuthKey.empty());

    std::shared_ptr<Node> folder = mt::makeNode(*client, FOLDERNODE, NodeHandle().set6byte(44));
    folder->setpubliclink(1, 2, 3, false, "someAuthKey");
    ASSERT_NE(nullptr, folder->plink);
    EXPECT_EQ("someAuthKey", folder->plink->mAuthKey);
}

// The API answers a second "w":"1" on a link that already has a write key with an error code in
// 'w' ({"ph":P,"w":-2} in the response, "w":"-2" in the ph action packet). It is not a key: a
// folder keeps the key it has, a new link gets none, and the rest of the update still applies.
TEST_F(MegaClientTest, SetPublicLinkIgnoresApiErrorCodeAsFolderAuthKey)
{
    std::shared_ptr<Node> folder = mt::makeNode(*client, FOLDERNODE, NodeHandle().set6byte(45));
    folder->setpubliclink(1, 2, 0, false, "someAuthKey");

    folder->setpubliclink(1, 2, 3, false, "-2");
    ASSERT_NE(nullptr, folder->plink);
    EXPECT_EQ("someAuthKey", folder->plink->mAuthKey);
    EXPECT_EQ(3, folder->plink->ets);

    folder->setpubliclink(1, 2, 3, false, "-11");
    EXPECT_EQ("someAuthKey", folder->plink->mAuthKey);

    std::shared_ptr<Node> newFolder = mt::makeNode(*client, FOLDERNODE, NodeHandle().set6byte(46));
    newFolder->setpubliclink(1, 2, 3, false, "-2");
    ASSERT_NE(nullptr, newFolder->plink);
    EXPECT_TRUE(newFolder->plink->mAuthKey.empty());

    // a real key may start with '-' (base64url): it is still a key
    newFolder->setpubliclink(1, 2, 3, false, "-bcdEFGHijklMNOPqrstuv");
    EXPECT_EQ("-bcdEFGHijklMNOPqrstuv", newFolder->plink->mAuthKey);

    // no 'w' at all still clears the key: that is how the API reports a read-only link
    folder->setpubliclink(1, 2, 3, false, "");
    EXPECT_TRUE(folder->plink->mAuthKey.empty());
}

// A session can have no key for a folder link that is writable on the server: it drops an error
// code stored as the key. The cached-link check must then not take a read-only export as already
// done, or the link keeps its write access. The EXP share tells whether the link is writable.
TEST_F(MegaClientTest, ExportNodeChecksExportShareBeforeUsingCachedFolderLink)
{
    std::shared_ptr<Node> folder = mt::makeNode(*client, FOLDERNODE, NodeHandle().set6byte(47));
    folder->setpubliclink(1, 2, 0, false, "");
    folder->outshares.reset(new share_map());
    (*folder->outshares)[0].reset(new Share(nullptr, FULL, 0)); // EXP share of a writable link

    bool completionCalled = false;
    auto completion = [&completionCalled](Error, handle, handle, std::string&&)
    {
        completionCalled = true;
    };

    // not answered from the cached link: it gets as far as the access check
    EXPECT_EQ(API_EACCESS,
              client->exportnode(folder, 0, 0, false /*writable*/, false, 1, completion));
    EXPECT_FALSE(completionCalled);

    // and a key does not make a read-only link writable
    (*folder->outshares)[0]->access = RDONLY;
    folder->setpubliclink(1, 2, 0, false, "someAuthKey");
    EXPECT_EQ(API_EACCESS,
              client->exportnode(folder, 0, 0, true /*writable*/, false, 1, completion));
    EXPECT_FALSE(completionCalled);

    // when the key and the EXP share agree, the cached link answers
    folder->setpubliclink(1, 2, 0, false, "");
    EXPECT_EQ(API_OK, client->exportnode(folder, 0, 0, false /*writable*/, false, 1, completion));
    EXPECT_TRUE(completionCalled);
}

// CommandSetPH looks up the exported node in the node manager.
class CommandSetPHTest: public mt::NodeManagerTest
{
protected:
    void SetUp() override
    {
        mt::NodeManagerTest::SetUp();
        folder = addNode(FOLDERNODE, 2);
    }

    void TearDown() override
    {
        folder.reset();
        mt::NodeManagerTest::TearDown();
    }

    // Runs CommandSetPH for a writable export of 'node' ('folder' by default) on the reply object
    // of the "l" command, and returns the error passed to the completion.
    Error replyToWritableExport(const std::string& reply, Node* node = nullptr)
    {
        Error result = API_EINTERNAL;
        bool completionCalled = false;
        CommandSetPH command(client.get(),
                             node ? node : folder.get(),
                             0 /*del*/,
                             0 /*ets*/,
                             true /*writable*/,
                             false /*megaHosted*/,
                             1 /*tag*/,
                             [&result, &completionCalled](Error e, handle, handle, std::string&&)
                             {
                                 result = e;
                                 completionCalled = true;
                             });
        command.client = client.get();

        // The framework enters the reply object before calling procresult(CmdObject).
        JSON json;
        json.pos = reply.c_str();
        EXPECT_TRUE(json.enterobject());
        // Like the framework, a reply counts as parsed only if procresult() returns true and
        // leaves the position at the end of the object.
        EXPECT_TRUE(command.procresult(Command::Result(Command::CmdObject), json));
        EXPECT_TRUE(json.leaveobject());

        EXPECT_TRUE(completionCalled);
        return result;
    }

    std::string replyWithKey(const std::string& w) const
    {
        const std::string publicHandle{Base64Str<MegaClient::NODEHANDLE>(ph)};
        return R"({"ph":")" + publicHandle + R"(","w":)" + w + "}";
    }

    const handle ph = 0x123456;
    std::shared_ptr<Node> folder;
};

// When nothing in the link changes (same expiry, share already "r":2) the reply has seqtag 0 and
// no ph action packet is sent, so the write key in the reply is the only place it arrives. A
// session that has no key for the link (e.g. it dropped a stored error code) must take it from
// there.
TEST_F(CommandSetPHTest, StoresWriteKeyFromReply)
{
    folder->setpubliclink(ph, 1, 0, false, "");
    ASSERT_NE(nullptr, folder->plink);
    ASSERT_TRUE(folder->plink->mAuthKey.empty());

    EXPECT_EQ(API_OK, replyToWritableExport(replyWithKey(R"("someAuthKey")")));
    EXPECT_EQ("someAuthKey", folder->plink->mAuthKey);

    // like a change from an action packet, it is saved to the DB and reported to the app
    EXPECT_TRUE(folder->changed.publiclink);
    EXPECT_EQ(1u, client->mNodeManager.nodeNotifySize());
}

// An error code in the reply's 'w' is not a key: the stored key is kept.
TEST_F(CommandSetPHTest, IgnoresApiErrorCodeInReply)
{
    folder->setpubliclink(ph, 1, 0, false, "someAuthKey");
    EXPECT_EQ(API_OK, replyToWritableExport(replyWithKey("-2")));
    EXPECT_EQ("someAuthKey", folder->plink->mAuthKey);
}

// A writable export must report the write key. When the reply has an error code and this session
// has no key to keep, it has none to report, so the export fails instead of finishing with API_OK.
TEST_F(CommandSetPHTest, FailsWithoutWriteKey)
{
    folder->setpubliclink(ph, 1, 0, false, "");
    EXPECT_EQ(API_EKEY, replyToWritableExport(replyWithKey("-2")));
    EXPECT_TRUE(folder->plink->mAuthKey.empty());
}

// The reply is for a link the node no longer has (e.g. another session removed or replaced it in
// the meantime). The key in the reply is not stored on the node, so the export has no key to
// report and fails instead of finishing with API_OK.
TEST_F(CommandSetPHTest, FailsWhenNodeHasNoLinkForReply)
{
    ASSERT_EQ(nullptr, folder->plink);
    EXPECT_EQ(API_EKEY, replyToWritableExport(replyWithKey(R"("someAuthKey")")));
    EXPECT_EQ(nullptr, folder->plink);

    folder->setpubliclink(ph + 1, 1, 0, false, "otherAuthKey");
    EXPECT_EQ(API_EKEY, replyToWritableExport(replyWithKey(R"("someAuthKey")")));
    EXPECT_EQ("otherAuthKey", folder->plink->mAuthKey);
}

TEST_F(CommandSetPHTest, FailsWhenNodeIsGone)
{
    std::shared_ptr<Node> gone = mt::makeNode(*client, FOLDERNODE, NodeHandle().set6byte(3));
    EXPECT_EQ(API_ENOENT, replyToWritableExport(replyWithKey(R"("someAuthKey")"), gone.get()));
}

// The ph action packet and the ph elements of fetchnodes carry the error code as a string,
// "w":"-2", where the "l" reply has a number. Both parsers must keep the folder's key, and the rest
// of the element still applies.
class PublicLinkElementTest: public mt::NodeManagerTest
{
protected:
    void SetUp() override
    {
        mt::NodeManagerTest::SetUp();
        folder = addNode(FOLDERNODE, 2);
        folder->setpubliclink(ph, 1, 0, false, "someAuthKey");
    }

    void TearDown() override
    {
        folder.reset();
        mt::NodeManagerTest::TearDown();
    }

    // A ph element for 'folder' with a new expiry and the given JSON value for 'w'.
    std::string elementWithKey(const std::string& w) const
    {
        return R"({"h":")" + std::string{Base64Str<MegaClient::NODEHANDLE>(folder->nodehandle)} +
               R"(","ph":")" + std::string{Base64Str<MegaClient::NODEHANDLE>(ph)} + R"(","w":)" +
               w + R"(,"ets":5,"ts":1,"u":1})";
    }

    const handle ph = 0x123456;
    std::shared_ptr<Node> folder;
};

TEST_F(PublicLinkElementTest, ActionPacketIgnoresApiErrorCodeAsFolderAuthKey)
{
    const std::string packet = elementWithKey(R"("-2")");
    JSON json;
    json.pos = packet.c_str();
    ASSERT_TRUE(json.enterobject()); // the action packet dispatcher has entered the object
    client->sc_ph(json);

    ASSERT_NE(nullptr, folder->plink);
    EXPECT_EQ("someAuthKey", folder->plink->mAuthKey);
    EXPECT_EQ(5, folder->plink->ets);
}

TEST_F(PublicLinkElementTest, FetchnodesIgnoresApiErrorCodeAsFolderAuthKey)
{
    const std::string element = elementWithKey(R"("-2")");
    JSON json;
    json.pos = element.c_str();
    EXPECT_EQ(1, client->procphelement(&json));

    ASSERT_NE(nullptr, folder->plink);
    EXPECT_EQ("someAuthKey", folder->plink->mAuthKey);
    EXPECT_EQ(5, folder->plink->ets);
}

} // namespace
