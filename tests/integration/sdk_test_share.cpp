#include "sdk_test_share.h"

#include "mega/user_attribute.h"
#include "megaapi_impl.h"

#include <gmock/gmock.h>

#include <chrono>
#include <thread>

class SdkTestShareOrder: public SdkTestShare
{
protected:
    class HandleUserPair
    {
    public:
        HandleUserPair(MegaHandle handle, const std::string& user, int64_t timestamp = 0):
            mHandle(handle),
            mUser(user),
            mTimestamp(timestamp)
        {}

    private:
        MegaHandle mHandle;

        std::string mUser;

        int64_t mTimestamp; // only for trace purpose

        friend bool operator==(const HandleUserPair& lhs, const HandleUserPair& rhs)
        {
            return lhs.mHandle == rhs.mHandle && lhs.mUser == rhs.mUser;
        }

        friend void PrintTo(const HandleUserPair& handleUserPair, std::ostream* os)
        {
            *os << "{" << toNodeHandle(handleUserPair.mHandle) << ", " << handleUserPair.mUser
                << ", " << handleUserPair.mTimestamp << "}";
        }
    };

    std::vector<HandleUserPair> toHandleUserPair(MegaShareList* shareList);

    bool waitForOutShare(MegaApi& api, unsigned expectedNum);
};

void SdkTestShare::createShareAtoB(MegaNode* node,
                                   const Party& partyA,
                                   const Party& partyB,
                                   int accessType)
{
    assert(partyA.apiIndex < mApi.size());
    assert(partyB.apiIndex < mApi.size());

    // convinience
    auto& apiA = mApi[partyA.apiIndex];
    auto& apiB = mApi[partyB.apiIndex];
    apiA.nodeUpdated = apiB.nodeUpdated = false;
    apiA.mOnNodesUpdateCompletion = createOnNodesUpdateLambda(node->getHandle(),
                                                              MegaNode::CHANGE_TYPE_OUTSHARE,
                                                              apiA.nodeUpdated);
    apiB.mOnNodesUpdateCompletion = createOnNodesUpdateLambda(node->getHandle(),
                                                              MegaNode::CHANGE_TYPE_INSHARE,
                                                              apiB.nodeUpdated);
    ASSERT_NO_FATAL_FAILURE(shareFolder(node, apiB.email.c_str(), accessType, partyA.apiIndex));

    if (partyA.wait)
    {
        ASSERT_TRUE(waitForResponse(&apiA.nodeUpdated))
            << "Node update not received after " << maxTimeout << " seconds";
    }

    if (partyB.wait)
    {
        ASSERT_TRUE(waitForResponse(&apiB.nodeUpdated))
            << "Node update not received after " << maxTimeout << " seconds";
    }

    resetOnNodeUpdateCompletionCBs();
    apiA.nodeUpdated = apiB.nodeUpdated = false;
}

void SdkTestShare::createShareAtoB(MegaNode* node, bool waitForA, bool waitForB, int accessType)
{
    createShareAtoB(node, {0, waitForA}, {1, waitForB}, accessType);
}

void SdkTestShare::removeShareAtoB(MegaNode* node, unsigned apiIndexA, unsigned apiIndexB)
{
    assert(apiIndexA < mApi.size());
    assert(apiIndexB < mApi.size());

    mApi[apiIndexA].mOnNodesUpdateCompletion =
        createOnNodesUpdateLambda(node->getHandle(),
                                  MegaNode::CHANGE_TYPE_OUTSHARE,
                                  mApi[apiIndexA].nodeUpdated);
    mApi[apiIndexB].mOnNodesUpdateCompletion =
        createOnNodesUpdateLambda(node->getHandle(),
                                  MegaNode::CHANGE_TYPE_REMOVED,
                                  mApi[apiIndexB].nodeUpdated);
    ASSERT_NO_FATAL_FAILURE(
        shareFolder(node, mApi[apiIndexB].email.c_str(), MegaShare::ACCESS_UNKNOWN, apiIndexA));
    ASSERT_TRUE(waitForResponse(&mApi[apiIndexA].nodeUpdated))
        << "Node update not received after " << maxTimeout << " seconds";
    ASSERT_TRUE(waitForResponse(&mApi[apiIndexB].nodeUpdated))
        << "Node update not received after " << maxTimeout << " seconds";
    resetOnNodeUpdateCompletionCBs();
    mApi[apiIndexA].nodeUpdated = mApi[apiIndexB].nodeUpdated = false;
}

void SdkTestShare::removeShareAtoB(MegaNode* node)
{
    removeShareAtoB(node, 0, 1);
}

void SdkTestShare::resetCredentialsIfContactFound(const unsigned i, const unsigned j)
{
    std::unique_ptr<MegaUser> c1(mApi[i].megaApi->getContact(mApi[j].email.c_str()));
    std::unique_ptr<MegaUser> c2(mApi[j].megaApi->getContact(mApi[i].email.c_str()));
    if (!c1 || !c2)
    {
        return;
    }
    ASSERT_NO_FATAL_FAILURE(resetCredential(i, j));
}

