/**
 * @file sdk_test_user_attributes.cpp
 * @brief This file defines tests that involve interactions with User attributes. They include
 * operations like:
 *   - Set and get attribute using generic function
 *   - Set and get attribute using dedicated function
 *   - Delete attribute
 */

#include "api_request_hook.h"
#include "mega/scoped_helpers.h"
#include "megaapi_impl.h"
#include "SdkTest_test.h"
#include "SdkTestSyncNodesOperations.h"

#include <gmock/gmock.h>

#include <atomic>
#include <charconv>

namespace
{

/**
 * @class SdkTestUserAttribute
 * @brief Setup an account with a certain user.
 *
 */
class SdkTestUserAttribute: public SdkTest
{
protected:
    void testStaticInformation(int at, const std::string& name, const std::string& longName)
    {
        ASSERT_GE(megaApi.size(), 1u);
        ASSERT_EQ(megaApi[0]->userAttributeFromString(name.c_str()), at);
        ASSERT_STREQ(megaApi[0]->userAttributeToString(at), name.c_str());
        ASSERT_STREQ(megaApi[0]->userAttributeToLongName(at), longName.c_str());
    }

    void testGenericSet(int at, ErrorCodes err)
    {
        ASSERT_GE(megaApi.size(), 1u);

        RequestTracker setAttrTracker(megaApi[0].get());
        megaApi[0]->setUserAttribute(at, "", &setAttrTracker);
        ASSERT_EQ(setAttrTracker.waitForResult(), err)
            << "Unexpected result of setUserAttribute() for "
            << megaApi[0]->userAttributeToLongName(at);
    }

    void testGenericGet(int at, const std::vector<ErrorCodes>& results, MegaUser* user = nullptr)
    {
        RequestTracker getAttrTracker(megaApi[0].get());
        megaApi[0]->getUserAttribute(user, at, &getAttrTracker);
        EXPECT_THAT(results, testing::Contains(getAttrTracker.waitForResult()))
            << "Unexpected result of getUserAttribute() for "
            << megaApi[0]->userAttributeToLongName(at);
    }

    template<typename T>
    void testValue(int at,
                   std::function<void(RequestTracker&)> get,
                   std::function<void(T, RequestTracker&)> set = nullptr,
                   const std::vector<T>& alternatives = {})
    {
        ASSERT_GE(megaApi.size(), 1u);
        string attributeName = megaApi[0]->userAttributeToLongName(at);
        T originalValue{};
        bool removeAttribute = false;

        if (get)
        {
            // get original attribute value
            auto [ec, v] = testValueGetOnly<T>(at, get);
            ASSERT_FALSE(HasFatalFailure());
            ASSERT_THAT(ec, testing::AnyOf(API_OK, API_ENOENT));
            originalValue = std::move(v);
            // Check if private encrypted attribute was set to blank. Caller should pass the value
            // which represents blank value for such attributes As an example - for Camera folder
            // and Chat folder one can pass UNDEF as third alternative parameter.
            removeAttribute = (ec == API_ENOENT) ||
                              (alternatives.size() == 3 && originalValue == alternatives[2]);
        }

        ASSERT_GE(alternatives.size(), 2u);
        T newValue = originalValue == alternatives[0] ? alternatives[1] : alternatives[0];

        // set new value to attribute
        {
            RequestTracker setAttrTracker(megaApi[0].get());
            set(newValue, setAttrTracker);
            ASSERT_EQ(API_OK, setAttrTracker.waitForResult())
                << "Failed to set " << attributeName << " to new value";

            if (!get)
                return; // nothing more to test here

            // confirm that it worked
            auto [ec, v] = testValueGetOnly<T>(at, get);
            ASSERT_FALSE(HasFatalFailure());
            ASSERT_EQ(ec, API_OK);
            ASSERT_EQ(v, newValue);
        }

        // set attribute back to original value
        {
            RequestTracker setAttrTracker(megaApi[0].get());
            if (removeAttribute)
            {
                megaApi[0]->deleteUserAttribute(at, &setAttrTracker);
                ASSERT_EQ(API_OK, setAttrTracker.waitForResult())
                    << "Failed to deleteUserAttribute() " << attributeName;
            }
            else
            {
                set(originalValue, setAttrTracker);
                ASSERT_EQ(API_OK, setAttrTracker.waitForResult())
                    << "Failed to set " << attributeName << " to original value";

                // confirm that it worked
                auto [ec, v] = testValueGetOnly<T>(at, get);
                ASSERT_FALSE(HasFatalFailure());
                ASSERT_EQ(ec, API_OK);
                ASSERT_EQ(v, originalValue);
            }
        }
    }

    template<typename T>
    void testRawPointer(int at,
                        std::function<void(RequestTracker&)> get,
                        std::function<void(T*, RequestTracker&)> set = nullptr,
                        const std::vector<std::shared_ptr<T>>& alternatives = {})
    {
        ASSERT_GE(megaApi.size(), 1u);
        string attributeName = megaApi[0]->userAttributeToLongName(at);
        std::unique_ptr<T> originalValue;
        bool removeAttribute = false;

        if (get)
        {
            // get original attribute value
            RequestTracker getAttrTracker(megaApi[0].get());
            get(getAttrTracker);
            ErrorCodes ec = getAttrTracker.waitForResult();
            if (ec == API_ENOENT)
            {
                removeAttribute = true;
            }
            else
            {
                ASSERT_EQ(API_OK, ec) << "Failed to get " << attributeName;
                ASSERT_NO_FATAL_FAILURE(originalValue.reset(
                    std::get<T*>(getRelevantPointer<T*>(at, *getAttrTracker.request))->copy()));
            }
        }

        if (!set)
            return; // nothing left to do here

        ASSERT_GE(alternatives.size(), 2u);
        std::shared_ptr<T> newValue{
            (originalValue && equalValues(*originalValue, *alternatives[0])) ? alternatives[1] :
                                                                               alternatives[0]};

        // set new value to attribute
        {
            RequestTracker setAttrTracker(megaApi[0].get());
            set(newValue.get(), setAttrTracker);
            ASSERT_EQ(API_OK, setAttrTracker.waitForResult())
                << "Failed to set " << attributeName << " to new value";

            if (!get)
                return; // nothing more to test here

            // confirm that it worked
            RequestTracker getAttrTracker(megaApi[0].get());
            get(getAttrTracker);
            ASSERT_EQ(API_OK, getAttrTracker.waitForResult());
            T* v{};
            ASSERT_NO_FATAL_FAILURE(
                v = std::get<T*>(getRelevantPointer<T*>(at, *getAttrTracker.request)));
            ASSERT_TRUE(equalValues(*v, *newValue));
        }

        // set attribute back to original value
        {
            RequestTracker setAttrTracker(megaApi[0].get());
            if (removeAttribute)
            {
                megaApi[0]->deleteUserAttribute(at, &setAttrTracker);
                ASSERT_EQ(API_OK, setAttrTracker.waitForResult())
                    << "Failed to deleteUserAttribute() " << attributeName;
            }
            else
            {
                set(originalValue.get(), setAttrTracker);
                ASSERT_EQ(API_OK, setAttrTracker.waitForResult())
                    << "Failed to set " << attributeName << " to original value";

                // confirm that it worked
                RequestTracker getAttrTracker(megaApi[0].get());
                get(getAttrTracker);
                ASSERT_EQ(API_OK, getAttrTracker.waitForResult());
                T* v{};
                ASSERT_NO_FATAL_FAILURE(
                    v = std::get<T*>(getRelevantPointer<T*>(at, *getAttrTracker.request)));
                ASSERT_TRUE(equalValues(*v, *originalValue));
            }
        }
    }

private:
    template<typename T>
    std::tuple<ErrorCodes, T> testValueGetOnly(int at, std::function<void(RequestTracker&)> get)
    {
        RequestTracker getAttrTracker(megaApi[0].get());
        get(getAttrTracker);
        ErrorCodes ec = getAttrTracker.waitForResult();
        T originalValue = ec == API_OK ? getRelevantValue<T>(at, *getAttrTracker.request) : T{};
        return {ec, originalValue};
    }

    template<typename T>
    T getNumericValueFromText(const std::string& text) const
    {
        if constexpr (std::is_same_v<T, bool>)
        {
            EXPECT_EQ(text.size(), 1);
            return text.size() == 1 && text[0] == '1';
        }
        else
        {
            T v{};
            auto [ptr, error] = std::from_chars(text.data(), text.data() + text.size(), v);
            EXPECT_EQ(error, std::errc{});
            return v;
        }
    }

    template<typename T>
    T getRelevantValue(int at, const MegaRequest& request) const
    {
        bool testFlag = false;

        switch (at)
        {
            case MegaApi::USER_ATTR_RUBBISH_TIME:
            case MegaApi::USER_ATTR_STORAGE_STATE:
                return static_cast<T>(request.getNumber());
            case MegaApi::USER_ATTR_COOKIE_SETTINGS:
                return static_cast<T>(request.getNumDetails());
            case MegaApi::USER_ATTR_CAMERA_UPLOADS_FOLDER:
            case MegaApi::USER_ATTR_MY_CHAT_FILES_FOLDER:
                return static_cast<T>(request.getNodeHandle());
            case MegaApi::USER_ATTR_LAST_PSA:
            {
                EXPECT_THAT(request.getText(), testing::NotNull());
                T v{};
                if (request.getText())
                {
                    std::string textB64{request.getText()};
                    std::string text{Base64::atob(textB64)};
                    v = getNumericValueFromText<T>(text);
                }
                return v;
            }
            case MegaApi::USER_ATTR_DISABLE_VERSIONS:
            case MegaApi::USER_ATTR_CONTACT_LINK_VERIFICATION:
            case MegaApi::USER_ATTR_VISIBLE_WELCOME_DIALOG:
            case MegaApi::USER_ATTR_VISIBLE_TERMS_OF_SERVICE:
                testFlag = true;
                [[fallthrough]];
            default:
            {
                EXPECT_THAT(request.getText(), testing::NotNull());
                T v = request.getText() == nullptr ? T{} :
                                                     getNumericValueFromText<T>(request.getText());

                if (testFlag)
                {
                    EXPECT_EQ(v, request.getFlag());
                }

                return v;
            }
        }
    }

    template<typename T>
    std::variant<MegaStringMap*, MegaPushNotificationSettings*>
        getRelevantPointer(int at, const MegaRequest& request) const
    {
        switch (at)
        {
            case MegaApi::USER_ATTR_PUSH_SETTINGS:
                return const_cast<MegaPushNotificationSettings*>(
                    request.getMegaPushNotificationSettings());
            default:
                return request.getMegaStringMap();
        }
    }

    static bool equalValues(const MegaPushNotificationSettings& first,
                            const MegaPushNotificationSettings& second)
    {
        return static_cast<const MegaPushNotificationSettingsPrivate&>(first) ==
               static_cast<const MegaPushNotificationSettingsPrivate&>(second);
    }

    static bool equalValues(const MegaStringMap& first, const MegaStringMap& second)
    {
        return *static_cast<const MegaStringMapPrivate&>(first).getMap() ==
               *static_cast<const MegaStringMapPrivate&>(second).getMap();
    }
};

template<>
std::string SdkTestUserAttribute::getRelevantValue<std::string>([[maybe_unused]] int at,
                                                                const MegaRequest& request) const
{
    EXPECT_THAT(request.getText(), testing::NotNull());
    return request.getText() ? request.getText() : "";
}

/**
 * @brief SdkTestUserAttribute.NoAccess
 */
TEST_F(SdkTestUserAttribute, NoAccess)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_AUTHRING;
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "*!authring", "AUTHRING"));
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EACCESS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    at = MegaApi::USER_ATTR_ED25519_PUBLIC_KEY;
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "+puEd255", "ED25519_PUBK"));
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EACCESS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    at = MegaApi::USER_ATTR_CU25519_PUBLIC_KEY;
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "+puCu255", "CU25519_PUBK"));
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EACCESS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    at = MegaApi::USER_ATTR_KEYRING;
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "*keyring", "KEYRING"));
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EACCESS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    at = MegaApi::USER_ATTR_SIG_RSA_PUBLIC_KEY;
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "+sigPubk", "SIG_RSA_PUBK"));
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EACCESS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    at = MegaApi::USER_ATTR_SIG_CU255_PUBLIC_KEY;
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "+sigCu255", "SIG_CU255_PUBK"));
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EACCESS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    at = 29; // ATTR_AUTHCU255 (deprecated)
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "*!authCu255", "AUTHCU255"));
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EACCESS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_EARGS, API_ENOENT}));

    at = MegaApi::USER_ATTR_MY_BACKUPS_FOLDER;
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!bak", "MY_BACKUPS_FOLDER"));
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EACCESS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    at = MegaApi::USER_ATTR_JSON_SYNC_CONFIG_DATA;
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "*~jscd", "JSON_SYNC_CONFIG_DATA"));
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EARGS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    at = 37; // ATTR_KEYS
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!keys", "KEYS"));
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EACCESS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));
}

