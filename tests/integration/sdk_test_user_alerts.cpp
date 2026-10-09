/**
 * @file sdk_test_user_alerts.cpp
 * @brief Tests that involve interactions with User alerts.
 */

#include "env_var_accounts.h"
#include "integration_test_utils.h"
#include "megaapi_impl.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"

namespace
{

static bool ComapreResults(const std::vector<int>& alertTypes, unique_ptr<MegaUserAlertList>&& list)
{
    if (alertTypes.size() != static_cast<size_t>(list->size()))
    {
        return false;
    }
    for (size_t idx = 0; idx < alertTypes.size(); ++idx)
    {
        if (alertTypes[idx] != list->get(static_cast<int>(idx))->getType())
        {
            return false;
        }
    }
    return true;
}

/**
 * @brief SdkTest.UserAlertPaymentVsReminder
 */
TEST_F(SdkTest, UserAlertPaymentVsReminder)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return megaApi[0]->isLoggedIn() && megaApi[0]->getClient()->useralerts.catchupdone;
        },
        3000));

    // there should be no existing alerts of test account
    UserAlerts& userAlerts = megaApi[0]->getClient()->useralerts;

    // add a Payment Reminder
    auto referenceTime = time(nullptr);
    userAlerts.add(
        new UserAlert::PaymentReminder(referenceTime, referenceTime + 100, userAlerts.nextId()));
    unique_ptr<MegaUserAlertList> megaAlerts{megaApi[0]->getUserAlerts()};
    ASSERT_TRUE(ComapreResults(std::vector<int>{MegaUserAlert::TYPE_PAYMENTREMINDER},
                               std::move(megaAlerts)));

    // add a failed Payment done after the reminder - reminder should be kept
    userAlerts.add(
        new UserAlert::Payment(false, 1, referenceTime, userAlerts.nextId(), name_id::psts_v2));
    megaAlerts.reset(megaApi[0]->getUserAlerts());
    ASSERT_TRUE(ComapreResults(
        std::vector<int>{MegaUserAlert::TYPE_PAYMENTREMINDER, MegaUserAlert::TYPE_PAYMENT_FAILED},
        std::move(megaAlerts)));

    // add a successful Payment done after the reminder - reminder should be removed
    userAlerts.add(
        new UserAlert::Payment(true, 1, referenceTime, userAlerts.nextId(), name_id::psts_v2));
    megaAlerts.reset(megaApi[0]->getUserAlerts());
    ASSERT_TRUE(ComapreResults(
        std::vector<int>{MegaUserAlert::TYPE_PAYMENT_FAILED, MegaUserAlert::TYPE_PAYMENT_SUCCEEDED},
        std::move(megaAlerts)));

    // prepare an empty file to upload
    // this will give alerts a chance to be persisted in database
    PerApi& target = mApi[0];
    target.resetlastEvent();
    std::unique_ptr<MegaNode> rootNode(megaApi[0]->getRootNode());
    ASSERT_NE(rootNode.get(), nullptr);

    const auto newNode = sdk_test::uploadFile(megaApi[0].get(),
                                              sdk_test::LocalTempFile{"alerts", 1},
                                              rootNode.get());
    ASSERT_TRUE(newNode) << "Cannot create node in Cloud Drive";
    ASSERT_TRUE(WaitFor(
        [&target]()
        {
            return target.lastEventsContain(MegaEvent::EVENT_COMMIT_DB);
        },
        10000));

    // store current session, for reading the same database later
    std::unique_ptr<char[]> session(dumpSession(0));

    // logout and use session to login, imitate app's restart
    ASSERT_NO_FATAL_FAILURE(locallogout(0));
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get(), 0));

    // this will make sure that alerts are loaded from database
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));

    // verify the alerts after restart
    // the removed reminder won't appear anymore
    megaAlerts.reset(megaApi[0]->getUserAlerts());
    ASSERT_TRUE(ComapreResults(
        std::vector<int>{MegaUserAlert::TYPE_PAYMENT_FAILED, MegaUserAlert::TYPE_PAYMENT_SUCCEEDED},
        std::move(megaAlerts)));

    // add an old payment reminder - it should be removed
    userAlerts.add(new UserAlert::PaymentReminder(referenceTime - 100,
                                                  referenceTime + 100,
                                                  userAlerts.nextId()));
    megaAlerts.reset(megaApi[0]->getUserAlerts());
    ASSERT_TRUE(ComapreResults(
        std::vector<int>{MegaUserAlert::TYPE_PAYMENT_FAILED, MegaUserAlert::TYPE_PAYMENT_SUCCEEDED},
        std::move(megaAlerts)));

    // add new reminder later than the successful payment - reminder should be kept
    userAlerts.add(new UserAlert::PaymentReminder(referenceTime + 3,
                                                  referenceTime + 100,
                                                  userAlerts.nextId()));
    megaAlerts.reset(megaApi[0]->getUserAlerts());
    ASSERT_TRUE(ComapreResults(std::vector<int>{MegaUserAlert::TYPE_PAYMENT_FAILED,
                                                MegaUserAlert::TYPE_PAYMENT_SUCCEEDED,
                                                MegaUserAlert::TYPE_PAYMENTREMINDER},
                               std::move(megaAlerts)));

    // add an old successful Payment done before the reminder - reminder should be kept
    userAlerts.add(
        new UserAlert::Payment(true, 1, referenceTime + 1, userAlerts.nextId(), name_id::psts_v2));
    megaAlerts.reset(megaApi[0]->getUserAlerts());
    ASSERT_TRUE(ComapreResults(std::vector<int>{MegaUserAlert::TYPE_PAYMENT_FAILED,
                                                MegaUserAlert::TYPE_PAYMENT_SUCCEEDED,
                                                MegaUserAlert::TYPE_PAYMENTREMINDER,
                                                MegaUserAlert::TYPE_PAYMENT_SUCCEEDED},
                               std::move(megaAlerts)));
}

static bool containsAlertType(MegaUserAlertList* userList, int type)
{
    if (!userList)
    {
        return false;
    }

    for (int i = 0; i < userList->size(); ++i)
    {
        if (userList->get(i)->getType() == type)
        {
            return true;
        }
    }

    return false;
}

static bool compareAlertLists(MegaUserAlertList* baseline, MegaUserAlertList* current)
{
    if (!baseline || !current)
    {
        return false;
    }

    if (baseline->size() != current->size())
    {
        return false;
    }

    for (int i = 0; i < baseline->size(); ++i)
    {
        if (baseline->get(i)->getType() != current->get(i)->getType())
        {
            return false;
        }
    }
    return true;
}

/**
 * @brief SdkTest.UserAlertReminderDroppedForActivePro
 *
 * Test setup:
 *  - Ensure login and initial user alerts catchup are complete
 *  - Promote account to PRO and refresh account details
 *
 * Test steps:
 *  - Capture baseline user alerts list
 *  - Add an expired PaymentReminder
 *  - Verify alerts list remains unchanged (reminder dropped)
 *  - Demote to FREE and refresh account details
 *  - Local logout and resume session
 *  - Fetch nodes from cache/server
 *  - Verify alerts list remains unchanged after restart
 */