void SdkTestShare::resetCredential(unsigned apiIndexA, unsigned apiIndexB)
{
    if (areCredentialsVerified(apiIndexA, mApi[apiIndexB].email))
    {
        ASSERT_NO_FATAL_FAILURE(resetCredentials(apiIndexA, mApi[apiIndexB].email));
        ASSERT_FALSE(areCredentialsVerified(apiIndexA, mApi[apiIndexB].email));
    }
    if (areCredentialsVerified(apiIndexB, mApi[apiIndexA].email))
    {
        ASSERT_NO_FATAL_FAILURE(resetCredentials(apiIndexB, mApi[apiIndexA].email));
        ASSERT_FALSE(areCredentialsVerified(apiIndexB, mApi[apiIndexA].email));
    }
}

void SdkTestShare::verifyContactCredentials(unsigned apiIndexA, unsigned apiIndexB)
{
    if (!areCredentialsVerified(apiIndexA, mApi[apiIndexB].email))
    {
        ASSERT_NO_FATAL_FAILURE(verifyCredentials(apiIndexA, mApi[apiIndexB].email));
        ASSERT_NO_FATAL_FAILURE(areCredentialsVerified(apiIndexA, mApi[apiIndexB].email));
    }

    if (!areCredentialsVerified(apiIndexB, mApi[apiIndexA].email))
    {
        ASSERT_NO_FATAL_FAILURE(verifyCredentials(apiIndexB, mApi[apiIndexA].email));
        ASSERT_NO_FATAL_FAILURE(areCredentialsVerified(apiIndexB, mApi[apiIndexA].email));
    }
}

void SdkTestShare::addContactsAndVerifyCredential(unsigned fromApiIndex, unsigned toApiIndex)
{
    mApi[fromApiIndex].contactRequestUpdated = mApi[toApiIndex].contactRequestUpdated = false;
    ASSERT_NO_FATAL_FAILURE(inviteContact(fromApiIndex,
                                          mApi[toApiIndex].email,
                                          "TestSharesContactVerification contact request A to B",
                                          MegaContactRequest::INVITE_ACTION_ADD));
    ASSERT_TRUE(waitForResponse(&mApi[fromApiIndex].contactRequestUpdated))
        << "Inviting contact timeout: " << maxTimeout << " seconds.";
    ASSERT_TRUE(waitForResponse(&mApi[toApiIndex].contactRequestUpdated))
        << "Waiting for invitation timeout: " << maxTimeout << " seconds.";
    ASSERT_NO_FATAL_FAILURE(getContactRequest(toApiIndex, false));

    mApi[fromApiIndex].contactRequestUpdated = mApi[toApiIndex].contactRequestUpdated = false;
    ASSERT_NO_FATAL_FAILURE(replyContact(mApi[toApiIndex].cr.get(),
                                         MegaContactRequest::REPLY_ACTION_ACCEPT,
                                         toApiIndex));
    ASSERT_TRUE(waitForResponse(&mApi[toApiIndex].contactRequestUpdated))
        << "Accepting contact timeout: " << maxTimeout << " seconds";
    ASSERT_TRUE(waitForResponse(&mApi[fromApiIndex].contactRequestUpdated))
        << "Waiting for invitation acceptance timeout: " << maxTimeout << " seconds";

    // Verify credentials:
    LOG_verbose << "TestSharesContactVerification :  Verify A and B credentials";
    verifyContactCredentials(fromApiIndex, toApiIndex);
}

std::pair<MegaHandle, std::unique_ptr<MegaNode>> SdkTestShare::createFolder(unsigned int apiIndex,
                                                                            const char* name,
                                                                            MegaNode* parent)
{
    MegaHandle nh = SdkTest::createFolder(apiIndex, name, parent);
    std::unique_ptr<MegaNode> node{megaApi[apiIndex]->getNodeByHandle(nh)};
    return {nh, std::move(node)};
}

void SdkTestShare::prepareTrustedContact(unsigned apiIndexA,
                                         unsigned apiIndexB,
                                         MegaHandle& contactHandle)
{
    // Promotion must depend on the authrings only, not on manual verification.
    megaApi[apiIndexA]->setManualVerificationFlag(false);

    std::unique_ptr<MegaUser> contact{
        megaApi[apiIndexA]->getContact(mApi[apiIndexB].email.c_str())};
    if (!contact || contact->getVisibility() != MegaUser::VISIBILITY_VISIBLE)
    {
        ASSERT_NO_FATAL_FAILURE(
            inviteTestAccount(apiIndexA, apiIndexB, "SdkTestShare trusted contact request"));

        contact.reset(megaApi[apiIndexA]->getContact(mApi[apiIndexB].email.c_str()));
    }

    ASSERT_TRUE(contact);
    contactHandle = contact->getHandle();

    ASSERT_TRUE(WaitFor(
        [this, apiIndexA, contactHandle]()
        {
            return liveAuthMethod(apiIndexA, ATTR_AUTHRING, contactHandle) >= AUTH_METHOD_SEEN &&
                   liveAuthMethod(apiIndexA, ATTR_AUTHCU255, contactHandle) ==
                       AUTH_METHOD_SIGNATURE &&
                   contactKeysCached(apiIndexA, contactHandle);
        },
        60000))
        << "Contact's Ed25519 key never became SEEN or its Cu25519 key signature-verified";
}