/**
 * @brief SdkTestUserAttribute.Lastname
 */
TEST_F(SdkTestUserAttribute, Lastname)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(2));

    int at = MegaApi::USER_ATTR_LASTNAME;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "lastname", "LASTNAME"));

    // test generic interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<std::string>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            api->getUserAttribute(at, &tracker);
        },
        [api = megaApi[0].get(), at](std::string newValue, RequestTracker& tracker)
        {
            api->setUserAttribute(at, newValue.c_str(), &tracker);
        },
        {"LastName 1", "LastName 2"}));

    // test generic getUserAttribute for other user
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}, megaApi[1]->getMyUser()));
}

/**
 * @brief SdkTestUserAttribute.PasswordReminder
 */
TEST_F(SdkTestUserAttribute, PasswordReminder)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_PWD_REMINDER;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!prd", "PWD_REMINDER"));

    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EARGS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));
}

/**
 * @brief SdkTestUserAttribute.DisableVersions
 */
TEST_F(SdkTestUserAttribute, DisableVersions)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_DISABLE_VERSIONS;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!dv", "DISABLE_VERSIONS"));

    // test generic interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<bool>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            api->getUserAttribute(at, &tracker);
        },
        [api = megaApi[0].get(), at](bool newValue, RequestTracker& tracker)
        {
            std::string v{std::to_string(newValue)};
            api->setUserAttribute(at, v.c_str(), &tracker);
        },
        {true, false}));

    // test dedicated interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<bool>(
        at,
        [api = megaApi[0].get()](RequestTracker& tracker)
        {
            api->getFileVersionsOption(&tracker);
        },
        [api = megaApi[0].get()](bool newValue, RequestTracker& tracker)
        {
            api->setFileVersionsOption(newValue, &tracker);
        },
        {true, false}));
}

/**
 * @brief SdkTestUserAttribute.ContactLinkVerification
 */
TEST_F(SdkTestUserAttribute, ContactLinkVerification)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_CONTACT_LINK_VERIFICATION;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^clv", "CONTACT_LINK_VERIFICATION"));

    // test generic interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<bool>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            api->getUserAttribute(at, &tracker);
        },
        [api = megaApi[0].get(), at](bool newValue, RequestTracker& tracker)
        {
            std::string v{std::to_string(newValue)};
            api->setUserAttribute(at, v.c_str(), &tracker);
        },
        {true, false}));

    // test dedicated interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<bool>(
        at,
        [api = megaApi[0].get()](RequestTracker& tracker)
        {
            api->getContactLinksOption(&tracker);
        },
        [api = megaApi[0].get()](bool newValue, RequestTracker& tracker)
        {
            api->setContactLinksOption(newValue, &tracker);
        },
        {true, false}));
}

/**
 * @brief SdkTestUserAttribute.VisibleWelcomeDialog
 */
TEST_F(SdkTestUserAttribute, VisibleWelcomeDialog)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_VISIBLE_WELCOME_DIALOG;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!weldlg", "VISIBLE_WELCOME_DIALOG"));

    // test generic interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<bool>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            api->getUserAttribute(at, &tracker);
        },
        [api = megaApi[0].get(), at](bool newValue, RequestTracker& tracker)
        {
            std::string v{std::to_string(newValue)};
            api->setUserAttribute(at, v.c_str(), &tracker);
        },
        {true, false}));

    // test dedicated interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<bool>(
        at,
        [api = megaApi[0].get()](RequestTracker& tracker)
        {
            api->getVisibleWelcomeDialog(&tracker);
        },
        [api = megaApi[0].get()](bool newValue, RequestTracker& tracker)
        {
            api->setVisibleWelcomeDialog(newValue, &tracker);
        },
        {true, false}));
}

/**
 * @brief SdkTestUserAttribute.VisibleTermsOfService
 */
TEST_F(SdkTestUserAttribute, VisibleTermsOfService)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_VISIBLE_TERMS_OF_SERVICE;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!tos", "VISIBLE_TERMS_OF_SERVICE"));

    // test generic interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<bool>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            api->getUserAttribute(at, &tracker);
        },
        [api = megaApi[0].get(), at](int newValue, RequestTracker& tracker)
        {
            std::string v{std::to_string(newValue)};
            api->setUserAttribute(at, v.c_str(), &tracker);
        },
        {true, false}));

    // test dedicated interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<bool>(
        at,
        [api = megaApi[0].get()](RequestTracker& tracker)
        {
            api->getVisibleTermsOfService(&tracker);
        },
        [api = megaApi[0].get()](bool newValue, RequestTracker& tracker)
        {
            api->setVisibleTermsOfService(newValue, &tracker);
        },
        {true, false}));
}

/**
 * @brief SdkTestUserAttribute.CookieSettings
 */
TEST_F(SdkTestUserAttribute, CookieSettings)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_COOKIE_SETTINGS;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!csp", "COOKIE_SETTINGS"));

    // test generic getUserAttribute (cannot be set using setUserAttribute)
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    // test dedicated interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<int>(
        at,
        [api = megaApi[0].get()](RequestTracker& tracker)
        {
            api->getCookieSettings(&tracker);
        },
        [api = megaApi[0].get()](int newValue, RequestTracker& tracker)
        {
            api->setCookieSettings(newValue, &tracker);
        },
        {1, 0}));
}

/**
 * @brief SdkTestUserAttribute.NoCallKit
 */
TEST_F(SdkTestUserAttribute, NoCallKit)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_NO_CALLKIT;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!nokit", "NO_CALLKIT"));

    // test generic interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<int>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            api->getUserAttribute(at, &tracker);
        },
        [api = megaApi[0].get(), at](int newValue, RequestTracker& tracker)
        {
            std::string v{std::to_string(newValue)};
            api->setUserAttribute(at, v.c_str(), &tracker);
        },
        {1, 0}));
}

/**
 * @brief SdkTestUserAttribute.RubbishTime
 */
TEST_F(SdkTestUserAttribute, RubbishTime)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_RUBBISH_TIME;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!rubbishtime", "RUBBISH_TIME"));

    // test generic interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<int>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            api->getUserAttribute(at, &tracker);
        },
        [api = megaApi[0].get(), at](int newValue, RequestTracker& tracker)
        {
            std::string v{std::to_string(newValue)};
            api->setUserAttribute(at, v.c_str(), &tracker);
        },
        {1, 2}));

    // test dedicated interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<int>(
        at,
        [api = megaApi[0].get()](RequestTracker& tracker)
        {
            api->getRubbishBinAutopurgePeriod(&tracker);
        },
        [api = megaApi[0].get()](int newValue, RequestTracker& tracker)
        {
            api->setRubbishBinAutopurgePeriod(newValue, &tracker);
        },
        {1, 2}));
}

/**
 * @brief SdkTestUserAttribute.LastPSA
 */
TEST_F(SdkTestUserAttribute, LastPSA)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_LAST_PSA;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!lastPsa", "LAST_PSA"));

    // test generic interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<int>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            api->getUserAttribute(at, &tracker);
        },
        [api = megaApi[0].get(), at](int newValue, RequestTracker& tracker)
        {
            std::string v{std::to_string(newValue)};
            api->setUserAttribute(at, v.c_str(), &tracker);
        },
        {1, 2}));

    // test dedicated interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<int>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            // has no dedicated interface for getting it
            api->getUserAttribute(at, &tracker);
        },
        [api = megaApi[0].get()](int newValue, RequestTracker& tracker)
        {
            api->setPSA(newValue, &tracker);
        },
        {1, 0}));
}

/**
 * @brief SdkTestUserAttribute.StorageState
 */
TEST_F(SdkTestUserAttribute, StorageState)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_STORAGE_STATE;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!usl", "STORAGE_STATE"));

    // test generic getUserAttribute (cannot be set using setUserAttribute)
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));
}

/**
 * @brief SdkTestUserAttribute.CameraUploadsFolder
 */
TEST_F(SdkTestUserAttribute, CameraUploadsFolder)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_CAMERA_UPLOADS_FOLDER;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "*!cam", "CAMERA_UPLOADS_FOLDER"));

    // test generic getUserAttribute (cannot be set using setUserAttribute)
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    // create 2 folders
    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    RequestTracker folderTracker1(megaApi[0].get());
    megaApi[0]->createFolder("TestCameraFolder1", rootnode.get(), &folderTracker1);
    RequestTracker folderTracker2(megaApi[0].get());
    megaApi[0]->createFolder("TestCameraFolder2", rootnode.get(), &folderTracker2);
    ASSERT_EQ(folderTracker1.waitForResult(), API_OK);
    ASSERT_EQ(folderTracker2.waitForResult(), API_OK);

    // test dedicated interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<MegaHandle>(
        at,
        [api = megaApi[0].get()](RequestTracker& tracker)
        {
            api->getCameraUploadsFolder(&tracker);
        },
        [api = megaApi[0].get()](MegaHandle newValue, RequestTracker& tracker)
        {
            api->setCameraUploadsFolder(newValue, &tracker);
        },
        {folderTracker1.getNodeHandle(), folderTracker2.getNodeHandle(), UNDEF}));
}

/**
 * @brief SdkTestUserAttribute.MyChatFilesFolder
 */
TEST_F(SdkTestUserAttribute, MyChatFilesFolder)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_MY_CHAT_FILES_FOLDER;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "*!cf", "MY_CHAT_FILES_FOLDER"));

    // test generic getUserAttribute (cannot be set using setUserAttribute)
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_OK, API_ENOENT}));

    // create 2 folders
    std::unique_ptr<MegaNode> rootnode{megaApi[0]->getRootNode()};
    RequestTracker folderTracker1(megaApi[0].get());
    megaApi[0]->createFolder("TestChatFilesFolder1", rootnode.get(), &folderTracker1);
    RequestTracker folderTracker2(megaApi[0].get());
    megaApi[0]->createFolder("TestChatFilesFolder2", rootnode.get(), &folderTracker2);
    ASSERT_EQ(folderTracker1.waitForResult(), API_OK);
    ASSERT_EQ(folderTracker2.waitForResult(), API_OK);

    // test dedicated interfaces
    ASSERT_NO_FATAL_FAILURE(testValue<MegaHandle>(
        at,
        [api = megaApi[0].get()](RequestTracker& tracker)
        {
            api->getMyChatFilesFolder(&tracker);
        },
        [api = megaApi[0].get()](MegaHandle newValue, RequestTracker& tracker)
        {
            api->setMyChatFilesFolder(newValue, &tracker);
        },
        {folderTracker1.getNodeHandle(), folderTracker2.getNodeHandle(), UNDEF}));
}

/**
 * @brief SdkTestUserAttribute.LastInteraction
 */
TEST_F(SdkTestUserAttribute, LastInteraction)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_LAST_INTERACTION;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "*!lstint", "LAST_INT"));

    std::string v1{"0:1710410495"};
    std::unique_ptr<char[]> v1b64(megaApi[0]->binaryToBase64(v1.c_str(), v1.size()));
    std::shared_ptr<MegaStringMap> alternative1{MegaStringMap::createInstance()};
    alternative1->set("BODjmzqzD3g", v1b64.get());
    std::string v2{"0:1710410496"};
    std::unique_ptr<char[]> v2b64(megaApi[0]->binaryToBase64(v2.c_str(), v2.size()));
    std::shared_ptr<MegaStringMap> alternative2{MegaStringMap::createInstance()};
    alternative2->set("BODjmzqzD3g", v2b64.get());

    // test generic interfaces
    ASSERT_NO_FATAL_FAILURE(testRawPointer<MegaStringMap>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            api->getUserAttribute(at, &tracker);
        },
        [api = megaApi[0].get(), at](MegaStringMap* newValue, RequestTracker& tracker)
        {
            api->setUserAttribute(at, newValue, &tracker);
        },
        {alternative1, alternative2}));
}

/**
 * @brief SdkTestUserAttribute.PushSettings
 */
