/**
 * (c) 2019 by Mega Limited, Wellsford, New Zealand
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

#include "utils.h"

#include <gtest/gtest.h>
#include <mega/account.h>
#include <mega/command.h>
#include <mega/json.h>
#include <mega/megaapp.h>
#include <mega/megaclient.h>
#include <mega/node.h>
#include <mega/nodemanager.h>
#include <mega/types.h>

#include <memory>
#include <string>

using namespace std;
using namespace mega;

namespace {

class MockApp_CommandGetCountryCallingCodes : public MegaApp
{
public:
    using DataType = map<string, vector<string>>;

    int mCallCount = 0;
    ErrorCodes mLastError = ErrorCodes::API_EINTERNAL;
    std::unique_ptr<DataType> mCountryCallingCodes;

    void getcountrycallingcodes_result(const ErrorCodes e, DataType* const data) override
    {
        ++mCallCount;
        mLastError = e;
        if (data)
        {
            mCountryCallingCodes = std::unique_ptr<DataType>{new DataType{*data}};
        }
        else
        {
            assert(e != ErrorCodes::API_OK);
        }
    }
};

} // anonymous

/*TEST(Commands, CommandGetCountryCallingCodes_processResult_happyPath)
{
    MockApp_CommandGetCountryCallingCodes app;

    JSON json;
    json.pos = R"({"cc":"AD","l":[376]},{"cc":"AE","l":[971,13]},{"cc":"AF","l":[93,13,42]})";
    const auto jsonBegin = json.pos;
    const auto jsonLength = strlen(json.pos);

    CommandGetCountryCallingCodes::processResult(app, json);

    const map<string, vector<string>> expected{
        {"AD", {"376"}},
        {"AE", {"971", "13"}},
        {"AF", {"93", "13", "42"}},
    };

    ASSERT_EQ(1, app.mCallCount);
    ASSERT_EQ(API_OK, app.mLastError);
    ASSERT_NE(nullptr, app.mCountryCallingCodes);
    ASSERT_EQ(expected, *app.mCountryCallingCodes);
    ASSERT_EQ(ptrdiff_t(jsonLength), std::distance(jsonBegin, json.pos)); // assert json has been parsed all the way
}

TEST(Commands, CommandGetCountryCallingCodes_processResult_onlyOneCountry)
{
    MockApp_CommandGetCountryCallingCodes app;

    JSON json;
    json.pos = R"({"cc":"AD","l":[12,376]})";
    const auto jsonBegin = json.pos;
    const auto jsonLength = strlen(json.pos);

    CommandGetCountryCallingCodes::processResult(app, json);

    const map<string, vector<string>> expected{
        {"AD", {"12", "376"}},
    };

    ASSERT_EQ(1, app.mCallCount);
    ASSERT_EQ(API_OK, app.mLastError);
    ASSERT_NE(nullptr, app.mCountryCallingCodes);
    ASSERT_EQ(expected, *app.mCountryCallingCodes);
    ASSERT_EQ(ptrdiff_t(jsonLength), std::distance(jsonBegin, json.pos)); // assert json has been parsed all the way
}

TEST(Commands, CommandGetCountryCallingCodes_processResult_extraFieldShouldBeIgnored)
{
    MockApp_CommandGetCountryCallingCodes app;

    JSON json;
    json.pos = R"({"cc":"AD","l":[12,376],"blah":"42"})";
    const auto jsonBegin = json.pos;
    const auto jsonLength = strlen(json.pos);

    CommandGetCountryCallingCodes::processResult(app, json);

    const map<string, vector<string>> expected{
        {"AD", {"12", "376"}},
    };

    ASSERT_EQ(1, app.mCallCount);
    ASSERT_EQ(API_OK, app.mLastError);
    ASSERT_NE(nullptr, app.mCountryCallingCodes);
    ASSERT_EQ(expected, *app.mCountryCallingCodes);
    ASSERT_EQ(ptrdiff_t(jsonLength), std::distance(jsonBegin, json.pos)); // assert json has been parsed all the way
}

TEST(Commands, CommandGetCountryCallingCodes_processResult_invalidResponse)
{
    MockApp_CommandGetCountryCallingCodes app;

    JSON json;
    json.pos = R"({"cc":"AD","blah":[12,376]})";
    const auto jsonBegin = json.pos;
    const auto jsonLength = strlen(json.pos);

    CommandGetCountryCallingCodes::processResult(app, json);

    ASSERT_EQ(1, app.mCallCount);
    ASSERT_EQ(API_EINTERNAL, app.mLastError);
    ASSERT_EQ(nullptr, app.mCountryCallingCodes);
    ASSERT_EQ(ptrdiff_t(jsonLength), std::distance(jsonBegin, json.pos)); // assert json has been parsed all the way
}

class FileSystemAccessMockup : public ::mega::FileSystemAccess
{
public:
    FileSystemAccessMockup()
    {}
    std::unique_ptr<FileAccess> newfileaccess(bool = true) override{ return std::unique_ptr<FileAccess>(); }
    DirAccess* newdiraccess() override {return nullptr;}
    bool getlocalfstype(const ::mega::LocalPath&, ::mega::FileSystemType&) const override { return false; }
    void path2local(const string*, string*) const override {}
    void local2path(const string*, string*) const override {}
    #if defined(_WIN32)
    void path2local(const string*, std::wstring*) const override {}
    void local2path(const std::wstring*, string*) const override {}
    #endif
    void tmpnamelocal(LocalPath&) const override {}
    bool getsname(const LocalPath& , LocalPath& ) const override { return false; }
    bool renamelocal(LocalPath&, LocalPath&, bool = true) override { return false; }
    bool copylocal(LocalPath&, LocalPath&, m_time_t) override { return false; }
    bool unlinklocal(LocalPath&) override { return false; }
    bool rmdirlocal(LocalPath&) override { return false; }
    bool mkdirlocal(LocalPath&, bool = false) override { return false; }
    bool setmtimelocal(LocalPath&, m_time_t) override { return false; }
    bool chdirlocal(LocalPath&) const override { return false; }
    bool getextension(const LocalPath&, string&) const override { return false; }
    bool expanselocalpath(LocalPath& , LocalPath& ) override { return false; }
    bool cwd(LocalPath&) const { return false; }

    void addevents(Waiter*, int) override {}

    virtual bool issyncsupported(const LocalPath&, bool& b, SyncError& se, SyncWarning& sw) { b = false; se = NO_SYNC_ERROR; sw = NO_SYNC_WARNING; return true;}
};

class HttpIOMockup : public ::mega::HttpIO
{
public:
    HttpIOMockup(){}
    void post(struct HttpReq*, const char* = NULL, unsigned = 0) override{};
    void cancel(HttpReq*) override{}
    m_off_t postpos(void*) override{ return 0; }
    bool doio(void)  override{ return false; }
    void setuseragent(string*) override{}

    void addevents(Waiter*, int) override {}
};

class MegaAppMockup : public ::mega::MegaApp
{
public:
    MegaAppMockup(){}
};

class ClientMockup : public ::mega::MegaClient
{
public:
    ClientMockup(MegaAppMockup& megaApp, HttpIOMockup& httpIO, FileSystemAccessMockup& fileSystem)
        : MegaClient(&megaApp, nullptr, &httpIO, &fileSystem, nullptr, nullptr, nullptr, "UserAgent", 1)
    {

    }
};


TEST(Commands, CommandFetchAds)
{
    FileSystemAccessMockup fileSystem;
    HttpIOMockup httpIO;
    MegaAppMockup megaApp;
    ClientMockup client(megaApp, httpIO, fileSystem);
    client.json.pos = R"({"id": "wphl","iu": "/22060108601/wph/wph_l"},{"id":"wphr","iu": "/22060108601/wph/wph_r"},{"id":"wpht","iu": "/22060108601/wph/wph_t"})";
    std::vector<std::string> v;
    handle h = UNDEF;
    int adFlags = 512;

    ::mega::CommandFetchAds command(&client, adFlags, v, h, [](::mega::Error e, ::mega::string_map value)
    {
        ASSERT_EQ(e, API_OK);
        ASSERT_EQ(value.size(), 3);
        ASSERT_NE(value.find("wphl"), value.end());
        ASSERT_EQ(value["wphl"], "/22060108601/wph/wph_l");
        ASSERT_NE(value.find("wphr"), value.end());
        ASSERT_EQ(value["wphr"], "/22060108601/wph/wph_r");
        ASSERT_NE(value.find("wpht"), value.end());
        ASSERT_EQ(value["wpht"], "/22060108601/wph/wph_t");
    });

    command.client = &client;

    ::mega::Command::Result r(::mega::Command::Outcome::CmdArray);
    command.procresult(r);
}

TEST(Commands, CommandQueryAds)
{
    FileSystemAccessMockup fileSystem;
    HttpIOMockup httpIO;
    MegaAppMockup megaApp;
    ClientMockup client(megaApp, httpIO, fileSystem);
    client.json.pos = R"(1)";
    handle h = UNDEF;
    int adFlags = 512;

    ::mega::CommandQueryAds command(&client, adFlags, h, [](::mega::Error e, int value)
    {
        ASSERT_EQ(e, API_OK);
        ASSERT_EQ(value, 1);
    });

    command.client = &client;

    ::mega::Command::Result r(::mega::Command::Outcome::CmdArray);
    command.procresult(r);
}
*/