AuthMethod SdkTestShare::liveAuthMethod(unsigned apiIndex,
                                        attr_t authringType,
                                        MegaHandle contactHandle)
{
    AuthMethod method = AUTH_METHOD_UNKNOWN;
    if (!runOnSdkThread(*megaApi[apiIndex],
                        [&](MegaClient& client)
                        {
                            auto it = client.mAuthRings.find(authringType);
                            if (it != client.mAuthRings.end())
                            {
                                method = it->second.getAuthMethod(contactHandle);
                            }
                        }))
    {
        ADD_FAILURE() << "SDK thread did not read the authring within 30s";
    }

    return method;
}

bool SdkTestShare::contactKeysCached(unsigned apiIndex, MegaHandle contactHandle)
{
    bool cached = false;
    if (!runOnSdkThread(*megaApi[apiIndex],
                        [&](MegaClient& client)
                        {
                            User* user = client.finduser(contactHandle);
                            auto valid = [user](attr_t at)
                            {
                                const UserAttribute* a = user ? user->getAttribute(at) : nullptr;
                                return a && a->isValid();
                            };
                            cached = valid(ATTR_ED25519_PUBK) && valid(ATTR_CU25519_PUBK) &&
                                     valid(ATTR_SIG_CU255_PUBK);
                        }))
    {
        ADD_FAILURE() << "SDK thread did not read the user cache within 30s";
    }

    return cached;
}

std::vector<SdkTestShareOrder::HandleUserPair>
    SdkTestShareOrder::toHandleUserPair(MegaShareList* shareList)
{
    std::vector<SdkTestShareOrder::HandleUserPair> ret;

    if (!shareList)
    {
        return ret;
    }

    for (int i = 0; i < shareList->size(); ++i)
    {
        auto share = shareList->get(i);
        ret.push_back({share->getNodeHandle(), share->getUser(), share->getTimestamp()});
    }
    return ret;
}

bool SdkTestShareOrder::waitForOutShare(MegaApi& api, unsigned expectedNum)
{
    return WaitFor(
        [&api, expectedNum]()
        {
            return unique_ptr<MegaShareList>(api.getOutShares())->size() ==
                   static_cast<int>(expectedNum);
        },
        60 * 1000);
}

/**
 * @brief TEST_F TestSharesContactVerification
 *
 * Test contact verification for shares
 *
 */
