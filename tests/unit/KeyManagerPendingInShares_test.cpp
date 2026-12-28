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

#include "DefaultedDbTable.h"
#include "utils.h"

#include <gtest/gtest.h>
#include <mega/megaapp.h>
#include <mega/megaclient.h>
#include <mega/node.h>
#include <mega/share.h>
#include <mega/types.h>

#include <cstring>
#include <memory>
#include <string>

using namespace mega;

namespace
{

constexpr handle kSenderHandle = 0x1111111111111111ULL;
constexpr handle kOtherHandle = 0x2222222222222222ULL;

// Any non-empty value works: these tests never reach the decryption of the key.
const std::string kEncryptedShareKey(SymmCipher::KEYLENGTH, 'E');

class KeyManagerPendingInSharesTest: public ::testing::Test
{
protected:
    void SetUp() override
    {
        // Pure in-memory node manager backed by a stub DB table.
        auto* table = new mt::DefaultedDbTable(mRng);
        client->sctable.reset(table);
        client->mNodeManager.setTable(table);

        mRoot = addNode(ROOTNODE, 1);
        mRubbish = addNode(RUBBISHNODE, 2);

        mSender = client->finduser(kSenderHandle, 1);
        mOther = client->finduser(kOtherHandle, 1);
        ASSERT_NE(mSender, nullptr);
        ASSERT_NE(mOther, nullptr);
    }

    void TearDown() override
    {
        // Nodes must not outlive the client
        mRoot.reset();
        mRubbish.reset();
        client.reset();
    }

    std::shared_ptr<Node> addNode(const nodetype_t type,
                                  const handle h,
                                  const std::shared_ptr<Node>& parent = nullptr)
    {
        auto node = mt::makeNode(*client, type, NodeHandle().set6byte(h), parent.get());

        NodeManager::MissingParentNodes missingParentNodes;
        client->mNodeManager.addNode(node, false, false, missingParentNodes);

        return node;
    }

    // Top level folder shared with us by 'sharer'
    std::shared_ptr<Node> addInShare(const handle h, User* sharer)
    {
        auto node = addNode(FOLDERNODE, h);
        node->inshare.reset(new Share(sharer, RDONLY, 0));
        return node;
    }

    bool addPendingInShare(const handle nodeHandle,
                           const handle sender,
                           const std::string& key = kEncryptedShareKey)
    {
        return client->mKeyManager.addPendingInShare(toNodeHandle(nodeHandle), sender, key);
    }

    bool isPending(const handle nodeHandle, const handle sender)
    {
        return client->mKeyManager.isUnverifiedInShare(nodeHandle, sender);
    }

