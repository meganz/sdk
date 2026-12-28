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

#include "NodeManagerTestBase.h"
#include "utils.h"

#include <gtest/gtest.h>
#include <mega/base64.h>
#include <mega/command.h>
#include <mega/megaapp.h>
#include <mega/megaclient.h>
#include <mega/node.h>
#include <mega/sharenodekeys.h>
#include <mega/transfer.h>
#include <mega/treeproc.h>
#include <mega/types.h>
#include <mega/utils.h>

#include <iterator>
#include <megaapi.h>
#include <megaapi_impl.h>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

using namespace mega;

namespace
{

// A raw wire-form key as kept for an undecryptable / foreign node. The only
// property that matters is that its length matches neither a file key
// (FILENODEKEYLENGTH = 32) nor a folder key (FOLDERNODEKEYLENGTH = 16), so
// keyApplied() is always false and it must not be used as a fixed-length key.
const std::string kRawOverlongKey = "share:" + std::string(FILENODEKEYLENGTH, 'x');

// A raw key shorter than a valid node key, and shorter than the IV offset at byte
// SymmCipher::KEYLENGTH (16): keyApplied() is false, and reading the IV/MAC at byte
// offsets >= 16 would run past it.
const std::string kRawShortKey = std::string(SymmCipher::KEYLENGTH / 2, 'x');

const std::string kFileKey =
    std::string(FILENODEKEYLENGTH / 2, 'K') + std::string(FILENODEKEYLENGTH / 2, 'L');
const std::string kOtherFileKey =
    std::string(FILENODEKEYLENGTH / 2, 'O') + std::string(FILENODEKEYLENGTH / 2, 'P');

FileFingerprint makeFingerprint()
{
    FileFingerprint fp;
    fp.size = 4096;
    fp.mtime = 1700000000;
    fp.crc = {1, 2, 3, 4};
    fp.isvalid = true;
    return fp;
}

// CommandNodeKeyUpdate builds its request into the protected jsonWriter while
// running its constructor. This thin subclass exposes that built string so a test
// can assert whether a node was actually encoded into the "nk" array.
struct ProbeNodeKeyUpdate: CommandNodeKeyUpdate
{
    ProbeNodeKeyUpdate(MegaClient* c, handle_vector* v):
        CommandNodeKeyUpdate(c, v)
    {}

    const std::string& builtJson() const
    {
        return jsonWriter.getstring();
    }
};

class NodeKeyValidationTest: public mt::NodeManagerTest
{
protected:
    void SetUp() override
    {
        mt::NodeManagerTest::SetUp();

        // Add a root so the node manager can host child nodes.
        addNode(ROOTNODE, 1);
    }