TEST_F(SdkTestShare, TestSharesContactVerification)
{
    // What we are going to test here:
    // 1: Create a share between A and B, being A and B already contacts in the following scenarios:
    //    1-1: A and B credentials already verified by both.
    //    1-2: A has verified B, but B has not verified A. B verifies A after creating the share.
    //    1-3: None are verified. Then A verifies B and later B verifies A.
    // 2: Create a share between A and B, being A and B no contacts.

    LOG_info << "___TEST TestSharesContactVerification___";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(2));
    // The idea of the test is to ensure manual verification works as expected, so force it to true
    megaApi[0]->setManualVerificationFlag(true);
    megaApi[1]->setManualVerificationFlag(true);

    // Define all folers needed for the tests.
    string folder11 = "EnhancedSecurityShares-1";
    string folder12 = "EnhancedSecurityShares-21";
    string folder13 = "EnhancedSecurityShares-22";
    string folder2 = "EnhancedSecurityShares-23";

    std::unique_ptr<MegaNode> remoteRootNode(megaApi[0]->getRootNode());
    ASSERT_NE(remoteRootNode.get(), nullptr);

    //
    // 1: Create a share between A and B, being A and B already contacts.
    //

    // Make accounts contacts
    LOG_verbose << "TestSharesContactVerification :  Make account contacts";
    mApi[0].contactRequestUpdated = mApi[1].contactRequestUpdated = false;
    ASSERT_NO_FATAL_FAILURE(inviteContact(0,
                                          mApi[1].email,
                                          "TestSharesContactVerification contact request A to B",
                                          MegaContactRequest::INVITE_ACTION_ADD));
    ASSERT_TRUE(waitForResponse(&mApi[0].contactRequestUpdated))
        << "Inviting contact timeout: " << maxTimeout << " seconds.";
    ASSERT_TRUE(waitForResponse(&mApi[1].contactRequestUpdated))
        << "Waiting for invitation timeout: " << maxTimeout << " seconds.";
    ASSERT_NO_FATAL_FAILURE(getContactRequest(1, false));

    mApi[0].contactRequestUpdated = mApi[1].contactRequestUpdated = false;
    ASSERT_NO_FATAL_FAILURE(
        replyContact(mApi[1].cr.get(), MegaContactRequest::REPLY_ACTION_ACCEPT));
    ASSERT_TRUE(waitForResponse(&mApi[1].contactRequestUpdated))
        << "Accepting contact timeout: " << maxTimeout << " seconds";
    ASSERT_TRUE(waitForResponse(&mApi[0].contactRequestUpdated))
        << "Waiting for invitation acceptance timeout: " << maxTimeout << " seconds";

    mApi[0].cr.reset();
    mApi[1].cr.reset();

    // Ensure no account has the other verified from previous unfinished tests.
    if (areCredentialsVerified(0, mApi[1].email))
    {
        ASSERT_NO_FATAL_FAILURE(resetCredentials(0, mApi[1].email));
    }
    if (areCredentialsVerified(1, mApi[0].email))
    {
        ASSERT_NO_FATAL_FAILURE(resetCredentials(1, mApi[0].email));
    }

    //
    // 1-1: A and B credentials already verified by both.
    //

    fs::path basePath = u8path_compat(folder11.c_str());

    auto [nh, remoteBaseNode] =
        createFolder(0, path_u8string(basePath).c_str(), remoteRootNode.get());
    ASSERT_NE(nh, UNDEF) << "Error creating remote basePath";
    ASSERT_NE(remoteBaseNode.get(), nullptr);

    // Verify credentials:
    LOG_verbose << "TestSharesContactVerification :  Verify A and B credentials";
    ASSERT_NO_FATAL_FAILURE(verifyCredentials(0, mApi[1].email));
    ASSERT_NO_FATAL_FAILURE(verifyCredentials(1, mApi[0].email));
    ASSERT_TRUE(areCredentialsVerified(0, mApi[1].email));
    ASSERT_TRUE(areCredentialsVerified(1, mApi[0].email));

    // Create share.
    // B should end with a new inshare and able to decrypt the new node.
    LOG_verbose << "TestSharesContactVerification :  Share a folder from A to B";
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    std::unique_ptr<MegaNode> inshareNode(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_TRUE(WaitFor(
        [this, nh = nh]()
        {
            return unique_ptr<MegaNode>(megaApi[1]->getNodeByHandle(nh))->isNodeKeyDecrypted();
        },
        60 * 1000))
        << "Cannot decrypt inshare in B account.";

    // Remove share
    LOG_verbose << "TestSharesContactVerification :  Remove shared folder from A to B";
    ASSERT_NO_FATAL_FAILURE(removeShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_EQ(inshareNode.get(), nullptr);

    // Share the same node again
    LOG_verbose << "TestSharesContactVerification :  Share again the same folder from A to B";
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_TRUE(WaitFor(
        [this, nh = nh]()
        {
            return unique_ptr<MegaNode>(megaApi[1]->getNodeByHandle(nh))->isNodeKeyDecrypted();
        },
        60 * 1000))
        << "Cannot decrypt inshare in B account.";

    // Auxiliar function to reset both accounts credentials verification
    auto resetAllCredentials = [this]()
    {
        ASSERT_NO_FATAL_FAILURE(resetCredentials(0, mApi[1].email));
        ASSERT_NO_FATAL_FAILURE(resetCredentials(1, mApi[0].email));
        ASSERT_FALSE(areCredentialsVerified(0, mApi[1].email));
        ASSERT_FALSE(areCredentialsVerified(1, mApi[0].email));
    };

    // Reset credentials
    LOG_verbose << "TestSharesContactVerification :  Reset credentials";
    ASSERT_NO_FATAL_FAILURE(resetAllCredentials());
    // Established share remains in the same status.
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_TRUE(inshareNode->isNodeKeyDecrypted()) << "Cannot decrypt inshare in B account.";

    // Remove share
    LOG_verbose << "TestSharesContactVerification :  Remove shared folder from A to B";
    ASSERT_NO_FATAL_FAILURE(removeShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_EQ(inshareNode.get(), nullptr);

    ASSERT_NO_FATAL_FAILURE(resetCredential(0, 1));

    //
    // 1-2: A has verified B, but B has not verified A. B verifies A after creating the share.
    //

    basePath = u8path_compat(folder12.c_str()); // Use a different node

    std::tie(nh, remoteBaseNode) =
        createFolder(0, path_u8string(basePath).c_str(), remoteRootNode.get());
    ASSERT_NE(nh, UNDEF) << "Error creating remote basePath";
    ASSERT_NE(remoteBaseNode.get(), nullptr);

    // Verify credentials
    LOG_verbose << "TestSharesContactVerification :  Verify B credentials:";
    ASSERT_NO_FATAL_FAILURE(verifyCredentials(0, mApi[1].email));
    ASSERT_TRUE(areCredentialsVerified(0, mApi[1].email));
    ASSERT_FALSE(areCredentialsVerified(1, mApi[0].email));

    // Create share
    // B should end with an unverified inshare and be unable to decrypt the node.
    LOG_verbose << "TestSharesContactVerification :  Share a folder from A to B";
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 1;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_FALSE(inshareNode->isNodeKeyDecrypted())
        << "Inshare is decrypted in B account, and it should be not.";

    // Remove share
    LOG_verbose << "TestSharesContactVerification :  Remove shared folder from A to B";
    ASSERT_NO_FATAL_FAILURE(removeShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_EQ(inshareNode.get(), nullptr);

    // Share the same node again
    LOG_verbose << "TestSharesContactVerification :  Share again the same folder from A to B";
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 1;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_FALSE(inshareNode->isNodeKeyDecrypted())
        << "Inshare is decrypted in B account, and it should be not.";

    // Verify A credentials in B account
    // B unverified inshare should end as a functional inshare. It should be able to decrypt the new
    // node.
    LOG_verbose << "TestSharesContactVerification :  Verify A credentials";
    mApi[1].mOnNodesUpdateCompletion =
        createOnNodesUpdateLambda(nh,
                                  MegaNode::CHANGE_TYPE_NAME,
                                  mApi[1].nodeUpdated); // file name is set when decrypted.
    ASSERT_NO_FATAL_FAILURE(verifyCredentials(1, mApi[0].email));
    ASSERT_TRUE(areCredentialsVerified(1, mApi[0].email));
    ASSERT_TRUE(waitForResponse(&mApi[1].nodeUpdated))
        << "Node update not received after " << maxTimeout << " seconds";
    resetOnNodeUpdateCompletionCBs();
    mApi[0].nodeUpdated = mApi[1].nodeUpdated = false;
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_TRUE(WaitFor(
        [this, nh = nh]()
        {
            return unique_ptr<MegaNode>(megaApi[1]->getNodeByHandle(nh))->isNodeKeyDecrypted();
        },
        60 * 1000))
        << "Cannot decrypt inshare in B account.";

    // Remove share
    LOG_verbose << "TestSharesContactVerification :  Remove shared folder from A to B";
    ASSERT_NO_FATAL_FAILURE(removeShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_EQ(inshareNode.get(), nullptr);

    // Reset credentials:
    LOG_verbose << "TestSharesContactVerification :  Reset credentials";
    ASSERT_NO_FATAL_FAILURE(resetCredential(0, 1));

    //
    // 1-3: None are verified. Then A verifies B and later B verifies A.
    //

    basePath = u8path_compat(folder13.c_str()); // Use a different node

    std::tie(nh, remoteBaseNode) =
        createFolder(0, path_u8string(basePath).c_str(), remoteRootNode.get());
    ASSERT_NE(nh, UNDEF) << "Error creating remote basePath";
    ASSERT_NE(remoteBaseNode.get(), nullptr);

    // Create share.
    // A should end with an unverified outshare and B should have an unverified inshare and unable
    // to decrypt the new node.
    LOG_verbose << "TestSharesContactVerification :  Share a folder from A to B";
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_FALSE(inshareNode->isNodeKeyDecrypted())
        << "Inshare is decrypted in B account, and it should be not.";

    // Remove share
    LOG_verbose << "TestSharesContactVerification :  Remove shared folder from A to B";
    ASSERT_NO_FATAL_FAILURE(removeShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_EQ(inshareNode.get(), nullptr);

    // Share the same node again
    LOG_verbose << "TestSharesContactVerification :  Share again the same folder from A to B";
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_FALSE(inshareNode->isNodeKeyDecrypted())
        << "Inshare is decrypted in B account, and it should be not.";

    // Verify B credentials in A account
    // Unverified outshare in A should disappear and be a regular outshare. No changes expected in
    // B, the share should still be unverified.
    LOG_verbose << "TestSharesContactVerification :  Verify B credentials";
    ASSERT_NO_FATAL_FAILURE(verifyCredentials(0, mApi[1].email));
    ASSERT_TRUE(areCredentialsVerified(0, mApi[1].email));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 1;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_FALSE(inshareNode->isNodeKeyDecrypted())
        << "Inshare is decrypted in B account, and it should be not.";

    // Verify A credentials in B account
    // B unverified inshare should end as a functional inshare. It should be able to decrypt the new
    // node.
    LOG_verbose << "TestSharesContactVerification :  Verify A credentials";
    mApi[1].mOnNodesUpdateCompletion =
        createOnNodesUpdateLambda(nh, MegaNode::CHANGE_TYPE_NAME, mApi[1].nodeUpdated);
    ASSERT_NO_FATAL_FAILURE(verifyCredentials(1, mApi[0].email));
    ASSERT_TRUE(areCredentialsVerified(1, mApi[0].email));
    ASSERT_TRUE(waitForResponse(&mApi[1].nodeUpdated))
        << "Node update not received after " << maxTimeout << " seconds";
    resetOnNodeUpdateCompletionCBs();
    mApi[0].nodeUpdated = mApi[1].nodeUpdated = false;
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_TRUE(WaitFor(
        [this, nh = nh]()
        {
            return unique_ptr<MegaNode>(megaApi[1]->getNodeByHandle(nh))->isNodeKeyDecrypted();
        },
        60 * 1000))
        << "Cannot decrypt inshare in B account.";

    // Remove share
    LOG_verbose << "TestSharesContactVerification :  Remove shared folder from A to B";
    ASSERT_NO_FATAL_FAILURE(removeShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_EQ(inshareNode.get(), nullptr);

    // Reset credentials
    LOG_verbose << "TestSharesContactVerification :  Reset credentials";
    ASSERT_NO_FATAL_FAILURE(resetCredential(0, 1));

    // Delete contacts
    LOG_verbose << "TestSharesContactVerification :  Remove Contact";
    ASSERT_EQ(API_OK, removeContact(0, mApi[1].email));
    unique_ptr<MegaUser> user(megaApi[0]->getContact(mApi[1].email.c_str()));
    ASSERT_FALSE(user == nullptr) << "Not user for contact email: " << mApi[1].email;
    ASSERT_EQ(MegaUser::VISIBILITY_HIDDEN, user->getVisibility())
        << "Contact is still visible after removing it." << mApi[1].email;

    //
    // 2: Create a share between A and B, being A and B no contacts.
    //

    basePath = u8path_compat(folder2.c_str()); // Use a different node

    std::tie(nh, remoteBaseNode) =
        createFolder(0, path_u8string(basePath).c_str(), remoteRootNode.get());
    ASSERT_NE(nh, UNDEF) << "Error creating remote basePath";
    remoteBaseNode.reset(megaApi[0]->getNodeByHandle(nh));
    ASSERT_NE(remoteBaseNode.get(), nullptr);

    // Create share.
    // Since are no contacts, B should receive a contact request.
    LOG_verbose << "TestSharesContactVerification :  Share a folder from A to B";
    mApi[0].contactRequestUpdated = mApi[1].contactRequestUpdated = false;
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(remoteBaseNode.get(), false, false));
    ASSERT_TRUE(waitForResponse(&mApi[0].contactRequestUpdated))
        << "Inviting contact timeout: " << maxTimeout << " seconds.";
    ASSERT_TRUE(waitForResponse(&mApi[1].contactRequestUpdated))
        << "Waiting for invitation timeout: " << maxTimeout << " seconds.";
    ASSERT_NO_FATAL_FAILURE(getContactRequest(1, false));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_EQ(inshareNode.get(), nullptr);

    // B accepts the contact request.
    // Now B should end with an inshare without 'pk' yet, so "verified".
    mApi[0].contactRequestUpdated = mApi[1].contactRequestUpdated = false;
    ASSERT_NO_FATAL_FAILURE(
        replyContact(mApi[1].cr.get(), MegaContactRequest::REPLY_ACTION_ACCEPT));
    ASSERT_TRUE(waitForResponse(&mApi[1].contactRequestUpdated))
        << "Accepting contact timeout: " << maxTimeout << " seconds";
    ASSERT_TRUE(waitForResponse(&mApi[0].contactRequestUpdated))
        << "Waiting for invitation acceptance timeout: " << maxTimeout << " seconds";
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));

    // Verify B credentials in A account
    // Unverified outshare in A should disappear and be a regular outshare. No changes expected in
    // B, the share should still be unverified.
    LOG_verbose << "TestSharesContactVerification :  Verify B credentials";
    ASSERT_NO_FATAL_FAILURE(verifyCredentials(0, mApi[1].email));
    ASSERT_TRUE(areCredentialsVerified(0, mApi[1].email));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 1;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_FALSE(inshareNode->isNodeKeyDecrypted())
        << "Inshare is decrypted in B account, and it should be not.";

    // Verify A credentials in B account
    // B unverified inshare should end as a functional inshare. It should be able to decrypt the new
    // node.
    LOG_verbose << "TestSharesContactVerification :  Verify A credentials";
    mApi[1].mOnNodesUpdateCompletion =
        createOnNodesUpdateLambda(nh, MegaNode::CHANGE_TYPE_NAME, mApi[1].nodeUpdated);
    ASSERT_NO_FATAL_FAILURE(verifyCredentials(1, mApi[0].email));
    ASSERT_TRUE(areCredentialsVerified(1, mApi[0].email));
    ASSERT_TRUE(waitForResponse(&mApi[1].nodeUpdated))
        << "Node update not received after " << maxTimeout << " seconds";
    resetOnNodeUpdateCompletionCBs();
    mApi[0].nodeUpdated = mApi[1].nodeUpdated = false;
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 1;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_NE(inshareNode.get(), nullptr);
    ASSERT_TRUE(WaitFor(
        [this, nh = nh]()
        {
            return unique_ptr<MegaNode>(megaApi[1]->getNodeByHandle(nh))->isNodeKeyDecrypted();
        },
        60 * 1000))
        << "Cannot decrypt inshare in B account.";

    // Remove share
    LOG_verbose << "TestSharesContactVerification :  Remove shared folder from A to B";
    ASSERT_NO_FATAL_FAILURE(removeShareAtoB(remoteBaseNode.get()));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[0]->getUnverifiedOutShares())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getInSharesList())->size() == 0;
        },
        60 * 1000));
    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return unique_ptr<MegaShareList>(megaApi[1]->getUnverifiedInShares())->size() == 0;
        },
        60 * 1000));
    inshareNode.reset(megaApi[1]->getNodeByHandle(nh));
    ASSERT_EQ(inshareNode.get(), nullptr);

    // Reset credentials
    LOG_verbose << "TestSharesContactVerification :  Reset credentials";
    ASSERT_NO_FATAL_FAILURE(resetCredential(0, 1));

    // Delete contacts
    LOG_verbose << "TestSharesContactVerification :  Remove Contact";
    ASSERT_EQ(API_OK, removeContact(0, mApi[1].email));
    user.reset(megaApi[0]->getContact(mApi[1].email.c_str()));
    ASSERT_FALSE(user == nullptr) << "Not user for contact email: " << mApi[1].email;
    ASSERT_EQ(MegaUser::VISIBILITY_HIDDEN, user->getVisibility())
        << "Contact is still visible after removing it." << mApi[1].email;
}