TEST_F(SdkTest, UserAlertReminderDroppedForActivePro)
{
    constexpr int catchupWaitMs = 3000;
    constexpr int proAccountLevel = 1;
    constexpr int freeAccountLevel = 0;
    constexpr auto reminderStartOffsetSec = 200;
    constexpr auto reminderEndOffsetSec = 100;

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return megaApi[0]->getClient()->useralerts.catchupdone;
        },
        catchupWaitMs));

    MegaClient* client = megaApi[0]->getClient();
    UserAlerts& userAlerts = client->useralerts;

    ASSERT_EQ(setAccountLevel(*megaApi[0],
                              MegaAccountDetails::ACCOUNT_TYPE_PROI,
                              proAccountLevel,
                              nullptr),
              API_OK);
    ASSERT_EQ(synchronousGetSpecificAccountDetails(0, false, false, true), API_OK);

    unique_ptr<MegaUserAlertList> baselineAlerts{megaApi[0]->getUserAlerts()};

    const auto referenceTime = time(nullptr);
    userAlerts.add(new UserAlert::PaymentReminder(referenceTime - reminderStartOffsetSec,
                                                  referenceTime - reminderEndOffsetSec,
                                                  userAlerts.nextId()));

    unique_ptr<MegaUserAlertList> megaAlerts{megaApi[0]->getUserAlerts()};
    ASSERT_TRUE(compareAlertLists(baselineAlerts.get(), megaAlerts.get()));

    // switch back to Free, restart session, and verify the reminder is still absent
    ASSERT_EQ(setAccountLevel(*megaApi[0],
                              MegaAccountDetails::ACCOUNT_TYPE_FREE,
                              freeAccountLevel,
                              nullptr),
              API_OK);
    ASSERT_EQ(synchronousGetSpecificAccountDetails(0, false, false, true), API_OK);

    std::unique_ptr<char[]> session(dumpSession(0));
    ASSERT_NO_FATAL_FAILURE(locallogout(0));
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get(), 0));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));

    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return megaApi[0]->getClient()->useralerts.catchupdone;
        },
        catchupWaitMs));

    megaAlerts.reset(megaApi[0]->getUserAlerts());
    ASSERT_TRUE(compareAlertLists(baselineAlerts.get(), megaAlerts.get()));
}

/**
 * @brief SdkTest.UserAlertReminderPurgedAfterAccountUpgrade
 *
 * Test setup:
 *  - Ensure login and initial user alerts catchup are complete
 *
 * Test steps:
 *  - Add an expired PaymentReminder and verify it appears
 *  - Promote account to PRO and refresh account details
 *  - Wait until the reminder is purged
 *  - Force a DB commit to persist removals
 *  - Demote to FREE and refresh account details
 *  - Local logout and resume session
 *  - Fetch nodes from cache/server
 *  - Verify the reminder is still absent after restart
 */
TEST_F(SdkTest, UserAlertReminderPurgedAfterAccountUpgrade)
{
    constexpr int catchupWaitMs = 3000;
    constexpr int purgeWaitMs = 5000;
    constexpr int commitWaitMs = 10000;
    constexpr int proAccountLevel = 1;
    constexpr int freeAccountLevel = 0;
    constexpr auto reminderStartOffsetSec = 200;
    constexpr auto reminderEndOffsetSec = 100;
    constexpr size_t uploadBytes = 1;

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return megaApi[0]->getClient()->useralerts.catchupdone;
        },
        catchupWaitMs));

    MegaClient* client = megaApi[0]->getClient();
    UserAlerts& userAlerts = client->useralerts;

    const auto referenceTime = time(nullptr);
    userAlerts.add(new UserAlert::PaymentReminder(referenceTime - reminderStartOffsetSec,
                                                  referenceTime - reminderEndOffsetSec,
                                                  userAlerts.nextId()));

    unique_ptr<MegaUserAlertList> megaAlerts{megaApi[0]->getUserAlerts()};
    ASSERT_TRUE(containsAlertType(megaAlerts.get(), MegaUserAlert::TYPE_PAYMENTREMINDER));

    ASSERT_EQ(setAccountLevel(*megaApi[0],
                              MegaAccountDetails::ACCOUNT_TYPE_PROI,
                              proAccountLevel,
                              nullptr),
              API_OK);
    ASSERT_EQ(synchronousGetSpecificAccountDetails(0, false, false, true), API_OK);

    ASSERT_TRUE(WaitFor(
        [this]()
        {
            unique_ptr<MegaUserAlertList> megaAlerts{megaApi[0]->getUserAlerts()};
            return !containsAlertType(megaAlerts.get(), MegaUserAlert::TYPE_PAYMENTREMINDER);
        },
        purgeWaitMs));

    // Force a DB commit so the removal is persisted
    PerApi& target = mApi[0];
    target.resetlastEvent();
    std::unique_ptr<MegaNode> rootNode(megaApi[0]->getRootNode());
    ASSERT_NE(rootNode.get(), nullptr);

    const auto newNode = sdk_test::uploadFile(megaApi[0].get(),
                                              sdk_test::LocalTempFile{"alerts_purge", uploadBytes},
                                              rootNode.get());
    ASSERT_TRUE(newNode) << "Cannot create node in Cloud Drive";
    ASSERT_TRUE(WaitFor(
        [&target]()
        {
            return target.lastEventsContain(MegaEvent::EVENT_COMMIT_DB);
        },
        commitWaitMs));

    // switch back to Free, restart session, and verify the reminder is still absent
    ASSERT_EQ(setAccountLevel(*megaApi[0],
                              MegaAccountDetails::ACCOUNT_TYPE_FREE,
                              freeAccountLevel,
                              nullptr),
              API_OK);
    ASSERT_EQ(synchronousGetSpecificAccountDetails(0, false, false, true), API_OK);

    std::unique_ptr<char[]> session(dumpSession(0));
    ASSERT_NO_FATAL_FAILURE(locallogout(0));
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get(), 0));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));

    ASSERT_TRUE(WaitFor(
        [this]()
        {
            return megaApi[0]->getClient()->useralerts.catchupdone;
        },
        catchupWaitMs));

    megaAlerts.reset(megaApi[0]->getUserAlerts());
    ASSERT_FALSE(containsAlertType(megaAlerts.get(), MegaUserAlert::TYPE_PAYMENTREMINDER));
}

// Alerts from previous tests can be in the cache of the session, so the node handle is checked
static vector<const MegaUserAlert*> findAlerts(MegaUserAlertList* list,
                                               int type,
                                               MegaHandle nodeHandle)
{
    vector<const MegaUserAlert*> found;
    for (int i = 0; list && i < list->size(); i++)
    {
        const MegaUserAlert* a = list->get(i);
        if (a->getType() == type && a->getNodeHandle() == nodeHandle)
        {
            found.push_back(a);
        }
    }
    return found;
}

// An empty folder in the root of account 0, deleted when it goes out of scope
struct TestFolder
{
    MegaHandle handle = UNDEF;
    std::unique_ptr<MegaNode> node;
    std::optional<MrProper> cleanup;
};

// Deletes an old folder with the same name first, which a failed run can leave
static void prepareTestFolder(SdkTest& test, const string& name, TestFolder& folder)
{
    const auto rootNode = makeUniqueFrom(test.megaApi[0]->getRootNode());
    ASSERT_NE(rootNode, nullptr);
    if (const auto oldFolder =
            makeUniqueFrom(test.megaApi[0]->getChildNode(rootNode.get(), name.c_str())))
    {
        ASSERT_EQ(API_OK, test.doDeleteNode(0, oldFolder.get()));
    }
    folder.handle = test.createFolder(0, name.c_str(), rootNode.get());
    ASSERT_NE(folder.handle, UNDEF);
    folder.cleanup.emplace(
        [&test, handle = folder.handle]()
        {
            if (const auto n = makeUniqueFrom(test.megaApi[0]->getNodeByHandle(handle)))
            {
                test.doDeleteNode(0, n.get());
            }
        });
    folder.node.reset(test.megaApi[0]->getNodeByHandle(folder.handle));
    ASSERT_NE(folder.node, nullptr);
}

static bool waitForCommitDb(SdkTest::PerApi& target, MegaApi* api, const string& fileName)
{
    target.resetlastEvent();
    const auto rootNode = makeUniqueFrom(api->getRootNode());
    if (!rootNode ||
        !sdk_test::uploadFile(api, sdk_test::LocalTempFile{fileName, 1}, rootNode.get()))
    {
        return false;
    }
    return SdkTest::WaitFor(
        [&target]()
        {
            return target.lastEventsContain(MegaEvent::EVENT_COMMIT_DB);
        },
        10000);
}

// Runs the function on the SDK thread, because MegaClient is not thread safe
static bool runOnSdkThread(MegaApi& api, std::function<void(MegaClient&)> fn)
{
    // The callers capture their locals by reference, so the function must not run after this
    // returns, also when the wait times out
    struct State
    {
        std::mutex mutex;
        bool cancelled = false;
        std::promise<void> done;
    };

    MegaApiImpl* impl = MegaApiImpl::ImplOf(&api);
    auto state = std::make_shared<State>();
    auto future = state->done.get_future();
    impl->executeOnThreadForTesting(std::make_shared<ExecuteOnce>(
        [impl, state, fn = std::move(fn)]()
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->cancelled)
            {
                return;
            }
            fn(*impl->getClientForTesting());
            state->done.set_value();
        }));

    if (future.wait_for(std::chrono::seconds(30)) == std::future_status::ready)
    {
        return true;
    }

    // A function that already started holds the mutex, so this waits until it finishes
    std::lock_guard<std::mutex> lock(state->mutex);
    if (future.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        return true;
    }
    state->cancelled = true;
    return false;
}