    std::shared_ptr<Node> addFileWithFingerprint(handle h, const std::string& key)
    {
        auto node = addNode(FILENODE, h);
        static_cast<FileFingerprint&>(*node) = makeFingerprint();
        node->setKey(key);
        return node;
    }
};

TEST_F(NodeKeyValidationTest, KeyAppliedReflectsKeyLength)
{
    auto node = addNode(FILENODE, 10);

    // Normal node with a properly sized key.
    ASSERT_TRUE(node->keyApplied());

    // The raw wire-form key.
    node->setKey(kRawOverlongKey);
    ASSERT_GT(kRawOverlongKey.size(), static_cast<size_t>(FILENODEKEYLENGTH));
    EXPECT_FALSE(node->keyApplied());
}

TEST_F(NodeKeyValidationTest, ForeignKeyRewriteSkipsNodeWithUnappliedKey)
{
    auto node = addNode(FILENODE, 11);
    node->foreignkey = true;
    node->setKey(kRawOverlongKey);
    ASSERT_FALSE(node->keyApplied());

    client->nodekeyrewrite.clear();

    TreeProcForeignKeys proc;
    proc.proc(client.get(), node);

    EXPECT_TRUE(client->nodekeyrewrite.empty());
    EXPECT_TRUE(node->foreignkey);
}

// Verify the normal behavior for a file node.
TEST_F(NodeKeyValidationTest, ForeignKeyRewriteCollectsNodeWithAppliedKey)
{
    auto node = addNode(FILENODE, 12);
    node->foreignkey = true;
    ASSERT_TRUE(node->keyApplied());

    client->nodekeyrewrite.clear();

    TreeProcForeignKeys proc;
    proc.proc(client.get(), node);

    ASSERT_EQ(client->nodekeyrewrite.size(), 1u);
    EXPECT_EQ(client->nodekeyrewrite.front(), node->nodehandle);
    EXPECT_FALSE(node->foreignkey);
}

TEST_F(NodeKeyValidationTest, ForeignKeyRewriteSkipsFolderWithUnappliedKey)
{
    auto node = addNode(FOLDERNODE, 13);
    node->foreignkey = true;
    node->setKey(kRawOverlongKey);
    ASSERT_FALSE(node->keyApplied());

    client->nodekeyrewrite.clear();

    TreeProcForeignKeys proc;
    proc.proc(client.get(), node);

    EXPECT_TRUE(client->nodekeyrewrite.empty());
    EXPECT_TRUE(node->foreignkey);
}

// Verify the normal behavior for a folder node.
TEST_F(NodeKeyValidationTest, ForeignKeyRewriteCollectsFolderWithAppliedKey)
{
    auto node = addNode(FOLDERNODE, 14);
    node->foreignkey = true;
    ASSERT_TRUE(node->keyApplied());

    client->nodekeyrewrite.clear();

    TreeProcForeignKeys proc;
    proc.proc(client.get(), node);

    ASSERT_EQ(client->nodekeyrewrite.size(), 1u);
    EXPECT_EQ(client->nodekeyrewrite.front(), node->nodehandle);
    EXPECT_FALSE(node->foreignkey);
}

// Use a helper subclass to inspect the request that CommandNodeKeyUpdate builds:
// an applied-key node is encoded, an unapplied-key node is skipped.
TEST_F(NodeKeyValidationTest, CommandNodeKeyUpdateEncodesAppliedKeyAndSkipsUnapplied)
{
    const std::string masterKey(SymmCipher::KEYLENGTH, 'K');
    client->key.setkey(reinterpret_cast<const byte*>(masterKey.data()));

    auto applied = addNode(FILENODE, 30);
    applied->setKey(std::string(FILENODEKEYLENGTH / 2, 'A') +
                    std::string(FILENODEKEYLENGTH / 2, 'B'));
    ASSERT_TRUE(applied->keyApplied());

    auto unapplied = addNode(FILENODE, 31);
    unapplied->setKey(kRawOverlongKey);
    ASSERT_FALSE(unapplied->keyApplied());

    handle_vector appliedHandles{applied->nodehandle};
    handle_vector unappliedHandles{unapplied->nodehandle};
    handle_vector empty;

    const std::string appliedJson = ProbeNodeKeyUpdate(client.get(), &appliedHandles).builtJson();
    const std::string skippedJson = ProbeNodeKeyUpdate(client.get(), &unappliedHandles).builtJson();
    const std::string emptyJson = ProbeNodeKeyUpdate(client.get(), &empty).builtJson();

    // Applied key node is encoded.
    EXPECT_NE(appliedJson, emptyJson);

    // Unapplied key node is skipped.
    EXPECT_EQ(skippedJson, emptyJson);
}

// Direct read (pread) reads the CTR IV from key bytes [16,24) and, downstream,
// DirectReadNode dereferences the cipher. A node whose key is not applied must fail
// the read cleanly (API_EKEY) instead of reading past a short key / dereferencing a
// null cipher.
TEST_F(NodeKeyValidationTest, PreadOnUnappliedKeyFailsCleanly)
{
    auto node = addNode(FILENODE, 40);
    node->setKey(kRawShortKey);
    ASSERT_FALSE(node->keyApplied());

    bool called = false;
    error captured = API_OK;
    client->pread(node.get(),
                  0 /*offset*/,
                  1 /*count*/,
                  [&](DirectRead::CallbackParam& param)
                  {
                      if (auto* failure = std::get_if<DirectRead::Failure>(&param))
                      {
                          called = true;
                          captured = failure->e;
                      }
                  });

    EXPECT_TRUE(called);
    EXPECT_EQ(captured, API_EKEY);
}

// The meta-MAC helpers read the IV [16,24) and remote MAC [24,32) straight out of the
// key. A key that is not a full file key must be refused, not read past.
TEST_F(NodeKeyValidationTest, MetaMacHelpersRejectInvalidLengthKey)
{
    MacComparisonResult result = CompareLocalFileMetaMacWithNodeKey(nullptr,
                                                                    kRawShortKey,
                                                                    FILENODE,
                                                                    std::nullopt,
                                                                    CancelToken());
    // errorCode is the specific marker the guard sets (it defaults to 0/success);
    // areEqualMacs alone is too weak since it defaults to false.
    EXPECT_EQ(result.errorCode, API_EKEY);
    EXPECT_FALSE(result.areEqualMacs);

    auto [localMac, remoteMac] =
        genLocalAndRemoteMetaMac(nullptr, kRawShortKey, FILENODE, std::nullopt);
    EXPECT_EQ(localMac, INVALID_META_MAC);
    EXPECT_EQ(remoteMac, INVALID_META_MAC);
}

// MAC/fingerprint comparison must refuse a node whose key is not applied instead of
// reading the remote MAC past a short key.
TEST_F(NodeKeyValidationTest, CompareNodeMacRejectsUnappliedKey)
{
    auto node = addNode(FILENODE, 41);
    node->setKey(kRawShortKey);
    ASSERT_FALSE(node->keyApplied());

    FileFingerprint fp;
    EXPECT_EQ(CompareNodeWithProvidedMacAndFpExcludingMtime(node.get(), fp, 12345),
              NODE_COMP_EARGS);
}

// TreeProcCopy flags a file node whose key was not applied so the whole copy can be
// aborted, and does not flag a node with an applied key.
TEST_F(NodeKeyValidationTest, TreeProcCopyFlagsUnappliedKey)
{
    {
        auto node = addNode(FILENODE, 52);
        node->setKey(kRawShortKey);
        ASSERT_FALSE(node->keyApplied());

        TreeProcCopy tc;
        tc.nc = 1;
        tc.allocnodes();
        tc.proc(client.get(), node);
        EXPECT_TRUE(tc.unusableKey);
    }
    {
        auto node = addNode(FILENODE, 53);
        node->setKey(std::string(FILENODEKEYLENGTH / 2, 'A') +
                     std::string(FILENODEKEYLENGTH / 2, 'B'));
        ASSERT_TRUE(node->keyApplied());

        TreeProcCopy tc;
        tc.nc = 1;
        tc.allocnodes();
        tc.proc(client.get(), node);
        EXPECT_FALSE(tc.unusableKey);
    }
}

TEST_F(NodeKeyValidationTest, MegaTreeProcCopyFlagsUnappliedKey)
{
    const std::string emptyAttrs;

    {
        MegaNodePrivate badNode("f",
                                MegaNode::TYPE_FILE,
                                1,
                                0,
                                0,
                                60,
                                &kRawShortKey,
                                &emptyAttrs,
                                nullptr,
                                nullptr,
                                INVALID_HANDLE);
        ASSERT_NE(badNode.getNodeKey()->size(), static_cast<size_t>(FILENODEKEYLENGTH));

        MegaTreeProcCopy tc(client.get());
        tc.processMegaNode(&badNode);
        EXPECT_TRUE(tc.unusableKey);
    }
    {
        const std::string goodKey(FILENODEKEYLENGTH, 'K');
        MegaNodePrivate goodNode("f",
                                 MegaNode::TYPE_FILE,
                                 1,
                                 0,
                                 0,
                                 61,
                                 &goodKey,
                                 &emptyAttrs,
                                 nullptr,
                                 nullptr,
                                 INVALID_HANDLE);
        ASSERT_EQ(goodNode.getNodeKey()->size(), static_cast<size_t>(FILENODEKEYLENGTH));

        MegaTreeProcCopy tc(client.get());
        tc.processMegaNode(&goodNode);
        EXPECT_FALSE(tc.unusableKey);
        EXPECT_EQ(tc.nc, 1u);
    }
}

// ===================================================================
// a malicious API can drive a stack-buffer-overflow through
// ShareNodeKeys::add() with a special node (t > FOLDERNODE, e.g. VAULT) that
// carries a long, unapplied "k" string. The tests below pin down the guards
// that close that chain at readnode(), applykey() and ShareNodeKeys.
// ===================================================================

// A compound node key whose first subkey decodes to a foreign user handle, so
// applykey() bails out before any decryption, and whose total length matches
// neither a file key (32) nor a folder key (16). This is the shape of the
// server-controlled payload that would drive the overflow.
static std::string makeForeignOverlongKey()
{
    const byte foreign[MegaClient::USERHANDLE] = {1, 2, 3, 4, 5, 6, 7, 8};
    char b64[16];
    const size_t n = Base64::btoa(foreign, sizeof foreign, b64);
    std::string key(b64, n);
    key += ':';
    key += std::string(100, 'A'); // long garbage tail -> 112-byte key
    return key;
}

// Minimal Command used only to observe whether ShareNodeKeys emitted any "cr"
// data: get() writes into the protected jsonWriter only when it has keys.
struct ProbeCrCommand: Command
{
    bool procresult(Result, JSON&) override
    {
        return true;
    }