namespace
{

TEST(Commands, CommandGetUserQuota_parsesPlanStartTime)
{
    // The uq `plans` array carries a per-plan start time in the `ts` field (plan
    // activation), alongside `expires`. Verify readPlans captures it into AccountPlan.
    MegaApp app;
    auto client = mt::makeClient(app);

    auto details = std::make_shared<AccountDetails>();

    // storage/transfer/pro all false: this skips the storage sanity checks and the
    // processPlans() account-status side effects, while readPlans still parses `plans`.
    CommandGetUserQuota command(client.get(), details, false, false, false, 0);
    command.client = client.get();

    // The framework enters the reply object before calling procresult(CmdObject).
    JSON json;
    json.pos = R"({"plans":[{"al":1,"ts":1783500245,"expires":1815036245,"type":2,)"
               R"("features":{"vpn":1,"pwm":1}}]})";
    ASSERT_TRUE(json.enterobject());

    command.procresult(Command::CmdObject, json);

    ASSERT_EQ(1u, details->plans.size());
    const AccountPlan& plan = details->plans[0];
    EXPECT_EQ(1783500245, plan.startTime);
    EXPECT_EQ(1815036245, plan.expiration);
    EXPECT_EQ(1, plan.level);
    EXPECT_EQ(2, plan.type);
}

// Captures the mobile offer parsed for each pricing item, to test utqa `mo` parsing.
class MobileOfferCapturingApp: public MegaApp
{
public:
    using MegaApp::enumeratequotaitems_result; // avoid hiding the other overloads