TEST_F(SdkTestUserAttribute, PushSettings)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    int at = MegaApi::USER_ATTR_PUSH_SETTINGS;

    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "^!ps", "PUSH_SETTINGS"));

    // test generic getUserAttribute (cannot be set using setUserAttribute)
    ASSERT_NO_FATAL_FAILURE(testRawPointer<MegaPushNotificationSettings>(
        at,
        [api = megaApi[0].get(), at](RequestTracker& tracker)
        {
            api->getUserAttribute(at, &tracker);
        }));

    // test dedicated interfaces
    std::shared_ptr<MegaPushNotificationSettings> alternative1{
        MegaPushNotificationSettings::createInstance()};
    std::shared_ptr<MegaPushNotificationSettings> alternative2{
        MegaPushNotificationSettings::createInstance()};
    alternative2->enableContacts(!alternative1->isContactsEnabled());
    ASSERT_NO_FATAL_FAILURE(testRawPointer<MegaPushNotificationSettings>(
        at,
        [api = megaApi[0].get()](RequestTracker& tracker)
        {
            api->getPushNotificationSettings(&tracker);
        },
        [api = megaApi[0].get()](MegaPushNotificationSettings* newValue, RequestTracker& tracker)
        {
            api->setPushNotificationSettings(newValue, &tracker);
        },
        {alternative1, alternative2}));
}

// Helpers shared by the pinned items tests below.
namespace
{

int clearPinnedItems(MegaApi* api)
{
    const std::unique_ptr<MegaHandleList> empty{MegaHandleList::createInstance()};
    RequestTracker tracker{api};
    api->resetPinnedItems(empty.get(), &tracker);
    return tracker.waitForResult();
}

int pinNode(MegaApi* api, MegaHandle h)
{
    RequestTracker tracker{api};
    api->pinNode(h, &tracker);
    return tracker.waitForResult();
}

int unpinNode(MegaApi* api, MegaHandle h)
{
    RequestTracker tracker{api};
    api->unpinNode(h, &tracker);
    return tracker.waitForResult();
}

int resetPinnedItems(MegaApi* api, const std::vector<MegaHandle>& order)
{
    const std::unique_ptr<MegaHandleList> handles{MegaHandleList::createInstance()};
    for (const MegaHandle h: order)
    {
        handles->addMegaHandle(h);
    }
    RequestTracker tracker{api};
    api->resetPinnedItems(handles.get(), &tracker);
    return tracker.waitForResult();
}

std::vector<MegaHandle> pinnedItemHandles(const MegaPinnedItemList& items)
{
    std::vector<MegaHandle> handles;
    for (unsigned i = 0; i < items.size(); ++i)
    {
        handles.push_back(items.get(i)->getNodeHandle());
    }
    return handles;
}

// Reads the pinned items and waits for the answer. Never call it from inside an SDK callback: the
// thread that would run the request is the one blocked waiting for it.
int readPinnedItems(MegaApi* api, std::unique_ptr<MegaPinnedItemList>& items)
{
    RequestTracker tracker{api};
    api->getPinnedItems(&tracker);
    const int result = tracker.waitForResult();
    if (result == API_OK)
    {
        const MegaPinnedItemList* const list = tracker.request->getMegaPinnedItemList();
        items.reset(list ? list->copy() : nullptr); // the request owns what it reported
    }
    return result;
}

std::unique_ptr<MegaPinnedItemList> getPinnedItemsNow(MegaApi* api)
{
    std::unique_ptr<MegaPinnedItemList> items;
    readPinnedItems(api, items);
    return items;
}

std::vector<MegaHandle> pinnedItemHandles(MegaApi* api)
{
    const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
    if (!items)
    {
        return {};
    }
    return pinnedItemHandles(*items);
}

// Returns nullptr if the handle is not pinned. The returned item belongs to `items`.
const MegaPinnedItem* findPinnedItem(const MegaPinnedItemList& items, MegaHandle h)
{
    for (unsigned i = 0; i < items.size(); ++i)
    {
        if (items.get(i)->getNodeHandle() == h)
        {
            return items.get(i);
        }
    }
    return nullptr;
}

// Counts the times the pinned items are reported as changed. The SDK stores the handle an
// overwritten file has now by itself, and it does that without a request the app can see, so this
// is what tells the test that the write happened -- and how many times, which is what the version
// and the resolved nodes it remembers are there to keep down to one.
class PinnedItemsUpdateCounter: public MegaGlobalListener
{
public:
    void onUsersUpdate(MegaApi*, MegaUserList* users) override
    {
        for (int i = 0; users && i < users->size(); ++i)
        {
            if (users->get(i)->hasChanged(MegaUser::CHANGE_TYPE_PINNED_ITEMS))
            {
                ++mUpdates;
            }
        }
    }

    int updates() const
    {
        return mUpdates.load();
    }

private:
    std::atomic<int> mUpdates{0};
};

} // namespace

/**
 * @brief SdkTestUserAttribute.PinnedItems
 *
 * Exercises the dedicated pinned items interface end to end: the storage format is private to the
 * SDK, items keep the order the user chose, records outlive their nodes but are reported as
 * inaccessible, and the number of items is capped.
 */