TEST_F(SdkTestShareOrder, GetOutSharesOrUnverifiedOutSharesOrderedByCreationTime)
{
    LOG_info << "___TEST TestSharesContactVerification___";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(3));
    megaApi[0]->setManualVerificationFlag(true);
    megaApi[1]->setManualVerificationFlag(true);
    megaApi[2]->setManualVerificationFlag(true);

    // Ensure no account has the other verified from previous unfinished tests.
    ASSERT_NO_FATAL_FAILURE(resetCredentialsIfContactFound(0, 1));
    ASSERT_NO_FATAL_FAILURE(resetCredentialsIfContactFound(0, 2));

    LOG_info << "Invite from account 0 to 1 and verify credential";
    ASSERT_NO_FATAL_FAILURE(addContactsAndVerifyCredential(0, 1));

    // Root node
    std::unique_ptr<MegaNode> remoteRootNode(megaApi[0]->getRootNode());
    ASSERT_NE(remoteRootNode.get(), nullptr);

    LOG_info << "Create folders";
    auto [handle1, shareNode1] = createFolder(0, "share1", remoteRootNode.get());
    auto [handle2, shareNode2] = createFolder(0, "share2", remoteRootNode.get());
    ASSERT_THAT(shareNode1, testing::NotNull());
    ASSERT_THAT(shareNode2, testing::NotNull());

    LOG_info << "Share folder from account 0 to account 1 share node 2";
    unsigned expectedNum = 1;
    auto& api = *megaApi[0].get();
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(shareNode2.get()));
    ASSERT_TRUE(waitForOutShare(api, expectedNum++));

    LOG_info << "Share folder from account 0 to account 2 share node 2";
    // Share creation time might be same if they are created too close, delay 3 seconds
    std::this_thread::sleep_for(std::chrono::seconds{3});
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(shareNode2.get(), {0, false}, {2, false}));
    ASSERT_TRUE(waitForOutShare(api, expectedNum++));

    LOG_info << "Share folder from account 0 to account 2 share node 1";
    std::this_thread::sleep_for(std::chrono::seconds{3});
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(shareNode1.get(), {0, false}, {2, false}));
    ASSERT_TRUE(waitForOutShare(api, expectedNum++));

    auto user1 = mApi[1].email;
    auto user2 = mApi[2].email;
    auto shares = toHandleUserPair(megaApi[0]->getOutShares(MegaApi::ORDER_SHARE_CREATION_ASC));
    auto expectedShares = std::vector<HandleUserPair>{
        {handle2, user1},
        {handle2, user2},
        {handle1, user2},
    };
    ASSERT_THAT(shares, testing::ElementsAreArray(expectedShares));

    shares =
        toHandleUserPair(megaApi[0]->getUnverifiedOutShares(MegaApi::ORDER_SHARE_CREATION_ASC));
    expectedShares = std::vector<HandleUserPair>{
        {handle2, user2},
        {handle1, user2},
    };
    ASSERT_THAT(shares, testing::ElementsAreArray(expectedShares));

    shares = toHandleUserPair(megaApi[0]->getOutShares(MegaApi::ORDER_SHARE_CREATION_DESC));
    expectedShares = std::vector<HandleUserPair>{
        {handle1, user2},
        {handle2, user2},
        {handle2, user1},
    };
    ASSERT_THAT(shares, testing::ElementsAreArray(expectedShares));

    shares =
        toHandleUserPair(megaApi[0]->getUnverifiedOutShares(MegaApi::ORDER_SHARE_CREATION_DESC));
    expectedShares = std::vector<HandleUserPair>{
        {handle1, user2},
        {handle2, user2},
    };
    ASSERT_THAT(shares, testing::ElementsAreArray(expectedShares));
}