    std::optional<MobileOffer> capturedOffer;
    int errorCalls = 0;
    error lastError = API_OK;

    void enumeratequotaitems_result(const Product& product) override
    {
        if (product.mobileOffer)
        {
            capturedOffer = product.mobileOffer;
        }
    }

    void enumeratequotaitems_result(error e) override
    {
        // This overload also signals successful completion (API_OK); only real
        // errors are of interest here.
        if (e != API_OK)
        {
            ++errorCalls;
            lastError = e;
        }
    }
};

TEST(Commands, CommandEnumerateQuotaItems_parsesMobileOffer)
{
    MobileOfferCapturingApp app;
    auto client = mt::makeClient(app);

    // A utqa reply is a JSON array whose first element carries the shared
    // currency (`l`) data, followed by one object per plan. A Product is only
    // delivered once an item passes its sanity checks (currency set, non-zero
    // `tc` and `mbp`, storage/transfer, store ids, ...), so the plan item here
    // is fully formed; the mobile offer (`mo`) rides along on it.
    JSON json;
    json.pos = R"([{"l":{"c":"EUR","cs":"4oKs"}},)"
               R"({"it":0,"id":"ITKCjurRtbQ","al":1,"s":3072,"t":36864,"m":12,"p":9999,"mbp":999,)"
               R"("d":"MEGA Pro I","tc":1,"ios":"mega.new.ios.pro1.oneYear.test",)"
               R"("google":"mega.android.pro1.oneyear.test",)"
               R"("mo":{"id":"mega-discount","uat":0,"f":3,"l":"MEGA Discount","p":20,)"
               R"("e":1787464050,"r":86400,"c":90210,)"
               R"("ios":{"oid":"mega.new.ios.pro1.oneYear.test.promo","ki":"KYV4FR348H",)"
               R"("n":"8c39d535-9237-4b96-888d-699296d5c877","tsm":1783997257514,)"
               R"("s":"sig-abc+def/ghi=="},)"
               R"("and":{"oid":"mega-discount"}}}])";

    // The framework enters the reply array before calling procresult(CmdArray).
    ASSERT_TRUE(json.enterarray());

    CommandEnumerateQuotaItems command(std::nullopt, client.get());
    command.client = client.get();

    command.procresult(Command::CmdArray, json);

    ASSERT_EQ(0, app.errorCalls) << "parser reported an error, code=" << app.lastError;
    ASSERT_TRUE(app.capturedOffer.has_value());
    const MobileOffer& mo = *app.capturedOffer;
    EXPECT_EQ("mega-discount", mo.id);
    EXPECT_FALSE(mo.uat);
    EXPECT_EQ("MEGA Discount", mo.label);
    EXPECT_EQ(20, mo.discountPercentage);
    EXPECT_EQ(1787464050, mo.expiryTimestamp);
    EXPECT_EQ(3u, mo.flags);
    EXPECT_EQ(86400, mo.reshowInterval);
    EXPECT_EQ(90210u, mo.campaignId);

    ASSERT_TRUE(mo.ios.has_value());
    EXPECT_EQ("mega.new.ios.pro1.oneYear.test.promo", mo.ios->offerId);
    EXPECT_EQ("KYV4FR348H", mo.ios->keyId);
    EXPECT_EQ("8c39d535-9237-4b96-888d-699296d5c877", mo.ios->nonce);
    EXPECT_EQ(1783997257514, mo.ios->timestampMs);
    EXPECT_EQ("sig-abc+def/ghi==", mo.ios->signature);

    ASSERT_TRUE(mo.android.has_value());
    EXPECT_EQ("mega-discount", mo.android->offerId);
}

TEST(Commands, CommandEnumerateQuotaItems_mobileOfferWithoutCampaignId)
{
    // `mo.c` is only sent for offers that belong to a campaign group. When absent,
    // campaignId stays 0, which the API never uses as a real campaign id.
    MobileOfferCapturingApp app;
    auto client = mt::makeClient(app);

    JSON json;
    json.pos = R"([{"l":{"c":"EUR","cs":"4oKs"}},)"
               R"({"it":0,"id":"ITKCjurRtbQ","al":1,"s":3072,"t":36864,"m":12,"p":9999,"mbp":999,)"
               R"("d":"MEGA Pro I","tc":1,"ios":"mega.new.ios.pro1.oneYear.test",)"
               R"("google":"mega.android.pro1.oneyear.test",)"
               R"("mo":{"id":"mega-discount","uat":0,"f":3,"l":"MEGA Discount","p":20,)"
               R"("e":1787464050,"r":86400}}])";

    ASSERT_TRUE(json.enterarray());

    CommandEnumerateQuotaItems command(std::nullopt, client.get());
    command.client = client.get();

    command.procresult(Command::CmdArray, json);

    ASSERT_EQ(0, app.errorCalls) << "parser reported an error, code=" << app.lastError;
    ASSERT_TRUE(app.capturedOffer.has_value());
    EXPECT_EQ(0u, app.capturedOffer->campaignId);
}

// Captures the code reported for a transfer quota query.
class TransferQuotaCapturingApp: public MegaApp
{
public:
    std::optional<int> capturedCode;