TEST_F(SdkTestUserAttribute, PinnedItems)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    const int at = MegaApi::USER_ATTR_PINNED_ITEMS;
    ASSERT_NO_FATAL_FAILURE(testStaticInformation(at, "*!pin", "PINNED_ITEMS"));

    // The storage format belongs to the SDK, so the generic interfaces must refuse it.
    ASSERT_NO_FATAL_FAILURE(testGenericSet(at, API_EARGS));
    ASSERT_NO_FATAL_FAILURE(testGenericGet(at, {API_EARGS}));

    MegaApi* const api = megaApi[0].get();
    ASSERT_EQ(PinnedItems::MAX_PIN_ITEMS, 10u);

    // The attribute belongs to the account, so leave it empty however this test ends.
    ASSERT_EQ(clearPinnedItems(api), API_OK) << "Failed to clear the pinned items to begin with";
    const auto cleanup = makeScopedDestructor(
        [api]()
        {
            clearPinnedItems(api);
        });

    ASSERT_THAT(pinnedItemHandles(api), testing::IsEmpty());

    // Everything this test creates lives under one folder, so that it can be taken away again
    // even when an assertion stops the test early. The account is shared with the other tests.
    const std::unique_ptr<MegaNode> cloud{api->getRootNode()};
    ASSERT_THAT(cloud, testing::NotNull());
    const MegaHandle rootHandle = createFolder(0, "pinned_items_test", cloud.get());
    ASSERT_NE(rootHandle, UNDEF);
    const auto removeFolder = makeScopedDestructor(
        [this, api, rootHandle]()
        {
            doDeleteNode(0, std::unique_ptr<MegaNode>{api->getNodeByHandle(rootHandle)}.get());
        });
    const std::unique_ptr<MegaNode> root{api->getNodeByHandle(rootHandle)};
    ASSERT_THAT(root, testing::NotNull());

    const MegaHandle first = createFolder(0, "pinned_first", root.get());
    ASSERT_NE(first, UNDEF);
    const MegaHandle second = createFolder(0, "pinned_second", root.get());
    ASSERT_NE(second, UNDEF);

    // --- pinning
    ASSERT_EQ(pinNode(api, first), API_OK);
    ASSERT_EQ(pinNode(api, second), API_OK);

    int64_t firstTs = 0;
    int64_t secondTs = 0;
    {
        const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
        ASSERT_THAT(items, testing::NotNull());
        ASSERT_EQ(items->size(), 2u);
        EXPECT_EQ(items->get(0)->getNodeHandle(), first) << "items must come back in pin order";
        EXPECT_EQ(items->get(0)->getPosition(), 0);
        EXPECT_TRUE(items->get(0)->isAccessible());
        EXPECT_GT(items->get(0)->getTimestamp(), 0);
        EXPECT_EQ(items->get(1)->getNodeHandle(), second);
        EXPECT_EQ(items->get(1)->getPosition(), 1);
        EXPECT_TRUE(items->get(1)->isAccessible());

        // the node is handed over with the item, so that the app does not have to look it up
        const std::unique_ptr<MegaNode> firstNode{items->get(0)->getMegaNode()};
        ASSERT_THAT(firstNode, testing::NotNull());
        EXPECT_EQ(firstNode->getHandle(), first);
        const std::unique_ptr<MegaNode> secondNode{items->get(1)->getMegaNode()};
        ASSERT_THAT(secondNode, testing::NotNull());
        EXPECT_EQ(secondNode->getHandle(), second);
        firstTs = items->get(0)->getTimestamp();
        secondTs = items->get(1)->getTimestamp();
    }

    // pinning something already pinned changes nothing
    ASSERT_EQ(pinNode(api, first), API_OK);
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(first, second));

    // a handle that is not a node handle, or that names no node, cannot be pinned
    EXPECT_EQ(pinNode(api, INVALID_HANDLE), API_EARGS);
    EXPECT_EQ(unpinNode(api, INVALID_HANDLE), API_EARGS);
    EXPECT_EQ(pinNode(api, 0xAABB000000000001ull), API_EARGS) << "not a 6-byte node handle";
    {
        RequestTracker tracker{api};
        api->resetPinnedItems(nullptr, &tracker);
        EXPECT_EQ(tracker.waitForResult(), API_EARGS);
    }

    // --- reordering keeps the moment each item was pinned
    ASSERT_EQ(resetPinnedItems(api, {second, first}), API_OK);
    {
        const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
        ASSERT_THAT(items, testing::NotNull());
        ASSERT_EQ(items->size(), 2u);
        EXPECT_EQ(items->get(0)->getNodeHandle(), second);
        EXPECT_EQ(items->get(0)->getPosition(), 0);
        EXPECT_EQ(items->get(0)->getTimestamp(), secondTs) << "reordering must not re-stamp items";
        EXPECT_EQ(items->get(1)->getNodeHandle(), first);
        EXPECT_EQ(items->get(1)->getPosition(), 1);
        EXPECT_EQ(items->get(1)->getTimestamp(), firstTs);
    }

    // a repeated handle is rejected, and nothing is written
    EXPECT_EQ(resetPinnedItems(api, {first, first}), API_EARGS);
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(second, first));

    // --- accessibility follows the node, the record stays put
    const std::unique_ptr<MegaNode> rubbish{api->getRubbishNode()};
    ASSERT_THAT(rubbish, testing::NotNull());
    ASSERT_EQ(doMoveNode(0,
                         nullptr,
                         std::unique_ptr<MegaNode>{api->getNodeByHandle(first)}.get(),
                         rubbish.get()),
              API_OK);
    {
        const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
        ASSERT_THAT(items, testing::NotNull());
        ASSERT_EQ(items->size(), 2u) << "a record must outlive its node reaching the rubbish bin";
        const MegaPinnedItem* item = findPinnedItem(*items, first);
        ASSERT_THAT(item, testing::NotNull());
        EXPECT_FALSE(item->isAccessible()) << "a node in the rubbish bin is not accessible";
        const std::unique_ptr<MegaNode> node{item->getMegaNode()};
        ASSERT_THAT(node, testing::NotNull())
            << "the node is still in the account, so it is still reported for the app to label";
        EXPECT_EQ(node->getHandle(), first);
        const MegaPinnedItem* untouched = findPinnedItem(*items, second);
        ASSERT_THAT(untouched, testing::NotNull());
        EXPECT_TRUE(untouched->isAccessible());
    }

    // restoring the node makes it accessible again, without any write
    ASSERT_EQ(doMoveNode(0,
                         nullptr,
                         std::unique_ptr<MegaNode>{api->getNodeByHandle(first)}.get(),
                         root.get()),
              API_OK);
    {
        const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
        ASSERT_THAT(items, testing::NotNull());
        const MegaPinnedItem* item = findPinnedItem(*items, first);
        ASSERT_THAT(item, testing::NotNull());
        EXPECT_TRUE(item->isAccessible()) << "a restored node must be accessible again";
        EXPECT_EQ(item->getTimestamp(), firstTs);
    }

    // the same holds once the node is gone for good
    ASSERT_EQ(doDeleteNode(0, std::unique_ptr<MegaNode>{api->getNodeByHandle(first)}.get()),
              API_OK);
    {
        const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
        ASSERT_THAT(items, testing::NotNull());
        ASSERT_EQ(items->size(), 2u) << "a record must outlive the removal of its node";
        const MegaPinnedItem* item = findPinnedItem(*items, first);
        ASSERT_THAT(item, testing::NotNull());
        EXPECT_FALSE(item->isAccessible());
        EXPECT_EQ(item->getMegaNode(), nullptr)
            << "nothing is left of the node, so there is nothing to report";
    }

    // an inaccessible item can still be reordered, so that the user does not lose it just by
    // rearranging the list
    ASSERT_EQ(resetPinnedItems(api, {first, second}), API_OK);
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(first, second));

    // a handle that is not pinned yet must name a node that exists
    const MegaHandle gone = createFolder(0, "pinned_gone", root.get());
    ASSERT_NE(gone, UNDEF);
    ASSERT_EQ(doDeleteNode(0, std::unique_ptr<MegaNode>{api->getNodeByHandle(gone)}.get()), API_OK);
    EXPECT_EQ(resetPinnedItems(api, {first, second, gone}), API_ENOENT);
    EXPECT_EQ(resetPinnedItems(api, {first, second, INVALID_HANDLE}), API_EARGS);
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(first, second))
        << "a rejected order must not disturb the stored items";

    // --- unpinning leaves the other records intact
    ASSERT_EQ(unpinNode(api, first), API_OK);
    {
        const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
        ASSERT_THAT(items, testing::NotNull());
        ASSERT_EQ(items->size(), 1u);
        EXPECT_EQ(items->get(0)->getNodeHandle(), second);
        EXPECT_EQ(items->get(0)->getPosition(), 0) << "positions must be renumbered";
        EXPECT_EQ(items->get(0)->getTimestamp(), secondTs);
    }

    // unpinning something that is not pinned changes nothing
    EXPECT_EQ(unpinNode(api, first), API_OK);
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(second));

    // --- a pinned file that is overwritten
    {
        // Overwriting a file makes a new node and keeps the old one as a version of it, so the
        // record ends up naming a version rather than the file. The item must still stand for the
        // file the user pinned.
        RequestTracker versioning{api};
        api->getFileVersionsOption(&versioning);
        const int read = versioning.waitForResult();
        ASSERT_TRUE(read == API_OK || read == API_ENOENT) << "cannot read the versioning option";
        const bool versionsWereDisabled = read == API_OK && versioning.request->getFlag();
        ASSERT_EQ(doSetFileVersionsOption(0, false), API_OK) << "false = versioning not disabled";
        const auto restoreVersioning = makeScopedDestructor(
            [this, versionsWereDisabled]()
            {
                doSetFileVersionsOption(0, versionsWereDisabled);
            });

        const std::string filename = "pinned_versioned.txt";
        ASSERT_TRUE(createFile(filename, false)) << "Cannot create " << filename;
        const auto removeLocalFile = makeScopedDestructor(
            [this, &filename]()
            {
                deleteFile(filename);
            });

        MegaHandle original = UNDEF;
        ASSERT_EQ(doStartUpload(0,
                                &original,
                                filename.c_str(),
                                root.get(),
                                nullptr,
                                MegaApi::INVALID_CUSTOM_MOD_TIME,
                                nullptr,
                                false,
                                false,
                                nullptr),
                  API_OK);
        ASSERT_NE(original, UNDEF);
        ASSERT_EQ(pinNode(api, original), API_OK);

        int64_t firstVersionTs = 0;
        {
            const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
            ASSERT_THAT(items, testing::NotNull());
            const MegaPinnedItem* item = findPinnedItem(*items, original);
            ASSERT_THAT(item, testing::NotNull());
            firstVersionTs = item->getTimestamp();
        }

        {
            std::ofstream f(filename);
            f << "overwritten";
        }
        MegaHandle latest = UNDEF;
        ASSERT_EQ(doStartUpload(0,
                                &latest,
                                filename.c_str(),
                                root.get(),
                                nullptr,
                                MegaApi::INVALID_CUSTOM_MOD_TIME,
                                nullptr,
                                false,
                                false,
                                nullptr),
                  API_OK);
        ASSERT_NE(latest, UNDEF);
        ASSERT_NE(latest, original) << "an overwrite must produce a new node";

        // From here to the count below, every write to the attribute is one the SDK decided to
        // make: the test only reads.
        PinnedItemsUpdateCounter counter;
        api->addGlobalListener(&counter);
        const auto stopCounting = makeScopedDestructor(
            [api, &counter]()
            {
                api->removeGlobalListener(&counter);
            });

        {
            const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
            ASSERT_THAT(items, testing::NotNull());
            const MegaPinnedItem* item = findPinnedItem(*items, latest);
            ASSERT_THAT(item, testing::NotNull())
                << "the item must be reported under the handle the file has now";
            EXPECT_TRUE(item->isAccessible());
            const std::unique_ptr<MegaNode> node{item->getMegaNode()};
            ASSERT_THAT(node, testing::NotNull());
            EXPECT_EQ(node->getHandle(), latest)
                << "the item must follow the version chain to the current file";
            EXPECT_EQ(item->getNodeHandle(), node->getHandle())
                << "both accessors must name the same node";
            EXPECT_EQ(item->getTimestamp(), firstVersionTs)
                << "following the version chain must not re-stamp the item";
        }

        // Reading the list also noticed that the record still holds the handle of a past version,
        // and queued one write of its own to store the current one. The record is not readable
        // from here, so what that write is for is asserted further down instead, by removing the
        // version the record was made with.
        //
        // Reading again while that write is on its way is what has to stay free: every one of
        // these reads finds the same drift in the same unchanged value, so the poll below is also
        // the case the count further down is about.
        ASSERT_TRUE(WaitFor(
            [api, &counter]()
            {
                const std::unique_ptr<MegaPinnedItemList> polled{getPinnedItemsNow(api)};
                return polled != nullptr && counter.updates() >= 1;
            },
            60 * 1000))
            << "the SDK did not store the handle the file has now";

        for (int i = 0; i < 5; ++i)
        {
            const std::unique_ptr<MegaPinnedItemList> settled{getPinnedItemsNow(api)};
            ASSERT_THAT(settled, testing::NotNull());
        }

        // Operations are keyed by the file, not by the handle stored in the record. An app that
        // comes from a file browser rather than from the pinned list holds `latest`, and this
        // would go wrong if the record were matched by handle alone.
        //
        // It also gives the count below a sync point it can trust: pinned-items requests are
        // dispatched in order, so anything the reads above had queued has finished by the time
        // this one has. Counting straight after the reads could not tell one write from one write
        // plus another still on its way.
        ASSERT_EQ(pinNode(api, latest), API_OK);
        EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(second, latest))
            << "pinning the file again must not store a second record for it";
        EXPECT_EQ(counter.updates(), 1)
            << "the current handle must be stored once, not once per read";

        // What the write was for: the record no longer depends on the node it was pinned with.
        // Without it the record would still name `original`, and removing that version would
        // leave the item with no file at all.
        {
            const std::unique_ptr<MegaNode> pinnedVersion{api->getNodeByHandle(original)};
            ASSERT_THAT(pinnedVersion, testing::NotNull())
                << "the overwrite should have kept the pinned node as a version of the file";
            RequestTracker removing{api};
            api->removeVersion(pinnedVersion.get(), &removing);
            ASSERT_EQ(removing.waitForResult(), API_OK);
        }
        ASSERT_TRUE(WaitFor(
            [api, original]()
            {
                return std::unique_ptr<MegaNode>{api->getNodeByHandle(original)} == nullptr;
            },
            60 * 1000))
            << "the version the item was pinned with was not removed";
        {
            const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
            ASSERT_THAT(items, testing::NotNull());
            const MegaPinnedItem* item = findPinnedItem(*items, latest);
            ASSERT_THAT(item, testing::NotNull())
                << "the pin must outlive the version it was made with";
            EXPECT_TRUE(item->isAccessible());
            EXPECT_EQ(item->getTimestamp(), firstVersionTs);
        }

        // With versioning off the replaced node is deleted outright, so nothing in the node tree
        // leads from the record to the node that took its place. The client that overwrote the
        // file holds both handles, and moves the record over from there.
        ASSERT_EQ(doSetFileVersionsOption(0, true), API_OK) << "true = versioning disabled";
        {
            std::ofstream f(filename);
            f << "overwritten with no version kept";
        }
        MegaHandle replacement = UNDEF;
        ASSERT_EQ(doStartUpload(0,
                                &replacement,
                                filename.c_str(),
                                root.get(),
                                nullptr,
                                MegaApi::INVALID_CUSTOM_MOD_TIME,
                                nullptr,
                                false,
                                false,
                                nullptr),
                  API_OK);
        ASSERT_NE(replacement, UNDEF);

        // A node goes away with the action packet that reports the replacement, not with the
        // upload, so wait for it rather than assuming it has already arrived.
        ASSERT_TRUE(WaitFor(
            [api, latest]()
            {
                return std::unique_ptr<MegaNode>{api->getNodeByHandle(latest)} == nullptr;
            },
            60 * 1000))
            << "the node that was overwritten was not replaced";

        ASSERT_TRUE(WaitFor(
            [api, replacement]()
            {
                const std::unique_ptr<MegaPinnedItemList> moved{getPinnedItemsNow(api)};
                return moved && findPinnedItem(*moved, replacement) != nullptr;
            },
            60 * 1000))
            << "the record was not moved to the node that replaced the pinned one";
        {
            const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
            ASSERT_THAT(items, testing::NotNull());
            const MegaPinnedItem* item = findPinnedItem(*items, replacement);
            ASSERT_THAT(item, testing::NotNull());
            EXPECT_TRUE(item->isAccessible())
                << "the pin must survive an overwrite that keeps no version";
            const std::unique_ptr<MegaNode> node{item->getMegaNode()};
            ASSERT_THAT(node, testing::NotNull());
            EXPECT_EQ(node->getHandle(), replacement);
            EXPECT_EQ(item->getTimestamp(), firstVersionTs)
                << "moving the record must not re-stamp it";
        }

        // The record is still the user's to remove, under whichever handle the file now has.
        ASSERT_EQ(unpinNode(api, replacement), API_OK);
        EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(second))
            << "unpinning with the handle the file has now must remove the record";

        // The same with no chain to keep: the pinned node is the one being replaced and has no
        // versions of its own, which is the state every freshly pinned item is in.
        const std::string plain = "pinned_replaced.txt";
        ASSERT_TRUE(createFile(plain, false, "the first content")) << "Cannot create " << plain;
        const auto removePlainFile = makeScopedDestructor(
            [this, &plain]()
            {
                deleteFile(plain);
            });

        MegaHandle pinned = UNDEF;
        ASSERT_EQ(doStartUpload(0,
                                &pinned,
                                plain.c_str(),
                                root.get(),
                                nullptr,
                                MegaApi::INVALID_CUSTOM_MOD_TIME,
                                nullptr,
                                false,
                                false,
                                nullptr),
                  API_OK);
        ASSERT_NE(pinned, UNDEF);
        ASSERT_EQ(pinNode(api, pinned), API_OK);

        {
            std::ofstream f(plain);
            f << "content that replaces the first";
        }
        MegaHandle replaced = UNDEF;
        ASSERT_EQ(doStartUpload(0,
                                &replaced,
                                plain.c_str(),
                                root.get(),
                                nullptr,
                                MegaApi::INVALID_CUSTOM_MOD_TIME,
                                nullptr,
                                false,
                                false,
                                nullptr),
                  API_OK);
        ASSERT_NE(replaced, UNDEF);
        ASSERT_TRUE(WaitFor(
            [api, pinned]()
            {
                return std::unique_ptr<MegaNode>{api->getNodeByHandle(pinned)} == nullptr;
            },
            60 * 1000))
            << "the node that was pinned was not replaced";

        ASSERT_TRUE(WaitFor(
            [api, replaced]()
            {
                const std::unique_ptr<MegaPinnedItemList> moved{getPinnedItemsNow(api)};
                return moved && findPinnedItem(*moved, replaced) != nullptr;
            },
            60 * 1000))
            << "the record was not moved to the node that replaced the pinned one";
        {
            const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
            ASSERT_THAT(items, testing::NotNull());
            const MegaPinnedItem* item = findPinnedItem(*items, replaced);
            ASSERT_THAT(item, testing::NotNull());
            EXPECT_TRUE(item->isAccessible());
            const std::unique_ptr<MegaNode> node{item->getMegaNode()};
            ASSERT_THAT(node, testing::NotNull());
            EXPECT_EQ(node->getHandle(), replaced);
        }

        ASSERT_EQ(unpinNode(api, replaced), API_OK);
    }

    // --- the limit
    std::vector<MegaHandle> everything{second};
    for (size_t i = 1; i < PinnedItems::MAX_PIN_ITEMS; ++i)
    {
        const std::string name = "pinned_" + std::to_string(i);
        const MegaHandle h = createFolder(0, name.c_str(), root.get());
        ASSERT_NE(h, UNDEF);
        everything.push_back(h);
        ASSERT_EQ(pinNode(api, h), API_OK) << "failed to pin item " << i;
    }
    ASSERT_EQ(pinnedItemHandles(api).size(), PinnedItems::MAX_PIN_ITEMS);

    const MegaHandle excess = createFolder(0, "pinned_excess", root.get());
    ASSERT_NE(excess, UNDEF);
    EXPECT_EQ(pinNode(api, excess), API_ETOOMANY);
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAreArray(everything))
        << "a rejected pin must not disturb the stored items";

    everything.push_back(excess);
    EXPECT_EQ(resetPinnedItems(api, everything), API_ETOOMANY);
    everything.back() = INVALID_HANDLE;
    EXPECT_EQ(resetPinnedItems(api, everything), API_ETOOMANY)
        << "an oversized order is refused for its size, whatever else is wrong with it";
    everything.pop_back();
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAreArray(everything));

    // --- an empty order clears everything
    ASSERT_EQ(resetPinnedItems(api, {}), API_OK);
    EXPECT_THAT(pinnedItemHandles(api), testing::IsEmpty());
}