TEST_F(SdkTestShare, TestSharesPermission)
{
    static const auto logPre = getLogPrefix();
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(3));

    // Ensure no account has the other verified from previous unfinished tests.
    ASSERT_NO_FATAL_FAILURE(resetCredentialsIfContactFound(0, 1));
    ASSERT_NO_FATAL_FAILURE(resetCredentialsIfContactFound(0, 2));

    LOG_info << logPre
             << "#### Test preconditions. Invite from account 0 to 1 and verify "
                "credential ####";
    ASSERT_NO_FATAL_FAILURE(addContactsAndVerifyCredential(0, 1));
    LOG_info << logPre
             << "#### Test preconditions. Invite from account 0 to 2 and verify "
                "credential ####";
    ASSERT_NO_FATAL_FAILURE(addContactsAndVerifyCredential(0, 2));

    // Root node
    std::unique_ptr<MegaNode> remoteRootNode(megaApi[0]->getRootNode());
    ASSERT_NE(remoteRootNode.get(), nullptr);

    LOG_info << logPre << "#### Test preconditions. Create folders ####";
    auto [handle1, shareNode1] = createFolder(0, "share1", remoteRootNode.get());
    auto [handle2, shareNode2] = createFolder(0, "share2", remoteRootNode.get());
    ASSERT_THAT(shareNode1, testing::NotNull());
    ASSERT_THAT(shareNode2, testing::NotNull());

    auto waitForNode = [this](const unsigned idx,
                              const std::string& sharedPath,
                              std::shared_ptr<MegaNode>& sharedNode) -> std::function<bool()>
    {
        // Wait until node attr's is decrypted, otherwise getNodeByPath could not retrieve
        // it, even if it has already been received
        return [=, this, &sharedNode]()
        {
            sharedNode.reset(megaApi[idx]->getNodeByPath(sharedPath.c_str()));
            return !!sharedNode;
        };
    };

    LOG_info << logPre
             << "#### Test1 Share (full access) folder from account 0 to account "
                "1 share node 1 ####";
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(shareNode1.get(), true, true, MegaShare::ACCESS_FULL));
    {
        std::shared_ptr<MegaNode> sharedNode;
        string sharedPath = megaApi[0]->getMyEmail();
        sharedPath.append(":share1");
        RequestTracker listener{megaApi[1].get()};
        ASSERT_TRUE(WaitFor(waitForNode(1, sharedPath, sharedNode), 60 * 1000))
            << "Cannot get outshare in A account.";
        megaApi[1]->setNodeLabel(sharedNode.get(), 1, &listener);
        ASSERT_TRUE(API_OK == listener.waitForResult());
        ASSERT_TRUE(WaitFor(
            [this]() -> bool
            {
                std::unique_ptr<MegaNode> sharedNode(megaApi[0]->getNodeByPath("/share1"));
                return (1 == sharedNode->getLabel());
            },
            20 * 1000));
    }

    LOG_info << logPre
             << "#### Test2. Share (Read and Write) folder from account 0 to "
                "account 2 share node 2 ####";
    ASSERT_NO_FATAL_FAILURE(createShareAtoB(shareNode2.get(), {0, true}, {2, true}));
    {
        std::shared_ptr<MegaNode> sharedNode;
        string sharedPath = megaApi[0]->getMyEmail();
        RequestTracker listener{megaApi[2].get()};
        sharedPath.append(":share2");
        ASSERT_TRUE(WaitFor(waitForNode(2, sharedPath, sharedNode), 60 * 1000))
            << "Cannot get outshare in A account.";
        megaApi[2]->setNodeLabel(sharedNode.get(), 1, &listener);
        ASSERT_TRUE(API_EACCESS == listener.waitForResult());
    }
}