    void querytransferquota_result(int code) override
    {
        capturedCode = code;
    }
};

// Feeds a `qbq` reply to the command and returns the code reported to the app. A positive code
// arrives as a plain JSON item, anything <= 0 has already been extracted as an error by the
// framework, which is the outcome the framework reports for those.
std::optional<int> reportedQuotaCode(const Command::Result& result, const char* item)
{
    TransferQuotaCapturingApp app;
    auto client = mt::makeClient(app);

    CommandQueryTransferQuota command(client.get(), {}, {}, 1024);
    command.client = client.get();

    JSON json;
    json.pos = item;

    command.procresult(result, json);
    return app.capturedCode;
}

TEST(Commands, CommandQueryTransferQuota_positiveCodeIsAValueNotAnError)
{
    // The API answers the pre-warning codes as bare positive numbers, e.g. `[3]`. JSON's numeric
    // error parser only recognises 0 and negatives, so they reach procresult as a JSON item and
    // must be reported as-is (2 and 3 are what the app turns into an overquota pre-warning).
    EXPECT_EQ(std::optional{2}, reportedQuotaCode(Command::Result(Command::CmdItem), "2]"));
    EXPECT_EQ(std::optional{3}, reportedQuotaCode(Command::Result(Command::CmdItem), "3]"));
    EXPECT_EQ(std::optional{1}, reportedQuotaCode(Command::Result(Command::CmdItem), "1]"));
}

TEST(Commands, CommandQueryTransferQuota_zeroAndNegativeAreErrorCodes)
{
    EXPECT_EQ(std::optional{0},
              reportedQuotaCode(Command::Result(Command::CmdError, Error(API_OK)), "]"));
    EXPECT_EQ(std::optional{API_EOVERQUOTA},
              reportedQuotaCode(Command::Result(Command::CmdError, Error(API_EOVERQUOTA)), "]"));
}

TEST(Commands, CommandQueryTransferQuota_unexpectedReplyIsUndetermined)
{
    // A reply we cannot read must not be reported as 0, which the app would take for enough quota.
    EXPECT_EQ(std::optional{API_EINTERNAL},
              reportedQuotaCode(Command::Result(Command::CmdItem), R"("unexpected"])"));
}

TEST(Commands, CommandQueryTransferQuota_completionTakesOverFromTheAppCallback)
{
    // Queries the SDK issues itself have no MegaRequest, so MegaApiImpl drops whatever arrives
    // through querytransferquota_result. They pass a completion instead, and it has to be the only
    // recipient: reporting to both would raise a spurious app-facing result.
    TransferQuotaCapturingApp app;
    auto client = mt::makeClient(app);

    std::optional<int> completionCode;
    CommandQueryTransferQuota command(client.get(),
                                      {},
                                      {},
                                      1024,
                                      [&completionCode](int code)
                                      {
                                          completionCode = code;
                                      });
    command.client = client.get();

    JSON json;
    json.pos = "3]";
    command.procresult(Command::Result(Command::CmdItem), json);

    EXPECT_EQ(std::optional{3}, completionCode);
    EXPECT_FALSE(app.capturedCode.has_value()) << "the app-facing callback must stay silent";
}

TEST(Commands, CommandGetUserQuota_parseFailureStillReportsToCompletion)
{
    // A caller that tracks a request in flight relies on being told how it ended, whatever the
    // outcome. Returning without reporting would leave it waiting for a reply that never comes.
    MegaApp app;
    auto client = mt::makeClient(app);

    std::optional<error> completionError;
    auto details = std::make_shared<AccountDetails>();
    CommandGetUserQuota command(client.get(),
                                details,
                                false, // storage
                                true, // transfer
                                false, // pro
                                -1, // source
                                [&completionError](std::shared_ptr<AccountDetails>, Error e)
                                {
                                    completionError = static_cast<error>(e);
                                });
    command.client = client.get();

    JSON json;
    json.pos = R"("features":1})"; // not the array the parser expects

    EXPECT_FALSE(command.procresult(Command::Result(Command::CmdObject), json));
    ASSERT_TRUE(completionError.has_value()) << "the completion was never called";
    EXPECT_EQ(API_EINTERNAL, *completionError);
}

// Runs procresult(CmdArray) of an account details command on a server reply.
template<typename CommandType>
std::shared_ptr<AccountDetails> parseAccountDetailsReply(const char* reply)
{
    MegaApp app;
    auto client = mt::makeClient(app);
    auto details = std::make_shared<AccountDetails>();

    CommandType command(client.get(), details);
    command.client = client.get();

    // The framework enters the reply array before calling procresult(CmdArray).
    JSON json;
    json.pos = reply;
    EXPECT_TRUE(json.enterarray());
    command.procresult(Command::CmdArray, json);

    return details;
}

TEST(Commands, CommandGetUserTransactions_readsOnlyTheValueOfEachField)
{
    // Short values must not pull in the JSON text that follows them.
    auto details =
        parseAccountDetailsReply<CommandGetUserTransactions>(R"([["ab",1700000000,2.5,"EU"]])");

    ASSERT_EQ(1u, details->transactions.size());
    const AccountTransaction& transaction = details->transactions[0];
    EXPECT_STREQ("ab", transaction.handle);
    EXPECT_STREQ("EU", transaction.currency);
    EXPECT_EQ(1700000000, transaction.timestamp);
    EXPECT_EQ(2.5, transaction.delta);
}

TEST(Commands, CommandGetUserTransactions_cutsTooLongValues)
{
    auto details = parseAccountDetailsReply<CommandGetUserTransactions>(
        R"([["abcdefghijkLONGER",1700000000,2.5,"EURO"]])");

    ASSERT_EQ(1u, details->transactions.size());
    EXPECT_STREQ("abcdefghijk", details->transactions[0].handle);
    EXPECT_STREQ("EUR", details->transactions[0].currency);
}

TEST(Commands, CommandGetUserTransactions_skipsEntryWithoutCurrency)
{
    auto details =
        parseAccountDetailsReply<CommandGetUserTransactions>(R"([["abcdefghijk",1700000000,2.5]])");

    EXPECT_TRUE(details->transactions.empty());
}

TEST(Commands, CommandGetUserTransactions_truncatedReplyDoesNotReadPastTheBuffer)
{
    // The reply ends right after the first letter of the currency. The buffer has exactly the
    // reply size, so reading 3 bytes of the currency would go past it.
    const std::string reply = R"([["abcdefghijk",1700000000,2.5,"E)";
    auto buffer = std::make_unique<char[]>(reply.size() + 1);
    std::copy(reply.begin(), reply.end(), buffer.get());
    buffer[reply.size()] = '\0';