namespace
{

// Reads the pinned items at the exact moment a fetch-nodes request finishes, which is where an app
// would populate its home screen. Safe from inside a callback: sdkMutex is recursive.
class PinnedItemsWhenFetchNodesFinishes: public MegaRequestListener
{
public:
    explicit PinnedItemsWhenFetchNodesFinishes(MegaApi* api):
        mApi(api)
    {}

    void onRequestFinish(MegaApi*, MegaRequest* request, MegaError* e) override
    {
        if (request->getType() == MegaRequest::TYPE_FETCH_NODES)
        {
            mError = e->getErrorCode();
            // This is where an app reads. The answer cannot be waited for from inside a callback,
            // so the read is started here and picked up below.
            mApi->getPinnedItems(this);
            return;
        }

        if (request->getType() != MegaRequest::TYPE_GET_ATTR_USER ||
            request->getParamType() != MegaApi::USER_ATTR_PINNED_ITEMS)
        {
            return;
        }

        mReadError = e->getErrorCode();
        if (const MegaPinnedItemList* const items = request->getMegaPinnedItemList())
        {
            mHandles = pinnedItemHandles(*items);
        }
        mFinished = true;
    }

    int readError() const
    {
        return mReadError;
    }

    bool finished() const
    {
        return mFinished.load();
    }

    int error() const
    {
        return mError;
    }

    const std::vector<MegaHandle>& handles() const
    {
        return mHandles;
    }

private:
    MegaApi* mApi;
    std::atomic<bool> mFinished{false};
    int mError{-999};
    int mReadError{-999};
    std::vector<MegaHandle> mHandles;
};

} // namespace

/**
 * @brief SdkTestUserAttribute.PinnedItemsReadyWhenFetchNodesFinishes
 *
 * An app populates its home screen from the fetch-nodes callback, so the pinned items have to be
 * readable by then. This covers the login path that resumes from the local cache, which is a
 * different code path from a full login and the one where the ordering was wrong.
 */
TEST_F(SdkTestUserAttribute, PinnedItemsReadyWhenFetchNodesFinishes)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* const api = megaApi[0].get();
    ASSERT_EQ(clearPinnedItems(api), API_OK) << "Failed to clear the pinned items to begin with";
    const auto cleanup = makeScopedDestructor(
        [api]()
        {
            clearPinnedItems(api);
        });

    const std::unique_ptr<MegaNode> cloud{api->getRootNode()};
    ASSERT_THAT(cloud, testing::NotNull());
    const MegaHandle folder = createFolder(0, "pinned_at_fetchnodes", cloud.get());
    ASSERT_NE(folder, UNDEF);
    const auto removeFolder = makeScopedDestructor(
        [this, api, folder]()
        {
            doDeleteNode(0, std::unique_ptr<MegaNode>{api->getNodeByHandle(folder)}.get());
        });

    ASSERT_EQ(pinNode(api, folder), API_OK);
    ASSERT_THAT(pinnedItemHandles(api), testing::ElementsAre(folder));

    // Resume the session, so that fetchnodes loads the tree from the local cache.
    const std::unique_ptr<char[]> session{dumpSession(0)};
    ASSERT_THAT(session, testing::NotNull());
    ASSERT_NO_FATAL_FAILURE(locallogout(0));
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get(), 0));

    PinnedItemsWhenFetchNodesFinishes listener{api};
    api->fetchNodes(&listener);
    // Detach it however this test ends: the SDK would otherwise call into a destroyed listener
    // when the request finishes after a timeout, taking the rest of the run with it.
    const auto detach = makeScopedDestructor(
        [api, &listener]()
        {
            api->removeRequestListener(&listener);
        });
    ASSERT_TRUE(WaitFor(
        [&listener]()
        {
            return listener.finished();
        },
        300 * 1000))
        << "fetchnodes did not finish";
    ASSERT_EQ(listener.error(), API_OK);
    ASSERT_EQ(listener.readError(), API_OK);
    EXPECT_THAT(listener.handles(), testing::ElementsAre(folder))
        << "a read started at the fetchnodes completion must report the pinned items";
}

/**
 * @brief SdkTestUserAttribute.PinnedItemsFirstPinCreatesTheAttribute
 *
 * The first pin on an account that has no *!pin writes the attribute without stating a version.
 * This test forces that path whatever state the account was left in.
 */
TEST_F(SdkTestUserAttribute, PinnedItemsFirstPinCreatesTheAttribute)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    MegaApi* const api = megaApi[0].get();

    // The attribute belongs to the account, so leave it empty however this test ends.
    const auto cleanup = makeScopedDestructor(
        [api]()
        {
            clearPinnedItems(api);
        });

    const std::unique_ptr<MegaNode> cloud{api->getRootNode()};
    ASSERT_THAT(cloud, testing::NotNull());
    const MegaHandle folder = createFolder(0, "pinned_first_pin_test", cloud.get());
    ASSERT_NE(folder, UNDEF);
    const auto removeFolder = makeScopedDestructor(
        [this, api, folder]()
        {
            doDeleteNode(0, std::unique_ptr<MegaNode>{api->getNodeByHandle(folder)}.get());
        });

    // Take the attribute away, so that the pin below has to create it rather than modify it.
    RequestTracker removeAttribute{api};
    api->deleteUserAttribute(MegaApi::USER_ATTR_PINNED_ITEMS, &removeAttribute);
    ASSERT_THAT(removeAttribute.waitForResult(), testing::AnyOf(API_OK, API_ENOENT))
        << "Failed to remove *!pin to begin with";

    ASSERT_EQ(pinNode(api, folder), API_OK) << "the first pin has to create the attribute";
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(folder));
}

/**
 * @brief SdkTestUserAttribute.PinnedItemsBackToBackRequests
 *
 * Each request reads the pinned items, changes them and writes them back. A request issued without
 * waiting for the one before it must start from what that one stored, not from the value it
 * replaced.
 */
TEST_F(SdkTestUserAttribute, PinnedItemsBackToBackRequests)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    MegaApi* const api = megaApi[0].get();

    ASSERT_EQ(clearPinnedItems(api), API_OK) << "Failed to clear the pinned items to begin with";
    const auto cleanup = makeScopedDestructor(
        [api]()
        {
            clearPinnedItems(api);
        });

    const std::unique_ptr<MegaNode> cloud{api->getRootNode()};
    ASSERT_THAT(cloud, testing::NotNull());
    const MegaHandle rootHandle = createFolder(0, "pinned_back_to_back_test", cloud.get());
    ASSERT_NE(rootHandle, UNDEF);
    const auto removeFolder = makeScopedDestructor(
        [this, api, rootHandle]()
        {
            doDeleteNode(0, std::unique_ptr<MegaNode>{api->getNodeByHandle(rootHandle)}.get());
        });
    const std::unique_ptr<MegaNode> root{api->getNodeByHandle(rootHandle)};
    ASSERT_THAT(root, testing::NotNull());

    const size_t maxItems = PinnedItems::MAX_PIN_ITEMS;
    std::vector<MegaHandle> nodes;
    for (size_t i = 0; i <= maxItems; ++i)
    {
        const MegaHandle h = createFolder(0, ("b2b_" + std::to_string(i)).c_str(), root.get());
        ASSERT_NE(h, UNDEF);
        nodes.push_back(h);
    }

    // --- unpinning and pinning the same node back to back
    ASSERT_EQ(pinNode(api, nodes[0]), API_OK);
    {
        RequestTracker unpinning{api};
        RequestTracker pinning{api};
        api->unpinNode(nodes[0], &unpinning);
        api->pinNode(nodes[0], &pinning);
        EXPECT_EQ(unpinning.waitForResult(), API_OK);
        EXPECT_EQ(pinning.waitForResult(), API_OK);
    }
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(nodes[0]))
        << "the pin must act on what the unpin left, not report the node it removed as pinned";

    // --- and the other way round
    {
        RequestTracker pinning{api};
        RequestTracker unpinning{api};
        api->pinNode(nodes[1], &pinning);
        api->unpinNode(nodes[1], &unpinning);
        EXPECT_EQ(pinning.waitForResult(), API_OK);
        EXPECT_EQ(unpinning.waitForResult(), API_OK);
    }
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(nodes[0]))
        << "the unpin must act on what the pin left, not report the node as not pinned";

    // --- making room and using it in the same breath
    for (size_t i = 1; i < maxItems; ++i)
    {
        ASSERT_EQ(pinNode(api, nodes[i]), API_OK);
    }
    ASSERT_EQ(pinnedItemHandles(api).size(), maxItems);
    {
        RequestTracker unpinning{api};
        RequestTracker pinning{api};
        api->unpinNode(nodes[0], &unpinning);
        api->pinNode(nodes.back(), &pinning);
        EXPECT_EQ(unpinning.waitForResult(), API_OK);
        EXPECT_EQ(pinning.waitForResult(), API_OK) << "the unpin ahead of it had already made room";
    }
    const auto pinned = pinnedItemHandles(api);
    EXPECT_EQ(pinned.size(), maxItems);
    EXPECT_THAT(pinned, testing::Contains(nodes.back()));
    EXPECT_THAT(pinned, testing::Not(testing::Contains(nodes[0])));
}

/**
 * @brief SdkTestUserAttribute.PinnedItemsConcurrentChange
 *
 * Two sessions changing the pinned items at the same time. The one whose request reaches the API
 * second must be told, not merged: the items carry an explicit order, so the SDK cannot reconcile
 * two versions without either losing an item or inventing an order.
 *
 * The losing session catching up is asserted, because the refetch is a plain read that completes
 * with its action packets still paused. What the app does next -- retrying on top of the new
 * value -- is not. Withholding action packets is the only way to make a session's version go
 * stale on purpose, and doing so delays the packet that was withheld for as long as the sc long
 * poll takes, which is minutes. Cross-session convergence is covered by
 * SdkTestUserAttribute.PinnedItemsCrossSession instead.
 */