// SdkTest::onUserAlertsUpdate() runs on the SDK thread, so its state is reset and read there
static bool resetUserAlertsUpdate(SdkTest& test, unsigned apiIndex)
{
    return runOnSdkThread(*test.megaApi[apiIndex],
                          [&test, apiIndex](MegaClient&)
                          {
                              test.mApi[apiIndex].userAlertsUpdated = false;
                              test.mApi[apiIndex].userAlertList.reset();
                          });
}

// Waits until onUserAlertsUpdate() was called with a list that "check" accepts. The list is null
// when the app must load all the alerts again.
static bool waitForUserAlertsUpdate(SdkTest& test,
                                    unsigned apiIndex,
                                    const std::function<bool(MegaUserAlertList*)>& check,
                                    unsigned timeoutMs)
{
    return SdkTest::WaitFor(
        [&test, apiIndex, &check]()
        {
            bool delivered = false;
            runOnSdkThread(*test.megaApi[apiIndex],
                           [&test, apiIndex, &check, &delivered](MegaClient&)
                           {
                               const auto& api = test.mApi[apiIndex];
                               delivered = api.userAlertsUpdated && check(api.userAlertList.get());
                           });
            return delivered;
        },
        timeoutMs);
}

// Waits until the alerts of this account are caught up. The SDK thread changes the flag, so it is
// read there.
static bool waitForAlertsCatchup(SdkTest& test, unsigned apiIndex, unsigned timeoutMs)
{
    return SdkTest::WaitFor(
        [&test, apiIndex]()
        {
            bool caughtUp = false;
            runOnSdkThread(*test.megaApi[apiIndex],
                           [&caughtUp](MegaClient& client)
                           {
                               caughtUp = client.useralerts.catchupdone;
                           });
            return caughtUp;
        },
        timeoutMs);
}

// One account, with its alerts caught up
static void getAccountWithAlerts(SdkTest& test)
{
    ASSERT_NO_FATAL_FAILURE(test.getAccountsForTest(1));
    ASSERT_TRUE(waitForAlertsCatchup(test, 0, 60000));
}

// The server fetchnodes clears the alerts and requests sc50, which creates them again
static void reloadFromServer(SdkTest& test)
{
    test.megaApi[0]->invalidateCache();
    ASSERT_NO_FATAL_FAILURE(test.fetchnodes(0));
    ASSERT_TRUE(waitForAlertsCatchup(test, 0, 120000));
}

/**
 * @brief SdkTest.UserAlertNoPublicUploadForWritableLink
 *
 * A public upload alert is made only for an action packet with "puf", which only uploads to a
 * file request have. An upload through a writable folder link has no "puf" and no originating
 * user, and it must not make the alert.
 *
 * Test steps:
 *  - Upload a file to a folder from the owner account
 *  - Upload a file to the same folder through a writable link, from a session without user
 *  - Wait until the owner has the uploaded node, and verify there is no public upload alert
 */
TEST_F(SdkTest, UserAlertNoPublicUploadForWritableLink)
{
    ASSERT_NO_FATAL_FAILURE(getAccountWithAlerts(*this));

    const string folderName = "UserAlertNoPublicUploadForWritableLink";
    TestFolder testFolder;
    ASSERT_NO_FATAL_FAILURE(prepareTestFolder(*this, folderName, testFolder));
    const MegaHandle folderHandle = testFolder.handle;
    auto& folder = testFolder.node;

    // the action packet of an own upload has the originating user
    ASSERT_TRUE(sdk_test::uploadFile(megaApi[0].get(),
                                     sdk_test::LocalTempFile{"own_upload.txt", 1},
                                     folder.get()));

    const string link = createPublicLink(0,
                                         folder.get(),
                                         0,
                                         maxTimeout,
                                         false /*isFreeAccount*/,
                                         true /*writable*/);
    folder.reset(megaApi[0]->getNodeByHandle(folderHandle));
    ASSERT_NE(folder->getWritableLinkAuthKey(), nullptr);
    const string authKey = folder->getWritableLinkAuthKey();

    // a session without user, logged into the writable link
    constexpr unsigned guestIndex = 1;
    const auto [guestEmail, guestPass] = getEnvVarAccounts().getVarValues(guestIndex);
    mApi.resize(guestIndex + 1);
    megaApi.resize(guestIndex + 1);
    configureTestInstance(guestIndex, guestEmail, guestPass);
    ASSERT_EQ(
        API_OK,
        asyncRequestLoginToFolder(guestIndex, link.c_str(), authKey.c_str())->waitForResult());
    ASSERT_EQ(API_OK, asyncRequestFetchnodes(guestIndex)->waitForResult());
    const auto linkRootNode = makeUniqueFrom(megaApi[guestIndex]->getRootNode());
    ASSERT_NE(linkRootNode, nullptr);

    const fs::path localFilePath = fs::current_path() / "public_upload.txt";
    const sdk_test::LocalTempFile localFile(localFilePath, "public-upload");
    TransferTracker uploadTracker(megaApi[guestIndex].get());
    MegaUploadOptions uploadOptions;
    uploadOptions.mtime = MegaApi::INVALID_CUSTOM_MOD_TIME;
    megaApi[guestIndex]->startUpload(path_u8string(localFilePath),
                                     linkRootNode.get(),
                                     nullptr /*cancelToken*/,
                                     &uploadOptions,
                                     &uploadTracker);
    ASSERT_EQ(API_OK, uploadTracker.waitForResult());
    const MegaHandle uploadedHandle = uploadTracker.resultNodeHandle;
    ASSERT_NE(uploadedHandle, UNDEF);

    // The owner gets the node from the action packet that would make the alert. The empty task
    // waits for the SDK thread to finish its current work, which normally includes that packet.
    ASSERT_TRUE(WaitFor(
        [this, uploadedHandle]()
        {
            return makeUniqueFrom(megaApi[0]->getNodeByHandle(uploadedHandle)) != nullptr;
        },
        60000))
        << "The owner did not get the uploaded node";
    ASSERT_TRUE(runOnSdkThread(*megaApi[0], [](MegaClient&) {}));
    const auto alerts = makeUniqueFrom(megaApi[0]->getUserAlerts());
    ASSERT_TRUE(findAlerts(alerts.get(), MegaUserAlert::TYPE_PUBLIC_UPLOAD, folderHandle).empty())
        << "A writable link upload made a public upload alert";
}

/**
 * @brief SdkTest.UserAlertPublicUploadFromActionPacket
 *
 * Only Webclient can upload to a file request, so this test calls the noting functions of
 * UserAlerts with real nodes, in the same order as the processing of a "t" action packet.
 *
 * Test steps:
 *  - Create a folder with a file and a subfolder, and a file in the subfolder
 *  - Note the nodes of a packet without "puf". Verify that there is no public upload alert.
 *  - Note the same nodes in a packet with "puf". Verify one alert for the folder, with the
 *    subfolder and the file. The file in the subfolder makes no alert, because the subfolder
 *    is new in the same packet.
 */