    auto details = parseAccountDetailsReply<CommandGetUserTransactions>(buffer.get());

    EXPECT_TRUE(details->transactions.empty());
}

TEST(Commands, CommandGetUserPurchases_readsOnlyTheValueOfEachField)
{
    auto details =
        parseAccountDetailsReply<CommandGetUserPurchases>(R"([["ab",1700000000,9.99,"EU",4]])");

    ASSERT_EQ(1u, details->purchases.size());
    const AccountPurchase& purchase = details->purchases[0];
    EXPECT_STREQ("ab", purchase.handle);
    EXPECT_STREQ("EU", purchase.currency);
    EXPECT_EQ(1700000000, purchase.timestamp);
    EXPECT_EQ(9.99, purchase.amount);
    EXPECT_EQ(4, purchase.method);
}

TEST(Commands, CommandGetUserTransactions_keepsEntryWithEmptyHandle)
{
    auto details =
        parseAccountDetailsReply<CommandGetUserTransactions>(R"([["",1700000000,2.5,"EUR"]])");

    ASSERT_EQ(1u, details->transactions.size());
    EXPECT_STREQ("", details->transactions[0].handle);
    EXPECT_STREQ("EUR", details->transactions[0].currency);
}

TEST(Commands, CommandGetUserSessions_readsOnlyTheValueOfCountry)
{
    auto details = parseAccountDetailsReply<CommandGetUserSessions>(
        R"([[1700000000,1700000001,"agent","1.2.3.4","N",1,"AAAAAAAAAAA",1,"device"]])");

    ASSERT_EQ(1u, details->sessions.size());
    const AccountSession& session = details->sessions[0];
    EXPECT_STREQ("N", session.country);
    EXPECT_EQ(1, session.current);
    EXPECT_EQ(1, session.alive);
    EXPECT_EQ("device", session.deviceid);
}