namespace
{
const std::string FAKE_CU25519_KEY(32, '\x42');
const std::string SHARE_KEY(16, '\x11');

// Runs check with a fake Cu25519 key cached; false if no real key is cached
bool withFakeCuKey(MegaClient& client, handle uh, const std::function<void(User&)>& check)
{
    User* user = client.finduser(uh);
    const UserAttribute* cu = user ? user->getAttribute(ATTR_CU25519_PUBK) : nullptr;
    if (!cu || !cu->isValid())
    {
        return false;
    }
    const std::string realKey = cu->value();
    const std::string realVersion = cu->version();

    user->setAttribute(ATTR_CU25519_PUBK, FAKE_CU25519_KEY, realVersion);
    check(*user);
    user->setAttribute(ATTR_CU25519_PUBK, realKey, realVersion);
    return true;
}
}

TEST_F(SdkTestShare, SwappedCachedCuKeyIsNotUsedForShareKeys)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(2));
    MegaHandle uh = UNDEF;
    ASSERT_NO_FATAL_FAILURE(prepareTrustedContact(0, 1, uh));

    bool keyCached = false;
    size_t before = 0;
    size_t swapped = 0;
    size_t restored = 0;

    ASSERT_TRUE(runOnSdkThread(
        *megaApi[0],
        [&](MegaClient& client)
        {
            before = client.mKeyManager.encryptShareKeyTo(uh, SHARE_KEY).size();
            keyCached =
                withFakeCuKey(client,
                              uh,
                              [&](User&)
                              {
                                  swapped =
                                      client.mKeyManager.encryptShareKeyTo(uh, SHARE_KEY).size();
                              });
            restored = client.mKeyManager.encryptShareKeyTo(uh, SHARE_KEY).size();
        }));

    ASSERT_TRUE(keyCached) << "Contact's Cu25519 key is not cached";
    EXPECT_EQ(SHARE_KEY.size(), before);
    EXPECT_EQ(0u, swapped)
        << "Share key wrapped with a Cu25519 key the authring does not vouch for";
    EXPECT_EQ(SHARE_KEY.size(), restored);
}