TEST_F(SdkTest, UserAlertPublicUploadFromActionPacket)
{
    ASSERT_NO_FATAL_FAILURE(getAccountWithAlerts(*this));

    const string folderName = "UserAlertPublicUploadFromActionPacket";
    TestFolder testFolder;
    ASSERT_NO_FATAL_FAILURE(prepareTestFolder(*this, folderName, testFolder));
    const MegaHandle folderHandle = testFolder.handle;
    auto& folder = testFolder.node;

    const auto topFile = sdk_test::uploadFile(megaApi[0].get(),
                                              sdk_test::LocalTempFile{"top_file.txt", 1},
                                              folder.get());
    ASSERT_TRUE(topFile);
    const MegaHandle subfolderHandle = createFolder(0, "subfolder", folder.get());
    ASSERT_NE(subfolderHandle, UNDEF);
    const auto subfolder = makeUniqueFrom(megaApi[0]->getNodeByHandle(subfolderHandle));
    ASSERT_NE(subfolder, nullptr);
    const auto innerFile = sdk_test::uploadFile(megaApi[0].get(),
                                                sdk_test::LocalTempFile{"inner_file.txt", 1},
                                                subfolder.get());
    ASSERT_TRUE(innerFile);

    const vector<MegaHandle> packetNodes{subfolderHandle,
                                         topFile->getHandle(),
                                         innerFile->getHandle()};
    auto processPacket = [this, &packetNodes](bool hasPublicUploadFolder)
    {
        return runOnSdkThread(*megaApi[0],
                              [&packetNodes, hasPublicUploadFolder](MegaClient& client)
                              {
                                  client.useralerts.beginNotingOwnNodes();
                                  for (const MegaHandle h: packetNodes)
                                  {
                                      if (const auto n = client.nodebyhandle(h))
                                      {
                                          client.useralerts.noteOwnNode(n->type, n->ctime, n.get());
                                      }
                                  }
                                  if (hasPublicUploadFolder)
                                  {
                                      client.useralerts.notePublicUploadFolder(
                                          MegaApi::base64ToHandle("wQgDgCTS"));
                                  }
                                  client.useralerts.convertNotedOwnNodes();
                              });
    };

    ASSERT_TRUE(processPacket(false));
    auto alerts = makeUniqueFrom(megaApi[0]->getUserAlerts());
    ASSERT_TRUE(findAlerts(alerts.get(), MegaUserAlert::TYPE_PUBLIC_UPLOAD, folderHandle).empty())
        << "A packet without \"puf\" made a public upload alert";

    ASSERT_TRUE(processPacket(true));
    alerts.reset(megaApi[0]->getUserAlerts());
    const auto found = findAlerts(alerts.get(), MegaUserAlert::TYPE_PUBLIC_UPLOAD, folderHandle);
    ASSERT_EQ(found.size(), 1u);
    const MegaUserAlert* a = found[0];
    ASSERT_EQ(a->getNumber(0), 1);
    ASSERT_EQ(a->getNumber(1), 1);
    ASSERT_EQ(a->getHandle(0), subfolderHandle);
    ASSERT_EQ(a->getHandle(1), topFile->getHandle());
    ASSERT_EQ(a->getHandle(2), INVALID_HANDLE);
    ASSERT_EQ(string(a->getTitle()), "1 folder and 1 file added to " + folderName);
    ASSERT_TRUE(
        findAlerts(alerts.get(), MegaUserAlert::TYPE_PUBLIC_UPLOAD, subfolderHandle).empty())
        << "The content of the uploaded folder made its own alert";
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
// Position of the "}" that closes the JSON object starting at "start", or npos if it has not
// arrived yet
static size_t findObjectEnd(const string& json, size_t start)
{
    int depth = 0;
    bool inString = false;
    for (size_t i = start; i < json.size(); i++)
    {
        const char c = json[i];
        if (inString)
        {
            if (c == '\\')
            {
                i++;
            }
            else if (c == '"')
            {
                inString = false;
            }
        }
        else if (c == '"')
        {
            inString = true;
        }
        else if (c == '{')
        {
            depth++;
        }
        else if (c == '}' && --depth == 0)
        {
            return i;
        }
    }
    return string::npos;
}

// The API adds "puf" at the end of the "t" action packet of an upload to a file request. Only
// Webclient can make such an upload, so this adds "puf" to the "t" action packets that the session
// with this sid gets, and sets the parsing mode of those responses.
static void addPublicUploadFolderToScResponses(const string& sid, bool streaming)
{
    globalMegaTestHooks.interceptSCRequest =
        [sessionParam = "&sid=" + Base64::btoa(sid), streaming](std::unique_ptr<HttpReq>& pendingsc)
    {
        static const string treePacket = R"({"a":"t",)";
        static const string publicUploadFolder = R"(,"puf":"wQgDgCTS")";
        if (!pendingsc || pendingsc->posturl.find(sessionParam) == string::npos ||
            pendingsc->in.empty() || pendingsc->in.front() != '{' ||
            pendingsc->in.find(publicUploadFolder) != string::npos)
        {
            return;
        }

        // "puf" goes at the end of a packet, so every "t" packet must have arrived. Until then
        // the response is left as it is. The old parsing mode waits for the whole response, so
        // this is called again then.
        string& in = pendingsc->in;
        vector<size_t> packetEnds;
        for (size_t pos = in.find(treePacket); pos != string::npos;
             pos = in.find(treePacket, pos + treePacket.size()))
        {
            const size_t end = findObjectEnd(in, pos);
            if (end == string::npos)
            {
                return;
            }
            packetEnds.push_back(end);
        }
        if (packetEnds.empty())
        {
            return;
        }

        size_t added = 0;
        for (auto it = packetEnds.rbegin(); it != packetEnds.rend(); it++)
        {
            in.insert(*it, publicUploadFolder);
            added += publicUploadFolder.size();
        }

        const string mode = streaming ? R"("apm":0,)" : R"("apm":1,)";
        in.insert(1, mode);
        added += mode.size();

        if (pendingsc->contentlength >= 0)
        {
            pendingsc->contentlength += static_cast<m_off_t>(added);
        }
    };
}

// Session 0 creates a folder. Session 1 of the same account gets it from a "t" action packet
// with "puf", which goes through the real parsing: sc_newnodes() or the filters of the streaming
// parser, and readnode().
static void checkPublicUploadFromActionPacket(SdkTest& test, bool streaming)
{
    ASSERT_NO_FATAL_FAILURE(getAccountWithAlerts(test));
    constexpr unsigned receiverIndex = 1;
    test.megaApi.resize(receiverIndex + 1);
    test.mApi.resize(receiverIndex + 1);
    test.configureTestInstance(receiverIndex, test.mApi[0].email, test.mApi[0].pwd);
    ASSERT_EQ(
        API_OK,
        test.asyncRequestLogin(receiverIndex, test.mApi[0].email.c_str(), test.mApi[0].pwd.c_str())
            ->waitForResult());
    ASSERT_NO_FATAL_FAILURE(test.fetchnodes(receiverIndex));
    auto& receiver = *test.megaApi[receiverIndex];
    ASSERT_TRUE(waitForAlertsCatchup(test, receiverIndex, 120000));

    const string folderName =
        string("UserAlertPublicUploadFromActionPacket") + (streaming ? "Streaming" : "Legacy");
    TestFolder testFolder;
    ASSERT_NO_FATAL_FAILURE(prepareTestFolder(test, folderName, testFolder));
    const MegaHandle folderHandle = testFolder.handle;
    ASSERT_TRUE(SdkTest::WaitFor(
        [&receiver, folderHandle]()
        {
            return makeUniqueFrom(receiver.getNodeByHandle(folderHandle)) != nullptr;
        },
        60000));
    auto& folder = testFolder.node;

    string receiverSid;
    ASSERT_TRUE(runOnSdkThread(receiver,
                               [&receiverSid](MegaClient& client)
                               {
                                   receiverSid = client.sid;
                               }));
    ASSERT_FALSE(receiverSid.empty());
    addPublicUploadFolderToScResponses(receiverSid, streaming);
    MrProper resetHook{[]()
                       {
                           globalMegaTestHooks.interceptSCRequest = nullptr;
                       }};
    ASSERT_TRUE(resetUserAlertsUpdate(test, receiverIndex));
    const MegaHandle uploadedHandle = test.createFolder(0, "uploaded_folder", folder.get());
    ASSERT_NE(uploadedHandle, UNDEF);

    ASSERT_TRUE(waitForUserAlertsUpdate(
        test,
        receiverIndex,
        [folderHandle](MegaUserAlertList* delivered)
        {
            return !findAlerts(delivered, MegaUserAlert::TYPE_PUBLIC_UPLOAD, folderHandle).empty();
        },
        60000))
        << "onUserAlertsUpdate did not deliver the public upload alert from the \"t\" action "
           "packet with \"puf\"";

    const auto alerts = makeUniqueFrom(receiver.getUserAlerts());
    const auto found = findAlerts(alerts.get(), MegaUserAlert::TYPE_PUBLIC_UPLOAD, folderHandle);
    ASSERT_EQ(found.size(), 1u);
    ASSERT_EQ(found[0]->getNumber(0), 1);
    ASSERT_EQ(found[0]->getNumber(1), 0);
    ASSERT_EQ(found[0]->getHandle(0), uploadedHandle);
    ASSERT_EQ(found[0]->getHandle(1), INVALID_HANDLE);
    ASSERT_EQ(found[0]->getUserHandle(), UNDEF);

    // The action packets of the session that created the node have no "puf"
    const auto executorAlerts = makeUniqueFrom(test.megaApi[0]->getUserAlerts());
    ASSERT_TRUE(
        findAlerts(executorAlerts.get(), MegaUserAlert::TYPE_PUBLIC_UPLOAD, folderHandle).empty());
}

/**
 * @brief SdkTest.UserAlertPublicUploadFromActionPacketLegacy
 *
 * Test steps:
 *  - Log in a second session to the same account
 *  - Create a folder from the first session. Its "t" action packet gets "puf", and the second
 *    session parses it in the old (non-streaming) mode.
 *  - Verify the public upload alert of the second session, and no alert in the first one
 */
TEST_F(SdkTest, UserAlertPublicUploadFromActionPacketLegacy)
{
    ASSERT_NO_FATAL_FAILURE(checkPublicUploadFromActionPacket(*this, false));
}

/**
 * @brief SdkTest.UserAlertPublicUploadFromActionPacketStreaming
 *
 * The same as UserAlertPublicUploadFromActionPacketLegacy, but the second session parses the
 * action packet in streaming mode.
 */
TEST_F(SdkTest, UserAlertPublicUploadFromActionPacketStreaming)
{
    ASSERT_NO_FATAL_FAILURE(checkPublicUploadFromActionPacket(*this, true));
}
#endif

// Helpers for the manual tests of uploads to a file request. Only Webclient can upload to a file
// request (the "pp" command), so a person does that part while the test waits. Run one of them
// alone, without --INSTANCES, and with --gtest_also_run_disabled_tests.
static constexpr unsigned FILE_REQUEST_MANUAL_TIMEOUT_MS = 5 * 60 * 1000;

struct FileRequestFolder: TestFolder
{
    string name;
};

// Creates a folder with a unique name and prints the steps for the person
static void prepareFileRequestFolder(SdkTest& test,
                                     FileRequestFolder& folder,
                                     const string& uploadStep)
{
    ASSERT_NO_FATAL_FAILURE(getAccountWithAlerts(test));
    folder.name = "FileRequest_" + std::to_string(m_time());
    ASSERT_NO_FATAL_FAILURE(prepareTestFolder(test, folder.name, folder));

    auto& api = *test.megaApi[0];
    const std::unique_ptr<char[]> email(api.getMyEmail());
    std::cout << "\n=== Manual steps, within " << FILE_REQUEST_MANUAL_TIMEOUT_MS / 60000
              << " minutes ===\n"
              << "1. Log in to Webclient as " << email.get() << "\n"
              << "2. Create a file request for the folder \"" << folder.name << "\"\n"
              << "3. Open the file request link in a private window, without a MEGA session\n"
              << "4. " << uploadStep << "\n"
              << std::endl;
}

// All public upload alerts, printed so that a person can see what the API sent
static vector<std::unique_ptr<MegaUserAlert>> publicUploadAlerts(MegaApi& api, const string& source)
{
    vector<std::unique_ptr<MegaUserAlert>> result;
    const auto alerts = makeUniqueFrom(api.getUserAlerts());
    for (int i = 0; alerts && i < alerts->size(); i++)
    {
        const MegaUserAlert* a = alerts->get(i);
        if (a->getType() != MegaUserAlert::TYPE_PUBLIC_UPLOAD)
        {
            continue;
        }

        std::unique_ptr<char[]> nodeB64(MegaApi::handleToBase64(a->getNodeHandle()));
        std::cout << source << ": node " << nodeB64.get() << ", folders " << a->getNumber(0)
                  << ", files " << a->getNumber(1) << ", handles";
        for (unsigned j = 0; a->getHandle(j) != INVALID_HANDLE; j++)
        {
            std::unique_ptr<char[]> b64(MegaApi::handleToBase64(a->getHandle(j)));
            std::cout << " " << b64.get();
        }
        std::cout << std::endl;
        result.emplace_back(a->copy());
    }
    return result;
}

/**
 * @brief SdkTest.DISABLED_UserAlertPublicUploadFilesManual
 *
 * Test steps:
 *  - Create a folder with a unique name and print the instructions
 *  - In Webclient, a person creates a file request for that folder and uploads two files to it
 *    from a private window without a MEGA session
 *  - Verify the live alert. It is made only if the action packets have "puf".
 *  - Fetch the account from the server and verify the alert made from the sc50 "puu" entries
 */
TEST_F(SdkTest, DISABLED_UserAlertPublicUploadFilesManual)
{
    FileRequestFolder requestFolder;
    ASSERT_NO_FATAL_FAILURE(
        prepareFileRequestFolder(*this,
                                 requestFolder,
                                 "Upload exactly two files, within one minute"));

    // Uploads to the same folder within 5 minutes are combined into one alert
    auto checkAlert = [this, &requestFolder](const string& source)
    {
        const auto children = makeUniqueFrom(megaApi[0]->getChildren(
            makeUniqueFrom(megaApi[0]->getNodeByHandle(requestFolder.handle)).get()));
        ASSERT_NE(children, nullptr);
        ASSERT_EQ(children->size(), 2) << source;
        std::set<MegaHandle> uploaded;
        for (int i = 0; i < children->size(); i++)
        {
            uploaded.insert(children->get(i)->getHandle());
        }

        const auto alerts = makeUniqueFrom(megaApi[0]->getUserAlerts());
        const auto found =
            findAlerts(alerts.get(), MegaUserAlert::TYPE_PUBLIC_UPLOAD, requestFolder.handle);
        ASSERT_EQ(found.size(), 1u) << source;
        const MegaUserAlert* a = found[0];
        ASSERT_STREQ(a->getName(), requestFolder.name.c_str()) << source;
        ASSERT_STREQ(a->getPath(), ("/" + requestFolder.name).c_str()) << source;
        ASSERT_EQ(a->getUserHandle(), UNDEF) << source;
        ASSERT_EQ(a->getEmail(), nullptr) << source;
        ASSERT_EQ(a->getNumber(0), 0) << source;
        ASSERT_EQ(a->getNumber(1), 2) << source;
        ASSERT_EQ((std::set<MegaHandle>{a->getHandle(0), a->getHandle(1)}), uploaded) << source;
        ASSERT_EQ(a->getHandle(2), INVALID_HANDLE) << source;
        ASSERT_STREQ(a->getHeading(), "File request") << source;
        ASSERT_EQ(string(a->getTitle()), "2 files added to " + requestFolder.name) << source;
        ASSERT_TRUE(a->getRelevant()) << source;
    };

    // The live alert is made from the "t" action packets, only when they have "puf"
    ASSERT_TRUE(WaitFor(
        [this, &requestFolder]()
        {
            const auto alerts = makeUniqueFrom(megaApi[0]->getUserAlerts());
            const auto found =
                findAlerts(alerts.get(), MegaUserAlert::TYPE_PUBLIC_UPLOAD, requestFolder.handle);
            return found.size() == 1 && found[0]->getNumber(1) == 2;
        },
        FILE_REQUEST_MANUAL_TIMEOUT_MS))
        << "No live alert with two uploaded files";
    ASSERT_NO_FATAL_FAILURE(checkAlert("live alert"));
    std::cout << "Live alert OK. Checking the alert from sc50." << std::endl;

    ASSERT_NO_FATAL_FAILURE(reloadFromServer(*this));
    ASSERT_NO_FATAL_FAILURE(checkAlert("alert from sc50"));
    std::cout << "Alert from sc50 OK." << std::endl;
}

/**
 * @brief SdkTest.DISABLED_UserAlertPublicUploadFolderManual
 *
 * A "puu" entry in sc50 has no node type. This test checks that an uploaded folder is still
 * counted as a folder, and prints the alerts to show how the API sends a folder upload.
 *
 * Test steps:
 *  - Create a folder with a unique name and print the instructions
 *  - In Webclient, a person creates a file request for that folder and uploads one folder with
 *    two files and no subfolders, from a private window without a MEGA session
 *  - Verify that live alerts were made, and that the uploaded folder is counted as a folder
 *  - Fetch the account from the server and verify the same for the alerts from sc50
 */
TEST_F(SdkTest, DISABLED_UserAlertPublicUploadFolderManual)
{
    FileRequestFolder requestFolder;
    ASSERT_NO_FATAL_FAILURE(
        prepareFileRequestFolder(*this,
                                 requestFolder,
                                 "Upload exactly one folder with two files and no subfolders"));

    MegaHandle uploadedFolder = UNDEF;
    ASSERT_TRUE(WaitFor(
        [this, &requestFolder, &uploadedFolder]()
        {
            const auto folder = makeUniqueFrom(megaApi[0]->getNodeByHandle(requestFolder.handle));
            const auto children = makeUniqueFrom(megaApi[0]->getChildren(folder.get()));
            if (!children || children->size() != 1 || !children->get(0)->isFolder())
            {
                return false;
            }
            const auto files = makeUniqueFrom(megaApi[0]->getChildren(children->get(0)));
            uploadedFolder = children->get(0)->getHandle();
            return files && files->size() == 2;
        },
        FILE_REQUEST_MANUAL_TIMEOUT_MS))
        << "The uploaded folder with two files did not arrive";
    // The empty task waits for the SDK thread to finish its current work, which normally
    // includes the action packets of the upload
    ASSERT_TRUE(runOnSdkThread(*megaApi[0], [](MegaClient&) {}));

    // An uploaded folder must be in the folder part of the handles, never in the file part
    auto checkFolderCounted =
        [uploadedFolder](const vector<std::unique_ptr<MegaUserAlert>>& alerts, const string& source)
    {
        for (const auto& a: alerts)
        {
            const auto folders = static_cast<unsigned>(a->getNumber(0));
            const auto total = folders + static_cast<unsigned>(a->getNumber(1));
            for (unsigned i = folders; i < total; i++)
            {
                ASSERT_NE(a->getHandle(i), uploadedFolder)
                    << source << ": the uploaded folder is counted as a file";
            }
        }
    };

    // The account can have alerts from older uploads, so only the alerts of this upload count
    const auto live = publicUploadAlerts(*megaApi[0], "live");
    ASSERT_TRUE(
        std::any_of(live.begin(),
                    live.end(),
                    [&requestFolder, uploadedFolder](const std::unique_ptr<MegaUserAlert>& a)
                    {
                        return a->getNodeHandle() == requestFolder.handle ||
                               a->getNodeHandle() == uploadedFolder;
                    }))
        << "No live alert for the folder upload";
    ASSERT_NO_FATAL_FAILURE(checkFolderCounted(live, "live"));
    std::cout << "Live alerts OK. Checking the alerts from sc50." << std::endl;

    ASSERT_NO_FATAL_FAILURE(reloadFromServer(*this));
    const auto fromSc50 = publicUploadAlerts(*megaApi[0], "sc50");
    ASSERT_NO_FATAL_FAILURE(checkFolderCounted(fromSc50, "sc50"));
    std::cout << "Alerts from sc50 OK." << std::endl;
}

/**
 * @brief SdkTest.DISABLED_UserAlertLinkActivityManual
 *
 * The API counts only the accesses to a public link from an IP other than the one that created
 * the link, and adds the link activity to sc50 about a minute later. A test on one machine cannot
 * make such an access, so a person does it while the test waits. Run it alone, without
 * --INSTANCES, and with --gtest_also_run_disabled_tests.
 *
 * Test steps:
 *  - Upload a file to a new folder, create a public link for the file, and print the link
 *  - A person opens the link from another IP, without a MEGA session, and downloads the file
 *  - Fetch the account from the server every 30 seconds, until sc50 has the link activity
 *  - Verify the link activity alert made from the real data of the API
 */
TEST_F(SdkTest, DISABLED_UserAlertLinkActivityManual)
{
    ASSERT_NO_FATAL_FAILURE(getAccountWithAlerts(*this));

    const string folderName = "LinkActivity_" + std::to_string(m_time());
    TestFolder testFolder;
    ASSERT_NO_FATAL_FAILURE(prepareTestFolder(*this, folderName, testFolder));
    const string linkedFileName = "linked_file.txt";
    auto linkedFile = sdk_test::uploadFile(megaApi[0].get(),
                                           sdk_test::LocalTempFile{linkedFileName, 1},
                                           testFolder.node.get());
    ASSERT_TRUE(linkedFile);
    const string link = createPublicLink(0, linkedFile.get(), 0, maxTimeout, false);
    linkedFile.reset(megaApi[0]->getNodeByHandle(linkedFile->getHandle()));
    ASSERT_NE(linkedFile, nullptr);
    const MegaHandle linkedHandle = linkedFile->getHandle();
    const MegaHandle publicHandle = linkedFile->getPublicHandle();
    ASSERT_NE(publicHandle, INVALID_HANDLE);
    const m_time_t linkTime = m_time();

    constexpr unsigned timeoutMinutes = 10;
    std::cout << "\n=== Manual steps, within " << timeoutMinutes << " minutes ===\n"
              << "1. Open this link from another IP, for example from a phone on mobile data,\n"
              << "   without a MEGA session: " << link << "\n"
              << "2. Download the file\n"
              << std::endl;

    // The account is fetched from the server again and again, because only a full fetch
    // requests sc50
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(timeoutMinutes);
    std::unique_ptr<MegaUserAlertList> alerts;
    for (;;)
    {
        std::this_thread::sleep_for(std::chrono::seconds(30));
        ASSERT_NO_FATAL_FAILURE(reloadFromServer(*this));
        alerts.reset(megaApi[0]->getUserAlerts());
        if (!findAlerts(alerts.get(), MegaUserAlert::TYPE_LINK_ACTIVITY, linkedHandle).empty())
        {
            break;
        }
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline)
            << "sc50 has no link activity for the link after " << timeoutMinutes << " minutes";
        std::cout << "No link activity yet, fetching again in 30 seconds" << std::endl;
    }

    const auto found = findAlerts(alerts.get(), MegaUserAlert::TYPE_LINK_ACTIVITY, linkedHandle);
    ASSERT_EQ(found.size(), 1u);
    const MegaUserAlert* a = found[0];
    std::cout << "Link activity: " << a->getNumber(0) << " views, " << a->getNumber(1)
              << " downloads, first access " << a->getTimestamp(1) << ", alert time "
              << a->getTimestamp(0) << std::endl;
    ASSERT_EQ(a->getHandle(0), publicHandle);
    ASSERT_STREQ(a->getName(), linkedFileName.c_str());
    ASSERT_STREQ(a->getPath(), ("/" + folderName + "/" + linkedFileName).c_str());
    ASSERT_GE(a->getNumber(0) + a->getNumber(1), 1);
    ASSERT_EQ(a->getUserHandle(), UNDEF);
    ASSERT_EQ(a->getEmail(), nullptr);
    ASSERT_STREQ(a->getHeading(), "Link activity");

    // The API sets "ts" and "td" after the link was created. The margin allows for clock skew.
    constexpr m_time_t clockMargin = 60;
    ASSERT_GE(a->getTimestamp(1), linkTime - clockMargin);
    ASSERT_LE(a->getTimestamp(1), m_time() + clockMargin);
    ASSERT_GE(a->getTimestamp(0), linkTime - clockMargin);
    ASSERT_LE(a->getTimestamp(0), m_time() + clockMargin);
    std::cout << "Link activity alert OK." << std::endl;
}