    PrnGen mRng;
    MegaApp app;
    std::shared_ptr<MegaClient> client = mt::makeClient(app);
    std::shared_ptr<Node> mRoot;
    std::shared_ptr<Node> mRubbish;
    User* mSender = nullptr;
    User* mOther = nullptr;
};

using Binding = KeyManager::PendingInShareBinding;

TEST_F(KeyManagerPendingInSharesTest, BindingChecks)
{
    auto& km = client->mKeyManager;

    auto ownFolder = addNode(FOLDERNODE, 50, mRoot);
    addNode(FILENODE, 56, ownFolder);
    addNode(FILENODE, 57, mRubbish);
    auto shareRoot = addInShare(51, mSender);
    auto nested = addNode(FOLDERNODE, 52, shareRoot);
    addNode(FILENODE, 58, nested);
    auto orphan = addNode(FOLDERNODE, 53); // inshare not merged yet
    addNode(FILENODE, 59, orphan);
    addInShare(54, nullptr); // sharer not known yet
    auto innerShare = addNode(FOLDERNODE, 55, shareRoot); // nested inshare by another user
    innerShare->inshare.reset(new Share(mOther, RDONLY, 0));

    // Node not available (yet)
    EXPECT_EQ(km.checkPendingInShareBinding(99, kSenderHandle), Binding::UNKNOWN);
    // Own nodes (root, Rubbish Bin and anything below them) never receive keys from other users
    EXPECT_EQ(km.checkPendingInShareBinding(1, kSenderHandle), Binding::OWN_NODE);
    EXPECT_EQ(km.checkPendingInShareBinding(50, kSenderHandle), Binding::OWN_NODE);
    EXPECT_EQ(km.checkPendingInShareBinding(56, kSenderHandle), Binding::OWN_NODE);
    EXPECT_EQ(km.checkPendingInShareBinding(57, kSenderHandle), Binding::OWN_NODE);
    // Inshare root and nodes within it (nested shares), sent by the sharer
    EXPECT_EQ(km.checkPendingInShareBinding(51, kSenderHandle), Binding::VALID);
    EXPECT_EQ(km.checkPendingInShareBinding(52, kSenderHandle), Binding::VALID);
    EXPECT_EQ(km.checkPendingInShareBinding(58, kSenderHandle), Binding::VALID);
    // Sent by someone other than the sharer
    EXPECT_EQ(km.checkPendingInShareBinding(51, kOtherHandle), Binding::SENDER_MISMATCH);
    EXPECT_EQ(km.checkPendingInShareBinding(58, kOtherHandle), Binding::SENDER_MISMATCH);
    // The nearest inshare decides
    EXPECT_EQ(km.checkPendingInShareBinding(55, kOtherHandle), Binding::VALID);
    EXPECT_EQ(km.checkPendingInShareBinding(55, kSenderHandle), Binding::SENDER_MISMATCH);
    // Cannot be decided yet
    EXPECT_EQ(km.checkPendingInShareBinding(53, kSenderHandle), Binding::UNKNOWN);
    EXPECT_EQ(km.checkPendingInShareBinding(59, kSenderHandle), Binding::UNKNOWN);
    EXPECT_EQ(km.checkPendingInShareBinding(54, kSenderHandle), Binding::UNKNOWN);
}

TEST_F(KeyManagerPendingInSharesTest, AddPendingInShareChecksSender)
{
    const std::string otherKey(SymmCipher::KEYLENGTH, 'O');

    // Own node: discarded on arrival
    addNode(FOLDERNODE, 100, mRoot);
    EXPECT_FALSE(addPendingInShare(100, kSenderHandle));
    EXPECT_FALSE(isPending(100, kSenderHandle));

    // Node not available: stored and replaced by anyone, as before
    EXPECT_TRUE(addPendingInShare(101, kSenderHandle));
    EXPECT_TRUE(addPendingInShare(101, kOtherHandle));
    EXPECT_TRUE(isPending(101, kOtherHandle));
    EXPECT_FALSE(isPending(101, kSenderHandle));

    // Inshare from the sender: a key from another user does not replace the sharer's key
    addInShare(102, mSender);
    EXPECT_TRUE(addPendingInShare(102, kSenderHandle));
    EXPECT_FALSE(addPendingInShare(102, kOtherHandle, otherKey));
    EXPECT_TRUE(isPending(102, kSenderHandle));
    EXPECT_FALSE(isPending(102, kOtherHandle));

    // ...but the sharer always replaces a key from another user
    addInShare(103, mSender);
    EXPECT_TRUE(addPendingInShare(103, kOtherHandle, otherKey));
    EXPECT_TRUE(addPendingInShare(103, kSenderHandle));
    EXPECT_TRUE(isPending(103, kSenderHandle));
    EXPECT_FALSE(isPending(103, kOtherHandle));

    // ...and the sharer can resend its own key
    EXPECT_TRUE(addPendingInShare(103, kSenderHandle, otherKey));
    EXPECT_TRUE(isPending(103, kSenderHandle));

    // Non-sharer with no pending key for the node: stored (kept pending, never promoted)
    addInShare(104, mSender);
    EXPECT_TRUE(addPendingInShare(104, kOtherHandle));
    EXPECT_TRUE(isPending(104, kOtherHandle));
    // The non-sharer may replace its own entry
    EXPECT_TRUE(addPendingInShare(104, kOtherHandle, otherKey));
    EXPECT_TRUE(isPending(104, kOtherHandle));
}

TEST_F(KeyManagerPendingInSharesTest, PromoteDiscardsKeyForOwnNode)
{
    // Received before the node was known (or loaded from ^!keys)
    addPendingInShare(60, kSenderHandle);
    auto ownFolder = addNode(FOLDERNODE, 60, mRoot);

    EXPECT_TRUE(client->mKeyManager.promotePendingInShares());
    EXPECT_FALSE(isPending(60, kSenderHandle));
    EXPECT_TRUE(client->mKeyManager.getShareKey(60).empty());
    EXPECT_FALSE(ownFolder->sharekey);
}

TEST_F(KeyManagerPendingInSharesTest, PromoteSkipsButKeepsKeyFromNonSharer)
{
    auto shareRoot = addInShare(61, mOther);
    addPendingInShare(61, kSenderHandle);

    // Not applied, but kept pending (and no update of ^!keys is required)
    EXPECT_FALSE(client->mKeyManager.promotePendingInShares());
    EXPECT_TRUE(client->mKeyManager.getShareKey(61).empty());
    EXPECT_FALSE(shareRoot->sharekey);

    // Still pending, stored with the sender
    EXPECT_TRUE(isPending(61, kSenderHandle));
    // Apps query by the sharer of the inshare: not reported as unverified inshare
    EXPECT_FALSE(isPending(61, kOtherHandle));
}

TEST_F(KeyManagerPendingInSharesTest, PromoteKeepsKeyWhenNodeNotAvailable)
{
    addPendingInShare(62, kSenderHandle);
    addNode(FOLDERNODE, 63); // inshare not merged yet
    addPendingInShare(63, kSenderHandle);

    EXPECT_FALSE(client->mKeyManager.promotePendingInShares());
    EXPECT_TRUE(isPending(62, kSenderHandle));
    EXPECT_TRUE(isPending(63, kSenderHandle));
}

TEST_F(KeyManagerPendingInSharesTest, PromoteKeepsValidKeyFromUnverifiedSharer)
{
    // No authrings: the sharer's keys are not verified, so the key stays pending as before
    addInShare(64, mSender);
    addPendingInShare(64, kSenderHandle);

    EXPECT_FALSE(client->mKeyManager.promotePendingInShares());
    EXPECT_TRUE(isPending(64, kSenderHandle));
}

TEST_F(KeyManagerPendingInSharesTest, LoadShareKeysSkipsUnsharedOwnNode)
{
    const std::string shareKey(SymmCipher::KEYLENGTH, 'S');
    auto ownFolder = addNode(FOLDERNODE, 70, mRoot);
    client->mKeyManager.addShareKey(70, shareKey);

    client->mKeyManager.loadShareKeys();

    EXPECT_FALSE(ownFolder->sharekey);
    // The key itself is preserved in ^!keys
    EXPECT_EQ(client->mKeyManager.getShareKey(70), shareKey);
}

TEST_F(KeyManagerPendingInSharesTest, LoadShareKeysSetsKeyOfSharedOwnNode)
{
    const std::string shareKey(SymmCipher::KEYLENGTH, 'S');
    auto ownFolder = addNode(FOLDERNODE, 71, mRoot);
    // A folder link is an outshare without user
    ownFolder->outshares.reset(new share_map());
    (*ownFolder->outshares)[UNDEF].reset(new Share(nullptr, RDONLY, 0));
    ASSERT_TRUE(ownFolder->isShared());
    client->mKeyManager.addShareKey(71, shareKey);

    client->mKeyManager.loadShareKeys();

    ASSERT_TRUE(ownFolder->sharekey);
    EXPECT_EQ(0, memcmp(ownFolder->sharekey->key, shareKey.data(), SymmCipher::KEYLENGTH));
}

TEST_F(KeyManagerPendingInSharesTest, LoadShareKeysSetsKeyOfNodeSharedWithUser)
{
    const std::string shareKey(SymmCipher::KEYLENGTH, 'S');
    auto ownFolder = addNode(FOLDERNODE, 72, mRoot);
    ownFolder->outshares.reset(new share_map());
    (*ownFolder->outshares)[kOtherHandle].reset(new Share(mOther, FULL, 0));
    ASSERT_TRUE(ownFolder->isShared());
    client->mKeyManager.addShareKey(72, shareKey);

    client->mKeyManager.loadShareKeys();

    ASSERT_TRUE(ownFolder->sharekey);
    EXPECT_EQ(0, memcmp(ownFolder->sharekey->key, shareKey.data(), SymmCipher::KEYLENGTH));
}

TEST_F(KeyManagerPendingInSharesTest, LoadShareKeysSetsKeyOfNodeWithPendingOutShare)
{
    const std::string shareKey(SymmCipher::KEYLENGTH, 'S');
    auto ownFolder = addNode(FOLDERNODE, 73, mRoot);
    ownFolder->pendingshares.reset(new share_map());
    (*ownFolder->pendingshares)[0x5555].reset(new Share(nullptr, FULL, 0));
    ASSERT_TRUE(ownFolder->isShared());
    client->mKeyManager.addShareKey(73, shareKey);

    client->mKeyManager.loadShareKeys();

    ASSERT_TRUE(ownFolder->sharekey);
    EXPECT_EQ(0, memcmp(ownFolder->sharekey->key, shareKey.data(), SymmCipher::KEYLENGTH));
}

// An own folder whose key is in ^!keys but not set in the node (as loadShareKeys() leaves it when
// it is not shared) gets it from the KeyManager when an outshare arrives (readoutshares / s2)
TEST_F(KeyManagerPendingInSharesTest, MergeNewShareLoadsOutShareKeyFromKeyManager)
{
    const std::string shareKey(SymmCipher::KEYLENGTH, 'S');
    auto ownFolder = addNode(FOLDERNODE, 74, mRoot);
    client->mKeyManager.addShareKey(74, shareKey);
    client->mKeyManager.loadShareKeys();
    ASSERT_FALSE(ownFolder->sharekey);

    NewShare outbound(74, 1, kOtherHandle, FULL, 0, nullptr);
    client->mergenewshare(&outbound, false, true);

    ASSERT_TRUE(ownFolder->sharekey);
    EXPECT_EQ(0, memcmp(ownFolder->sharekey->key, shareKey.data(), SymmCipher::KEYLENGTH));
    ASSERT_TRUE(ownFolder->outshares);
    EXPECT_EQ(1u, ownFolder->outshares->count(kOtherHandle));
}

// mergenewshare() must not set an inbound share key on an own node, whatever its source
TEST_F(KeyManagerPendingInSharesTest, MergeNewShareRejectsInboundKeyOnOwnNode)
{
    const std::string shareKey(SymmCipher::KEYLENGTH, 'S');
    auto ownFolder = addNode(FOLDERNODE, 80, mRoot);

    NewShare inbound(80,
                     0,
                     UNDEF,
                     ACCESS_UNKNOWN,
                     0,
                     reinterpret_cast<const byte*>(shareKey.data()));
    client->mergenewshare(&inbound, false, true);

    EXPECT_FALSE(ownFolder->sharekey);
    EXPECT_FALSE(ownFolder->inshare);
}

// ...but an inbound key for a top-level folder (inshare root, share not merged yet, as when
// loaded from the local cache) and for a node within an inshare is still applied
TEST_F(KeyManagerPendingInSharesTest, MergeNewShareAppliesInboundKeyOnSharedNodes)
{
    const std::string shareKey(SymmCipher::KEYLENGTH, 'S');
    auto topLevel = addNode(FOLDERNODE, 81);
    auto shareRoot = addInShare(82, mSender);
    auto nested = addNode(FOLDERNODE, 83, shareRoot);

    for (const handle h: {handle(81), handle(83)})
    {
        NewShare inbound(h,
                         0,
                         UNDEF,
                         ACCESS_UNKNOWN,
                         0,
                         reinterpret_cast<const byte*>(shareKey.data()));
        client->mergenewshare(&inbound, false, true);
    }

    ASSERT_TRUE(topLevel->sharekey);
    EXPECT_EQ(0, memcmp(topLevel->sharekey->key, shareKey.data(), SymmCipher::KEYLENGTH));
    ASSERT_TRUE(nested->sharekey);
    EXPECT_EQ(0, memcmp(nested->sharekey->key, shareKey.data(), SymmCipher::KEYLENGTH));
}

// The existing symmetric check: an outbound key is not set on a node that is not ours
TEST_F(KeyManagerPendingInSharesTest, MergeNewShareRejectsOutboundKeyOnForeignNode)
{
    const std::string shareKey(SymmCipher::KEYLENGTH, 'S');
    auto shareRoot = addInShare(84, mSender);
    auto nested = addNode(FOLDERNODE, 85, shareRoot);

    NewShare outbound(85, 1, kOtherHandle, FULL, 0, reinterpret_cast<const byte*>(shareKey.data()));
    client->mergenewshare(&outbound, false, true);

    EXPECT_FALSE(nested->sharekey);
}

// Merging an inshare whose key is pending requests a promotion for the end of the batch of
// action packets; nothing is requested otherwise
TEST_F(KeyManagerPendingInSharesTest, MergeNewShareRequestsPromotionOfPendingKey)
{
    auto& km = client->mKeyManager;
    ASSERT_FALSE(km.takePendingInSharesPromotionRequest());

    auto mergeInShare = [this](const handle h, const handle sharer)
    {
        NewShare inbound(h, 0, sharer, RDONLY, 0, nullptr);
        client->mergenewshare(&inbound, false, true);
    };

    // Before statecurrent: handled by sc_pk() later, no request
    client->statecurrent = false;
    addNode(FOLDERNODE, 90);
    addPendingInShare(90, kSenderHandle);
    mergeInShare(90, kSenderHandle);
    EXPECT_FALSE(km.takePendingInSharesPromotionRequest());

    client->statecurrent = true;

    // No pending key for the merged inshare: no request
    addNode(FOLDERNODE, 91);
    mergeInShare(91, kSenderHandle);
    EXPECT_FALSE(km.takePendingInSharesPromotionRequest());

    // Pending key from another user than the sharer: no request
    addNode(FOLDERNODE, 92);
    addPendingInShare(92, kOtherHandle);
    mergeInShare(92, kSenderHandle);
    EXPECT_FALSE(km.takePendingInSharesPromotionRequest());

    // Pending key from the sharer: request (and it is cleared once taken)
    addNode(FOLDERNODE, 93);
    addPendingInShare(93, kSenderHandle);
    mergeInShare(93, kSenderHandle);
    EXPECT_TRUE(km.takePendingInSharesPromotionRequest());
    EXPECT_FALSE(km.takePendingInSharesPromotionRequest());

    client->statecurrent = false;
}

} // namespace