TEST_F(SdkTestShare, ChangedCuKeyIsDowngradedBeforeSignatureCheck)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(2));
    MegaHandle uh = UNDEF;
    ASSERT_NO_FATAL_FAILURE(prepareTrustedContact(0, 1, uh));

    bool keyCached = false;
    AuthMethod methodAfterChange = AUTH_METHOD_SIGNATURE;

    // Restored in the same task, so a failure here cannot leave the fake key cached.
    ASSERT_TRUE(runOnSdkThread(
        *megaApi[0],
        [&](MegaClient& client)
        {
            keyCached = withFakeCuKey(client,
                                      uh,
                                      [&](User& user)
                                      {
                                          // Without it, only the trackKey block can downgrade
                                          user.removeAttribute(ATTR_SIG_CU255_PUBK);
                                          client.trackKey(ATTR_CU25519_PUBK, uh, FAKE_CU25519_KEY);

                                          auto it = client.mAuthRings.find(ATTR_AUTHCU255);
                                          if (it != client.mAuthRings.end())
                                          {
                                              methodAfterChange = it->second.getAuthMethod(uh);
                                          }
                                      });

            if (!keyCached)
            {
                return;
            }

            // Fetches the signature again, which verifies against the restored real key
            client.trackKey(ATTR_CU25519_PUBK,
                            uh,
                            client.finduser(uh)->getAttribute(ATTR_CU25519_PUBK)->value());
        }));

    ASSERT_TRUE(keyCached) << "Contact's Cu25519 key is not cached";
    EXPECT_EQ(AUTH_METHOD_UNKNOWN, methodAfterChange)
        << "Changed Cu25519 key kept its verified status";

    // The real key is signature-verified again once the change is saved and loaded back.
    ASSERT_TRUE(WaitFor(
        [this, uh]()
        {
            return liveAuthMethod(0, ATTR_AUTHCU255, uh) == AUTH_METHOD_SIGNATURE;
        },
        60000))
        << "Cu25519 entry did not return to SIGNATURE after the real key was restored";
}