    bool emittedCr() const
    {
        return !jsonWriter.getstring().empty();
    }
};

// applykey() must NOT clear attrstring for a special node that still holds a
// non-empty, unapplied key. Clearing it unconditionally for type > FOLDERNODE
// would let the long key slip past ShareNodeKeys::add's attrstring guard.
TEST_F(NodeKeyValidationTest, ApplyKeyKeepsAttrstringForSpecialNodeWithKey)
{
    client->me = 0x999; // local user, different from the foreign handle in the key

    auto node = addNode(VAULTNODE, 70);
    node->attrstring.reset(new std::string("encrypted-attrs"));
    node->setKey(makeForeignOverlongKey());
    ASSERT_FALSE(node->keyApplied());
    ASSERT_GT(node->nodekeyUnchecked().size(), static_cast<size_t>(FILENODEKEYLENGTH));

    const bool applied = node->applykey();
    EXPECT_FALSE(applied);

    ASSERT_NE(node->attrstring, nullptr)
        << "attrstring was cleared for a special node that still holds an unapplied key";
    EXPECT_FALSE(node->keyApplied());
}

// A legit special/root node with an EMPTY key must still get its (empty)
// attrstring cleared, exactly as before. This is the normal fetchnodes and
// resume-from-cache case.
TEST_F(NodeKeyValidationTest, ApplyKeyClearsAttrstringForKeylessSpecialNode)
{
    auto node = addNode(RUBBISHNODE, 71);
    node->attrstring.reset(new std::string("")); // root nodes carry an empty attrstring
    ASSERT_TRUE(node->nodekeyUnchecked().empty());

    node->applykey();

    EXPECT_EQ(node->attrstring, nullptr)
        << "a keyless special node must still get its empty attrstring cleared";
}

// readnode() must reject a special node (t = 3) that carries a "k": root/special
// nodes never carry a node key, so one here is unexpected server data and the
// record is dropped instead of being created.
TEST_F(NodeKeyValidationTest, ReadnodeRejectsSpecialNodeCarryingKey)
{
    client->me = 0x999;

    const handle h = 0x0A0B0C0D0E0FULL;
    char hb[16];
    const std::string hb64(hb, static_cast<size_t>(Base64::btoa((const byte*)&h, 6, hb)));

    std::string payload =
        "[{\"h\":\"" + hb64 + "\",\"t\":3,\"k\":\"" + makeForeignOverlongKey() + "\"}]";

    JSON json;
    json.pos = payload.c_str();
    client->readnodes(&json, 0, PUTNODES_APP, nullptr, false, true);

    EXPECT_EQ(client->nodebyhandle(h), nullptr)
        << "a special node carrying a node key was accepted by readnode()";
}

// A keyless special node (a real root node) must still be accepted, and an
// unknown higher type without a key must stay tolerated (forward compatibility).
TEST_F(NodeKeyValidationTest, ReadnodeAcceptsKeylessSpecialNode)
{
    const handle h = 0x1A1B1C1D1E1FULL;
    char hb[16];
    const std::string hb64(hb, static_cast<size_t>(Base64::btoa((const byte*)&h, 6, hb)));

    const std::string payload = "[{\"h\":\"" + hb64 + "\",\"t\":3}]";

    JSON json;
    json.pos = payload.c_str();
    client->readnodes(&json, 0, PUTNODES_APP, nullptr, false, true);

    EXPECT_NE(client->nodebyhandle(h), nullptr)
        << "a legit keyless special (root) node was wrongly rejected by readnode()";
}

// Root nodes may come with an explicitly empty key ("k":""). getvalue() then
// returns a pointer to the closing quote, which is not an empty C string, so
// readnode() must decode the value before deciding the node carries a key.
TEST_F(NodeKeyValidationTest, ReadnodeAcceptsSpecialNodeWithEmptyKey)
{
    const handle h = 0x2A2B2C2D2E2FULL;
    char hb[16];
    const std::string hb64(hb, static_cast<size_t>(Base64::btoa((const byte*)&h, 6, hb)));

    const std::string payload = "[{\"h\":\"" + hb64 + "\",\"t\":3,\"a\":\"\",\"k\":\"\"}]";

    JSON json;
    json.pos = payload.c_str();
    client->readnodes(&json, 0, PUTNODES_APP, nullptr, false, true);

    auto node = client->nodebyhandle(h);
    ASSERT_NE(node, nullptr)
        << "a special (root) node with an empty \"k\" was wrongly rejected by readnode()";
    EXPECT_TRUE(node->nodekeyUnchecked().empty());
}

// ShareNodeKeys::add(Node) must never feed an unapplied/oversized key into its
// fixed 96/32-byte stack buffers. This exercises the real path used by
// TreeProcShareKeys: a node with a null attrstring but a raw, oversized key.
TEST_F(NodeKeyValidationTest, ShareNodeKeysRejectsUnappliedKey)
{
    client->me = 0x999;

    auto shareNode = addNode(FOLDERNODE, 80);
    const std::string shareKey(SymmCipher::KEYLENGTH, 'S');
    shareNode->sharekey.reset(new SymmCipher(reinterpret_cast<const byte*>(shareKey.data())));

    // The exact dangerous state the chain produces: special-typed node, null
    // attrstring, raw oversized key that keyApplied() rejects.
    auto victim = addNode(VAULTNODE, 81);
    victim->attrstring.reset(); // as applykey() would leave it on the unpatched code
    victim->setKey(makeForeignOverlongKey());
    ASSERT_EQ(victim->attrstring, nullptr);
    ASSERT_FALSE(victim->keyApplied());

    ShareNodeKeys snk;
    snk.add(victim, shareNode, /*includeParentChain=*/false);

    ProbeCrCommand probe;
    snk.get(&probe);
    EXPECT_FALSE(probe.emittedCr())
        << "ShareNodeKeys emitted a key for a node whose key was not applied";
}

// A node modified by this client whose attributes cannot be decrypted makes NodeManager queue a
// "NK" report (cs "clog" plus "log" event). At that point the node key is already decrypted, so
// the report must not carry it (nor the attribute blob, which the API already stores).
TEST_F(NodeKeyValidationTest, NoKeyReportDoesNotIncludeNodeKey)
{
    auto node = addNode(FILENODE, 14);
    ASSERT_TRUE(node->keyApplied()); // nodekeydata holds the decrypted key
    node->size = 1234;
    node->attrstring = std::make_unique<std::string>("undecryptable-attributes");
    node->changed.attrs = true;
    node->changed.modifiedByThisClient = true;

    ASSERT_FALSE(client->fetchingnodes);
    client->mNodeManager.notifyNode(node);

    // notifyNode queued the report commands. Serialize the next cs request (nothing is sent:
    // the unit test HttpIO is a stub and MegaClient::exec never runs).
    bool includesFetchingNodes = false;
    std::string idempotenceId;
    const std::string request =
        client->reqs.serverrequest(includesFetchingNodes, client.get(), idempotenceId);

    ASSERT_NE(request.find(R"("a":"clog")"), std::string::npos) << request;
    ASSERT_NE(request.find(R"("a":"log")"), std::string::npos) << request;

    const std::string keyB64 = Base64::btoa(node->nodekeyUnchecked());
    const std::string attrsB64 = Base64::btoa(*node->attrstring);
    EXPECT_EQ(request.find(keyB64), std::string::npos) << request;
    EXPECT_EQ(request.find(attrsB64), std::string::npos) << request;

    // Report payload: "<handle> <type> <size> <attrstring length> <changed flags>"
    const std::string reportPrefix = R"("t":"NK","d":")";
    size_t pos = request.find(reportPrefix);
    ASSERT_NE(pos, std::string::npos) << request;
    pos += reportPrefix.size();
    const std::string report = request.substr(pos, request.find('"', pos) - pos);