// Makes account 0 process this sc50 (user alerts) response, and waits until the app gets the
// alerts through onUserAlertsUpdate(). After sc50 the list is null, so the app loads all the
// alerts again.
static void processSc50Response(SdkTest& test, const string& sc50Response)
{
    auto& api = *test.megaApi[0];
#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    // The account is fetched from the server, so the SDK requests sc50 itself, and the hook
    // replaces the response. The hook runs on the SDK thread right before the response is
    // parsed, so an earlier onUserAlertsUpdate() cannot be taken for this one.
    auto replaced = std::make_shared<std::atomic<bool>>(false);
    ASSERT_TRUE(runOnSdkThread(api,
                               [&test, &sc50Response, replaced](MegaClient& client)
                               {
                                   client.megaTestHooks.interceptSCUserAlertsResponse =
                                       [&test, sc50Response, replaced](string& in)
                                   {
                                       in = sc50Response;
                                       test.mApi[0].userAlertsUpdated = false;
                                       test.mApi[0].userAlertList.reset();
                                       replaced->store(true);
                                   };
                               }));
    MrProper resetHook{[&api]()
                       {
                           runOnSdkThread(api,
                                          [](MegaClient& client)
                                          {
                                              client.megaTestHooks.interceptSCUserAlertsResponse =
                                                  nullptr;
                                          });
                       }};
    ASSERT_NO_FATAL_FAILURE(reloadFromServer(test));
    ASSERT_TRUE(waitForUserAlertsUpdate(
        test,
        0,
        [replaced](MegaUserAlertList* delivered)
        {
            return replaced->load() && delivered == nullptr;
        },
        120000))
        << "onUserAlertsUpdate did not deliver the alerts of the sc50 response";
#else
    // Without the test hooks, the response is given to the parser of sc50 directly
    ASSERT_TRUE(resetUserAlertsUpdate(test, 0));
    bool processed = false;
    ASSERT_TRUE(runOnSdkThread(
        api,
        [&sc50Response, &processed](MegaClient& client)
        {
            // the state of the client when the sc50 response arrives
            client.useralerts.begincatchup = true;
            client.useralerts.catchupdone = false;

            JSON json;
            json.begin(sc50Response.c_str());
            json.enterobject();
            processed = client.useralerts.procsc_useralert(json);
            client.app->useralerts_updated(nullptr, int(client.useralerts.alerts.size()));
        }));
    ASSERT_TRUE(processed);
    ASSERT_TRUE(waitForUserAlertsUpdate(
        test,
        0,
        [](MegaUserAlertList* delivered)
        {
            return delivered == nullptr;
        },
        60000));
#endif
}