TEST(Commands, CommandGetUserSessions_emptyCountryStaysEmpty)
{
    auto details = parseAccountDetailsReply<CommandGetUserSessions>(
        R"([[1700000000,1700000001,"agent","1.2.3.4","",1,"AAAAAAAAAAA",1,"device"]])");

    ASSERT_EQ(1u, details->sessions.size());
    EXPECT_STREQ("", details->sessions[0].country);
    EXPECT_EQ(1, details->sessions[0].current);
}

// Runs procresult(CmdObject) of CommandGetUserQuota on a server reply.
std::shared_ptr<AccountDetails> parseAccountQuotaReply(const char* reply)
{
    MegaApp app;
    auto client = mt::makeClient(app);
    auto details = std::make_shared<AccountDetails>();

    // storage/transfer/pro all false: this skips the storage sanity checks.
    CommandGetUserQuota command(client.get(), details, false, false, false, 0);
    command.client = client.get();

    JSON json;
    json.pos = reply;
    EXPECT_TRUE(json.enterobject());
    command.procresult(Command::CmdObject, json);

    return details;
}

TEST(Commands, CommandGetUserQuota_balanceReadsOnlyTheValueOfCurrency)
{
    auto details = parseAccountQuotaReply(R"({"balance":[[1.5,"E"]]})");

    ASSERT_EQ(1u, details->balances.size());
    EXPECT_EQ(1.5, details->balances[0].amount);
    EXPECT_STREQ("E", details->balances[0].currency);
}

TEST(Commands, CommandGetUserQuota_balanceWithoutCurrencyIsSkipped)
{
    auto details = parseAccountQuotaReply(R"({"balance":[[1.5],[2.5,"EUR"]]})");

    ASSERT_EQ(1u, details->balances.size());
    EXPECT_EQ(2.5, details->balances[0].amount);
    EXPECT_STREQ("EUR", details->balances[0].currency);
}

struct S4UsageReply
{
    bool parsed = false;
    std::optional<error> e;
    std::map<std::string, int64_t> daily;
    std::optional<int64_t> used;
    int64_t maximumAllowance = 0;
};

// Feeds an s4pqu reply to the command and returns what reached the completion.
S4UsageReply s4UsageReply(const Command::Result& result,
                          const char* reply,
                          bool overallUsage = false)
{
    MegaApp app;
    auto client = mt::makeClient(app);

    S4UsageReply out;
    CommandGetS4TransferUsage command(client.get(),
                                      0,
                                      0,
                                      overallUsage,
                                      [&out](const Error& e,
                                             std::map<std::string, int64_t>&& daily,
                                             std::optional<int64_t> used,
                                             int64_t maximumAllowance)
                                      {
                                          out.e = static_cast<error>(e);
                                          out.daily = std::move(daily);
                                          out.used = used;
                                          out.maximumAllowance = maximumAllowance;
                                      });
    command.client = client.get();

    JSON json;
    json.pos = reply;
    // The framework enters the reply object before calling procresult(CmdObject).
    if (result.hasJsonObject() && !json.enterobject())
        return out;

    out.parsed = command.procresult(result, json);
    return out;
}

TEST(Commands, CommandGetS4TransferUsage_parsesDailyUsageAndOverallUsage)
{
    const auto r = s4UsageReply(
        Command::Result(Command::CmdObject),
        R"({"s4dl":{"20260829":0,"20260830":12345,"20260831":0},"s4xfer":197912092999680,"used":12345})",
        true);

    EXPECT_TRUE(r.parsed);
    EXPECT_EQ(std::optional{API_OK}, r.e);
    const std::map<std::string, int64_t> expected{{"20260829", 0},
                                                  {"20260830", 12345},
                                                  {"20260831", 0}};
    EXPECT_EQ(expected, r.daily);
    EXPECT_EQ(std::optional<int64_t>{12345}, r.used);
    EXPECT_EQ(197912092999680, r.maximumAllowance);
}

TEST(Commands, CommandGetS4TransferUsage_usedIsAbsentWhenNotReturned)
{
    const auto r = s4UsageReply(Command::Result(Command::CmdObject),
                                R"({"s4dl":{"20261013":42},"unknown":1})");

    EXPECT_TRUE(r.parsed);
    EXPECT_EQ(std::optional{API_OK}, r.e);
    EXPECT_EQ((std::map<std::string, int64_t>{{"20261013", 42}}), r.daily);
    EXPECT_FALSE(r.used.has_value());
    EXPECT_EQ(-1, r.maximumAllowance);
}

TEST(Commands, CommandGetS4TransferUsage_missingRequestedUsedIsInternalError)
{
    const auto r =
        s4UsageReply(Command::Result(Command::CmdObject), R"({"s4dl":{"20261013":42}})", true);

    EXPECT_TRUE(r.parsed);
    EXPECT_EQ(std::optional{API_EINTERNAL}, r.e);
    EXPECT_FALSE(r.used.has_value());
}