TEST_F(SdkTestUserAttribute, PinnedItemsConcurrentChange)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ASSERT_NO_FATAL_FAILURE(loginSameAccountsForTest(0)); // megaApi[1]: same account, 2nd session
    ASSERT_GE(megaApi.size(), 2u);

    MegaApi* const winner = megaApi[0].get();
    MegaApi* const loser = megaApi[1].get();

    ASSERT_EQ(clearPinnedItems(winner), API_OK) << "Failed to clear the pinned items to begin with";
    const auto cleanup = makeScopedDestructor(
        [winner]()
        {
            clearPinnedItems(winner);
        });

    const std::unique_ptr<MegaNode> cloud{winner->getRootNode()};
    ASSERT_THAT(cloud, testing::NotNull());
    const MegaHandle rootHandle = createFolder(0, "pinned_conflict_test", cloud.get());
    ASSERT_NE(rootHandle, UNDEF);
    const auto removeFolder = makeScopedDestructor(
        [this, winner, rootHandle]()
        {
            doDeleteNode(0, std::unique_ptr<MegaNode>{winner->getNodeByHandle(rootHandle)}.get());
        });
    const std::unique_ptr<MegaNode> root{winner->getNodeByHandle(rootHandle)};
    ASSERT_THAT(root, testing::NotNull());

    const MegaHandle shared = createFolder(0, "conflict_shared", root.get());
    ASSERT_NE(shared, UNDEF);
    const MegaHandle byWinner = createFolder(0, "conflict_by_winner", root.get());
    ASSERT_NE(byWinner, UNDEF);
    const MegaHandle byLoser = createFolder(0, "conflict_by_loser", root.get());
    ASSERT_NE(byLoser, UNDEF);

    // Both sessions must hold the same version of the attribute before the race.
    ASSERT_EQ(pinNode(winner, shared), API_OK);
    ASSERT_TRUE(WaitFor(
        [loser, shared]()
        {
            return pinnedItemHandles(loser) == std::vector<MegaHandle>{shared};
        },
        maxTimeout * 1000))
        << "the second session never caught up, so there is no shared version to race from";

    // Keep the second session on that version by stopping its action packets, so that it does not
    // learn about the change the first session is about to make.
    loser->pauseActionPackets();
    const auto resume = makeScopedDestructor(
        [loser]()
        {
            // Resuming is not optional: the SDK documents that it misbehaves otherwise, and a
            // versioned write issued while paused never completes.
            loser->resumeActionPackets();
        });

    ASSERT_EQ(pinNode(winner, byWinner), API_OK);
    EXPECT_THAT(pinnedItemHandles(winner), testing::ElementsAre(shared, byWinner));

    // The second session now writes from a version the API has already moved past. Only writes
    // the API rejects may happen while its action packets are paused: an accepted versioned write
    // waits for its matching action packet and would hang here.
    EXPECT_EQ(pinNode(loser, byLoser), API_EEXPIRED)
        << "a write from a stale version must be reported, not merged";

    // The losing write must not have touched what the winner stored.
    EXPECT_THAT(pinnedItemHandles(winner), testing::ElementsAre(shared, byWinner));

    // Losing the race expires the cached attribute, so this session has no answer to give until
    // the refetch lands. Two states are legitimate: unknown, or already caught up. Reporting an
    // empty list would be a third, wrong one -- it would claim nothing is pinned -- and so would
    // reporting the write that was just rejected.
    const std::unique_ptr<MegaPinnedItemList> loserItems{getPinnedItemsNow(loser)};
    if (loserItems)
    {
        EXPECT_THAT(pinnedItemHandles(*loserItems), testing::ElementsAre(shared, byWinner))
            << "if the losing session has an answer at all, it must be the one that won";
    }

    // The refetch issued alongside the clear brings back what the winner stored. It is a plain
    // read, so it completes even with the action packets of this session paused.
    ASSERT_TRUE(WaitFor(
        [loser, shared, byWinner]()
        {
            return pinnedItemHandles(loser) == std::vector<MegaHandle>{shared, byWinner};
        },
        maxTimeout * 1000))
        << "the losing session never picked up the value that won";

    // A reset must not replay its complete order against a newer value either: doing so would
    // restore the item the winner just unpinned. The loser's action packets are still paused.
    ASSERT_EQ(unpinNode(winner, shared), API_OK);
    EXPECT_EQ(resetPinnedItems(loser, {byWinner, shared}), API_EEXPIRED);
}

/**
 * @brief SdkTestUserAttribute.PinnedItemsReadWaitsForTheValue
 *
 * Losing a versioned write expires the cached attribute, which is the one state in which there is
 * nothing in memory to answer a read with. A read must wait for the refreshed value rather than
 * report that the list is unknown, so a single call answers with the list that won.
 *
 * Withholding action packets is the only way to make a session's version go stale on purpose. It
 * is done here for the same reason as in SdkTestUserAttribute.PinnedItemsConcurrentChange, and
 * the refetch this test depends on is a plain read, which completes while they are paused.
 *
 * Losing the write queues a refetch of its own, which would answer the read from memory and leave
 * the waiting untested. Where the test hooks are compiled in, that refetch is failed so that the
 * attribute is still expired when the read runs, which is the state that forces the read to go to
 * the API. Without the hooks the read is still asserted to report the value that won, whichever
 * way it obtained it.
 */
TEST_F(SdkTestUserAttribute, PinnedItemsReadWaitsForTheValue)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ASSERT_NO_FATAL_FAILURE(loginSameAccountsForTest(0)); // megaApi[1]: same account, 2nd session
    ASSERT_GE(megaApi.size(), 2u);

    MegaApi* const winner = megaApi[0].get();
    MegaApi* const loser = megaApi[1].get();

    ASSERT_EQ(clearPinnedItems(winner), API_OK) << "Failed to clear the pinned items to begin with";
    const auto cleanup = makeScopedDestructor(
        [winner]()
        {
            clearPinnedItems(winner);
        });

    const std::unique_ptr<MegaNode> cloud{winner->getRootNode()};
    ASSERT_THAT(cloud, testing::NotNull());
    const MegaHandle rootHandle = createFolder(0, "pinned_async_wait_test", cloud.get());
    ASSERT_NE(rootHandle, UNDEF);
    const auto removeFolder = makeScopedDestructor(
        [this, winner, rootHandle]()
        {
            doDeleteNode(0, std::unique_ptr<MegaNode>{winner->getNodeByHandle(rootHandle)}.get());
        });
    const std::unique_ptr<MegaNode> root{winner->getNodeByHandle(rootHandle)};
    ASSERT_THAT(root, testing::NotNull());

    const MegaHandle shared = createFolder(0, "async_wait_shared", root.get());
    ASSERT_NE(shared, UNDEF);
    const MegaHandle byWinner = createFolder(0, "async_wait_by_winner", root.get());
    ASSERT_NE(byWinner, UNDEF);
    const MegaHandle byLoser = createFolder(0, "async_wait_by_loser", root.get());
    ASSERT_NE(byLoser, UNDEF);

    // Both sessions must hold the same version of the attribute before the race.
    ASSERT_EQ(pinNode(winner, shared), API_OK);
    ASSERT_TRUE(WaitFor(
        [loser, shared]()
        {
            return pinnedItemHandles(loser) == std::vector<MegaHandle>{shared};
        },
        maxTimeout * 1000))
        << "the second session never caught up, so there is no shared version to race from";

    loser->pauseActionPackets();
    const auto resume = makeScopedDestructor(
        [loser]()
        {
            loser->resumeActionPackets();
        });

    ASSERT_EQ(pinNode(winner, byWinner), API_OK);

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    // Fail the refetch that losing the write issues, so that the attribute is still expired when
    // the read below runs. The predicate is switched off once that has happened, so that the reads
    // after it go through.
    const auto blockRefetch = std::make_shared<std::atomic_bool>(true);
    const sdk_test::ScopedApiErrorInjector refetchFails{
        API_EACCESS,
        [blockRefetch](const std::string& command)
        {
            return blockRefetch->load() && sdk_test::commandStringArg(command, "a") == "uga" &&
                   sdk_test::commandStringArg(command, "ua") == "*!pin";
        }};
#endif

    ASSERT_EQ(pinNode(loser, byLoser), API_EEXPIRED)
        << "the second session was expected to write from a version the API had moved past";

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    // The refetch is queued as a command, so the write result arrives before it reaches the wire.
    // Waiting for the injection is what makes the state below certain.
    ASSERT_TRUE(WaitFor(
        [&refetchFails]()
        {
            return refetchFails.fired();
        },
        maxTimeout * 1000))
        << "the refetch that losing the write issues was never sent";
    *blockRefetch = false;
#endif

    // The read must return the list that won, and must never report that there is none.
    // With the hooks, the refetch above failed, so the attribute is still expired and the read
    // has to fetch the value itself. Without them the refetch may have succeeded already, and
    // the read is answered from memory.
    std::unique_ptr<MegaPinnedItemList> items;
    ASSERT_EQ(readPinnedItems(loser, items), API_OK)
        << "a read must wait for a value rather than report there is none";
    ASSERT_THAT(items, testing::NotNull());
    EXPECT_THAT(pinnedItemHandles(*items), testing::ElementsAre(shared, byWinner));
}

namespace
{

// Starts a read from inside onUsersUpdate and reports whether it came back with exactly the
// handles expected. That is the acceptance criterion itself: a read triggered by the notification
// sees the change. Counting notifications instead would depend on how many the SDK happens to
// send, and on nothing else having sent one just before.
class PinnedItemsOnNotification: public MegaGlobalListener, public MegaRequestListener
{
public:
    PinnedItemsOnNotification(MegaApi* api, std::vector<MegaHandle> expected):
        mApi(api),
        mExpected(std::move(expected))
    {
        mApi->addGlobalListener(this);
    }

    ~PinnedItemsOnNotification() override
    {
        mApi->removeGlobalListener(this);
        mApi->removeRequestListener(this);
    }

    void onUsersUpdate(MegaApi*, MegaUserList* users) override
    {
        if (!users || mMatched.load())
        {
            return;
        }

        for (int i = 0; i < users->size(); ++i)
        {
            if (users->get(i)->hasChanged(MegaUser::CHANGE_TYPE_PINNED_ITEMS))
            {
                // Waiting here would deadlock: the thread that runs the request is this one.
                mApi->getPinnedItems(this);
                return;
            }
        }
    }

    void onRequestFinish(MegaApi*, MegaRequest* request, MegaError* e) override
    {
        if (request->getType() != MegaRequest::TYPE_GET_ATTR_USER ||
            request->getParamType() != MegaApi::USER_ATTR_PINNED_ITEMS ||
            e->getErrorCode() != API_OK)
        {
            return;
        }

        const MegaPinnedItemList* const items = request->getMegaPinnedItemList();
        if (items && pinnedItemHandles(*items) == mExpected)
        {
            mMatched = true;
        }
    }

    bool matched() const
    {
        return mMatched.load();
    }

private:
    MegaApi* mApi;
    std::vector<MegaHandle> mExpected;
    std::atomic<bool> mMatched{false};
};

} // namespace

/**
 * @brief SdkTestUserAttribute.PinnedItemsCrossSession
 *
 * A change made in one session must reach the other sessions of the account, and a session that
 * logs in afterwards must read the items without the app asking for them.
 */
TEST_F(SdkTestUserAttribute, PinnedItemsCrossSession)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ASSERT_NO_FATAL_FAILURE(loginSameAccountsForTest(0)); // megaApi[1]: same account, 2nd session
    ASSERT_GE(megaApi.size(), 2u);

    MegaApi* const owner = megaApi[0].get();
    MegaApi* const observer = megaApi[1].get();

    ASSERT_EQ(clearPinnedItems(owner), API_OK) << "Failed to clear the pinned items to begin with";
    const auto cleanup = makeScopedDestructor(
        [owner]()
        {
            clearPinnedItems(owner);
        });

    const std::unique_ptr<MegaNode> root{owner->getRootNode()};
    ASSERT_THAT(root, testing::NotNull());
    const MegaHandle folder = createFolder(0, "pinned_cross_session", root.get());
    ASSERT_NE(folder, UNDEF);
    const auto removeFolder = makeScopedDestructor(
        [this, owner, folder]()
        {
            doDeleteNode(0, std::unique_ptr<MegaNode>{owner->getNodeByHandle(folder)}.get());
        });

    {
        // Watching from before the change, so that neither session can be told while nothing is
        // listening.
        PinnedItemsOnNotification onObserver{observer, {folder}};
        PinnedItemsOnNotification onOwner{owner, {folder}};

        ASSERT_EQ(pinNode(owner, folder), API_OK);
        EXPECT_THAT(pinnedItemHandles(owner), testing::ElementsAre(folder));

        EXPECT_TRUE(WaitFor(
            [&onObserver]()
            {
                return onObserver.matched();
            },
            maxTimeout * 1000))
            << "the other session was never told, or a read on being told did not see the change";
        EXPECT_TRUE(WaitFor(
            [&onOwner]()
            {
                return onOwner.matched();
            },
            maxTimeout * 1000))
            << "the session that made the change must be told too";
    }

    // A session that logs in later reads the items straight away, without the app asking.
    ASSERT_NO_FATAL_FAILURE(loginSameAccountsForTest(0)); // megaApi[2]
    ASSERT_GE(megaApi.size(), 3u);
    ASSERT_TRUE(WaitFor(
        [api = megaApi[2].get(), folder]()
        {
            return pinnedItemHandles(api) == std::vector<MegaHandle>{folder};
        },
        maxTimeout * 1000))
        << "a fresh session did not fetch the pinned items after login";

    // Unpinning propagates the same way.
    {
        PinnedItemsOnNotification onObserver{observer, {}};

        ASSERT_EQ(unpinNode(owner, folder), API_OK);
        EXPECT_TRUE(WaitFor(
            [&onObserver]()
            {
                return onObserver.matched();
            },
            maxTimeout * 1000))
            << "the other session was never told, or a read on being told still saw the item";
    }
}