/**
 * @brief SdkTest.UserAlertLinkActivityAndPublicUploadFromSc50
 *
 * The API can send link activity and file request uploads in the sc50 response at login.
 * It sends "puu" only for uploads to a file request (the "pp" command), which the SDK cannot
 * make. It sends "ls" only for accesses from an IP other than the one that created the link,
 * which a test on one machine cannot make. So this test builds the entries itself to check
 * combining, the seen state and the getter values. A "puu" entry has no node type, so one of
 * the entries is an uploaded folder.
 *
 * Test steps:
 *  - Upload two files to a folder, create a subfolder, and create a public link for the first file
 *  - Fetch the account from the server, and replace its sc50 response with link activity entries
 *    and file request uploads: the two files, the subfolder, and a link and a node that the
 *    account does not have
 *  - Verify that onUserAlertsUpdate delivers the alerts
 *  - Verify the alerts, that the three uploads are combined into one alert, that the subfolder
 *    is counted as a folder, and the alerts of the link and the node that are not found
 *  - Acknowledge the alerts and verify that they are seen
 *  - Resume the session and verify the alerts are loaded from the local cache
 */
TEST_F(SdkTest, UserAlertLinkActivityAndPublicUploadFromSc50)
{
    ASSERT_NO_FATAL_FAILURE(getAccountWithAlerts(*this));

    const string folderName = "UserAlertLinkActivityAndPublicUploadFromSc50";
    TestFolder testFolder;
    ASSERT_NO_FATAL_FAILURE(prepareTestFolder(*this, folderName, testFolder));
    const MegaHandle folderHandle = testFolder.handle;
    auto& folder = testFolder.node;

    const string linkedFileName = "linked_file.txt";
    auto linkedFile = sdk_test::uploadFile(megaApi[0].get(),
                                           sdk_test::LocalTempFile{linkedFileName, 1},
                                           folder.get());
    ASSERT_TRUE(linkedFile);
    auto otherFile = sdk_test::uploadFile(megaApi[0].get(),
                                          sdk_test::LocalTempFile{"other_file.txt", 1},
                                          folder.get());
    ASSERT_TRUE(otherFile);
    const MegaHandle uploadedFolder = createFolder(0, "uploaded_folder", folder.get());
    ASSERT_NE(uploadedFolder, UNDEF);
    createPublicLink(0, linkedFile.get(), 0, maxTimeout, false /*isFreeAccount*/);
    linkedFile.reset(megaApi[0]->getNodeByHandle(linkedFile->getHandle()));
    const MegaHandle publicHandle = linkedFile->getPublicHandle();
    ASSERT_NE(publicHandle, INVALID_HANDLE);

    constexpr int64_t views = 142;
    constexpr int64_t downloads = 37;
    const int64_t firstAccess = m_time() - 3600;
    std::unique_ptr<char[]> ph(MegaApi::handleToBase64(publicHandle));
    std::unique_ptr<char[]> h1(MegaApi::handleToBase64(linkedFile->getHandle()));
    std::unique_ptr<char[]> h2(MegaApi::handleToBase64(otherFile->getHandle()));
    std::unique_ptr<char[]> h3(MegaApi::handleToBase64(uploadedFolder));

    // Handles of a link and of a node that the account does not have, for example because they
    // were deleted after the activity or the upload
    const string unknownPublicHandle = "zzzzzzzz";
    const string unknownNodeHandle = "yyyyyyyy";

    // A last seen time delta larger than the time deltas of the entries makes them not seen
    std::ostringstream sc50;
    sc50 << R"({"c":[)" << R"({"t":"ls","ph":")" << unknownPublicHandle << R"(","v":1,"d":2,"ts":)"
         << firstAccess << R"(,"td":40},)" << R"({"t":"ls","ph":")" << ph.get() << R"(","v":)"
         << views << R"(,"d":)" << downloads << R"(,"ts":)" << firstAccess << R"(,"td":30},)"
         << R"({"t":"puu","puf":"wQgDgCTS","h":")" << h1.get() << R"(","a":"x","td":20},)"
         << R"({"t":"puu","puf":"wQgDgCTS","h":")" << h3.get() << R"(","a":"x","td":15},)"
         << R"({"t":"puu","puf":"wQgDgCTS","h":")" << h2.get() << R"(","a":"x","td":10},)"
         << R"({"t":"puu","puf":"wQgDgCTS","h":")" << unknownNodeHandle << R"(","a":"x","td":5})"
         << R"(],"ltd":600})";
    const string sc50Response = sc50.str();
    ASSERT_NO_FATAL_FAILURE(processSc50Response(*this, sc50Response));

    auto checkAlerts = [&](MegaUserAlertList* alerts, bool seen)
    {
        const auto foundLs =
            findAlerts(alerts, MegaUserAlert::TYPE_LINK_ACTIVITY, linkedFile->getHandle());
        ASSERT_EQ(foundLs.size(), 1u);
        const MegaUserAlert* ls = foundLs[0];
        ASSERT_STREQ(ls->getTypeString(), "LINK_ACTIVITY");
        ASSERT_EQ(ls->getNodeHandle(), linkedFile->getHandle());
        ASSERT_STREQ(ls->getName(), linkedFileName.c_str());
        ASSERT_EQ(ls->getHandle(0), publicHandle);
        ASSERT_EQ(ls->getNumber(0), views);
        ASSERT_EQ(ls->getNumber(1), downloads);
        ASSERT_EQ(ls->getTimestamp(1), firstAccess);
        ASSERT_NEAR(static_cast<double>(ls->getTimestamp(0)),
                    static_cast<double>(m_time() - 30),
                    600);
        ASSERT_EQ(ls->getUserHandle(), UNDEF);
        ASSERT_STREQ(ls->getHeading(), "Link activity");
        ASSERT_EQ(string(ls->getTitle()),
                  "New activity on link " + linkedFileName + " (142 views, 37 downloads)");
        ASSERT_TRUE(ls->getRelevant());
        ASSERT_EQ(ls->getSeen(), seen);

        const auto foundPu = findAlerts(alerts, MegaUserAlert::TYPE_PUBLIC_UPLOAD, folderHandle);
        ASSERT_EQ(foundPu.size(), 1u) << "The uploads to the same folder must be combined";
        const MegaUserAlert* pu = foundPu[0];
        ASSERT_STREQ(pu->getName(), folderName.c_str());
        ASSERT_EQ(pu->getNumber(0), 1) << "The uploaded folder must be counted as a folder";
        ASSERT_EQ(pu->getNumber(1), 2);
        ASSERT_EQ(pu->getHandle(0), uploadedFolder);
        ASSERT_EQ(pu->getHandle(1), linkedFile->getHandle());
        ASSERT_EQ(pu->getHandle(2), otherFile->getHandle());
        ASSERT_EQ(pu->getHandle(3), INVALID_HANDLE);
        ASSERT_EQ(string(pu->getTitle()), "1 folder and 2 files added to " + folderName);
        ASSERT_TRUE(pu->getRelevant());
        ASSERT_EQ(pu->getSeen(), seen);

        // The node of a link that the account does not have is not found
        const auto unknownLs = findAlerts(alerts, MegaUserAlert::TYPE_LINK_ACTIVITY, UNDEF);
        ASSERT_EQ(unknownLs.size(), 1u);
        ASSERT_EQ(unknownLs[0]->getHandle(0), MegaApi::base64ToHandle(unknownPublicHandle.c_str()));
        ASSERT_EQ(unknownLs[0]->getName(), nullptr);
        ASSERT_EQ(unknownLs[0]->getPath(), nullptr);
        ASSERT_EQ(unknownLs[0]->getNumber(0), 1);
        ASSERT_EQ(unknownLs[0]->getNumber(1), 2);
        ASSERT_EQ(string(unknownLs[0]->getTitle()),
                  "New activity on your shared link (1 view, 2 downloads)");
        ASSERT_TRUE(unknownLs[0]->getRelevant());
        ASSERT_EQ(unknownLs[0]->getSeen(), seen);

        // The folder of an upload that the account does not have is not known, and the upload
        // is not combined with the others
        const auto unknownPu = findAlerts(alerts, MegaUserAlert::TYPE_PUBLIC_UPLOAD, UNDEF);
        ASSERT_EQ(unknownPu.size(), 1u);
        ASSERT_EQ(unknownPu[0]->getName(), nullptr);
        ASSERT_EQ(unknownPu[0]->getPath(), nullptr);
        ASSERT_EQ(unknownPu[0]->getNumber(0), 0);
        ASSERT_EQ(unknownPu[0]->getNumber(1), 1);
        ASSERT_EQ(unknownPu[0]->getHandle(0), MegaApi::base64ToHandle(unknownNodeHandle.c_str()));
        ASSERT_EQ(unknownPu[0]->getHandle(1), INVALID_HANDLE);
        ASSERT_STREQ(unknownPu[0]->getHeading(), "File request");
        ASSERT_EQ(string(unknownPu[0]->getTitle()), "New files uploaded to file request");
        ASSERT_TRUE(unknownPu[0]->getRelevant());
        ASSERT_EQ(unknownPu[0]->getSeen(), seen);
    };

    auto alerts = makeUniqueFrom(megaApi[0]->getUserAlerts());
    ASSERT_NO_FATAL_FAILURE(checkAlerts(alerts.get(), false));

    ASSERT_TRUE(resetUserAlertsUpdate(*this, 0));
    ASSERT_EQ(API_OK, doAckUserAlerts(0));
    ASSERT_TRUE(waitForUserAlertsUpdate(
        *this,
        0,
        [](MegaUserAlertList*)
        {
            return true;
        },
        60000));
    alerts.reset(megaApi[0]->getUserAlerts());
    ASSERT_NO_FATAL_FAILURE(checkAlerts(alerts.get(), true));

    // restart the app and load the alerts from the local cache
    ASSERT_TRUE(waitForCommitDb(mApi[0], megaApi[0].get(), "sc50_alerts_commit.txt"));
    std::unique_ptr<char[]> session(dumpSession(0));
    ASSERT_NO_FATAL_FAILURE(locallogout(0));
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get(), 0));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));
    alerts.reset(megaApi[0]->getUserAlerts());
    ASSERT_NO_FATAL_FAILURE(checkAlerts(alerts.get(), true));
}