    std::istringstream reportStream(report);
    const std::vector<std::string> fields{std::istream_iterator<std::string>(reportStream),
                                          std::istream_iterator<std::string>()};
    ASSERT_EQ(fields.size(), 5u) << report;
    EXPECT_EQ(fields[0], std::string(Base64Str<MegaClient::NODEHANDLE>(node->nodehandle)));
    EXPECT_EQ(fields[1], std::to_string(FILENODE));
    EXPECT_EQ(fields[2], "1234");
    EXPECT_EQ(fields[3], std::to_string(node->attrstring->size()));
    EXPECT_EQ(fields[4], "2"); // only changed.attrs (bit 1) is set
}

TEST_F(NodeKeyValidationTest, MatchesKeyAndFingerprint_IdenticalKeyAndFingerprint)
{
    auto node = addFileWithFingerprint(90, kFileKey);
    EXPECT_TRUE(node->matchesKeyAndFingerprint(makeFingerprint(), kFileKey));
}

TEST_F(NodeKeyValidationTest, MatchesKeyAndFingerprint_RejectsDifferentKey)
{
    auto node = addFileWithFingerprint(91, kFileKey);
    EXPECT_FALSE(node->matchesKeyAndFingerprint(makeFingerprint(), kOtherFileKey));
}

TEST_F(NodeKeyValidationTest, MatchesKeyAndFingerprint_RejectsDifferentSampledBytes)
{
    auto node = addFileWithFingerprint(93, kFileKey);
    auto fp = makeFingerprint();
    fp.crc[2] ^= 1;
    EXPECT_FALSE(node->matchesKeyAndFingerprint(fp, kFileKey));
}