TEST(Commands, CommandGetS4TransferUsage_errorReachesCompletion)
{
    const auto r = s4UsageReply(Command::Result(Command::CmdError, Error(API_EACCESS)), "]");

    EXPECT_TRUE(r.parsed);
    EXPECT_EQ(std::optional{API_EACCESS}, r.e);
    EXPECT_TRUE(r.daily.empty());
    EXPECT_FALSE(r.used.has_value());
    EXPECT_EQ(-1, r.maximumAllowance);
}

TEST(Commands, CommandGetS4TransferUsage_bareOkReplyIsInternalError)
{
    const auto r = s4UsageReply(Command::Result(Command::CmdError, Error(API_OK)), "]", true);

    EXPECT_TRUE(r.parsed);
    EXPECT_EQ(std::optional{API_EINTERNAL}, r.e);
    EXPECT_TRUE(r.daily.empty());
    EXPECT_FALSE(r.used.has_value());
    EXPECT_EQ(-1, r.maximumAllowance);
}

TEST(Commands, CommandGetS4TransferUsage_nonObjectReplyIsInternalError)
{
    const auto r = s4UsageReply(Command::Result(Command::CmdItem), "5]");

    EXPECT_FALSE(r.parsed);
    EXPECT_EQ(std::optional{API_EINTERNAL}, r.e);
}

TEST(Commands, CommandGetS4TransferUsage_nonNumericBytesIsInternalError)
{
    const auto r =
        s4UsageReply(Command::Result(Command::CmdObject), R"({"s4dl":{"20261013":"abc"}})");

    EXPECT_FALSE(r.parsed);
    EXPECT_EQ(std::optional{API_EINTERNAL}, r.e);
    EXPECT_TRUE(r.daily.empty());
}

TEST(Commands, CommandGetS4TransferUsage_negativeDailyBytesIsInternalError)
{
    const auto r = s4UsageReply(Command::Result(Command::CmdObject), R"({"s4dl":{"20261013":-5}})");

    EXPECT_FALSE(r.parsed);
    EXPECT_EQ(std::optional{API_EINTERNAL}, r.e);
    EXPECT_TRUE(r.daily.empty());
}

TEST(Commands, CommandGetS4TransferUsage_arrayDailyUsageIsInternalError)
{
    const auto r = s4UsageReply(Command::Result(Command::CmdObject), R"({"s4dl":[]})");

    EXPECT_FALSE(r.parsed);
    EXPECT_EQ(std::optional{API_EINTERNAL}, r.e);
    EXPECT_TRUE(r.daily.empty());
}

TEST(Commands, CommandGetS4TransferUsage_negativeUsedIsInternalError)
{
    const auto r = s4UsageReply(Command::Result(Command::CmdObject), R"({"s4dl":{},"used":-1})");

    EXPECT_FALSE(r.parsed);
    EXPECT_EQ(std::optional{API_EINTERNAL}, r.e);
    EXPECT_FALSE(r.used.has_value());
}

TEST(Commands, CommandGetS4TransferUsage_negativeMaximumAllowanceIsInternalError)
{
    const auto r = s4UsageReply(Command::Result(Command::CmdObject), R"({"s4dl":{},"s4xfer":-1})");

    EXPECT_FALSE(r.parsed);
    EXPECT_EQ(std::optional{API_EINTERNAL}, r.e);
    EXPECT_EQ(-1, r.maximumAllowance);
}

TEST(Commands, CommandGetS4TransferUsage_nonNumericMaximumAllowanceIsInternalError)
{
    const auto r =
        s4UsageReply(Command::Result(Command::CmdObject), R"({"s4dl":{},"s4xfer":"unlimited"})");

    EXPECT_FALSE(r.parsed);
    EXPECT_EQ(std::optional{API_EINTERNAL}, r.e);
    EXPECT_EQ(-1, r.maximumAllowance);
}

TEST(Commands, CommandGetS4TransferUsage_sendsOnlyGivenArguments)
{
    MegaApp app;
    auto client = mt::makeClient(app);
    const auto noop =
        [](const Error&, std::map<std::string, int64_t>&&, std::optional<int64_t>, int64_t) {};

    CommandGetS4TransferUsage all(client.get(), 20261001, 20261014, true, noop);
    const std::string allJson = all.getJSON(client.get());
    EXPECT_NE(std::string::npos, allJson.find(R"("a":"s4pqu")"));
    EXPECT_NE(std::string::npos, allJson.find(R"("fd":20261001)"));
    EXPECT_NE(std::string::npos, allJson.find(R"("td":20261014)"));
    EXPECT_NE(std::string::npos, allJson.find(R"("ou":1)"));

    // 0 dates and no overall usage leave the server defaults (today, no total)
    CommandGetS4TransferUsage none(client.get(), 0, 0, false, noop);
    const std::string noneJson = none.getJSON(client.get());
    EXPECT_EQ(std::string::npos, noneJson.find("\"fd\""));
    EXPECT_EQ(std::string::npos, noneJson.find("\"td\""));
    EXPECT_EQ(std::string::npos, noneJson.find("\"ou\""));
}