/**
 * @brief SdkTestUserAttribute.PinnedItemsOverwriteWhileTheValueIsUnknown
 *
 * A pinned file overwritten with versioning off while this session does not hold the pinned
 * items. The replaced node is deleted outright, so nothing in the node tree leads from the
 * stored handle to the node that took its place; only the client that performed the overwrite
 * holds both handles. Reading "not known" as "not pinned" there drops the record for good, so
 * the repair is queued whenever the session cannot say the file is unpinned, and decided after
 * the attribute has been read.
 *
 * Writes run in arrival order whether the SDK or the app queued them, so a write that completes
 * has every earlier one's result in the attribute. The internal migration here produces no
 * request callbacks of its own.
 */
TEST_F(SdkTestUserAttribute, PinnedItemsOverwriteWhileTheValueIsUnknown)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ASSERT_NO_FATAL_FAILURE(loginSameAccountsForTest(0)); // megaApi[1]: same account, 2nd session
    ASSERT_GE(megaApi.size(), 2u);

    MegaApi* const api = megaApi[0].get();
    MegaApi* const other = megaApi[1].get();

    ASSERT_EQ(clearPinnedItems(api), API_OK) << "Failed to clear the pinned items to begin with";
    const auto cleanup = makeScopedDestructor(
        [api]()
        {
            clearPinnedItems(api);
        });

    const std::unique_ptr<MegaNode> cloud{api->getRootNode()};
    ASSERT_THAT(cloud, testing::NotNull());
    const MegaHandle rootHandle = createFolder(0, "pinned_unknown_overwrite_test", cloud.get());
    ASSERT_NE(rootHandle, UNDEF);
    const auto removeFolder = makeScopedDestructor(
        [this, api, rootHandle]()
        {
            doDeleteNode(0, std::unique_ptr<MegaNode>{api->getNodeByHandle(rootHandle)}.get());
        });
    const std::unique_ptr<MegaNode> root{api->getNodeByHandle(rootHandle)};
    ASSERT_THAT(root, testing::NotNull());

    const std::string filename = "pinned_unknown_overwrite.txt";
    ASSERT_TRUE(createFile(filename, false)) << "Cannot create " << filename;
    const auto removeLocalFile = makeScopedDestructor(
        [this, &filename]()
        {
            deleteFile(filename);
        });

    MegaHandle original = UNDEF;
    ASSERT_EQ(doStartUpload(0,
                            &original,
                            filename.c_str(),
                            root.get(),
                            nullptr,
                            MegaApi::INVALID_CUSTOM_MOD_TIME,
                            nullptr,
                            false,
                            false,
                            nullptr),
              API_OK);
    ASSERT_NE(original, UNDEF);

    const MegaHandle byOther = createFolder(0, "pinned_unknown_by_other", root.get());
    ASSERT_NE(byOther, UNDEF);

    ASSERT_EQ(pinNode(api, original), API_OK);

    // Both sessions must hold the same version before the write below makes this one stale.
    ASSERT_TRUE(WaitFor(
        [other, original]()
        {
            return pinnedItemHandles(other) == std::vector<MegaHandle>{original};
        },
        maxTimeout * 1000))
        << "the second session never caught up, so there is no shared version to go stale from";

    // A stored handle is reported whether or not the node is known, so the wait above says
    // nothing about the node tree. Pinning byOther below needs the node itself.
    ASSERT_TRUE(WaitFor(
        [other, byOther]()
        {
            return std::unique_ptr<MegaNode>{other->getNodeByHandle(byOther)} != nullptr;
        },
        maxTimeout * 1000))
        << "the second session never received the folder it is about to pin";

    // Versioning off is what deletes the replaced node outright.
    RequestTracker versioning{api};
    api->getFileVersionsOption(&versioning);
    const int read = versioning.waitForResult();
    ASSERT_TRUE(read == API_OK || read == API_ENOENT) << "cannot read the versioning option";
    const bool versionsWereDisabled = read == API_OK && versioning.request->getFlag();
    ASSERT_EQ(doSetFileVersionsOption(0, true), API_OK) << "true = versioning disabled";
    const auto restoreVersioning = makeScopedDestructor(
        [this, versionsWereDisabled]()
        {
            doSetFileVersionsOption(0, versionsWereDisabled);
        });

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    // Fail only the refetch that the other session's write triggers here, so the attribute is
    // still expired when the overwrite below asks whether the file is pinned. Every later read
    // goes through, which is what lets the repair this test is about complete.
    const auto refetchesToFail = std::make_shared<std::atomic_int>(1);
    const sdk_test::ScopedApiErrorInjector firstRefetchFails{
        API_EACCESS,
        [refetchesToFail](const std::string& command)
        {
            if (sdk_test::commandStringArg(command, "a") != "uga" ||
                sdk_test::commandStringArg(command, "ua") != "*!pin")
            {
                return false;
            }
            int remaining = 1;
            return refetchesToFail->compare_exchange_strong(remaining, 0);
        }};
#endif

    // Makes this session's copy stale, so that it expires the attribute when the change reaches
    // it. With the hooks the refetch that follows is failed, so the value is still unknown when
    // the overwrite below runs. Without them the refetch races the overwrite and the state is
    // not forced either way; the assertions below hold for both.
    ASSERT_EQ(pinNode(other, byOther), API_OK) << "the other session could not change the value";

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    ASSERT_TRUE(WaitFor(
        [&firstRefetchFails]()
        {
            return firstRefetchFails.fired();
        },
        maxTimeout * 1000))
        << "the refetch that learning of the change issues was never sent";
#endif

    struct PinnedWriteCallbacks: MegaRequestListener
    {
        std::atomic_int starts{0};
        std::atomic_int finishes{0};

        void onRequestStart(MegaApi*, MegaRequest* request) override
        {
            if (request->getType() == MegaRequest::TYPE_SET_ATTR_USER &&
                request->getParamType() == MegaApi::USER_ATTR_PINNED_ITEMS)
            {
                ++starts;
            }
        }

        void onRequestFinish(MegaApi*, MegaRequest* request, MegaError*) override
        {
            if (request->getType() == MegaRequest::TYPE_SET_ATTR_USER &&
                request->getParamType() == MegaApi::USER_ATTR_PINNED_ITEMS)
            {
                ++finishes;
            }
        }
    } callbacks;

    api->addRequestListener(&callbacks);
    const auto detachCallbacks = makeScopedDestructor(
        [api, &callbacks]()
        {
            api->removeRequestListener(&callbacks);
        });

    {
        std::ofstream f(filename);
        f << "overwritten while the pinned items were unknown";
    }
    MegaHandle replacement = UNDEF;
    ASSERT_EQ(doStartUpload(0,
                            &replacement,
                            filename.c_str(),
                            root.get(),
                            nullptr,
                            MegaApi::INVALID_CUSTOM_MOD_TIME,
                            nullptr,
                            false,
                            false,
                            nullptr),
              API_OK);
    ASSERT_NE(replacement, UNDEF);
    ASSERT_NE(replacement, original) << "an overwrite must produce a new node";

    // This no-op public write must finish after the internal migration, waiting if it is still
    // in flight. Only the public write should produce request callbacks.
    ASSERT_EQ(pinNode(api, byOther), API_OK);
    EXPECT_EQ(callbacks.starts.load(), 1);
    EXPECT_EQ(callbacks.finishes.load(), 1);
    EXPECT_THAT(pinnedItemHandles(api), testing::UnorderedElementsAre(replacement, byOther))
        << "the public write did not wait for the internal migration";

    ASSERT_TRUE(WaitFor(
        [api, original]()
        {
            return std::unique_ptr<MegaNode>{api->getNodeByHandle(original)} == nullptr;
        },
        60 * 1000))
        << "the node that was overwritten was not replaced";

    ASSERT_TRUE(WaitFor(
        [api, replacement]()
        {
            const std::unique_ptr<MegaPinnedItemList> moved{getPinnedItemsNow(api)};
            return moved && findPinnedItem(*moved, replacement) != nullptr;
        },
        60 * 1000))
        << "the record was not moved to the node that replaced the pinned one";

    const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
    ASSERT_THAT(items, testing::NotNull());
    const MegaPinnedItem* const item = findPinnedItem(*items, replacement);
    ASSERT_THAT(item, testing::NotNull());
    EXPECT_TRUE(item->isAccessible()) << "the pin must survive an overwrite that keeps no version";
    EXPECT_THAT(pinnedItemHandles(*items), testing::UnorderedElementsAre(replacement, byOther))
        << "the value the repair wrote must also hold what the other session pinned";
}

/**
 * @brief SdkTestUserAttribute.PinnedItemsInAnIncomingShare
 *
 * A record outlives the incoming share its node lives in. Revoking the share removes the node from
 * the sharee's account, so the item is reported as inaccessible and without a node. Sharing the
 * folder again brings the node back with the same handle, and the item is accessible again.
 * Read-only is the lowest access a share grants, and it is enough for an item to be accessible;
 * removing read access revokes the share.
 */
TEST_F(SdkTestUserAttribute, PinnedItemsInAnIncomingShare)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(2));

    MegaApi* const sharer = megaApi[0].get();
    MegaApi* const sharee = megaApi[1].get();

    ASSERT_EQ(clearPinnedItems(sharee), API_OK) << "Failed to clear the pinned items to begin with";
    const auto cleanup = makeScopedDestructor(
        [sharee]()
        {
            clearPinnedItems(sharee);
        });

    ASSERT_NO_FATAL_FAILURE(inviteTestAccount(0, 1, "pinned items in an incoming share"));

    const std::unique_ptr<MegaNode> cloud{sharer->getRootNode()};
    ASSERT_THAT(cloud, testing::NotNull());
    const MegaHandle sharedHandle = createFolder(0, "pinned_inshare_test", cloud.get());
    ASSERT_NE(sharedHandle, UNDEF);
    const auto removeFolder = makeScopedDestructor(
        [this, sharer, sharedHandle]()
        {
            doDeleteNode(0, std::unique_ptr<MegaNode>{sharer->getNodeByHandle(sharedHandle)}.get());
        });
    const std::unique_ptr<MegaNode> shared{sharer->getNodeByHandle(sharedHandle)};
    ASSERT_THAT(shared, testing::NotNull());
    const MegaHandle pinned = createFolder(0, "pinned_inshare_child", shared.get());
    ASSERT_NE(pinned, UNDEF);

    const auto share = [this, &shared](int access)
    {
        shareFolder(shared.get(), mApi[1].email.c_str(), access);
    };

    // The sharee can use the node once it holds its key, not merely once it has the node.
    const auto waitForShare = [sharee, sharedHandle, pinned](int access)
    {
        return WaitFor(
            [sharee, sharedHandle, pinned, access]()
            {
                const std::unique_ptr<MegaShareList> shares{sharee->getInSharesList()};
                for (int i = 0; shares && i < shares->size(); ++i)
                {
                    if (shares->get(i)->getNodeHandle() == sharedHandle)
                    {
                        const std::unique_ptr<MegaNode> node{sharee->getNodeByHandle(pinned)};
                        return shares->get(i)->getAccess() == access && node &&
                               node->isNodeKeyDecrypted();
                    }
                }
                return false;
            },
            maxTimeout * 1000);
    };

    const auto waitForRevocation = [sharee, pinned]()
    {
        return WaitFor(
            [sharee, pinned]()
            {
                return std::unique_ptr<MegaNode>{sharee->getNodeByHandle(pinned)} == nullptr;
            },
            maxTimeout * 1000);
    };

    // node is the handle of the node the item is expected to report, UNDEF for none.
    const auto expectPinnedItem = [sharee, pinned](bool accessible, MegaHandle node)
    {
        const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(sharee)};
        ASSERT_THAT(items, testing::NotNull());
        const MegaPinnedItem* const item = findPinnedItem(*items, pinned);
        ASSERT_THAT(item, testing::NotNull()) << "the record must outlive any change to the share";
        EXPECT_EQ(item->isAccessible(), accessible);
        const std::unique_ptr<MegaNode> reported{item->getMegaNode()};
        EXPECT_EQ(reported ? reported->getHandle() : UNDEF, node);
    };

    ASSERT_NO_FATAL_FAILURE(share(MegaShare::ACCESS_FULL));
    ASSERT_TRUE(waitForShare(MegaShare::ACCESS_FULL)) << "the sharee never received the share";
    ASSERT_EQ(pinNode(sharee, pinned), API_OK);
    {
        SCOPED_TRACE("full access");
        ASSERT_NO_FATAL_FAILURE(expectPinnedItem(true, pinned));
    }

    ASSERT_NO_FATAL_FAILURE(share(MegaShare::ACCESS_READ));
    ASSERT_TRUE(waitForShare(MegaShare::ACCESS_READ)) << "the share never became read-only";
    {
        SCOPED_TRACE("read-only");
        ASSERT_NO_FATAL_FAILURE(expectPinnedItem(true, pinned));
    }

    ASSERT_NO_FATAL_FAILURE(share(MegaShare::ACCESS_UNKNOWN));
    ASSERT_TRUE(waitForRevocation()) << "the sharee kept the node after the share was revoked";
    {
        SCOPED_TRACE("revoked");
        ASSERT_NO_FATAL_FAILURE(expectPinnedItem(false, UNDEF));
    }

    ASSERT_NO_FATAL_FAILURE(share(MegaShare::ACCESS_READ));
    ASSERT_TRUE(waitForShare(MegaShare::ACCESS_READ))
        << "the sharee never received the share again";
    {
        SCOPED_TRACE("shared again");
        ASSERT_NO_FATAL_FAILURE(expectPinnedItem(true, pinned));
    }
}