TEST_F(NodeKeyValidationTest, MatchesKeyAndFingerprint_RejectsDifferentSize)
{
    auto node = addFileWithFingerprint(94, kFileKey);
    auto fp = makeFingerprint();
    ++fp.size;
    EXPECT_FALSE(node->matchesKeyAndFingerprint(fp, kFileKey));
}

TEST_F(NodeKeyValidationTest, MatchesKeyAndFingerprint_RejectsInvalidFingerprint)
{
    auto node = addFileWithFingerprint(95, kFileKey);
    auto fp = makeFingerprint();
    fp.isvalid = false;
    EXPECT_FALSE(node->matchesKeyAndFingerprint(fp, kFileKey));

    node->isvalid = false;
    EXPECT_FALSE(node->matchesKeyAndFingerprint(makeFingerprint(), kFileKey));
}

TEST_F(NodeKeyValidationTest, MatchesKeyAndFingerprint_RejectsUnappliedExistingKey)
{
    auto node = addFileWithFingerprint(97, kRawOverlongKey);
    ASSERT_FALSE(node->keyApplied());
    EXPECT_FALSE(node->matchesKeyAndFingerprint(makeFingerprint(), kFileKey));
    EXPECT_FALSE(node->matchesKeyAndFingerprint(makeFingerprint(), kRawOverlongKey));
}

TEST_F(NodeKeyValidationTest, MatchesKeyAndFingerprint_RejectsZeroKey)
{
    const std::string zeroKey(FILENODEKEYLENGTH, '\0');
    auto node = addFileWithFingerprint(99, zeroKey);
    ASSERT_TRUE(node->hasZeroKey());
    EXPECT_FALSE(node->matchesKeyAndFingerprint(makeFingerprint(), zeroKey));
}

TEST_F(NodeKeyValidationTest, MatchesKeyAndFingerprint_RejectsFolder)
{
    auto node = addNode(FOLDERNODE, 98);
    static_cast<FileFingerprint&>(*node) = makeFingerprint();
    EXPECT_FALSE(node->matchesKeyAndFingerprint(makeFingerprint(), kFileKey));
}

} // anonymous namespace