TEST(Commands, CommandDiscountCodeGetInfo_escapesTheCode)
{
    MegaApp app;
    auto client = mt::makeClient(app);
    const auto noop = [](const Error&, DiscountCodeInfoExtended&&) {};

    // An attempt to inject a second command, and characters that break a raw JSON string
    const std::pair<std::string, std::string> codes[] = {
        {R"(X"},{"a":"uq","x":")", R"(X\"},{\"a\":\"uq\",\"x\":\")"},
        {R"(a"b)", R"(a\"b)"},
        {R"(a\b)", R"(a\\b)"},
        {"a\nb", R"(a\nb)"},
        {"a\x01z", R"(a\u0001z)"},
    };
    for (const auto& [code, escaped]: codes)
    {
        CommandDiscountCodeGetInfo command(client.get(), code, noop);
        EXPECT_EQ(R"("a":"dci","dc":")" + escaped + R"(","extra":1)",
                  std::string(command.getJSON(client.get())));
    }
}

std::shared_ptr<Node> addFolderNode(MegaClient& client, uint64_t handle, bool withKey)
{
    const auto nh = NodeHandle().set6byte(handle);
    auto node =
        withKey ?
            mt::makeNode(client, FOLDERNODE, nh, nullptr) :
            std::make_shared<Node>(client, nh, NodeHandle(), FOLDERNODE, -1, UNDEF, nullptr, 0);
    NodeManager::MissingParentNodes missingParentNodes;
    client.mNodeManager.addNode(node, false, false, missingParentNodes);
    return node;
}

std::unique_ptr<CommandSetAttr>
    makeSetAttr(MegaClient& client, std::shared_ptr<Node> node, attr_map updates, Error& result)
{
    auto command = std::make_unique<CommandSetAttr>(
        &client,
        std::move(node),
        std::move(updates),
        [&result](NodeHandle, Error e)
        {
            result = e;
        },
        false);
    command->client = &client;
    return command;
}

attr_map smallUpdate()
{
    attr_map updates;
    updates[AttrMap::string2nameid("t")] = "1";
    return updates;
}

void finish(Command& command)
{
    JSON json;
    command.procresult(Command::Result(Command::CmdError, API_OK), json);
}

TEST(Commands, CommandSetAttr_noKeyClearsPendingChanges)
{
    MegaApp app;
    auto client = mt::makeClient(app);
    auto node = addFolderNode(*client, 1, false);
    Error result = API_OK;
    auto command = makeSetAttr(*client, node, smallUpdate(), result);
    ASSERT_FALSE(node->mPendingChanges.empty());

    static_cast<Command&>(*command).getJSON(client.get());
    EXPECT_TRUE(node->mPendingChanges.empty());

    finish(*command);
    EXPECT_EQ(API_EKEY, error(result));
}

TEST(Commands, CommandSetAttr_oversizedClearsPendingChanges)
{
    MegaApp app;
    auto client = mt::makeClient(app);
    auto node = addFolderNode(*client, 1, true);
    Error result = API_OK;
    attr_map updates;
    updates[AttrMap::string2nameid("t")] = std::string(MAX_NODE_ATTRIBUTE_SIZE, 'x');
    auto command = makeSetAttr(*client, node, std::move(updates), result);

    static_cast<Command&>(*command).getJSON(client.get());
    EXPECT_TRUE(node->mPendingChanges.empty());

    finish(*command);
    EXPECT_EQ(API_EARGS, error(result));
}

TEST(Commands, CommandSetAttr_nodeNotInManagerClearsPendingChanges)
{
    MegaApp app;
    auto client = mt::makeClient(app);
    auto node = mt::makeNode(*client, FOLDERNODE, NodeHandle().set6byte(1), nullptr);
    Error result = API_OK;
    auto command = makeSetAttr(*client, node, smallUpdate(), result);

    static_cast<Command&>(*command).getJSON(client.get());
    EXPECT_TRUE(node->mPendingChanges.empty());

    finish(*command);
    EXPECT_EQ(API_ENOENT, error(result));
}

TEST(Commands, CommandSetAttr_destroyedWithoutResultClearsPendingChanges)
{
    MegaApp app;
    auto client = mt::makeClient(app);
    auto node = addFolderNode(*client, 1, true);
    Error result = API_OK;
    makeSetAttr(*client, node, smallUpdate(), result).reset();

    EXPECT_TRUE(node->mPendingChanges.empty());
}

TEST(Commands, CommandSetAttr_successClearsPendingChangesOnResult)
{
    MegaApp app;
    auto client = mt::makeClient(app);
    auto node = addFolderNode(*client, 1, true);
    Error result = API_EINTERNAL;
    auto command = makeSetAttr(*client, node, smallUpdate(), result);

    static_cast<Command&>(*command).getJSON(client.get());
    EXPECT_FALSE(node->mPendingChanges.empty());

    finish(*command);
    EXPECT_TRUE(node->mPendingChanges.empty());
    EXPECT_EQ(API_OK, error(result));
}

} // anonymous