/**
 * @brief SdkTestUserAttribute.PinnedItemsLogoutWhileRequestsArePending
 *
 * A logout drops the commands still waiting for the API without running their callbacks, then
 * finishes the requests that were waiting for them and drops the pinned items write queue: the
 * write in progress and the one waiting behind it. Each request must finish once, with an error,
 * neither write may reach the attribute, and the next session must start with an empty queue: a
 * write left in it would hold every later one, or run for a request that no longer exists.
 */
TEST_F(SdkTestUserAttribute, PinnedItemsLogoutWhileRequestsArePending)
{
#ifndef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    GTEST_SKIP() << "Requires MEGASDK_DEBUG_TEST_HOOKS_ENABLED";
#else
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    ASSERT_NO_FATAL_FAILURE(loginSameAccountsForTest(0)); // megaApi[1]: same account, 2nd session
    ASSERT_GE(megaApi.size(), 2u);

    MegaApi* const api = megaApi[0].get();
    MegaApi* const other = megaApi[1].get();

    // The cleanup goes through the other session, which stays logged in throughout.
    ASSERT_EQ(clearPinnedItems(other), API_OK) << "Failed to clear the pinned items to begin with";
    const auto cleanup = makeScopedDestructor(
        [other]()
        {
            clearPinnedItems(other);
        });

    const std::unique_ptr<MegaNode> cloud{other->getRootNode()};
    ASSERT_THAT(cloud, testing::NotNull());
    const MegaHandle rootHandle = createFolder(1, "pinned_logout_test", cloud.get());
    ASSERT_NE(rootHandle, UNDEF);
    const auto removeFolder = makeScopedDestructor(
        [this, other, rootHandle]()
        {
            doDeleteNode(1, std::unique_ptr<MegaNode>{other->getNodeByHandle(rootHandle)}.get());
        });
    const std::unique_ptr<MegaNode> root{other->getNodeByHandle(rootHandle)};
    ASSERT_THAT(root, testing::NotNull());

    const MegaHandle first = createFolder(1, "pinned_logout_first", root.get());
    ASSERT_NE(first, UNDEF);
    const MegaHandle byOther = createFolder(1, "pinned_logout_by_other", root.get());
    ASSERT_NE(byOther, UNDEF);
    const MegaHandle droppedInProgress = createFolder(1, "pinned_logout_in_progress", root.get());
    ASSERT_NE(droppedInProgress, UNDEF);
    const MegaHandle droppedWaiting = createFolder(1, "pinned_logout_waiting", root.get());
    ASSERT_NE(droppedWaiting, UNDEF);
    const MegaHandle afterLogin = createFolder(1, "pinned_logout_after_login", root.get());
    ASSERT_NE(afterLogin, UNDEF);

    // The other session's write below must not need to read the attribute first, since the hook
    // holds every read of it.
    ASSERT_EQ(pinNode(other, first), API_OK);
    ASSERT_TRUE(WaitFor(
        [api, first, afterLogin]()
        {
            return pinnedItemHandles(api) == std::vector<MegaHandle>{first} &&
                   std::unique_ptr<MegaNode>{api->getNodeByHandle(afterLogin)} != nullptr;
        },
        maxTimeout * 1000))
        << "this session never caught up with the other one";

    // Swallow every request that reads the pinned items, without answering it. The client keeps
    // waiting for it, so the commands queued after it are not sent either. The predicate is
    // switched off before the session is resumed, so that the reads of the new session go through.
    struct Hold
    {
        std::atomic_bool active{true};
        std::atomic_bool held{false};
    };

    const auto hold = std::make_shared<Hold>();
    const sdk_test::ScopedHttpReqPostHook holdReads{
        [hold](::mega::HttpReq* req)
        {
            if (!hold->active.load() || !req || req->type != ::mega::REQ_JSON || !req->out)
            {
                return false;
            }
            const auto commands = sdk_test::splitApiCommands(*req->out);
            const bool readsPinnedItems =
                std::any_of(commands.begin(),
                            commands.end(),
                            [](const std::string& command)
                            {
                                return sdk_test::commandStringArg(command, "a") == "uga" &&
                                       sdk_test::commandStringArg(command, "ua") == "*!pin";
                            });
            if (readsPinnedItems)
            {
                hold->held = true;
            }
            return readsPinnedItems;
        }};

    // Learning of this change expires this session's value and sends the read that is held.
    ASSERT_EQ(pinNode(other, byOther), API_OK);
    ASSERT_TRUE(WaitFor(
        [hold]()
        {
            return hold->held.load();
        },
        maxTimeout * 1000))
        << "the refetch that learning of the change issues was never sent";

    // The read and the first write have to read the attribute first, and that read is queued
    // behind the held one. The second write waits behind the first in the pinned items queue.
    RequestTracker read{api};
    api->getPinnedItems(&read);
    RequestTracker inProgress{api};
    api->pinNode(droppedInProgress, &inProgress);
    RequestTracker waiting{api};
    api->pinNode(droppedWaiting, &waiting);
    ASSERT_TRUE(WaitFor(
        [&read, &inProgress, &waiting]()
        {
            return read.started.load() && inProgress.started.load() && waiting.started.load();
        },
        maxTimeout * 1000));
    ASSERT_FALSE(read.finished.load() || inProgress.finished.load() || waiting.finished.load())
        << "a request finished while the read it depends on was held";

    const std::unique_ptr<char[]> session{dumpSession(0)};
    ASSERT_NO_FATAL_FAILURE(locallogout(0));
    EXPECT_EQ(read.waitForResult(), API_EACCESS) << "the logout did not finish the pending read";
    EXPECT_EQ(inProgress.waitForResult(), API_EACCESS)
        << "the logout did not finish the write in progress";
    EXPECT_EQ(waiting.waitForResult(), API_EACCESS)
        << "the logout did not finish the write waiting in the queue";

    hold->active = false;
    ASSERT_NO_FATAL_FAILURE(resumeSession(session.get(), 0));
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0));

    ASSERT_EQ(pinNode(api, afterLogin), API_OK) << "a write was left in the queue by the logout";
    EXPECT_THAT(pinnedItemHandles(api), testing::ElementsAre(first, byOther, afterLogin))
        << "the writes the logout dropped must not have reached the attribute";
#endif
}

#ifdef ENABLE_SYNC

/**
 * @class SdkTestSyncPinnedItems
 * @brief Sets up a synced folder holding one file, which the test body then pins and overwrites.
 *
 * The initial cloud tree created by getElements() is:
 *   dir1/
 *     pinned.txt
 */
class SdkTestSyncPinnedItems: public sdk_test::SdkTestSyncNodesOperations
{
public:
    const std::vector<sdk_test::NodeInfo>& getElements() const override
    {
        static const std::vector<sdk_test::NodeInfo> ELEMENTS{
            sdk_test::DirNodeInfo(DEFAULT_SYNC_REMOTE_PATH)
                .addChild(sdk_test::FileNodeInfo("pinned.txt").setSize(16))};
        return ELEMENTS;
    }

    const std::string& getRootTestDir() const override
    {
        static const std::string dirName{"SDK_TEST_SYNC_PINNED_ITEMS_AUX_DIR"};
        return dirName;
    }
};

/**
 * @brief SdkTestSyncPinnedItems.PinFollowsAnOverwriteWithVersioningOff
 *
 * With versions off the putnodes the sync sends for the new content names the pinned node as ov,
 * and the API deletes that node, so nothing in the node tree leads from the pinned node to the one
 * that took its place. The pin must still open the file the user pinned.
 */
TEST_F(SdkTestSyncPinnedItems, PinFollowsAnOverwriteWithVersioningOff)
{
    static const auto logPre = getLogPrefix();
    MegaApi* const api = megaApi[0].get();

    LOG_verbose << logPre << "Waiting for the sync to settle";
    ASSERT_NO_FATAL_FAILURE(ensureSyncNodeIsRunning(DEFAULT_SYNC_REMOTE_PATH));
    ASSERT_NO_FATAL_FAILURE(waitForSyncToMatchCloudAndLocal());

    RequestTracker versioning{api};
    api->getFileVersionsOption(&versioning);
    const int read = versioning.waitForResult();
    ASSERT_TRUE(read == API_OK || read == API_ENOENT) << "cannot read the versioning option";
    const bool versionsWereDisabled = read == API_OK && versioning.request->getFlag();
    ASSERT_EQ(doSetFileVersionsOption(0, true), API_OK) << "true = versioning disabled";
    const auto restoreVersioning = makeScopedDestructor(
        [this, versionsWereDisabled]()
        {
            doSetFileVersionsOption(0, versionsWereDisabled);
        });

    // The attribute belongs to the account, so leave it empty however this test ends.
    ASSERT_EQ(clearPinnedItems(api), API_OK) << "Failed to clear the pinned items to begin with";
    const auto clearPins = makeScopedDestructor(
        [api]()
        {
            clearPinnedItems(api);
        });

    const std::string remotePath = DEFAULT_SYNC_REMOTE_PATH + "/pinned.txt";
    const std::unique_ptr<MegaNode> before{getNodeByPath(remotePath)};
    ASSERT_THAT(before, testing::NotNull());
    const MegaHandle original = before->getHandle();

    LOG_verbose << logPre << "Pinning " << remotePath;
    ASSERT_EQ(pinNode(api, original), API_OK);

    int64_t pinnedAt = 0;
    {
        const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
        ASSERT_THAT(items, testing::NotNull());
        ASSERT_EQ(items->size(), 1u);
        ASSERT_EQ(items->get(0)->getNodeHandle(), original);
        pinnedAt = items->get(0)->getTimestamp();
    }

    LOG_verbose << logPre << "Overwriting the pinned file locally";
    sdk_test::appendToFile(getLocalTmpDir() / "pinned.txt", 32);

    MegaHandle replacement = UNDEF;
    ASSERT_TRUE(sdk_test::waitFor(
        [this, &remotePath, original, &replacement]()
        {
            const std::unique_ptr<MegaNode> now{getNodeByPath(remotePath)};
            replacement = now ? now->getHandle() : UNDEF;
            return replacement != UNDEF && replacement != original;
        },
        COMMON_TIMEOUT,
        std::chrono::seconds(1)))
        << "the sync did not upload a new node for the overwritten file";

    // What makes this the case under test: the pinned node is deleted rather than kept as a
    // version, so no version chain leads from it to the new node.
    ASSERT_TRUE(sdk_test::waitFor(
        [api, original]()
        {
            return std::unique_ptr<MegaNode>{api->getNodeByHandle(original)} == nullptr;
        },
        COMMON_TIMEOUT,
        std::chrono::seconds(1)))
        << "the pinned node was kept, so the overwrite left a version chain";

    LOG_verbose << logPre << "Waiting for the pin to follow the file";
    ASSERT_TRUE(sdk_test::waitFor(
        [api, replacement]()
        {
            const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
            return items && items->size() == 1 && items->get(0)->getNodeHandle() == replacement;
        },
        COMMON_TIMEOUT,
        std::chrono::seconds(1)))
        << "the pin still names the node the overwrite deleted";

    const std::unique_ptr<MegaPinnedItemList> items{getPinnedItemsNow(api)};
    ASSERT_THAT(items, testing::NotNull());
    ASSERT_EQ(items->size(), 1u);
    const MegaPinnedItem* const item = items->get(0);
    EXPECT_TRUE(item->isAccessible());
    EXPECT_EQ(item->getTimestamp(), pinnedAt) << "the pin timestamp must survive the overwrite";
    const std::unique_ptr<MegaNode> node{item->getMegaNode()};
    ASSERT_THAT(node, testing::NotNull());
    EXPECT_EQ(node->getHandle(), replacement);
}

#endif // ENABLE_SYNC
}