/**
 * @brief SdkTest.UserAlertPublicUploadFromSc50NotCombinedWithSeen
 *
 * The sc50 response sends the last seen time delta "ltd" after the "c" entries. File request
 * uploads that the user has already seen are combined like the ones not seen yet. An upload that
 * the user has not seen must not be combined into an alert that the user has already seen.
 *
 * Test steps:
 *  - Upload three files to a folder
 *  - Fetch the account from the server, and replace its sc50 response with three file request
 *    uploads to the folder: two older and one newer than the last seen time
 *  - Verify that the two older uploads are combined into one seen alert, and that the newer one
 *    has its own alert that is not seen
 */
TEST_F(SdkTest, UserAlertPublicUploadFromSc50NotCombinedWithSeen)
{
    ASSERT_NO_FATAL_FAILURE(getAccountWithAlerts(*this));

    const string folderName = "UserAlertPublicUploadFromSc50NotCombinedWithSeen";
    TestFolder testFolder;
    ASSERT_NO_FATAL_FAILURE(prepareTestFolder(*this, folderName, testFolder));
    const MegaHandle folderHandle = testFolder.handle;
    auto& folder = testFolder.node;

    const auto seenFile = sdk_test::uploadFile(megaApi[0].get(),
                                               sdk_test::LocalTempFile{"seen_file.txt", 1},
                                               folder.get());
    ASSERT_TRUE(seenFile);
    const auto otherSeenFile =
        sdk_test::uploadFile(megaApi[0].get(),
                             sdk_test::LocalTempFile{"other_seen_file.txt", 1},
                             folder.get());
    ASSERT_TRUE(otherSeenFile);
    const auto newFile = sdk_test::uploadFile(megaApi[0].get(),
                                              sdk_test::LocalTempFile{"new_file.txt", 1},
                                              folder.get());
    ASSERT_TRUE(newFile);
    std::unique_ptr<char[]> h1(MegaApi::handleToBase64(seenFile->getHandle()));
    std::unique_ptr<char[]> h2(MegaApi::handleToBase64(otherSeenFile->getHandle()));
    std::unique_ptr<char[]> h3(MegaApi::handleToBase64(newFile->getHandle()));

    // The uploads are less than 5 minutes apart, so the seen state alone decides the combining
    std::ostringstream sc50;
    sc50 << R"({"c":[)" << R"({"t":"puu","puf":"wQgDgCTS","h":")" << h1.get()
         << R"(","a":"x","td":250},)" << R"({"t":"puu","puf":"wQgDgCTS","h":")" << h2.get()
         << R"(","a":"x","td":200},)" << R"({"t":"puu","puf":"wQgDgCTS","h":")" << h3.get()
         << R"(","a":"x","td":100})" << R"(],"ltd":150})";
    const string sc50Response = sc50.str();
    ASSERT_NO_FATAL_FAILURE(processSc50Response(*this, sc50Response));

    const auto alerts = makeUniqueFrom(megaApi[0]->getUserAlerts());
    const auto found = findAlerts(alerts.get(), MegaUserAlert::TYPE_PUBLIC_UPLOAD, folderHandle);
    ASSERT_EQ(found.size(), 2u) << "A new upload was combined into an alert that was seen";
    ASSERT_EQ(found[0]->getNumber(1), 2) << "The uploads that were seen were not combined";
    ASSERT_EQ(found[0]->getHandle(0), seenFile->getHandle());
    ASSERT_EQ(found[0]->getHandle(1), otherSeenFile->getHandle());
    ASSERT_EQ(found[0]->getHandle(2), INVALID_HANDLE);
    ASSERT_TRUE(found[0]->getSeen());
    ASSERT_EQ(found[1]->getHandle(0), newFile->getHandle());
    ASSERT_EQ(found[1]->getHandle(1), INVALID_HANDLE);
    ASSERT_FALSE(found[1]->getSeen());
}
}
