/**
 * @brief Mega SDK test file for server implementations (TCP, HTTP)
 *
 * This test suite includes HTTP server functionality tests, stability tests,
 * and error handling tests. Tests include positive cases, negative cases,
 * edge cases, and stress tests.
 *
 * (c) 2025 by Mega Limited, New Zealand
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

#include "easy_curl.h"
#include "mega/common/testing/utility.h"
#include "mega/scoped_helpers.h"
#include "mega/utils.h"
#include "megaapi_impl.h"
#include "sdk_server_test_utils.h"
#include "sdk_test_utils.h"

#include <curl/curl.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace ::mega;
using namespace ::std;
using ::mega::common::testing::randomBytes;

namespace
{

std::string baseURL(int port)
{
    return "http://localhost:" + std::to_string(port) + "/";
}

std::string extractEndpointFromUrl(const std::string& url)
{
    // extract <protocol>://<ip:port> from url: http://127.0.0.1:4443/... or
    // https://[::1]:4443/...
    size_t schemeEndPos = url.find("://");
    if (schemeEndPos == string::npos)
    {
        return "";
    }
    size_t hostStartPos = schemeEndPos + 3;
    size_t hostEndPos = url.find('/', hostStartPos);
    if (hostEndPos == string::npos)
    {
        return url;
    }
    return url.substr(0, hostEndPos);
}

// Counts getPublicNode() requests an API starts, including the HTTP server's own
class PublicNodeRequestCounter: public MegaRequestListener
{
public:
    explicit PublicNodeRequestCounter(MegaApi* api):
        mApi{api}
    {
        mApi->addRequestListener(this);
    }

    ~PublicNodeRequestCounter() override
    {
        mApi->removeRequestListener(this);
    }

    PublicNodeRequestCounter(const PublicNodeRequestCounter&) = delete;
    PublicNodeRequestCounter& operator=(const PublicNodeRequestCounter&) = delete;

    // onRequestStart runs before the server waits for the result, so the count is current
    // once the HTTP response arrives
    void onRequestStart(MegaApi*, MegaRequest* request) override
    {
        if (request->getType() == MegaRequest::TYPE_GET_PUBLIC_NODE)
        {
            ++mCount;
        }
    }

    int count() const
    {
        return mCount.load();
    }

private:
    MegaApi* mApi;
    std::atomic<int> mCount{0};
};

// Static: a thread may still be inside log() just after the output class is switched back
sdk_test::LogCapture gLogCapture{testOutputLogger()};

size_t discardBody(char*, size_t size, size_t nmemb, void*)
{
    return size * nmemb;
}

// Sends a GET to the server of url with target as the request target, exactly as given, such as
// a path that starts with "//" or an absolute URL. Returns the status code, the body is dropped.
long getWithRequestTarget(const std::string& url, const std::string& target)
{
    sdk_test::EasyCurl easyCurl;
    CURL* curl = easyCurl.curl();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_REQUEST_TARGET, target.c_str());
    curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discardBody);

    long status = 0;
    if (curl_easy_perform(curl) == CURLE_OK)
    {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    }
    return status;
}

class SdkHttpServerTest: public SdkServerTest
{};

class SdkHttpServerLinkTest: public SdkServerTest
{
protected:
    void SetUp() override;

    std::unique_ptr<MegaApiTest> makeNonLoginApi()
    {
        // Use a large 10 to avoid conflicting with getAccountsForTest
        constexpr int cacheIndex = 10;
        auto api = std::make_unique<MegaApiTest>(APP_KEY.c_str(),
                                                 megaApiCacheFolder(cacheIndex).c_str(),
                                                 USER_AGENT.c_str(),
                                                 unsigned(THREADS_PER_MEGACLIENT));
        api->addListener(this);
        return api;
    }

    void runPublicFileLinkTest(MegaApi* api, const std::string& publicLink)
    {
        RequestTracker rt(api);
        api->getPublicNode(publicLink.c_str(), &rt);
        EXPECT_EQ(API_OK, rt.waitForResult());

        auto server = scopedHttpServer(api);
        ASSERT_TRUE(server);

        std::unique_ptr<char[]> link(api->httpServerGetLocalLink(rt.getPublicMegaNode().get()));
        ASSERT_NE(link, nullptr);

        auto response = HttpClient::get(link.get(), "1-5");
        EXPECT_EQ(206, response.statusCode);
        EXPECT_EQ(5, response.body.size());
    }

    void runPublicFolderLinkTest(MegaApi* api, const std::string& publicLink)
    {
        auto rt = asyncRequestLoginToFolder(api, publicLink.c_str());
        ASSERT_EQ(API_OK, rt->waitForResult());

        rt = asyncRequestFetchnodes(api);
        ASSERT_EQ(API_OK, rt->waitForResult());

        auto server = scopedHttpServer(api);
        ASSERT_TRUE(server);

        std::unique_ptr<MegaNode> root{api->getRootNode()};
        ASSERT_TRUE(root);

        std::unique_ptr<MegaNodeList> children{api->getChildren(root.get())};
        ASSERT_GE(children->size(), 1);

        std::unique_ptr<char[]> link(api->httpServerGetLocalLink(children->get(0)));
        ASSERT_NE(link, nullptr);

        auto response = HttpClient::get(link.get(), "1-5");
        EXPECT_EQ(206, response.statusCode);
        EXPECT_EQ(5, response.body.size());
    }

    void runPublicSetTest(MegaApi* api, const std::string& setLink)
    {
        RequestTracker fetchRt(api);
        api->fetchPublicSet(setLink.c_str(), &fetchRt);
        ASSERT_EQ(API_OK, fetchRt.waitForResult());

        std::unique_ptr<MegaSetElementList> sel{fetchRt.request->getMegaSetElementList()->copy()};
        ASSERT_TRUE(sel);
        ASSERT_EQ(sel->size(), 1);

        RequestTracker previewRt(api);
        api->getPreviewElementNode(sel->get(0)->id(), &previewRt);
        ASSERT_EQ(API_OK, previewRt.waitForResult()) << "getPreviewElementNode fails";
        std::unique_ptr<MegaNode> elementNode{previewRt.request->getPublicMegaNode()};
        ASSERT_TRUE(elementNode);

        auto server = scopedHttpServer(api);
        ASSERT_TRUE(server);

        std::unique_ptr<char[]> link(api->httpServerGetLocalLink(elementNode.get()));
        ASSERT_NE(link, nullptr);

        auto response = HttpClient::get(link.get(), "1-5");
        EXPECT_EQ(206, response.statusCode);
        EXPECT_EQ(5, response.body.size());
    }

    std::string createSetLink()
    {
        MegaSet* newSet = nullptr;
        if (doCreateSet(0, &newSet, "test", MegaSet::SET_TYPE_ALBUM) != API_OK)
        {
            return "";
        }
        const unique_ptr<MegaSet> newSetP(newSet);
        const MegaHandle sh = newSetP->id();

        MegaSetElementList* newElls = nullptr;
        if (doCreateSetElement(0, &newElls, sh, mFileNode->getHandle(), /*name=*/nullptr) != API_OK)
        {
            return "";
        }
        unique_ptr<MegaSetElementList> newEllsP(newElls);

        MegaSet* exportedSet = nullptr;
        string exportedSetURL;
        if (doExportSet(0, &exportedSet, exportedSetURL, sh) != API_OK)
        {
            return "";
        }
        unique_ptr<MegaSet> exportedSetP(exportedSet);
        return exportedSetURL;
    }

    unique_ptr<MegaNode> resolvePublicNode(MegaApi* api, const std::string& publicLink)
    {
        RequestTracker rt(api);
        api->getPublicNode(publicLink.c_str(), &rt);
        if (rt.waitForResult() != API_OK)
        {
            return nullptr;
        }
        return rt.getPublicMegaNode();
    }

    std::string localLink(MegaApi* api, MegaNode* node)
    {
        std::unique_ptr<char[]> link(api->httpServerGetLocalLink(node));
        return link ? link.get() : "";
    }

    unique_ptr<MegaNode> mFolderNode;

    unique_ptr<MegaNode> mFileNode;
};

void SdkHttpServerLinkTest::SetUp()
{
    SdkServerTest::SetUp();
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(2));

    mFolderNode = createFolder(0, "folder");
    ASSERT_TRUE(mFolderNode);

    mFileNode = uploadFile(0, "file.txt", "0123456789", mFolderNode.get());
    ASSERT_TRUE(mFileNode);
}

TEST_F(SdkHttpServerTest, HttpServerStartStop)
{
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(1));
    CASE_info << "started";
    // Test starting HTTP server with default port
    ASSERT_TRUE(megaApi[0]->httpServerStart(true, 0));

    // Verify server is running
    EXPECT_GT(megaApi[0]->httpServerIsRunning(), 0);

    // Test stopping HTTP server (returns void)
    megaApi[0]->httpServerStop();

    // Verify server is no longer running
    EXPECT_FALSE(megaApi[0]->httpServerIsRunning());
    CASE_info << "finished";
}

/**
 * @brief Checks that the HTTP server survives connections it cannot set up after accepting them
 *
 * A connection that fails right after being accepted is never added to the pool by the old
 * code, so its context is freed while the libuv close callbacks are still pending. Running
 * this test under ASAN reports that use after free.
 */
TEST_F(SdkHttpServerTest, HttpServerDropsConnectionsThatCannotBeSetUp)
{
#ifndef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    GTEST_SKIP() << "Requires MEGASDK_DEBUG_TEST_HOOKS_ENABLED";
#else
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    ASSERT_TRUE(megaApi[0]->httpServerStart(true, 0));
    const auto httpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->httpServerStop();
        });

    const int port = megaApi[0]->httpServerIsRunning();
    ASSERT_GT(port, 0);

    const std::string url = baseURL(port);

    constexpr int failures = 5;
    const ScopedTcpServerAcceptFailure acceptFailure{failures};

    // The server drops every one of these connections, so the client gets no answer at all
    for (int i = 0; i < failures; i++)
    {
        const auto response = HttpClient::get(url);
        EXPECT_EQ(0, response.statusCode) << "the server answered a dropped connection";
    }

    EXPECT_EQ(failures, acceptFailure.simulatedFailures());

    // Each dropped connection must close on its own. A context that was freed too early, or
    // one that was never closed, does not get here
    EXPECT_TRUE(acceptFailure.waitForClosedConnections(failures, std::chrono::seconds(30)))
        << "only " << acceptFailure.closedConnections() << " of " << failures
        << " dropped connections finished closing";

    // Without the lifetime fix the context is freed as soon as the accept path returns, so the
    // server no longer owns it when its close callbacks run
    EXPECT_EQ(0, acceptFailure.connectionsClosedAfterBeingFreed())
        << "a dropped connection was freed before its close callbacks ran";

    // Dropping a connection must not stop the server from listening
    const auto response = HttpClient::get(url);
    EXPECT_NE(0, response.statusCode) << "the server stopped accepting connections";

    megaApi[0]->httpServerStop();
    EXPECT_FALSE(megaApi[0]->httpServerIsRunning());
#endif
}

/**
 * Test for HTTP server using port 0, which also consist of:
 * - start two HTTP servers from a thread and no ports conflicting
 * - stop HTTP servers from a different thread, to allow TSAN to report any data races
 */
TEST_F(SdkHttpServerTest, HttpServerCanUsePort0)
{
    CASE_info << "started";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(2, false));

    ASSERT_TRUE(megaApi[0]->httpServerStart(true, 0));
    ASSERT_TRUE(megaApi[1]->httpServerStart(true, 0));
    ASSERT_TRUE(megaApi[0]->httpServerIsRunning());
    ASSERT_TRUE(megaApi[1]->httpServerIsRunning());

    std::async(std::launch::async,
               [&api = megaApi]()
               {
                   api[0]->httpServerStop();
                   api[1]->httpServerStop();
               })
        .get();

    CASE_info << "finished";
}

TEST_F(SdkHttpServerTest, HttpServerStartNotOnLocal)
{
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(1));
    CASE_info << "started";
    // Test starting server not limited to localhost
    ASSERT_TRUE(megaApi[0]->httpServerStart(false, 0));
    EXPECT_GT(megaApi[0]->httpServerIsRunning(), 0);
    EXPECT_FALSE(megaApi[0]->httpServerIsLocalOnly());
    megaApi[0]->httpServerStop();
    CASE_info << "finished";
}

TEST_F(SdkHttpServerTest, HttpServerIPv6)
{
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(1));
    CASE_info << "started";
    // Test starting server with IPv6 support
    ASSERT_TRUE(megaApi[0]->httpServerStart(true, 0, false, nullptr, nullptr, true));
    EXPECT_GT(megaApi[0]->httpServerIsRunning(), 0);
    megaApi[0]->httpServerStop();
    CASE_info << "finished";
}

TEST_F(SdkHttpServerTest, EnableOfflineAttribute)
{
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(1));
    CASE_info << "started";
    // Test enabling offline attribute
    megaApi[0]->httpServerEnableOfflineAttribute(true);
    EXPECT_TRUE(megaApi[0]->httpServerIsOfflineAttributeEnabled());

    megaApi[0]->httpServerEnableOfflineAttribute(false);
    EXPECT_FALSE(megaApi[0]->httpServerIsOfflineAttributeEnabled());
    CASE_info << "finished";
}

TEST_F(SdkHttpServerTest, httpServerEnableSubtitlesSupport)
{
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(1));
    CASE_info << "started";
    // Test enabling subtitles support
    megaApi[0]->httpServerEnableSubtitlesSupport(true);
    EXPECT_TRUE(megaApi[0]->httpServerIsSubtitlesSupportEnabled());

    megaApi[0]->httpServerEnableSubtitlesSupport(false);
    EXPECT_FALSE(megaApi[0]->httpServerIsSubtitlesSupportEnabled());
    CASE_info << "finished";
}

/**
 * Local links may be minted from the API thread while the server loop validates tokens for
 * in-flight requests. getLink() writes the token maps under allowedLinksMutex,
 * and request handling reads and refreshes them from the server thread, so concurrent mint and
 * serve must not race.
 */
TEST_F(SdkHttpServerTest, HttpServerConcurrentLocalLinkMint)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "HTTP server concurrent local link mint";
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_link_concurrent.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    MegaNode* node = uploadedNode.get();
    std::atomic<bool> stopMinting{false};
    std::thread minter(
        [api, node, &stopMinting]()
        {
            while (!stopMinting)
            {
                std::unique_ptr<char[]> freshLink(api->httpServerGetLocalLink(node));
            }
        });

    // The minter has to be stopped and joined on every way out of the test, a fatal failure below
    // included, or the thread outlives its std::thread and the process ends. Declared after the
    // thread so that it is destroyed first and the join happens while the thread still exists.
    const auto stopMinter = makeScopedDestructor(
        [&stopMinting, &minter]()
        {
            stopMinting = true;
            minter.join();
        });

    for (int i = 0; i < 50; i++)
    {
        auto response = HttpClient::get(url);
        EXPECT_EQ(200, response.statusCode);
        EXPECT_EQ(testFileContent, response.body);
    }
}

TEST_F(SdkHttpServerTest, httpServerSetMaxBufferSize)
{
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(1));
    CASE_info << "started";
    // Test setting and getting max buffer size
    int testSize = 2 * 1024 * 1024; // 2 MB
    megaApi[0]->httpServerSetMaxBufferSize(testSize);
    EXPECT_EQ(testSize, megaApi[0]->httpServerGetMaxBufferSize());
    CASE_info << "finished";
}

TEST_F(SdkHttpServerTest, httpServerSetMaxOutputSize)
{
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(1));
    CASE_info << "started";
    // Test setting and getting max output size
    int testSize = 1 * 1024 * 1024; // 1 MB
    megaApi[0]->httpServerSetMaxOutputSize(testSize);
    EXPECT_EQ(testSize, megaApi[0]->httpServerGetMaxOutputSize());
    CASE_info << "finished";
}

// test httpServerEnableFolderServer and httpServerGetLocalLink for directories
TEST_F(SdkHttpServerTest, HttpServerDirectoryListing)
{
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(1));
    CASE_info << "started";
    megaApi[0]->httpServerEnableFolderServer(false);
    EXPECT_FALSE(megaApi[0]->httpServerIsFolderServerEnabled());

    auto server = scopedHttpServer(megaApi[0].get());
    ASSERT_TRUE(server);

    unique_ptr<MegaNode> rootNode(megaApi[0]->getRootNode());
    ASSERT_NE(nullptr, rootNode.get());

    unique_ptr<char[]> localLink(megaApi[0]->httpServerGetLocalLink(rootNode.get()));
    ASSERT_TRUE(localLink);

    CASE_info << "Performing HTTP request to folder link" << localLink.get();

    auto response = HttpClient::get(localLink.get());
    EXPECT_EQ(403, response.statusCode);

    megaApi[0]->httpServerEnableFolderServer(true);
    EXPECT_TRUE(megaApi[0]->httpServerIsFolderServerEnabled());

    response = HttpClient::get(localLink.get());
    EXPECT_EQ(200, response.statusCode);
    EXPECT_FALSE(response.body.empty());

    const std::string folderName = "subfolder";
    auto node = createFolder(0, folderName, rootNode.get());
    ASSERT_TRUE(node);
    localLink.reset(megaApi[0]->httpServerGetLocalLink(node.get()));
    ASSERT_TRUE(localLink);

    CASE_info << "Performing HTTP request to subfolder link" << localLink.get();

    response = HttpClient::get(localLink.get());
    EXPECT_EQ(200, response.statusCode);

    EXPECT_TRUE(response.body.find(folderName) != string::npos)
        << "Response body: " << response.body << " does not contain folder name: " << folderName;
    CASE_info << "finished";
}

// test httpServerEnableFileServer and httpServerGetLocalLink for files
TEST_F(SdkHttpServerTest, HttpServerFileAccess)
{
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(1));
    CASE_info << "started";
    // Prepare a test file
    const std::string testFileName = "http_test_file.txt";
    const std::string testFileContents = "This is a test file for HTTP server access.";
    auto node = uploadFile(0, testFileName, testFileContents);
    ASSERT_TRUE(node);

    megaApi[0]->httpServerEnableFileServer(false);
    EXPECT_FALSE(megaApi[0]->httpServerIsFileServerEnabled());

    auto server = scopedHttpServer(megaApi[0].get());
    ASSERT_TRUE(server);

    unique_ptr<char[]> localLink(megaApi[0]->httpServerGetLocalLink(node.get()));
    ASSERT_TRUE(localLink);

    CASE_info << "Performing HTTP request to file link " << localLink.get();

    auto response = HttpClient::get(localLink.get());
    EXPECT_EQ(403, response.statusCode);

    megaApi[0]->httpServerEnableFileServer(true);
    EXPECT_TRUE(megaApi[0]->httpServerIsFileServerEnabled());
    response = HttpClient::get(localLink.get());

    EXPECT_EQ(200, response.statusCode);
    EXPECT_EQ(testFileContents, response.body);
    CASE_info << "finished";
}

// test httpServerSetRestrictedMode and httpServerGetRestrictedMode
TEST_F(SdkHttpServerTest, GetSetRestrictedMode)
{
    ASSERT_NO_FATAL_FAILURE(SdkTest::getAccountsForTest(1));
    CASE_info << "started";
    // default mode is ALLOW_CREATED_LOCAL_LINKS
    EXPECT_EQ(MegaApi::HTTP_SERVER_ALLOW_CREATED_LOCAL_LINKS,
              megaApi[0]->httpServerGetRestrictedMode());
    megaApi[0]->httpServerEnableFileServer(true);

    auto server = scopedHttpServer(megaApi[0].get());
    ASSERT_TRUE(server);

    const std::string testFileNameStart = "http_test_file_start.txt";
    const std::string testFileContentsStart =
        "This is a test file for HTTP server access before changing modes.";
    auto fileNodeStart = uploadFile(0, testFileNameStart, testFileContentsStart);
    ASSERT_TRUE(fileNodeStart);

    const std::string testFileNameAfter = "http_test_file.txt";
    const std::string testFileContentsAfter = "This is a test file for HTTP server access.";
    auto fileNodeAfter = uploadFile(0, testFileNameAfter, testFileContentsAfter);
    ASSERT_TRUE(fileNodeAfter);
    unique_ptr<char[]> fileLinkAfter(megaApi[0]->httpServerGetLocalLink(fileNodeAfter.get()));
    ASSERT_TRUE(fileLinkAfter);
    std::string fileLinkAfterStr(fileLinkAfter.get());

    CASE_info << "Generated file link: " << fileLinkAfterStr;

    // generate file link for the first file
    std::string link = extractEndpointFromUrl(fileLinkAfterStr);
    ASSERT_FALSE(link.empty());
    unique_ptr<char[]> base64handlePtr(fileNodeStart->getBase64Handle());
    std::string name = fileNodeStart->getName();
    std::string escapedName;
    URLCodec::escape(&name, &escapedName);
    std::string fileLinkStartStr = link + "/" + base64handlePtr.get() + "/" + escapedName;

    CASE_info << "Generated file link for first file: " << fileLinkStartStr;

    // test restricted modes MegaApi::HTTP_SERVER_DENY_ALL
    {
        megaApi[0]->httpServerSetRestrictedMode(MegaApi::HTTP_SERVER_DENY_ALL);
        EXPECT_EQ(MegaApi::HTTP_SERVER_DENY_ALL, megaApi[0]->httpServerGetRestrictedMode());
        auto fileStartResponse = HttpClient::get(fileLinkStartStr);
        EXPECT_EQ(403, fileStartResponse.statusCode);
        auto fileAfterResponse = HttpClient::get(fileLinkAfterStr);
        EXPECT_EQ(403, fileAfterResponse.statusCode);
    }

    // test restricted modes MegaApi::HTTP_SERVER_ALLOW_ALL
    {
        megaApi[0]->httpServerSetRestrictedMode(MegaApi::HTTP_SERVER_ALLOW_ALL);
        EXPECT_EQ(MegaApi::HTTP_SERVER_ALLOW_ALL, megaApi[0]->httpServerGetRestrictedMode());
        auto fileStartResponse = HttpClient::get(fileLinkStartStr);
        EXPECT_EQ(200, fileStartResponse.statusCode);
        auto fileAfterResponse = HttpClient::get(fileLinkAfterStr);
        EXPECT_EQ(200, fileAfterResponse.statusCode);
    }

    // test restricted modes MegaApi::HTTP_SERVER_ALLOW_CREATED_LOCAL_LINKS
    {
        megaApi[0]->httpServerSetRestrictedMode(MegaApi::HTTP_SERVER_ALLOW_CREATED_LOCAL_LINKS);
        EXPECT_EQ(MegaApi::HTTP_SERVER_ALLOW_CREATED_LOCAL_LINKS,
                  megaApi[0]->httpServerGetRestrictedMode());
        auto fileStartResponse = HttpClient::get(fileLinkStartStr);
        EXPECT_EQ(403, fileStartResponse.statusCode);
        auto fileAfterResponse = HttpClient::get(fileLinkAfterStr);
        EXPECT_EQ(200, fileAfterResponse.statusCode);
    }

    // test restricted modes MegaApi::HTTP_SERVER_ALLOW_LAST_LOCAL_LINK
    {
        const std::string testFileNameLast = "http_test_file_last.txt";
        const std::string testFileContentsLast = "This is a last test file for HTTP server access.";
        auto fileNodeLast = uploadFile(0, testFileNameLast, testFileContentsLast);
        ASSERT_TRUE(fileNodeLast);
        unique_ptr<char[]> fileLinkLast(megaApi[0]->httpServerGetLocalLink(fileNodeLast.get()));
        ASSERT_TRUE(fileLinkLast);

        CASE_info << "Generated file link for last file: " << fileLinkLast.get();

        megaApi[0]->httpServerSetRestrictedMode(MegaApi::HTTP_SERVER_ALLOW_LAST_LOCAL_LINK);
        EXPECT_EQ(MegaApi::HTTP_SERVER_ALLOW_LAST_LOCAL_LINK,
                  megaApi[0]->httpServerGetRestrictedMode());
        auto fileStartResponse = HttpClient::get(fileLinkStartStr);
        EXPECT_EQ(403, fileStartResponse.statusCode);
        auto fileAfterResponse = HttpClient::get(fileLinkAfterStr);
        EXPECT_EQ(403, fileAfterResponse.statusCode);
        auto fileLastResponse = HttpClient::get(fileLinkLast.get());
        EXPECT_EQ(200, fileLastResponse.statusCode);
    }

    // test invalid restricted mode value (should not change)
    megaApi[0]->httpServerSetRestrictedMode(99);
    EXPECT_EQ(MegaApi::HTTP_SERVER_ALLOW_LAST_LOCAL_LINK,
              megaApi[0]->httpServerGetRestrictedMode());
    CASE_info << "finished";
}

/**
 * Test basic HTTP server functionality with GET request.
 */
TEST_F(SdkHttpServerTest, BasicGet)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "HTTP server basic test content";
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_basic.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    auto response = HttpClient::get(url);
    EXPECT_EQ(200, response.statusCode);
    EXPECT_EQ(testFileContent, response.body);
}
/**
 * Test basic HTTP server rate limit with GET request.
 */
TEST_F(SdkHttpServerTest, BasicGetWithRateLimit)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    // 1MBytes(8Mbits) data
    std::string testFileContent = randomBytes(1024 * 1024);
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_basic_with_ratelimit.bin", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    // 256Kbytes per second (2Mbits per second)
    api->httpServerSetThrottleBitrate(2 * 1024 * 1024);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    auto response = HttpClient::get(url);
    ASSERT_EQ(200, response.statusCode);
    ASSERT_EQ(testFileContent.size(), response.body.size());
    ASSERT_EQ(testFileContent.compare(response.body), 0);
}

/**
 * Test HTTP server with HEAD request.
 */
TEST_F(SdkHttpServerTest, HeadRequest)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "HTTP server HEAD test content";
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_head.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    auto response = HttpClient::head(url);
    EXPECT_EQ(200, response.statusCode);
    EXPECT_TRUE(response.body.empty());
    ASSERT_TRUE(response.headers.find("content-length") != response.headers.end());
    EXPECT_EQ(response.headers["content-length"], std::to_string(testFileContent.size()));
}

/**
 * Test HTTP server with valid range requests.
 */
TEST_F(SdkHttpServerTest, ValidRangeRequests)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_range.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    // Standard range: first 10 bytes
    auto range1 = HttpClient::get(url, "0-9");
    EXPECT_EQ(206, range1.statusCode);
    EXPECT_EQ("0123456789", range1.body);

    // Standard range: middle 10 bytes
    auto range2 = HttpClient::get(url, "10-19");
    EXPECT_EQ(206, range2.statusCode);
    EXPECT_EQ("ABCDEFGHIJ", range2.body);

    // Overlapping range
    auto range3 = HttpClient::get(url, "5-14");
    EXPECT_EQ(206, range3.statusCode);
    EXPECT_EQ("56789ABCDE", range3.body);

    // Suffix range: last 10 bytes
    auto suffixRange = HttpClient::get(url, "-10");
    EXPECT_EQ(200, suffixRange.statusCode); // BUG: HTTP protocol expects 206 Partial Content
    EXPECT_EQ(testFileContent,
              suffixRange.body); // BUG: Server returns full file instead of last 10 bytes

    // Suffix range: last 5 bytes
    auto suffixRange2 = HttpClient::get(url, "-5");
    EXPECT_EQ(200, suffixRange2.statusCode); // BUG: HTTP protocol expects 206 Partial Content
    EXPECT_EQ(testFileContent,
              suffixRange2.body); // BUG: Server returns full file instead of last 5 bytes

    // Single byte range: first byte
    auto singleByte1 = HttpClient::get(url, "0-0");
    EXPECT_EQ(206, singleByte1.statusCode);
    EXPECT_EQ("0", singleByte1.body);

    // Single byte range: middle byte
    auto singleByte2 = HttpClient::get(url, "15-15");
    EXPECT_EQ(206, singleByte2.statusCode);
    EXPECT_EQ("F", singleByte2.body);

    // Single byte range: last byte
    size_t fileSize = testFileContent.size();
    auto singleByte3 =
        HttpClient::get(url, std::to_string(fileSize - 1) + "-" + std::to_string(fileSize - 1));
    EXPECT_EQ(206, singleByte3.statusCode);
    EXPECT_EQ("Z", singleByte3.body);

    // Prefix range: first 15 bytes (0-14)
    auto prefixRange = HttpClient::get(url, "0-14");
    EXPECT_EQ(206, prefixRange.statusCode);
    EXPECT_EQ("0123456789ABCDE", prefixRange.body);

    // Range from position to end (should return from N to end)
    auto rangeToEnd = HttpClient::get(url, "26-");
    EXPECT_EQ(206, rangeToEnd.statusCode);
    EXPECT_EQ("QRSTUVWXYZ", rangeToEnd.body);

    // Full file range (0 to last byte)
    auto fullRange = HttpClient::get(url, "0-" + std::to_string(fileSize - 1));
    EXPECT_EQ(206, fullRange.statusCode);
    EXPECT_EQ(testFileContent, fullRange.body);

    // Range starting at 1
    auto edgeCase1 = HttpClient::get(url, "1-5");
    EXPECT_EQ(206, edgeCase1.statusCode);
    EXPECT_EQ("12345", edgeCase1.body);

    // Range ending at second-to-last byte
    auto edgeCase2 =
        HttpClient::get(url, std::to_string(fileSize - 3) + "-" + std::to_string(fileSize - 2));
    EXPECT_EQ(206, edgeCase2.statusCode);
    EXPECT_EQ("XY", edgeCase2.body);
}

/**
 * Test HTTP server with very large range requests.
 * Tests various range formats on very large files including suffix ranges.
 */
TEST_F(SdkHttpServerTest, VeryLargeRangeRequests)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = randomBytes(50 * 1024 * 1024);
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_large_range.bin", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    // Full file range
    auto fileSize = testFileContent.size();
    auto largeRange = HttpClient::get(url, "0-" + std::to_string(fileSize - 1));
    EXPECT_EQ(206, largeRange.statusCode);
    EXPECT_TRUE(testFileContent == largeRange.body);

    // Middle range: from 25% to 50%, end is inclusive
    auto begin = fileSize / 4;
    auto end = fileSize / 2;
    auto midRange = HttpClient::get(url, std::to_string(begin) + "-" + std::to_string(end));
    EXPECT_EQ(206, midRange.statusCode);
    EXPECT_TRUE(std::string_view(testFileContent.data() + begin, end - begin + 1) == midRange.body);

    // Suffix range: last 10MB (bytes=-10485760)
    auto suffixRange = HttpClient::get(url, "-10485760");
    EXPECT_EQ(200, suffixRange.statusCode); // BUG: HTTP protocol expects 206 Partial Content
    EXPECT_TRUE(testFileContent ==
                suffixRange.body); // BUG: Server returns full file instead of last 10MB

    // Suffix range: last 25% of file
    auto suffixRange2 = HttpClient::get(url, "-" + std::to_string(fileSize / 4));
    EXPECT_EQ(200, suffixRange2.statusCode); // BUG: HTTP protocol expects 206 Partial Content
    EXPECT_TRUE(testFileContent ==
                suffixRange2.body); // BUG: Server returns full file instead of last 25%

    // Range from 75% to end
    begin = fileSize * 3 / 4;
    end = testFileContent.size() - 1;
    auto rangeToEnd = HttpClient::get(url, std::to_string(begin) + "-");
    EXPECT_EQ(206, rangeToEnd.statusCode);
    EXPECT_TRUE(std::string_view(testFileContent.data() + begin, end - begin + 1) ==
                rangeToEnd.body);
}

/**
 * Test HTTP server with invalid range requests (416 Requested Range Not Satisfiable).
 */
TEST_F(SdkHttpServerTest, InvalidRangeRequests)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "Test content";
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_invalid_range.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    // Range starting beyond file end
    auto fileSize = testFileContent.size();
    auto invalidRange1 =
        HttpClient::get(url, std::to_string(fileSize) + "-" + std::to_string(fileSize + 100));
    EXPECT_EQ(416, invalidRange1.statusCode);

    // Range completely beyond file end
    auto invalidRange2 = HttpClient::get(url, "1000-2000");
    EXPECT_EQ(416, invalidRange2.statusCode);

    // Range with start > end
    auto invalidRange3 = HttpClient::get(url, "10-5");
    EXPECT_EQ(416, invalidRange3.statusCode);
}

/**
 * Test HTTP server with non-existent file (404 Not Found).
 */
TEST_F(SdkHttpServerTest, NonExistentFile)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    int port = api->httpServerIsRunning();
    std::string invalidHandle = "12345678";
    std::string invalidUrl = baseURL(port) + invalidHandle + "/nonexistent_file.txt";

    auto response = HttpClient::get(invalidUrl);
    EXPECT_EQ(403, response.statusCode); // BUG: HTTP protocol expects 404 Not Found
}

/**
 * Test HTTP server with empty file.
 * Tests GET, HEAD, and range requests for empty files.
 */
TEST_F(SdkHttpServerTest, EmptyFile)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    // Upload empty file
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_empty.txt", "");
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    // GET request for empty file
    auto response = HttpClient::get(url);
    EXPECT_EQ(200, response.statusCode);
    EXPECT_TRUE(response.body.empty());
    EXPECT_TRUE(response.headers.find("content-length") != response.headers.end());
    EXPECT_EQ("0", response.headers["content-length"]);

    // HEAD request for empty file
    auto headResponse = HttpClient::head(url);
    EXPECT_EQ(200, headResponse.statusCode);
    EXPECT_TRUE(headResponse.body.empty());
    EXPECT_TRUE(headResponse.headers.find("content-length") != headResponse.headers.end());

    // Range requests for empty file
    auto rangeResponse1 = HttpClient::get(url, "0-0");
    EXPECT_EQ(206,
              rangeResponse1.statusCode); // BUG: HTTP protocol expects 416 Range Not Satisfiable

    auto rangeResponse2 = HttpClient::get(url, "0-10");
    EXPECT_EQ(206,
              rangeResponse2.statusCode); // BUG: HTTP protocol expects 416 Range Not Satisfiable

    auto suffixRange = HttpClient::get(url, "-10");
    EXPECT_EQ(200, suffixRange.statusCode); // BUG: HTTP protocol expects 416 Range Not Satisfiable
}

/**
 * Test HTTP server with large file.
 * Tests various range requests on large files including suffix ranges.
 */
TEST_F(SdkHttpServerTest, LargeFile)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = randomBytes(10 * 1024 * 1024);
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_large.bin", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    // Full file GET request
    auto response = HttpClient::get(url);
    EXPECT_EQ(200, response.statusCode);
    EXPECT_TRUE(testFileContent == response.body);

    // Standard range: first 1MB
    auto rangeResponse = HttpClient::get(url, "0-1048575");
    EXPECT_EQ(206, rangeResponse.statusCode);
    EXPECT_TRUE(std::string_view(testFileContent.data(), 1048575u + 1) == rangeResponse.body);

    // Standard range: second 1MB
    auto rangeResponse2 = HttpClient::get(url, "1048576-2097151");
    EXPECT_EQ(206, rangeResponse2.statusCode);
    EXPECT_TRUE(std::string_view(testFileContent.data() + 1048576, 2097151u - 1048576u + 1) ==
                rangeResponse2.body);

    // Suffix range: last 1MB (bytes=-1048576)
    auto suffixRange = HttpClient::get(url, "-1048576");
    EXPECT_EQ(200,
              suffixRange.statusCode); // BUG: HTTP protocol expects 206 Partial Content
    EXPECT_TRUE(testFileContent ==
                suffixRange.body); // BUG: Server returns full file instead of last 1MB

    // Suffix range: last 512KB
    auto suffixRange2 = HttpClient::get(url, "-524288");
    EXPECT_EQ(200,
              suffixRange2.statusCode); // BUG: HTTP protocol expects 206 Partial Content
    EXPECT_TRUE(testFileContent ==
                suffixRange2.body); // BUG: Server returns full file instead of last 512KB

    // Range from middle to near end
    auto midRange = HttpClient::get(url, "5242880-6291455");
    EXPECT_EQ(206, midRange.statusCode);
    EXPECT_TRUE(std::string_view(testFileContent.data() + 5242880, 6291455u - 5242880u + 1) ==
                midRange.body);

    // Small range from beginning
    auto smallRange = HttpClient::get(url, "0-1023");
    EXPECT_EQ(206, smallRange.statusCode);
    EXPECT_TRUE(std::string_view(testFileContent.data(), 1023u + 1) == smallRange.body);
}

/**
 * Test HTTP server with concurrent requests.
 */
TEST_F(SdkHttpServerTest, ConcurrentRequests)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = randomBytes(100 * 1024);
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_concurrent.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    const int numRequests = 10;
    std::vector<std::future<HttpClient::Response>> futures;

    for (int i = 0; i < numRequests; i++)
    {
        futures.push_back(std::async(std::launch::async,
                                     [url]()
                                     {
                                         return HttpClient::get(url);
                                     }));
    }

    for (size_t i = 0; i < futures.size(); i++)
    {
        auto response = futures[i].get();
        EXPECT_EQ(200, response.statusCode);
        EXPECT_TRUE(testFileContent == response.body);
    }
}

/**
 * Test HTTP server with concurrent range requests.
 * Tests concurrent standard and suffix range requests.
 */
TEST_F(SdkHttpServerTest, ConcurrentRangeRequests)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = randomBytes(2 * 1024 * 1024);
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_concurrent_range.bin", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    const int numRequests = 5;
    std::vector<std::future<HttpClient::Response>> futures;

    // Concurrent standard range requests
    constexpr auto INTERVAL = 200000;
    constexpr auto LENGTH = 200000;
    for (size_t i = 0; i < numRequests; i++)
    {
        size_t start = i * INTERVAL;
        size_t end = start + LENGTH - 1;
        std::string range = std::to_string(start) + "-" + std::to_string(end);
        futures.push_back(std::async(std::launch::async,
                                     [url, range]()
                                     {
                                         return HttpClient::get(url, range);
                                     }));
    }

    for (size_t i = 0; i < futures.size(); i++)
    {
        auto response = futures[i].get();
        EXPECT_EQ(206, response.statusCode);
        size_t start = i * INTERVAL;
        EXPECT_TRUE(std::string_view(testFileContent.data() + start, LENGTH) == response.body);
    }

    futures.clear();

    // Concurrent suffix range requests
    std::vector<size_t> suffixSizes = {100000, 200000, 300000, 400000, 500000};
    for (size_t suffixSize: suffixSizes)
    {
        std::string range = "-" + std::to_string(suffixSize);
        futures.push_back(std::async(
            std::launch::async,
            [url, range, &testFileContent]()
            {
                auto resp = HttpClient::get(url, range);
                EXPECT_EQ(200, resp.statusCode); // BUG: HTTP protocol expects 206 Partial Content
                EXPECT_TRUE(testFileContent ==
                            resp.body); // BUG: Server returns full file instead of last N bytes
                return resp;
            }));
    }

    for (auto& future: futures)
    {
        future.get();
    }
}

/**
 * Test HTTP server restart and multiple start/stop cycles.
 */
TEST_F(SdkHttpServerTest, Restart)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "HTTP server restart test";
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_restart.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    for (int cycle = 0; cycle < 10; cycle++)
    {
        auto server = scopedHttpServer(api);
        ASSERT_TRUE(server);

        std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
        ASSERT_NE(link, nullptr);

        auto response = HttpClient::get(link.get());
        EXPECT_EQ(200, response.statusCode);
        EXPECT_EQ(testFileContent, response.body);
    }
}

/**
 * Test HTTP server with malformed URLs.
 */
TEST_F(SdkHttpServerTest, MalformedUrls)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::string baseUrl = baseURL(api->httpServerIsRunning());
    std::vector<std::string> malformedUrls = {
        baseUrl + "invalid",
        baseUrl + "12345/invalid",
        baseUrl + "!@#$%^&*()",
        baseUrl + "",
        baseUrl + "a/b/c/d/e/f",
    };

    for (const auto& url: malformedUrls)
    {
        auto response = HttpClient::get(url);
        EXPECT_TRUE(response.statusCode == 404 ||
                    response.statusCode ==
                        403); // BUG: HTTP protocol expects 400 Bad Request or 404 Not Found
    }
}

/**
 * A foreign link URL whose type and auth field after the size is short or empty is refused.
 *
 * The URL is parsed before any token check, so anything that can reach the port can send it, a web
 * page in a browser included. An empty field made the auth length negative, and as a size it threw
 * from the server thread and terminated the application.
 */
TEST_F(SdkHttpServerTest, ForeignLinkWithBadAuthFieldIsRefused)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "still serving";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_http_bad_auth.txt", content);
    ASSERT_NE(node, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    // Neither the handle nor the key has to exist, the field is read while the URL is parsed.
    const std::string sizeField =
        baseURL(api->httpServerIsRunning()) + "AAAAAAAA!" + std::string(43, 'B') + "!1!";
    const std::vector<std::string> badUrls{
        sizeField + "/x", // no type and no auth
        sizeField + "p/x", // a type with an empty auth
        sizeField + "f/x", // a private auth, which has no fixed size, that is empty
        sizeField + "pAAA/x", // a public auth shorter than it is issued
        sizeField + "cAAAAAAAAAAAA/x", // a chat auth longer than it is issued
        sizeField + "zAAAAAAAA/x", // a type the server never issues
    };

    for (const auto& url: badUrls)
    {
        EXPECT_EQ(404, HttpClient::get(url).statusCode) << url;
    }

    // The server is still up and serving.
    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    auto response = HttpClient::get(link.get());
    EXPECT_EQ(200, response.statusCode);
    EXPECT_EQ(content, response.body);
}

/**
 * Test HTTP server with unsupported HTTP methods.
 */
TEST_F(SdkHttpServerTest, UnsupportedMethods)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "HTTP methods test";
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_methods.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    auto postResponse = HttpClient::post(url);
    EXPECT_EQ(200, postResponse.statusCode); // BUG: HTTP protocol expects 405 Method Not Allowed

    auto putResponse = HttpClient::put(url);
    EXPECT_EQ(405, putResponse.statusCode);

    auto deleteResponse = HttpClient::del(url);
    EXPECT_EQ(405, deleteResponse.statusCode);
}

/**
 * Test HTTP server stability under rapid requests.
 */
TEST_F(SdkHttpServerTest, RapidRequests)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = randomBytes(1024);
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_rapid.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    constexpr int numRequests = 50;
    int successCount = 0;
    int failureCount = 0;

    for (int i = 0; i < numRequests; i++)
    {
        auto response = HttpClient::get(url);
        if (response.statusCode == 200 && response.body == testFileContent)
        {
            ++successCount;
        }
        else
        {
            ++failureCount;
        }
    }

    EXPECT_GT(successCount, numRequests * 0.9);
    EXPECT_LT(failureCount, numRequests * 0.1);
}

/**
 * Test HTTP server with special characters in file names.
 * Tests files with spaces, URL-encoded characters, non-ASCII, and special symbols.
 */
TEST_F(SdkHttpServerTest, SpecialCharactersInFilename)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    // Files and content
    const std::vector<std::string> testFiles = {
        "file with spaces.txt",
        "file%with&special#.txt",
        "file+=with+plus.txt",
        "\xD1\x83\xD0\xBA\xD1\x80\xD0\xB0\xD1\x97\xD0\xBD\xD1\x81\xD1\x8C\xD0\xBA\xD0\xB8\xD0\xB9."
        "txt",
        "test-file-normal.txt",
    };

    std::vector<std::unique_ptr<MegaNode>> uploadedNodes;
    for (const auto& fileName: testFiles)
    {
        std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, fileName, fileName);
        ASSERT_NE(uploadedNode, nullptr);
        uploadedNodes.push_back(std::move(uploadedNode));
    }

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    for (size_t i = 0; i < testFiles.size(); i++)
    {
        const auto& fileName = testFiles[i];
        std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNodes[i].get()));
        ASSERT_NE(link, nullptr);
        std::string url = link.get();

        auto response = HttpClient::get(url);
        EXPECT_EQ(200, response.statusCode);
        EXPECT_EQ(fileName, response.body);
    }
}

/**
 * Test HTTP server with very small file sizes.
 */
TEST_F(SdkHttpServerTest, DifferentFileSizes)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    // Test 1-byte file
    std::string testFileContent1 = "A";
    std::unique_ptr<MegaNode> uploadedNode1 = uploadFile(0, "test_1byte.tx", testFileContent1);
    ASSERT_NE(uploadedNode1, nullptr);

    // Test 2-byte file
    std::string testFileContent2 = "AB";
    std::unique_ptr<MegaNode> uploadedNode2 = uploadFile(0, "test_2byte.tx", testFileContent2);
    ASSERT_NE(uploadedNode2, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    // Test 1-byte file
    std::unique_ptr<char[]> link1(api->httpServerGetLocalLink(uploadedNode1.get()));
    ASSERT_NE(link1, nullptr);
    std::string url1 = link1.get();

    // Full file GET
    auto response = HttpClient::get(url1);
    EXPECT_EQ(200, response.statusCode);
    EXPECT_EQ("A", response.body);

    // Range request for single byte
    auto rangeResponse = HttpClient::get(url1, "0-0");
    EXPECT_EQ(206, rangeResponse.statusCode);
    EXPECT_EQ("A", rangeResponse.body);

    // Range request beyond file
    auto invalidRange = HttpClient::get(url1, "1-5");
    EXPECT_EQ(416, invalidRange.statusCode);

    // Test 2-byte file
    std::unique_ptr<char[]> link2(api->httpServerGetLocalLink(uploadedNode2.get()));
    ASSERT_NE(link2, nullptr);
    std::string url2 = link2.get();

    // Range: first byte
    auto range1 = HttpClient::get(url2, "0-0");
    EXPECT_EQ(206, range1.statusCode);
    EXPECT_EQ("A", range1.body);

    // Range: second byte
    auto range2 = HttpClient::get(url2, "1-1");
    EXPECT_EQ(206, range2.statusCode);
    EXPECT_EQ("B", range2.body);

    // Range: both bytes
    auto range3 = HttpClient::get(url2, "0-1");
    EXPECT_EQ(206, range3.statusCode);
    EXPECT_EQ("AB", range3.body);
}

/**
 * Test HTTP server with very long URLs
 * Tests server behavior with extremely long URL paths, including non-existent files (404).
 */
TEST_F(SdkHttpServerTest, VeryLongUrl)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "Test content";
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_long.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    // Create a 1 KB long path by appending many characters
    constexpr size_t targetSize = 1 * 1024;
    std::string longPath;
    longPath.reserve(targetSize);
    while (longPath.size() < targetSize)
    {
        longPath += "/very/long/path/segment/for/testing/";
    }
    longPath.resize(targetSize);

    // Test with very long path to non-existent file
    std::string longUrl = baseURL(api->httpServerIsRunning()) + longPath;
    auto response = HttpClient::get(longUrl);
    EXPECT_EQ(404, response.statusCode);

    // Test with valid URL but very long query parameters
    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();
    std::string longUrlWithQuery = url + "?" + std::string(targetSize - 1, 'x');
    auto queryResponse = HttpClient::get(longUrlWithQuery);
    EXPECT_EQ(404, queryResponse.statusCode); // BUG: Server treats query as part of filename

    // Verify normal URL still works
    auto normalResponse = HttpClient::get(url);
    EXPECT_EQ(200, normalResponse.statusCode);
    EXPECT_EQ(testFileContent, normalResponse.body);
}

/**
 * Test HTTP server various connections handling.
 */
TEST_F(SdkHttpServerTest, ConnectionHandling)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = randomBytes(1024);
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_connection.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    // Test multiple sequential requests
    for (int i = 0; i < 5; i++)
    {
        auto response = HttpClient::get(url);
        EXPECT_EQ(200, response.statusCode);
        EXPECT_TRUE(testFileContent == response.body);
    }

    // Test HEAD followed by GET
    auto headResponse = HttpClient::head(url);
    EXPECT_EQ(200, headResponse.statusCode);

    auto getResponse = HttpClient::get(url);
    EXPECT_EQ(200, getResponse.statusCode);
    EXPECT_TRUE(testFileContent == getResponse.body);

    // Test range request followed by full request
    auto rangeResponse = HttpClient::get(url, "0-99");
    EXPECT_EQ(206, rangeResponse.statusCode);
    EXPECT_TRUE(100 == rangeResponse.body.size());

    auto fullResponse = HttpClient::get(url);
    EXPECT_EQ(200, fullResponse.statusCode);
    EXPECT_TRUE(testFileContent == fullResponse.body);
}

/**
 * GET `url` from `offset` to the end, but abruptly close the connection after
 * receiving `abortAfter` bytes — as a media player does when the user seeks
 * elsewhere or closes the player. Returning 0 from the write callback makes
 * curl abort the transfer and close the socket while the server is still
 * streaming.
 *
 * Returns the number of bytes received before the connection was closed.
 */
size_t getAndAbort(const std::string& url, const uint64_t offset, const size_t abortAfter)
{
    struct AbortContext
    {
        size_t received;
        size_t limit;
    } context{0, abortAfter};

    auto easyCurl = sdk_test::EasyCurl();
    auto curl = easyCurl.curl();

    const std::string range = std::to_string(offset) + "-";

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_RANGE, range.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &context);
    curl_easy_setopt(
        curl,
        CURLOPT_WRITEFUNCTION,
        +[](char*, size_t size, size_t nmemb, void* userp) -> size_t
        {
            auto& ctx = *static_cast<AbortContext*>(userp);
            ctx.received += size * nmemb;
            return ctx.received >= ctx.limit ? 0 : size * nmemb;
        });

    // CURLE_WRITE_ERROR is the expected outcome — the abort is the point.
    curl_easy_perform(curl);
    return context.received;
}

/**
 * Workflow: several viewers stream a large video from the local HTTP server
 * at once; some scrub through it — every seek opens a new ranged request and
 * abruptly drops the previous connection — while others watch end to end.
 *
 * Aborted connections exercise teardown while the server still has
 * asynchronous cache-file reads pending, and the parallel viewers keep the
 * libuv threadpool busy so teardown also lands on reads still queued behind
 * other connections' work. The end-to-end watchers verify that every
 * download stays bit-exact throughout.
 *
 * Recommended way to run this test:
 *   1. Configure the build with -DENABLE_ASAN=ON -DUSE_LIBUV=ON.
 *   2. Run:
 *        UV_THREADPOOL_SIZE=1 ASAN_OPTIONS="detect_leaks=0" \
 *        ./test_integration \
 *            --gtest_filter=SdkHttpServerTest.StreamingAbortSoak \
 *            --gtest_repeat=5 --gtest_break_on_failure
 * UV_THREADPOOL_SIZE=1 serializes the libuv threadpool so more reads are
 * still queued when a connection is dropped, and ASAN turns latent memory
 * errors into deterministic test failures.
 */
TEST_F(SdkHttpServerTest, StreamingAbortSoak)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    // Several MAX_READ_SIZE (2MB) cache-read cycles per connection.
    constexpr size_t fileSize = 10 * 1024 * 1024;
    const std::string testFileContent = randomBytes(fileSize);
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_abort_soak.bin", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    // Play once to the end: validates content and fully populates the
    // file-service cache, so all connections below stream from the local
    // cache file (the readCacheFile/onReadComplete path) at full speed.
    auto response = HttpClient::get(url);
    ASSERT_EQ(200, response.statusCode);
    ASSERT_TRUE(testFileContent == response.body);

    std::atomic<bool> scrubbing{true};

    // Watchers: stream the whole file end to end, repeatedly, while the
    // scrubbers below tear connections down, byte-comparing every download
    // against the uploaded content.
    constexpr int watchers = 2;
    std::vector<std::future<int>> watcherResults;
    for (int w = 0; w < watchers; w++)
    {
        watcherResults.push_back(std::async(std::launch::async,
                                            [&]()
                                            {
                                                int corrupted = 0;
                                                while (scrubbing)
                                                {
                                                    auto r = HttpClient::get(url);
                                                    if (r.statusCode != 200 ||
                                                        r.body != testFileContent)
                                                    {
                                                        corrupted++;
                                                    }
                                                }
                                                return corrupted;
                                            }));
    }

    // Scrubbers: seek and drop connections at deterministic pseudo-random
    // offsets and abort points, so teardown lands at every stage of the read
    // pump — during the first buffer fill, mid-refill, and on headers alone.
    constexpr int scrubbers = 8;
    constexpr int seeksPerScrubber = 25;
    std::vector<std::future<void>> scrubberResults;
    for (int t = 0; t < scrubbers; t++)
    {
        scrubberResults.push_back(std::async(
            std::launch::async,
            [&, t]()
            {
                for (int i = 0; i < seeksPerScrubber; i++)
                {
                    const auto seek = static_cast<uint64_t>(t * seeksPerScrubber + i);
                    const uint64_t offset = (seek * 1327 * 1024) % (fileSize - 2 * 1024 * 1024);
                    const size_t abortAfter = 1 + (seek * 37 * 1024) % (4 * 1024 * 1024);
                    getAndAbort(url, offset, abortAfter);
                }
            }));
    }

    for (auto& scrubber: scrubberResults)
    {
        scrubber.get();
    }
    scrubbing = false;

    for (auto& watcher: watcherResults)
    {
        EXPECT_EQ(0, watcher.get()) << "corrupted or failed downloads during scrubbing";
    }

    // The server must have survived every abort and still serve intact data.
    EXPECT_GT(api->httpServerIsRunning(), 0);
    response = HttpClient::get(url);
    ASSERT_EQ(200, response.statusCode);
    ASSERT_EQ(testFileContent.size(), response.body.size());
    EXPECT_TRUE(testFileContent == response.body);
}

// fd-recycling: abruptly drop streaming connections mid-transfer while the other
// files are streamed and (re)opened concurrently, so file descriptors and buffers
// released by one connection are immediately recycled by the others. Each file
// carries a distinct marker, so any cross-file data in a response is caught
// byte-exactly and its source file is reported. See StreamingAbortSoak above for
// the recommended way to run this test.
TEST_F(SdkHttpServerTest, StreamingFdRecycleNoCrossFileData)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    MegaApi* api = megaApi[0].get();

    // Each file spans several MAX_READ_SIZE (2MB) cache-read cycles, so reads
    // chain for the whole transfer and aborts land while the pump is active.
    constexpr size_t kNumFiles = 4; // single-digit markers -> unambiguous
    constexpr size_t kFileSize = 8 * 1024 * 1024;
    constexpr size_t kAbortsPerFile = 12;

    auto markerFor = [](size_t i)
    {
        return "MEGAFILE#" + std::to_string(i) + "#";
    };

    auto makeContent = [&](size_t i)
    {
        const std::string marker = markerFor(i);
        std::string content;
        content.reserve(kFileSize + marker.size());
        while (content.size() < kFileSize)
            content += marker;
        content.resize(kFileSize);
        return content;
    };

    std::vector<std::string> contents(kNumFiles);
    std::vector<std::unique_ptr<MegaNode>> nodes(kNumFiles);
    for (size_t i = 0; i < kNumFiles; ++i)
    {
        contents[i] = makeContent(i);
        nodes[i] = uploadFile(0, "fd_recycle_" + std::to_string(i) + ".bin", contents[i]);
        ASSERT_TRUE(nodes[i]);
    }

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::vector<std::string> links(kNumFiles);
    for (size_t i = 0; i < kNumFiles; ++i)
    {
        std::unique_ptr<char[]> link(api->httpServerGetLocalLink(nodes[i].get()));
        ASSERT_NE(link, nullptr);
        links[i] = link.get();
    }

    // Returns an empty string if the download is clean, otherwise a
    // description of the first problem found.
    auto checkFullGet = [&](size_t i) -> std::string
    {
        auto response = HttpClient::get(links[i]);
        if (response.statusCode != 200)
            return "file " + std::to_string(i) + ": status " + std::to_string(response.statusCode);

        for (size_t j = 0; j < kNumFiles; ++j)
        {
            if (j != i && response.body.find(markerFor(j)) != std::string::npos)
                return "cross-file data leak: file " + std::to_string(j) +
                       " bytes appeared in file " + std::to_string(i) + "'s response";
        }

        if (response.body != contents[i])
            return "file " + std::to_string(i) + ": body content mismatch";

        return {};
    };

    // Warm-up pass: validates content and fully populates the file-service
    // cache, so every connection below streams from the local cache file at
    // full speed.
    for (size_t i = 0; i < kNumFiles; ++i)
    {
        const auto problem = checkFullGet(i);
        ASSERT_TRUE(problem.empty()) << problem;
    }

    // Verifiers: stream every file end to end, repeatedly, while the aborters
    // below churn connections, fds and buffers.
    std::atomic<bool> aborting{true};
    std::vector<std::future<std::string>> verifiers;
    for (size_t v = 0; v < kNumFiles; ++v)
    {
        verifiers.push_back(std::async(std::launch::async,
                                       [&, v]() -> std::string
                                       {
                                           while (aborting)
                                           {
                                               if (auto problem = checkFullGet(v); !problem.empty())
                                                   return problem;
                                           }
                                           return {};
                                       }));
    }

    // Aborters: drop connections at deterministic pseudo-random mid-transfer
    // depths, one per file, concurrently with the verifiers.
    std::vector<std::future<void>> aborters;
    for (size_t t = 0; t < kNumFiles; ++t)
    {
        aborters.push_back(
            std::async(std::launch::async,
                       [&, t]()
                       {
                           for (size_t i = 0; i < kAbortsPerFile; ++i)
                           {
                               const auto seek = static_cast<uint64_t>(t * kAbortsPerFile + i);
                               const uint64_t offset = (seek * 1327 * 1024) % (kFileSize / 2);
                               const size_t abortAfter = 1 + (seek * 37 * 1024) % (4 * 1024 * 1024);
                               getAndAbort(links[t], offset, abortAfter);
                           }
                       }));
    }

    for (auto& aborter: aborters)
    {
        aborter.get();
    }
    aborting = false;

    for (auto& verifier: verifiers)
    {
        const auto problem = verifier.get();
        EXPECT_TRUE(problem.empty()) << problem;
    }

    // Everything must still be served intact after the churn.
    EXPECT_GT(api->httpServerIsRunning(), 0);
    for (size_t i = 0; i < kNumFiles; ++i)
    {
        const auto problem = checkFullGet(i);
        EXPECT_TRUE(problem.empty()) << problem;
    }
}

/**
 * Test HTTP server with empty folder.
 */
TEST_F(SdkHttpServerTest, FolderEmpty)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    // Create empty folder
    auto folderNode = createFolder(0, "test_http_folder_empty");
    ASSERT_NE(folderNode, nullptr);

    // Enable folder server support
    api->httpServerEnableFolderServer(true);
    ASSERT_TRUE(api->httpServerIsFolderServerEnabled());

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(folderNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    auto response = HttpClient::get(url);
    EXPECT_EQ(200, response.statusCode);
    EXPECT_NE(response.body.find("<title>"),
              std::string::npos); // BUG: Server returns HTML page without <html></html>

    auto headResponse = HttpClient::head(url);
    EXPECT_EQ(200, headResponse.statusCode);
}

/**
 * Test HTTP server with folder with files.
 */
TEST_F(SdkHttpServerTest, FolderWithFiles)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    // Create folder
    auto folderNode = createFolder(0, "test_http_folder_files");
    ASSERT_NE(folderNode, nullptr);

    // Upload files to folder
    const std::vector<std::string> testFiles = {
        "file 1.txt",
        "file#2.txt",
#ifndef WIN32 // ? is not allowed on Windows
        "file?3.dat",
#endif
        "file-3.dat",
    };

    std::vector<std::unique_ptr<MegaNode>> uploadedNodes;
    for (const auto& fileName: testFiles)
    {
        std::unique_ptr<MegaNode> uploadedNode =
            uploadFile(0, fileName, fileName, folderNode.get());
        ASSERT_NE(uploadedNode, nullptr);
        uploadedNodes.push_back(std::move(uploadedNode));
    }

    // Enable folder server support
    api->httpServerEnableFolderServer(true);
    ASSERT_TRUE(api->httpServerIsFolderServerEnabled());

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(folderNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    auto response = HttpClient::get(url);
    EXPECT_EQ(200, response.statusCode);
    EXPECT_NE(response.body.find("<title>"),
              std::string::npos); // BUG: Server returns HTML page without <html></html>

    // Check that file names appear in the HTML
    for (const auto& fileName: testFiles)
    {
        EXPECT_TRUE(response.body.find(fileName) != std::string::npos);
    }

    // HEAD request
    auto headResponse = HttpClient::head(url);
    EXPECT_EQ(200, headResponse.statusCode);
}

/**
 * Test that node names containing HTML special characters are escaped in the
 * directory listing, so the generated HTML stays well-formed.
 */
TEST_F(SdkHttpServerTest, FolderListingEscapesNodeNames)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    // Parent folder that will be served and listed
    auto folderNode = createFolder(0, "test_http_folder_escaping");
    ASSERT_NE(folderNode, nullptr);

    // Child folder whose name contains HTML special characters. Node names accept
    // arbitrary UTF-8 (including < > " &), so the name reaches the listing unchanged.
    const std::string markupFolderName = "<folder-name>";
    auto childFolder = createFolder(0, markupFolderName, folderNode.get());
    ASSERT_NE(childFolder, nullptr);
    ASSERT_STREQ(markupFolderName.c_str(), childFolder->getName());

#ifndef _WIN32
    // On native Unix filesystems < and > are usually valid in file names, so a file
    // (not only a folder) can carry these characters in its cloud name and appear in
    // the listing. They are not valid in file names on Windows, hence the guard.
    const std::string markupFileName = "<file-name>.txt";
    auto childFile = uploadFile(0, markupFileName, "content", folderNode.get());
    ASSERT_NE(childFile, nullptr);
    ASSERT_STREQ(markupFileName.c_str(), childFile->getName());
#endif

    api->httpServerEnableFolderServer(true);
    ASSERT_TRUE(api->httpServerIsFolderServerEnabled());

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(folderNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    auto response = HttpClient::get(url);
    EXPECT_EQ(200, response.statusCode);

    // The raw characters must not appear verbatim: they must be escaped instead.
    EXPECT_EQ(response.body.find("<folder-name"), std::string::npos)
        << "Folder name was not escaped in directory listing. Body: " << response.body;
    EXPECT_NE(response.body.find("&lt;folder-name"), std::string::npos)
        << "Escaped folder name not found in directory listing. Body: " << response.body;

#ifndef _WIN32
    // Same expectation for the file name.
    EXPECT_EQ(response.body.find("<file-name"), std::string::npos)
        << "File name was not escaped in directory listing. Body: " << response.body;
    EXPECT_NE(response.body.find("&lt;file-name"), std::string::npos)
        << "Escaped file name not found in directory listing. Body: " << response.body;
#endif

    // In relative-link mode (the default) the served folder name becomes the first
    // segment of each child's href. That value must resolve as a relative path and
    // must never be interpreted as a URI scheme, so it is emitted with a leading "./".
    auto schemeFolder = createFolder(0, "javascript:void(0)");
    ASSERT_NE(schemeFolder, nullptr);
    ASSERT_NE(createFolder(0, "child", schemeFolder.get()), nullptr);

    std::unique_ptr<char[]> schemeLink(api->httpServerGetLocalLink(schemeFolder.get()));
    ASSERT_NE(schemeLink, nullptr);
    auto schemeResponse = HttpClient::get(schemeLink.get());
    EXPECT_EQ(200, schemeResponse.statusCode);
    EXPECT_EQ(schemeResponse.body.find("href=\"javascript:"), std::string::npos)
        << "Child href must be a relative path, not a URI scheme. Body: " << schemeResponse.body;
}

/**
 * Test that a name containing % or + is escaped with references that are legal in both
 * consumers of escapewebdavchar(): the HTML directory listing and the WebDAV PROPFIND
 * response.
 *
 * The named forms once used here, &percnt; and the non existent &add;, are undefined in
 * XML without a DTD, and a single such name invalidates the whole multistatus response,
 * so a strict client cannot list the collection at all rather than losing just that row.
 * Each name is therefore checked positively, which also fails if the old named form comes
 * back, and the response as a whole is checked for any unresolvable reference.
 */
TEST_F(SdkHttpServerTest, FolderListingAndPropFindEscapeNamesWithValidXmlReferences)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    auto folderNode = createFolder(0, "test_http_reference_escaping");
    ASSERT_NE(folderNode, nullptr);

    // % and + are valid in file names on every supported platform, so no guard is needed.
    const std::string percentFileName = "100%done.txt";
    auto percentFile = uploadFile(0, percentFileName, "content", folderNode.get());
    ASSERT_NE(percentFile, nullptr);
    ASSERT_STREQ(percentFileName.c_str(), percentFile->getName());

    const std::string plusFileName = "a+b.txt";
    auto plusFile = uploadFile(0, plusFileName, "content", folderNode.get());
    ASSERT_NE(plusFile, nullptr);
    ASSERT_STREQ(plusFileName.c_str(), plusFile->getName());

    api->httpServerEnableFileServer(true);
    api->httpServerEnableFolderServer(true);
    ASSERT_TRUE(api->httpServerIsFolderServerEnabled());

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    // HTML directory listing: the visible name must not carry the bogus &add;, which a
    // browser renders as literal text.
    std::unique_ptr<char[]> listingLink(api->httpServerGetLocalLink(folderNode.get()));
    ASSERT_NE(listingLink, nullptr);

    auto listing = HttpClient::get(listingLink.get());
    EXPECT_EQ(200, listing.statusCode);
    EXPECT_NE(listing.body.find("a&#43;b.txt"), std::string::npos)
        << "Escaped name not found in directory listing. Body: " << listing.body;
    EXPECT_NE(listing.body.find("100&#37;done.txt"), std::string::npos)
        << "Escaped name not found in directory listing. Body: " << listing.body;

    // PROPFIND: the whole multistatus document must stay parseable.
    std::unique_ptr<char[]> webDavLink(api->httpServerGetLocalWebDavLink(folderNode.get()));
    ASSERT_NE(webDavLink, nullptr);

    const std::map<std::string, std::string> propfindHeaders{{"Depth", "1"}};
    auto propfind = HttpClient::request(webDavLink.get(), "PROPFIND", propfindHeaders);
    EXPECT_EQ(207, propfind.statusCode);

    EXPECT_NE(propfind.body.find("<d:displayname>a&#43;b.txt</d:displayname>"), std::string::npos)
        << "Child not escaped with a numeric reference. Body: " << propfind.body;
    EXPECT_NE(propfind.body.find("<d:displayname>100&#37;done.txt</d:displayname>"),
              std::string::npos)
        << "Child not escaped with a numeric reference. Body: " << propfind.body;

    // Not just the two names: no element of the multistatus document may carry a reference
    // that a parser without a DTD cannot resolve.
    const auto invalidReference = sdk_test::findInvalidXmlReference(propfind.body);
    EXPECT_FALSE(invalidReference.has_value())
        << invalidReference.value_or("") << ". Body: " << propfind.body;
}

/**
 * Test that a control character in a node name does not break the PROPFIND response.
 *
 * XML 1.0 cannot carry such a byte in any form, not even as a numeric character reference,
 * so passing it through would cost the client the whole collection, exactly like an unknown
 * entity does. The SDK stores the name fine, because a node attribute is JSON and escapes
 * the byte as \u0001, so the name survives the round trip and reaches the response.
 *
 * A folder is used because a control character is not valid in a file name on Windows,
 * while a cloud folder name never touches the local filesystem.
 */
TEST_F(SdkHttpServerTest, PropFindSurvivesAControlCharacterInAName)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    auto folderNode = createFolder(0, "test_http_control_character");
    ASSERT_NE(folderNode, nullptr);

    const std::string controlName = std::string("ctrl\x01name");
    auto childFolder = createFolder(0, controlName, folderNode.get());
    ASSERT_NE(childFolder, nullptr);
    ASSERT_EQ(controlName, std::string(childFolder->getName()))
        << "The account did not keep the control character, so the case is not covered.";

    api->httpServerEnableFolderServer(true);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> webDavLink(api->httpServerGetLocalWebDavLink(folderNode.get()));
    ASSERT_NE(webDavLink, nullptr);

    const std::map<std::string, std::string> propfindHeaders{{"Depth", "1"}};
    auto propfind = HttpClient::request(webDavLink.get(), "PROPFIND", propfindHeaders);
    EXPECT_EQ(207, propfind.statusCode);

    // The raw byte must not reach the document, and neither must a reference to it.
    EXPECT_EQ(propfind.body.find('\x01'), std::string::npos)
        << "A control character reached the response. Body: " << propfind.body;

    const auto invalidReference = sdk_test::findInvalidXmlReference(propfind.body);
    EXPECT_FALSE(invalidReference.has_value())
        << invalidReference.value_or("") << ". Body: " << propfind.body;

    EXPECT_NE(propfind.body.find("<d:displayname>ctrl\xEF\xBF\xBDname</d:displayname>"),
              std::string::npos)
        << "The name was not repaired with U+FFFD. Body: " << propfind.body;
}

/**
 * Manual inspection helper for the HTTP directory listing.
 *
 * DISABLED by default. Run explicitly with:
 *   --gtest_also_run_disabled_tests
 *   --gtest_filter='*ManualFolderListingInspection'
 *
 * Keeps the local HTTP server running so listing HTML and file downloads can be
 * checked from a browser or curl.
 */
TEST_F(SdkHttpServerTest, DISABLED_ManualFolderListingInspection)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));
    MegaApi* api = megaApi[0].get();

    auto root = createFolder(0, "manual_listing_check");
    ASSERT_NE(root, nullptr);

    const std::string markupFolderName = "<folder-name>";
    auto markupFolder = createFolder(0, markupFolderName, root.get());
    ASSERT_NE(markupFolder, nullptr);

    auto schemeFolder = createFolder(0, "javascript:void(0)", root.get());
    ASSERT_NE(schemeFolder, nullptr);
    ASSERT_NE(createFolder(0, "child", schemeFolder.get()), nullptr);

    const std::string downloadContent = "manual-download-ok\n";
    auto downloadFile = uploadFile(0, "download-me.txt", downloadContent, root.get());
    ASSERT_NE(downloadFile, nullptr);

#ifndef _WIN32
    const std::string markupFileName = "<file-name>.txt";
    auto markupFile = uploadFile(0, markupFileName, "markup-file-content\n", root.get());
    ASSERT_NE(markupFile, nullptr);
#endif

    api->httpServerEnableFolderServer(true);
    api->httpServerEnableFileServer(true);
    // Absolute /handle/name links in the listing, easier to click in a browser.
    api->httpServerSetRestrictedMode(MegaApi::HTTP_SERVER_ALLOW_ALL);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    const int port = api->httpServerIsRunning();
    ASSERT_GT(port, 0);

    auto localLink = [](MegaApi* megaApi, MegaNode* node) -> std::string
    {
        std::unique_ptr<char[]> link(megaApi->httpServerGetLocalLink(node));
        return link ? std::string(link.get()) : std::string();
    };

    const std::string rootUrl = localLink(api, root.get());
    const std::string markupFolderUrl = localLink(api, markupFolder.get());
    const std::string schemeFolderUrl = localLink(api, schemeFolder.get());
    const std::string downloadUrl = localLink(api, downloadFile.get());
#ifndef _WIN32
    const std::string markupFileUrl = localLink(api, markupFile.get());
#endif
    ASSERT_FALSE(rootUrl.empty());
    ASSERT_FALSE(downloadUrl.empty());

    constexpr int seconds = 900;

    std::cout << "\n"
              << "========== Manual HTTP listing inspection ==========\n"
              << "Server port: " << port << "\n"
              << "Restricted mode: HTTP_SERVER_ALLOW_ALL\n"
              << "Open the listing URL in a browser, or use the curl commands below.\n"
              << "Expect escaped names in HTML (&lt;...&gt;), working downloads,\n"
              << "and child hrefs that do not start with a URI scheme.\n"
              << "\n"
              << "Listing (parent folder):\n"
              << "  " << rootUrl << "\n"
              << "  curl -sS '" << rootUrl << "'\n"
              << "\n"
              << "Markup folder listing:\n"
              << "  " << markupFolderUrl << "\n"
              << "\n"
              << "Scheme-looking folder listing:\n"
              << "  " << schemeFolderUrl << "\n"
              << "\n"
              << "Plain file download (expect body: manual-download-ok):\n"
              << "  " << downloadUrl << "\n"
              << "  curl -sS '" << downloadUrl << "'\n"
#ifndef _WIN32
              << "\n"
              << "Markup-named file download (expect body: markup-file-content):\n"
              << "  " << markupFileUrl << "\n"
              << "  curl -sS '" << markupFileUrl << "'\n"
#endif
              << "\n"
              << "Quick checks on the listing HTML:\n"
              << "  curl -sS '" << rootUrl << "' | grep -F '&lt;folder-name'\n"
              << "  curl -sS '" << rootUrl
              << "' | grep -F 'href=\"javascript:'   # should find nothing\n"
              << "\n"
              << "Server stays up for " << seconds << " seconds. Ctrl+C to stop earlier.\n"
              << "======================================================\n"
              << std::flush;

    std::this_thread::sleep_for(std::chrono::seconds(seconds));
}

/**
 * Test that the HTTP server rejects path traversal outside the served folder.
 */
TEST_F(SdkHttpServerTest, HttpServerPathTraversalOutsideServedFolderBlocked)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    api->httpServerEnableFileServer(true);

    const std::string outsideContent = "outside secret content";
    std::unique_ptr<MegaNode> outsideNode = uploadFile(0, "outside_secret.txt", outsideContent);
    ASSERT_NE(outsideNode, nullptr);

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_6224");
    ASSERT_NE(servedFolder, nullptr);

    const std::string insideContent = "inside allowed content";
    std::unique_ptr<MegaNode> insideNode =
        uploadFile(0, "inside.txt", insideContent, servedFolder.get());
    ASSERT_NE(insideNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalWebDavLink(servedFolder.get()));
    ASSERT_NE(link, nullptr);
    const std::string baseLink(link.get());

    // Legitimate relative path within the served folder must succeed.
    auto allowedResponse = HttpClient::get(baseLink + "/inside.txt");
    EXPECT_EQ(200, allowedResponse.statusCode);
    EXPECT_EQ(insideContent, allowedResponse.body);

    // Literal double slash makes subpathrelative start with '/', resolving from Cloud Drive root.
    auto absoluteSlashResponse = HttpClient::get(baseLink + "//outside_secret.txt");
    EXPECT_EQ(403, absoluteSlashResponse.statusCode);
    EXPECT_NE(outsideContent, absoluteSlashResponse.body);

    // URL-encoded leading slash (%2F) is decoded to '/' and must be blocked the same way.
    auto encodedSlashResponse = HttpClient::get(baseLink + "/%2Foutside_secret.txt");
    EXPECT_EQ(403, encodedSlashResponse.statusCode);
    EXPECT_NE(outsideContent, encodedSlashResponse.body);

    // Parent traversal via '..' must not reach a sibling outside the served subtree.
    // CURLOPT_PATH_AS_IS keeps dot-segments on the wire (libcurl would normalize them otherwise).
    auto parentTraversalResponse =
        HttpClient::get(baseLink + "/../outside_secret.txt", HttpClient::EmptyRange, {}, true);
    EXPECT_EQ(403, parentTraversalResponse.statusCode);
    EXPECT_NE(outsideContent, parentTraversalResponse.body);

    // PROPFIND must not enumerate a node outside the served subtree.
    const std::map<std::string, std::string> propfindHeaders{{"Depth", "0"}};
    auto propfindOutside =
        HttpClient::request(baseLink + "//outside_secret.txt", "PROPFIND", propfindHeaders);
    EXPECT_EQ(403, propfindOutside.statusCode);
    EXPECT_NE(outsideContent, propfindOutside.body);

    // DELETE must not remove a node outside the served subtree.
    auto deleteOutside =
        HttpClient::request(baseLink + "/../outside_secret.txt", "DELETE", {}, "", true);
    EXPECT_EQ(403, deleteOutside.statusCode);
}

/**
 * Same boundary check as HttpServerPathTraversalOutsideServedFolderBlocked, but through a plain
 * local link to a folder (httpServerGetLocalLink), which has no WebDAV permission. The traversal
 * is refused with 403 as it is for a WebDAV link. A plain link to a file refuses every subpath
 * before this check, see HttpServerSubpathRejectedForFileLink.
 */
TEST_F(SdkHttpServerTest, HttpServerFolderLinkPathTraversalOutsideServedFolderBlocked)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    api->httpServerEnableFileServer(true);

    const std::string outsideContent = "outside secret content";
    std::unique_ptr<MegaNode> outsideNode =
        uploadFile(0, "outside_stream_6224.txt", outsideContent);
    ASSERT_NE(outsideNode, nullptr);

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_stream_6224");
    ASSERT_NE(servedFolder, nullptr);

    const std::string insideContent = "inside allowed content";
    std::unique_ptr<MegaNode> insideNode =
        uploadFile(0, "inside.txt", insideContent, servedFolder.get());
    ASSERT_NE(insideNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(servedFolder.get()));
    ASSERT_NE(link, nullptr);
    const std::string baseLink(link.get());
    std::unique_ptr<MegaNodeList> webDavNodes(api->httpServerGetWebDavAllowedNodes());
    ASSERT_NE(webDavNodes, nullptr);
    ASSERT_EQ(0, webDavNodes->size()) << "The folder must be served without the WebDAV permission";

    // Positive control: the plain folder link serves its children through a subpath.
    auto allowedResponse = HttpClient::get(baseLink + "/inside.txt");
    EXPECT_EQ(200, allowedResponse.statusCode);
    EXPECT_EQ(insideContent, allowedResponse.body);

    auto absoluteSlashResponse = HttpClient::get(baseLink + "//outside_stream_6224.txt");
    EXPECT_EQ(403, absoluteSlashResponse.statusCode);
    EXPECT_NE(outsideContent, absoluteSlashResponse.body);

    auto encodedSlashResponse = HttpClient::get(baseLink + "/%2Foutside_stream_6224.txt");
    EXPECT_EQ(403, encodedSlashResponse.statusCode);
    EXPECT_NE(outsideContent, encodedSlashResponse.body);

    // CURLOPT_PATH_AS_IS keeps the dot segment on the wire, libcurl would normalize it otherwise.
    auto parentTraversalResponse =
        HttpClient::get(baseLink + "/../outside_stream_6224.txt", HttpClient::EmptyRange, {}, true);
    EXPECT_EQ(403, parentTraversalResponse.statusCode);
    EXPECT_NE(outsideContent, parentTraversalResponse.body);

    // Encoded dots are decoded by the server. libcurl would rewrite them without PATH_AS_IS.
    auto encodedParentResponse = HttpClient::get(baseLink + "/%2E%2E%2Foutside_stream_6224.txt",
                                                 HttpClient::EmptyRange,
                                                 {},
                                                 true);
    EXPECT_EQ(403, encodedParentResponse.statusCode);
    EXPECT_NE(outsideContent, encodedParentResponse.body);

    // POST streams a file through a plain link like GET, so it is held to the same boundary.
    auto postTraversalResponse =
        HttpClient::request(baseLink + "/../outside_stream_6224.txt", "POST", {}, "", true);
    EXPECT_EQ(403, postTraversalResponse.statusCode);
    EXPECT_NE(outsideContent, postTraversalResponse.body);
}

/**
 * A link that serves a file rejects any subpath.
 *
 * Plain streaming never needs a subpath, so a file link refuses one before the path is resolved.
 * That keeps the traversal surface out of reach of the links the mobile clients stream, and makes
 * every subpath below a file answer alike, so the response cannot tell an existing path from a
 * missing one. A folder link keeps resolving subpaths, which is what WEBDAV and the folder listing
 * need.
 */
TEST_F(SdkHttpServerTest, HttpServerSubpathRejectedForFileLink)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    api->httpServerEnableFileServer(true);
    api->httpServerEnableFolderServer(true);

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_subpath_6401");
    ASSERT_NE(servedFolder, nullptr);

    const std::string fileContent = "subpath rejection test";
    std::unique_ptr<MegaNode> fileNode =
        uploadFile(0, "inside.txt", fileContent, servedFolder.get());
    ASSERT_NE(fileNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> fileLink(api->httpServerGetLocalLink(fileNode.get()));
    ASSERT_NE(fileLink, nullptr);
    const std::string fileUrl(fileLink.get());

    // Positive control: the file link itself keeps working.
    auto fileResponse = HttpClient::get(fileUrl);
    EXPECT_EQ(200, fileResponse.statusCode);
    EXPECT_EQ(fileContent, fileResponse.body);

    // "." resolves back to the served file and stays within the served subtree, so without this
    // check the request would be answered with the file contents. CURLOPT_PATH_AS_IS keeps the dot
    // segment on the wire, libcurl would normalize it away otherwise.
    auto selfSubpath = HttpClient::get(fileUrl + "/.", HttpClient::EmptyRange, {}, true);
    EXPECT_EQ(403, selfSubpath.statusCode);
    EXPECT_NE(fileContent, selfSubpath.body);

    // A name that does not exist below the file is refused with the same status, so the response
    // does not reveal whether the path resolves.
    auto missingSubpath = HttpClient::get(fileUrl + "/whatever.txt");
    EXPECT_EQ(403, missingSubpath.statusCode);

    // A folder link keeps serving its children through a subpath.
    std::unique_ptr<char[]> folderLink(api->httpServerGetLocalLink(servedFolder.get()));
    ASSERT_NE(folderLink, nullptr);
    auto childResponse = HttpClient::get(std::string(folderLink.get()) + "/inside.txt");
    EXPECT_EQ(200, childResponse.statusCode);
    EXPECT_EQ(fileContent, childResponse.body);
}

/**
 * PUT writes into the account, so a local link accepts it only once the node has the WebDAV
 * permission. A plain local link is for reading, even when it serves a folder and the folder
 * server is enabled.
 */
TEST_F(SdkHttpServerTest, HttpServerPutRequiresWebDavPermission)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    api->httpServerEnableFileServer(true);
    api->httpServerEnableFolderServer(true);

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_put");
    ASSERT_NE(servedFolder, nullptr);

    const std::string fileContent = "put permission test";
    std::unique_ptr<MegaNode> fileNode =
        uploadFile(0, "inside.txt", fileContent, servedFolder.get());
    ASSERT_NE(fileNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> folderLink(api->httpServerGetLocalLink(servedFolder.get()));
    ASSERT_NE(folderLink, nullptr);
    const std::string folderUrl(folderLink.get());

    // Positive control: the plain folder link serves its children for reading.
    auto childResponse = HttpClient::get(folderUrl + "/inside.txt");
    EXPECT_EQ(200, childResponse.statusCode);
    EXPECT_EQ(fileContent, childResponse.body);

    // PUT below the folder is refused. The server answers a PUT only once the upload has finished,
    // so the new node would already exist here if the PUT had been accepted.
    const std::string newName = "put_without_webdav.txt";
    auto putBelowFolder = HttpClient::request(folderUrl + "/" + newName, "PUT", {}, "payload");
    EXPECT_EQ(405, putBelowFolder.statusCode);
    std::unique_ptr<MegaNode> notCreated(api->getChildNode(servedFolder.get(), newName.c_str()));
    EXPECT_EQ(notCreated, nullptr) << "PUT through a plain local link created a node";

    // Once the folder gets the WebDAV permission the same URL accepts the PUT, so the refusals
    // above come from the missing permission and not from a broken upload.
    std::unique_ptr<char[]> webDavLink(api->httpServerGetLocalWebDavLink(servedFolder.get()));
    ASSERT_NE(webDavLink, nullptr);
    ASSERT_EQ(folderUrl, webDavLink.get());
    auto putWithWebDav = HttpClient::request(folderUrl + "/" + newName, "PUT", {}, "payload");
    EXPECT_EQ(201, putWithWebDav.statusCode);
    std::unique_ptr<MegaNode> created(api->getChildNode(servedFolder.get(), newName.c_str()));
    EXPECT_NE(created, nullptr) << "PUT with the WebDAV permission did not create the node";
}

/**
 * Test that WebDAV write operations (MKCOL/PUT/COPY/MOVE) reject destinations that resolve
 * outside the served folder, while a legitimate destination inside it is allowed.
 */
TEST_F(SdkHttpServerTest, HttpServerWebDavDestinationOutsideServedFolderBlocked)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    api->httpServerEnableFileServer(true);
    api->httpServerEnableFolderServer(true);

    // Sibling folder at the Cloud Drive root, outside the served subtree.
    std::unique_ptr<MegaNode> outsideFolder = createFolder(0, "outside_dav_6224");
    ASSERT_NE(outsideFolder, nullptr);

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_dav_6224");
    ASSERT_NE(servedFolder, nullptr);

    std::unique_ptr<MegaNode> insideNode =
        uploadFile(0, "inside.txt", "inside allowed content", servedFolder.get());
    ASSERT_NE(insideNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalWebDavLink(servedFolder.get()));
    ASSERT_NE(link, nullptr);
    const std::string baseLink(link.get());

    // Positive control: MKCOL inside the served folder must be allowed (proves WebDAV writes work,
    // so the rejections below are due to the boundary check, not a misconfigured server).
    auto mkcolInside = HttpClient::request(baseLink + "/inside_dir", "MKCOL");
    EXPECT_EQ(201, mkcolInside.statusCode);

    // MKCOL whose parent resolves outside the served folder (absolute path via '//') must be
    // denied.
    auto mkcolOutside = HttpClient::request(baseLink + "//outside_dav_6224/hacked_dir", "MKCOL");
    EXPECT_EQ(403, mkcolOutside.statusCode);

    // PUT whose parent resolves outside the served folder must be denied.
    auto putOutside =
        HttpClient::request(baseLink + "//outside_dav_6224/hacked.txt", "PUT", {}, "payload");
    EXPECT_EQ(403, putOutside.statusCode);

    // COPY with a Destination that escapes the served folder via '..' must be denied.
    const std::map<std::string, std::string> copyHeaders{
        {"Destination", baseLink + "/../outside_dav_6224/inside_copy.txt"},
        {"Overwrite", "F"},
    };
    auto copyOutside = HttpClient::request(baseLink + "/inside.txt", "COPY", copyHeaders);
    EXPECT_EQ(403, copyOutside.statusCode);

    // MOVE with a Destination that escapes the served folder via '..' must be denied.
    const std::map<std::string, std::string> moveHeaders{
        {"Destination", baseLink + "/../outside_dav_6224/moved.txt"},
        {"Overwrite", "F"},
    };
    auto moveOutside = HttpClient::request(baseLink + "/inside.txt", "MOVE", moveHeaders);
    EXPECT_EQ(403, moveOutside.statusCode);
}

TEST_F(SdkHttpServerLinkTest, LoginClientPublicFileLink)
{
    CASE_info << "started";

    const std::string fileLink = createPublicLink(0, mFileNode.get(), 0, maxTimeout, true);
    ASSERT_FALSE(fileLink.empty());

    auto& api = megaApi[1];

    auto rt = std::make_unique<RequestTracker>(api.get());
    api->getPublicNode(fileLink.c_str(), rt.get());
    EXPECT_EQ(API_OK, rt->waitForResult()) << "Public link retrieval failed";
    auto server = scopedHttpServer(api.get());
    ASSERT_TRUE(server);
    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(rt->getPublicMegaNode().get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    auto response = HttpClient::get(url, "1-5");
    EXPECT_EQ(206, response.statusCode);
    EXPECT_EQ(5, response.body.size());

    CASE_info << "finished";
}

TEST_F(SdkHttpServerLinkTest, NonLoginClientPublicFileLink)
{
    CASE_info << "started";

    const std::string fileLink = createPublicLink(0, mFileNode.get(), 0, maxTimeout, true);
    ASSERT_FALSE(fileLink.empty());

    auto api = makeNonLoginApi();
    ASSERT_NO_FATAL_FAILURE(runPublicFileLinkTest(api.get(), fileLink));

    CASE_info << "finished";
}

/**
 * The local link of a public or foreign node carries the file key right after the handle
 * (/<token>/<handle>!<key>/<name>). HTTP_SERVER_ALLOW_ALL is the documented way to serve a node
 * without a per-link token, so such a URL must still be parsed when the token segment is stripped.
 */
TEST_F(SdkHttpServerLinkTest, AllowAllServesPublicNodeLinkWithoutToken)
{
    CASE_info << "started";

    const std::string fileLink = createPublicLink(0, mFileNode.get(), 0, maxTimeout, true);
    ASSERT_FALSE(fileLink.empty());

    MegaApi* api = megaApi[1].get();

    RequestTracker rt(api);
    api->getPublicNode(fileLink.c_str(), &rt);
    ASSERT_EQ(API_OK, rt.waitForResult()) << "Public link retrieval failed";

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    const int previousMode = api->httpServerGetRestrictedMode();
    auto restoreMode = makeScopedDestructor(
        [api, previousMode]()
        {
            api->httpServerSetRestrictedMode(previousMode);
        });

    api->httpServerSetRestrictedMode(MegaApi::HTTP_SERVER_ALLOW_ALL);
    ASSERT_EQ(MegaApi::HTTP_SERVER_ALLOW_ALL, api->httpServerGetRestrictedMode());

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(rt.getPublicMegaNode().get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    const std::string noTokenUrl = linkWithoutToken(url);
    ASSERT_NE(noTokenUrl, url);
    // The segment left after the token is <handle>!<key>, much longer than a bare handle.
    ASSERT_NE(std::string::npos, noTokenUrl.find('!'));

    auto response = HttpClient::get(noTokenUrl, "1-5");
    EXPECT_EQ(206, response.statusCode);
    EXPECT_EQ(5u, response.body.size());

    CASE_info << "finished";
}

/**
 * The URL of a public or foreign node carries two secrets: the per-link token and the file key that
 * follows the handle. Neither may reach any log line, wherever in the request they are. The handle
 * and the node name may.
 * onUrlReceived() also logs the key and the foreign auth on their own lines, so checking only the
 * "URL received:" line would miss them.
 */
TEST_F(SdkHttpServerLinkTest, PublicNodeLinkSecretsAreRedactedInLogs)
{
    CASE_info << "started";

    const std::string fileLink = createPublicLink(0, mFileNode.get(), 0, maxTimeout, true);
    ASSERT_FALSE(fileLink.empty());

    MegaApi* api = megaApi[1].get();

    RequestTracker rt(api);
    api->getPublicNode(fileLink.c_str(), &rt);
    ASSERT_EQ(API_OK, rt.waitForResult()) << "Public link retrieval failed";
    std::unique_ptr<MegaNode> publicNode = rt.getPublicMegaNode();
    ASSERT_NE(publicNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(publicNode.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    const std::string token = linkToken(url);
    ASSERT_FALSE(token.empty());
    std::unique_ptr<char[]> base64Key(publicNode->getBase64Key());
    ASSERT_NE(base64Key, nullptr);
    const std::string key = base64Key.get();
    ASSERT_FALSE(key.empty());
    std::unique_ptr<char[]> base64Handle(publicNode->getBase64Handle());
    ASSERT_NE(base64Handle, nullptr);

    gLogCapture.start();
    {
        auto stopCapture = makeScopedDestructor(
            []()
            {
                gLogCapture.stop();
            });

        auto response = HttpClient::get(url, "1-5");
        EXPECT_EQ(206, response.statusCode);

        // A request can put the secrets where a link never does: after an empty first segment,
        // or in an absolute URL. They must not reach the log there either. The server does not
        // have to serve these requests, only to log them.
        const size_t pathStart = url.find('/', std::strlen("http://"));
        ASSERT_NE(pathStart, std::string::npos);
        const std::string path = url.substr(pathStart);
        const std::string pathAfterToken = path.substr(1 + token.size());
        for (const std::string& target: {"/" + path, url, "/" + pathAfterToken})
        {
            EXPECT_NE(0, getWithRequestTarget(url, target)) << "No answer to " << target;
        }
    }

    ASSERT_GT(gLogCapture.size(), 0u) << "The HTTP server did not log the request";
    EXPECT_EQ(0u, gLogCapture.messagesContaining(token).size()) << "Per-link token logged";
    EXPECT_EQ(0u, gLogCapture.messagesContaining(key).size()) << "Node key logged";

    // The handle is not a secret and stays readable, so the log still identifies the request.
    const auto urlLines = gLogCapture.messagesContaining("URL received: ");
    ASSERT_FALSE(urlLines.empty()) << "The HTTP server did not log the URL it received";
    for (const auto& line: urlLines)
    {
        EXPECT_NE(std::string::npos, line.find(base64Handle.get()))
            << "Node handle hidden: " << line;
    }

    CASE_info << "finished";
}

/**
 * A WEBDAV PROPFIND response lists the URLs of the nodes below the link, and they carry its token.
 * The server logs the response it sends, so the token has to be taken out there.
 */
TEST_F(SdkHttpServerTest, LocalLinkTokenIsRedactedInPropFindLogs)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> folder = createFolder(0, "propfind_log_folder");
    ASSERT_NE(folder, nullptr);
    ASSERT_NE(uploadFile(0, "inside.txt", "propfind log content", folder.get()), nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalWebDavLink(folder.get()));
    ASSERT_NE(link, nullptr);
    const std::string folderUrl = link.get();
    const std::string token = linkToken(folderUrl);
    ASSERT_FALSE(token.empty());

    gLogCapture.start();
    {
        auto stopCapture = makeScopedDestructor(
            []()
            {
                gLogCapture.stop();
            });

        auto propfind = HttpClient::request(folderUrl, "PROPFIND", {{"Depth", "1"}});
        EXPECT_EQ(207, propfind.statusCode);
        EXPECT_NE(propfind.body.find(token), std::string::npos)
            << "The listing no longer carries the token, so it proves nothing about the log";
    }

    EXPECT_FALSE(gLogCapture.messagesContaining("Response headers: ").empty())
        << "The HTTP server did not log the response it sent";
    for (const auto& message: gLogCapture.messagesContaining(token))
    {
        ADD_FAILURE() << "Per-link token logged: " << message;
    }
}

/**
 * Request headers can carry the per-link token too: a WEBDAV Destination is a full local link, and
 * a browser sends the page it came from as Referer. The server logs only the values of headers that
 * can never hold a secret, so neither the token nor the credentials a client may send reach the
 * log.
 */
TEST_F(SdkHttpServerTest, LocalLinkTokenIsRedactedInHeaderLogs)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    api->httpServerEnableFolderServer(true);

    std::unique_ptr<MegaNode> folder = createFolder(0, "header_log_folder");
    ASSERT_NE(folder, nullptr);
    ASSERT_NE(uploadFile(0, "inside.txt", "header log content", folder.get()), nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalWebDavLink(folder.get()));
    ASSERT_NE(link, nullptr);
    const std::string folderUrl = link.get();
    const std::string token = linkToken(folderUrl);
    ASSERT_FALSE(token.empty());

    const std::string credential = "c2VjcmV0LWNyZWRlbnRpYWw";
    const std::string cookie = "session-cookie-value";

    gLogCapture.start();
    {
        auto stopCapture = makeScopedDestructor(
            []()
            {
                gLogCapture.stop();
            });

        const std::map<std::string, std::string> headers{
            {"Destination", folderUrl + "/copy.txt"},
            {"Referer", folderUrl},
            {"Authorization", "Basic " + credential},
            {"Cookie", cookie},
            {"Overwrite", "F"},
        };
        auto copy = HttpClient::request(folderUrl + "/inside.txt", "COPY", headers);
        EXPECT_EQ(201, copy.statusCode);
    }

    EXPECT_EQ(0u, gLogCapture.messagesContaining(token).size()) << "Per-link token logged";
    EXPECT_EQ(0u, gLogCapture.messagesContaining(credential).size()) << "Credential logged";
    EXPECT_EQ(0u, gLogCapture.messagesContaining(cookie).size()) << "Cookie logged";
    EXPECT_FALSE(gLogCapture.messagesContaining("onHeaderValue: destination = <redacted>").empty())
        << "The HTTP server did not log the Destination header as redacted";
}

TEST_F(SdkHttpServerLinkTest, LoginClientPublicFolderLink)
{
    CASE_info << "started";

    const std::string folderLink = createPublicLink(0, mFolderNode.get(), 0, maxTimeout, true);
    ASSERT_FALSE(folderLink.empty());
    ASSERT_NO_FATAL_FAILURE(runPublicFolderLinkTest(megaApi[1].get(), folderLink));

    CASE_info << "finished";
}

TEST_F(SdkHttpServerLinkTest, NonLoginClientPublicFolderLink)
{
    CASE_info << "started";

    const std::string folderLink = createPublicLink(0, mFolderNode.get(), 0, maxTimeout, true);
    ASSERT_FALSE(folderLink.empty());
    auto api = makeNonLoginApi();
    ASSERT_NO_FATAL_FAILURE(runPublicFolderLinkTest(api.get(), folderLink));

    CASE_info << "finished";
}

TEST_F(SdkHttpServerLinkTest, PublicFileLinkWithWrongKeyIsNotServed)
{
    CASE_info << "started";

    const std::string fileLink = createPublicLink(0, mFileNode.get(), 0, maxTimeout, true);
    ASSERT_FALSE(fileLink.empty());

    auto& api = megaApi[1];

    RequestTracker rt(api.get());
    api->getPublicNode(fileLink.c_str(), &rt);
    ASSERT_EQ(API_OK, rt.waitForResult()) << "Public link retrieval failed";

    auto server = scopedHttpServer(api.get());
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(rt.getPublicMegaNode().get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    // the right key populates the cache
    auto response = HttpClient::get(url, "1-5");
    ASSERT_EQ(206, response.statusCode);
    ASSERT_EQ("12345", response.body);

    // <endpoint>/<token>/<8 chars handle>!<43 chars key>/<name>. The token stays in every URL
    // below, so each request reaches the key checks.
    const size_t endpointPos = extractEndpointFromUrl(url).size();
    ASSERT_GT(endpointPos, 0);
    const std::string token = linkToken(url);
    ASSERT_FALSE(token.empty());
    const size_t keyPos = endpointPos + 1 + token.size() + 1 + 8 + 1;
    ASSERT_EQ('!', url[keyPos - 1]);

    // change the first key character
    std::string wrongKeyUrl = url;
    wrongKeyUrl[keyPos] = (wrongKeyUrl[keyPos] == 'A') ? 'B' : 'A';

    // a wrong key is not served
    response = HttpClient::get(wrongKeyUrl, "1-5");
    EXPECT_EQ(404, response.statusCode) << "a wrong key was served";
    EXPECT_NE("12345", response.body);

    // a wrong key gives an undecryptable node named CRYPTO_ERROR; asking for that name must
    // not get it served
    const std::string cryptoErrorUrl =
        wrongKeyUrl.substr(0, wrongKeyUrl.rfind('/') + 1) + Node::CRYPTO_ERROR;
    response = HttpClient::get(cryptoErrorUrl, "1-5");
    EXPECT_EQ(404, response.statusCode) << "a wrong key was served under the CRYPTO_ERROR name";

    // an empty key, or no key at all, is not served from the cache
    const std::string handlePart = url.substr(0, keyPos - 1);
    const std::string namePart = url.substr(url.rfind('/'));
    response = HttpClient::get(handlePart + "!" + namePart, "1-5");
    EXPECT_EQ(404, response.statusCode) << "an empty key was served";
    EXPECT_NE("12345", response.body);

    response = HttpClient::get(handlePart + namePart, "1-5");
    EXPECT_EQ(404, response.statusCode) << "a link without a key was served";
    EXPECT_NE("12345", response.body);

    // a link without a trailing name is not found
    response = HttpClient::get(url.substr(0, url.rfind('/')), "1-5");
    EXPECT_EQ(404, response.statusCode) << "a link without a name was served";

    // the right key keeps working
    response = HttpClient::get(url, "1-5");
    ASSERT_EQ(206, response.statusCode);
    ASSERT_EQ("12345", response.body);

    CASE_info << "finished";
}

TEST_F(SdkHttpServerLinkTest, PublicNodeCacheIsNotSharedBetweenServers)
{
    CASE_info << "started";

    const std::string fileLink = createPublicLink(0, mFileNode.get(), 0, maxTimeout, true);
    ASSERT_FALSE(fileLink.empty());

    auto* apiA = megaApi[0].get();
    auto* apiB = megaApi[1].get();

    auto nodeA = resolvePublicNode(apiA, fileLink);
    ASSERT_TRUE(nodeA);
    auto nodeB = resolvePublicNode(apiB, fileLink);
    ASSERT_TRUE(nodeB);

    auto serverA = scopedHttpServer(apiA);
    ASSERT_TRUE(serverA);
    auto serverB = scopedHttpServer(apiB);
    ASSERT_TRUE(serverB);

    const std::string urlA = localLink(apiA, nodeA.get());
    ASSERT_FALSE(urlA.empty());
    std::string urlB = localLink(apiB, nodeB.get());
    ASSERT_FALSE(urlB.empty());
    ASSERT_NE(urlA, urlB);

    PublicNodeRequestCounter counterA{apiA};
    PublicNodeRequestCounter counterB{apiB};

    // account A's server resolves and caches the node
    auto response = HttpClient::get(urlA, "1-5");
    ASSERT_EQ(206, response.statusCode);
    ASSERT_EQ("12345", response.body);
    EXPECT_EQ(1, counterA.count());
    EXPECT_EQ(0, counterB.count());

    // account B's server doesn't see A's cache and resolves the node itself
    response = HttpClient::get(urlB, "1-5");
    ASSERT_EQ(206, response.statusCode);
    ASSERT_EQ("12345", response.body);
    EXPECT_EQ(1, counterA.count());
    EXPECT_EQ(1, counterB.count()) << "account B's server reused account A's cached node";

    // a restarted server starts with an empty cache
    serverB.reset();
    auto restartedServerB = scopedHttpServer(apiB);
    ASSERT_TRUE(restartedServerB);
    urlB = localLink(apiB, nodeB.get());
    ASSERT_FALSE(urlB.empty());

    response = HttpClient::get(urlB, "1-5");
    ASSERT_EQ(206, response.statusCode);
    ASSERT_EQ("12345", response.body);
    EXPECT_EQ(2, counterB.count()) << "a restarted server reused the stopped server's cache";
    EXPECT_EQ(1, counterA.count());

    CASE_info << "finished";
}

TEST_F(SdkHttpServerLinkTest, PublicNodeCacheAvoidsRepeatedLookups)
{
    CASE_info << "started";

    const std::string fileLink = createPublicLink(0, mFileNode.get(), 0, maxTimeout, true);
    ASSERT_FALSE(fileLink.empty());

    auto* api = megaApi[1].get();
    auto publicNode = resolvePublicNode(api, fileLink);
    ASSERT_TRUE(publicNode);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    const std::string url = localLink(api, publicNode.get());
    ASSERT_FALSE(url.empty());

    PublicNodeRequestCounter counter{api};

    auto response = HttpClient::get(url, "1-5");
    ASSERT_EQ(206, response.statusCode);
    ASSERT_EQ("12345", response.body);
    EXPECT_EQ(1, counter.count());

    // same handle and key, as a player issuing several ranged requests would
    response = HttpClient::get(url, "1-5");
    ASSERT_EQ(206, response.statusCode);
    ASSERT_EQ("12345", response.body);

    response = HttpClient::get(url, "0-9");
    ASSERT_EQ(206, response.statusCode);
    ASSERT_EQ("0123456789", response.body);

    EXPECT_EQ(1, counter.count()) << "a cached public node was fetched from the API again";

    CASE_info << "finished";
}

TEST_F(SdkHttpServerLinkTest, LinkKeysAndAuthTokensAreNotLogged)
{
    CASE_info << "started";

    const std::string fileLink = createPublicLink(0, mFileNode.get(), 0, maxTimeout, true);
    ASSERT_FALSE(fileLink.empty());

    auto* api = megaApi[1].get();
    auto publicNode = resolvePublicNode(api, fileLink);
    ASSERT_TRUE(publicNode);

    // a node authorized by a logged-in account carries that account's auth token in its link
    std::unique_ptr<MegaNode> foreignNode{megaApi[0]->authorizeNode(mFileNode.get())};
    ASSERT_TRUE(foreignNode);
    std::unique_ptr<char[]> accountAuth{megaApi[0]->getAccountAuth()};
    ASSERT_TRUE(accountAuth);
    const std::string authToken = accountAuth.get();
    ASSERT_FALSE(authToken.empty());

    const std::string linkKey = std::unique_ptr<char[]>{publicNode->getBase64Key()}.get();
    ASSERT_FALSE(linkKey.empty());

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    const std::string publicUrl = localLink(api, publicNode.get());
    ASSERT_NE(publicUrl.find(linkKey), std::string::npos);
    const std::string foreignUrl = localLink(api, foreignNode.get());
    ASSERT_NE(foreignUrl.find("!f" + authToken), std::string::npos);

    gLogCapture.start();
    {
        auto stopCapture = makeScopedDestructor(
            []()
            {
                gLogCapture.stop();
            });

        // a cache miss, so the getPublicNode() path is logged too
        auto response = HttpClient::get(publicUrl, "1-5");
        EXPECT_EQ(206, response.statusCode);
        EXPECT_EQ("12345", response.body);

        response = HttpClient::get(foreignUrl, "1-5");
        EXPECT_EQ(206, response.statusCode);
        EXPECT_EQ("12345", response.body);
    }

    ASSERT_GT(gLogCapture.size(), 0u) << "no log messages were captured";

    EXPECT_TRUE(gLogCapture.messagesContaining("(HttpCtx#").size() > 0)
        << "no HTTP server log messages were captured";

    // the link key is never sent to the API, so it must not appear anywhere
    EXPECT_EQ(0u, gLogCapture.messagesContaining(linkKey).size())
        << "the link key was logged in plaintext";

    // the auth token is sent to the API, whose request payload log carries it: only check the
    // HTTP server's own messages
    EXPECT_EQ(0u, gLogCapture.messagesContaining(authToken, "(HttpCtx#").size())
        << "the HTTP server logged an auth token in plaintext";

    CASE_info << "finished";
}

TEST_F(SdkHttpServerLinkTest, LoginClientPublicSet)
{
    CASE_info << "started";

    auto exportedSetURL = createSetLink();
    ASSERT_FALSE(exportedSetURL.empty());

    ASSERT_NO_FATAL_FAILURE(runPublicSetTest(megaApi[1].get(), exportedSetURL));

    CASE_info << "finished";
}

TEST_F(SdkHttpServerLinkTest, NonLoginClientPublicSet)
{
    CASE_info << "started";

    auto exportedSetURL = createSetLink();
    ASSERT_FALSE(exportedSetURL.empty());

    auto api = makeNonLoginApi();
    ASSERT_NO_FATAL_FAILURE(runPublicSetTest(api.get(), exportedSetURL));

    CASE_info << "finished";
}

/**
 * Replace the file extension in a local streaming URL.
 */
std::string replaceLinkExtension(const std::string& link, const std::string& extension)
{
    size_t dotPos = link.find_last_of('.');
    if (dotPos == string::npos)
    {
        return link;
    }

    size_t pathStartPos = link.find('/', link.find("://") + 3);
    if (pathStartPos == string::npos || dotPos <= pathStartPos)
    {
        return link;
    }

    return link.substr(0, dotPos) + extension;
}

/**
 * Each minted per-link token must map to exactly one node. registerLocalLinkToken() asserts that a
 * newly generated token is not already registered, so token collisions must never occur.
 */
TEST_F(SdkHttpServerTest, LocalLinkMintedTokensAreUnique)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::set<std::string> tokens;
    const int nodeCount = 32;

    for (int i = 0; i < nodeCount; i++)
    {
        const std::string name = "http_unique_token_" + std::to_string(i) + ".txt";
        std::unique_ptr<MegaNode> node = uploadFile(0, name, "unique token test");
        ASSERT_NE(node, nullptr);

        std::unique_ptr<char[]> link(api->httpServerGetLocalLink(node.get()));
        ASSERT_NE(link, nullptr);

        const std::string token = linkToken(link.get());
        ASSERT_FALSE(token.empty());
        // 16 random bytes in unpadded MEGA base64, always 22 characters. splitFtpLinkTokenPath()
        // and splitLocalLinkPathPrefix() accept only that length as a token prefix.
        EXPECT_EQ(22u, token.size())
            << "Minted per-link token has unexpected length for node " << name;
        EXPECT_TRUE(tokens.insert(token).second)
            << "Duplicate per-link token minted for node " << name;
    }

    EXPECT_EQ(static_cast<size_t>(nodeCount), tokens.size());
}

/**
 * Local streaming links require a valid per-session token when the restricted mode is not
 * HTTP_SERVER_ALLOW_ALL.
 */
TEST_F(SdkHttpServerTest, LocalLinkTokenRequired)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "token auth test";
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_token.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    auto validResponse = HttpClient::get(url);
    EXPECT_EQ(200, validResponse.statusCode);
    EXPECT_EQ(testFileContent, validResponse.body);

    auto noTokenResponse = HttpClient::get(linkWithoutToken(url));
    EXPECT_EQ(403, noTokenResponse.statusCode);

    auto wrongTokenResponse = HttpClient::get(linkWithToken(url, "wrongTokenValue1234567"));
    EXPECT_EQ(403, wrongTokenResponse.statusCode);
}

/**
 * In HTTP_SERVER_ALLOW_ALL mode per-link token validation is disabled. A URL without the token
 * segment must still be served when the node handle and name are known.
 */
TEST_F(SdkHttpServerTest, LocalLinkAllowAllBypassesToken)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "allow all token bypass test";
    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_allow_all.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    api->httpServerSetRestrictedMode(MegaApi::HTTP_SERVER_ALLOW_ALL);
    EXPECT_EQ(MegaApi::HTTP_SERVER_ALLOW_ALL, api->httpServerGetRestrictedMode());

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    auto noTokenResponse = HttpClient::get(linkWithoutToken(url));
    EXPECT_EQ(200, noTokenResponse.statusCode);
    EXPECT_EQ(testFileContent, noTokenResponse.body);
}

/**
 * A URL that carries only the node handle, with neither a per-link token nor a node name, must
 * still be parsed. OPTIONS answers before the node name is checked, so it tells apart a handle
 * that was parsed from a URL that was rejected as having no handle at all.
 */
TEST_F(SdkHttpServerTest, LocalLinkAllowAllAcceptsHandleOnlyUrl)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> uploadedNode =
        uploadFile(0, "test_http_handle_only.txt", "handle only url test");
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    const int previousMode = api->httpServerGetRestrictedMode();
    auto restoreMode = makeScopedDestructor(
        [api, previousMode]()
        {
            api->httpServerSetRestrictedMode(previousMode);
        });

    api->httpServerSetRestrictedMode(MegaApi::HTTP_SERVER_ALLOW_ALL);
    ASSERT_EQ(MegaApi::HTTP_SERVER_ALLOW_ALL, api->httpServerGetRestrictedMode());

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    std::unique_ptr<char[]> base64Handle(uploadedNode->getBase64Handle());
    ASSERT_NE(base64Handle, nullptr);
    const std::string handleOnlyUrl =
        extractEndpointFromUrl(url) + "/" + std::string(base64Handle.get());

    auto handleOnlyResponse = HttpClient::request(handleOnlyUrl, "OPTIONS");
    EXPECT_EQ(200, handleOnlyResponse.statusCode);

    // A first segment that is neither a handle nor a token is still rejected.
    auto garbageResponse =
        HttpClient::request(extractEndpointFromUrl(url) + "/notAHandle", "OPTIONS");
    EXPECT_EQ(404, garbageResponse.statusCode);
}

/**
 * In HTTP_SERVER_ALLOW_LAST_LOCAL_LINK mode only the last minted link's handle is allowed, but
 * per-link token validation remains enforced.
 */
TEST_F(SdkHttpServerTest, LocalLinkAllowLastRequiresToken)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string contentA = "allow last node A";
    const std::string contentB = "allow last node B";
    std::unique_ptr<MegaNode> nodeA = uploadFile(0, "test_http_allow_last_a.txt", contentA);
    std::unique_ptr<MegaNode> nodeB = uploadFile(0, "test_http_allow_last_b.txt", contentB);
    ASSERT_NE(nodeA, nullptr);
    ASSERT_NE(nodeB, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> linkA(api->httpServerGetLocalLink(nodeA.get()));
    ASSERT_NE(linkA, nullptr);
    std::unique_ptr<char[]> linkB(api->httpServerGetLocalLink(nodeB.get()));
    ASSERT_NE(linkB, nullptr);

    api->httpServerSetRestrictedMode(MegaApi::HTTP_SERVER_ALLOW_LAST_LOCAL_LINK);
    EXPECT_EQ(MegaApi::HTTP_SERVER_ALLOW_LAST_LOCAL_LINK, api->httpServerGetRestrictedMode());

    const std::string urlA = linkA.get();
    const std::string urlB = linkB.get();

    auto lastNoTokenResponse = HttpClient::get(linkWithoutToken(urlB));
    EXPECT_EQ(403, lastNoTokenResponse.statusCode);

    auto lastValidResponse = HttpClient::get(urlB);
    EXPECT_EQ(200, lastValidResponse.statusCode);
    EXPECT_EQ(contentB, lastValidResponse.body);

    auto previousWithTokenResponse = HttpClient::get(urlA);
    EXPECT_EQ(403, previousWithTokenResponse.statusCode);
}

/**
 * A per-link token is bound to the node it was issued for. Presenting a valid token from one link
 * together with another node's handle and name must be rejected.
 */
TEST_F(SdkHttpServerTest, LocalLinkTokenBoundToIssuedNode)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string contentA = "token node A";
    const std::string contentB = "token node B";
    std::unique_ptr<MegaNode> nodeA = uploadFile(0, "test_http_token_a.txt", contentA);
    std::unique_ptr<MegaNode> nodeB = uploadFile(0, "test_http_token_b.txt", contentB);
    ASSERT_NE(nodeA, nullptr);
    ASSERT_NE(nodeB, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> linkA(api->httpServerGetLocalLink(nodeA.get()));
    std::unique_ptr<char[]> linkB(api->httpServerGetLocalLink(nodeB.get()));
    ASSERT_NE(linkA, nullptr);
    ASSERT_NE(linkB, nullptr);

    const std::string urlA = linkA.get();
    const std::string urlB = linkB.get();
    const std::string tokenA = linkToken(urlA);
    const std::string tokenB = linkToken(urlB);
    ASSERT_FALSE(tokenA.empty());
    ASSERT_FALSE(tokenB.empty());
    ASSERT_NE(tokenA, tokenB);

    auto validResponse = HttpClient::get(urlB);
    EXPECT_EQ(200, validResponse.statusCode);
    EXPECT_EQ(contentB, validResponse.body);

    auto crossNodeResponse = HttpClient::get(linkWithToken(urlB, tokenA));
    EXPECT_EQ(403, crossNodeResponse.statusCode);
    EXPECT_NE(contentB, crossNodeResponse.body);

    auto ownTokenResponse = HttpClient::get(linkWithToken(urlB, tokenB));
    EXPECT_EQ(200, ownTokenResponse.statusCode);
    EXPECT_EQ(contentB, ownTokenResponse.body);
}

/**
 * Per-link tokens live in the server instance and do not survive a stop/start cycle.
 * MegaApi::httpServerStart clears the authorised link set whenever the server is restarted.
 * Clients often stop the server during logout before starting it again, but the invalidation
 * is caused by destroying the server, not by logout alone.
 */
TEST_F(SdkHttpServerTest, LocalLinkTokensDoNotSurviveServerRestart)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "http server restart token test";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_http_restart_token.txt", content);
    ASSERT_NE(node, nullptr);
    const MegaHandle nodeHandle = node->getHandle();

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    const int port = api->httpServerIsRunning();
    ASSERT_GT(port, 0);
    EXPECT_EQ(200, HttpClient::get(url).statusCode);

    // Restart alone invalidates the previous token. Logout is not required for this.
    api->httpServerStop();
    ASSERT_TRUE(api->httpServerStart(true, port));
    EXPECT_EQ(403, HttpClient::get(url).statusCode);

    std::unique_ptr<char[]> session(api->dumpSession());
    ASSERT_NE(session, nullptr);

    locallogout(0);
    api->httpServerStop();

    resumeSession(session.get(), 0);
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));

    ASSERT_TRUE(api->httpServerStart(true, port));
    EXPECT_EQ(403, HttpClient::get(url).statusCode);

    std::unique_ptr<MegaNode> nodeAgain(api->getNodeByHandle(nodeHandle));
    ASSERT_NE(nodeAgain, nullptr);
    std::unique_ptr<char[]> freshLink(api->httpServerGetLocalLink(nodeAgain.get()));
    ASSERT_NE(freshLink, nullptr);
    auto freshResponse = HttpClient::get(freshLink.get());
    EXPECT_EQ(200, freshResponse.statusCode);
    EXPECT_EQ(content, freshResponse.body);
}

/**
 * An application that keeps a node served across a server restart stores the token of its link and
 * restores it after the restart, so the URL it handed out keeps working. The restore is refused for
 * anything that would let it mint or take over a credential.
 */
TEST_F(SdkHttpServerTest, LocalLinkRestoredAfterServerRestart)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "http restore token test";
    std::unique_ptr<MegaNode> nodeA = uploadFile(0, "test_http_restore_a.txt", content);
    ASSERT_NE(nodeA, nullptr);
    std::unique_ptr<MegaNode> nodeB = uploadFile(0, "test_http_restore_b.txt", "other node");
    ASSERT_NE(nodeB, nullptr);
    const MegaHandle handleA = nodeA->getHandle();
    const MegaHandle handleB = nodeB->getHandle();

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(nodeA.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    const int port = api->httpServerIsRunning();
    ASSERT_GT(port, 0);

    std::unique_ptr<char[]> token(api->httpServerGetLocalLinkToken(handleA));
    ASSERT_NE(token, nullptr);
    EXPECT_EQ(linkToken(url), token.get());
    std::unique_ptr<char[]> noLinkToken(api->httpServerGetLocalLinkToken(handleB));
    EXPECT_EQ(noLinkToken, nullptr) << "A node without a local link has no token";

    api->httpServerStop();
    ASSERT_TRUE(api->httpServerStart(true, port));
    EXPECT_EQ(403, HttpClient::get(url).statusCode);
    std::unique_ptr<char[]> tokenAfterRestart(api->httpServerGetLocalLinkToken(handleA));
    EXPECT_EQ(tokenAfterRestart, nullptr) << "The restart must have dropped the token";

    // Tokens not in the form the server issues are refused as bad arguments.
    const std::string tokenA = token.get();
    std::string nonCanonical = tokenA;
    nonCanonical.back() = nonCanonical.back() == 'B' ? 'C' : 'B';
    EXPECT_EQ(MegaError::API_EARGS, api->httpServerRestoreLocalLink(handleA, nullptr));
    EXPECT_EQ(MegaError::API_EARGS, api->httpServerRestoreLocalLink(handleA, "short"));
    EXPECT_EQ(MegaError::API_EARGS,
              api->httpServerRestoreLocalLink(handleA, std::string(tokenA.size(), '!').c_str()));
    EXPECT_EQ(MegaError::API_EARGS, api->httpServerRestoreLocalLink(handleA, nonCanonical.c_str()));
    EXPECT_EQ(403, HttpClient::get(url).statusCode);

    // The stored token brings the same URL back, through both getters.
    ASSERT_EQ(MegaError::API_OK, api->httpServerRestoreLocalLink(handleA, tokenA.c_str()));
    auto restoredResponse = HttpClient::get(url);
    EXPECT_EQ(200, restoredResponse.statusCode);
    EXPECT_EQ(content, restoredResponse.body);
    std::unique_ptr<char[]> linkAgain(api->httpServerGetLocalLink(nodeA.get()));
    ASSERT_NE(linkAgain, nullptr);
    EXPECT_EQ(url, linkAgain.get());
    std::unique_ptr<char[]> webDavLink(api->httpServerGetLocalWebDavLink(nodeA.get()));
    ASSERT_NE(webDavLink, nullptr);
    EXPECT_EQ(url, webDavLink.get());
    EXPECT_EQ(MegaError::API_OK, api->httpServerRestoreLocalLink(handleA, tokenA.c_str()))
        << "Restoring the token a node already has must be harmless";

    // A token bound to one node cannot be moved to another. That is a conflict, not a bad token.
    EXPECT_EQ(MegaError::API_EEXIST, api->httpServerRestoreLocalLink(handleB, tokenA.c_str()));
    std::unique_ptr<char[]> linkB(api->httpServerGetLocalLink(nodeB.get()));
    ASSERT_NE(linkB, nullptr);
    EXPECT_EQ(403, HttpClient::get(linkWithToken(linkB.get(), tokenA)).statusCode);

    // A node that has a live link does not take a second token, even one that is free again.
    const std::string tokenB = linkToken(linkB.get());
    api->httpServerRemoveAllowedNode(handleB);
    EXPECT_EQ(MegaError::API_EEXIST, api->httpServerRestoreLocalLink(handleA, tokenB.c_str()));
    EXPECT_EQ(403, HttpClient::get(linkWithToken(url, tokenB)).statusCode);

    // A restored link is revoked like any other.
    api->httpServerRemoveAllowedNode(handleA);
    EXPECT_EQ(403, HttpClient::get(url).statusCode);

    // Nothing is restored while the server is not running.
    api->httpServerStop();
    EXPECT_EQ(MegaError::API_EACCESS, api->httpServerRestoreLocalLink(handleA, tokenA.c_str()));
    std::unique_ptr<char[]> tokenWhileStopped(api->httpServerGetLocalLinkToken(handleA));
    EXPECT_EQ(tokenWhileStopped, nullptr);
}

/**
 * Logging out must drop every local link the server issued, even when the server itself keeps
 * running across the logout.
 *
 * The server is deliberately left running here, unlike LocalLinkTokensDoNotSurviveServerRestart,
 * so that the only thing which can revoke the link is the logout itself.
 */
TEST_F(SdkHttpServerTest, LocalLinkTokensDoNotSurviveLogout)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "http server logout token test";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_http_logout_token.txt", content);
    ASSERT_NE(node, nullptr);
    const MegaHandle nodeHandle = node->getHandle();

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    EXPECT_EQ(200, HttpClient::get(url).statusCode);

    std::unique_ptr<char[]> session(api->dumpSession());
    ASSERT_NE(session, nullptr);

    // 403 is what distinguishes a revoked token from a node that merely stopped resolving: the
    // token is checked before the handle is looked up, so a token that survived the logout would
    // reach the lookup and answer 404 instead, the logged out client resolving no nodes.
    locallogout(0);
    EXPECT_EQ(403, HttpClient::get(url).statusCode);

    resumeSession(session.get(), 0);
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));

    // The node resolves again, so this 403 is the old token still being refused rather than a
    // missing node.
    EXPECT_EQ(403, HttpClient::get(url).statusCode);

    std::unique_ptr<MegaNode> nodeAgain(api->getNodeByHandle(nodeHandle));
    ASSERT_NE(nodeAgain, nullptr);
    std::unique_ptr<char[]> freshLink(api->httpServerGetLocalLink(nodeAgain.get()));
    ASSERT_NE(freshLink, nullptr);
    auto freshResponse = HttpClient::get(freshLink.get());
    EXPECT_EQ(200, freshResponse.statusCode);
    EXPECT_EQ(content, freshResponse.body);
}

/**
 * Logging in must drop every local link the server issued, the same way an explicit logout does.
 *
 * A login ends the previous session on its own, without the application asking for a logout and
 * without a logout result being produced, so the clearing cannot hang off that result alone. The
 * session is resumed here with no logout in front of it, so the login is the only thing that can
 * revoke the link.
 */
TEST_F(SdkHttpServerTest, LocalLinkTokensDoNotSurviveLogin)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "http server login token test";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_http_login_token.txt", content);
    ASSERT_NE(node, nullptr);
    const MegaHandle nodeHandle = node->getHandle();

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    EXPECT_EQ(200, HttpClient::get(url).statusCode);

    std::unique_ptr<char[]> session(api->dumpSession());
    ASSERT_NE(session, nullptr);

    // Logging in over the live session, with no logout in between.
    resumeSession(session.get(), 0);
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));

    // The account is the same one, so the node still resolves. That is what makes 403 the telling
    // answer: the token is checked before the handle is looked up, so a token that survived the
    // login would reach the lookup and be served.
    std::unique_ptr<MegaNode> nodeAgain(api->getNodeByHandle(nodeHandle));
    ASSERT_NE(nodeAgain, nullptr);
    EXPECT_EQ(403, HttpClient::get(url).statusCode);

    std::unique_ptr<char[]> freshLink(api->httpServerGetLocalLink(nodeAgain.get()));
    ASSERT_NE(freshLink, nullptr);
    ASSERT_NE(url, std::string(freshLink.get()));
    auto freshResponse = HttpClient::get(freshLink.get());
    EXPECT_EQ(200, freshResponse.statusCode);
    EXPECT_EQ(content, freshResponse.body);
}

/**
 * Link enumeration and repeat generation must reuse the live credential for each node, not mint a
 * fresh token on every call.
 */
TEST_F(SdkHttpServerTest, LocalLinkEnumerationReusesCredential)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_enum_6401");
    ASSERT_NE(servedFolder, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> directLink(api->httpServerGetLocalWebDavLink(servedFolder.get()));
    ASSERT_NE(directLink, nullptr);
    const std::string directUrl(directLink.get());
    const std::string directToken = linkToken(directUrl);
    ASSERT_FALSE(directToken.empty());

    std::unique_ptr<MegaStringList> enumeratedOnce(api->httpServerGetWebDavLinks());
    ASSERT_NE(enumeratedOnce, nullptr);
    ASSERT_EQ(1, enumeratedOnce->size());
    EXPECT_EQ(directUrl, enumeratedOnce->get(0));
    EXPECT_EQ(directToken, linkToken(enumeratedOnce->get(0)));

    std::unique_ptr<MegaStringList> enumeratedTwice(api->httpServerGetWebDavLinks());
    ASSERT_NE(enumeratedTwice, nullptr);
    ASSERT_EQ(1, enumeratedTwice->size());
    EXPECT_EQ(directUrl, enumeratedTwice->get(0));

    std::unique_ptr<char[]> directAgain(api->httpServerGetLocalWebDavLink(servedFolder.get()));
    ASSERT_NE(directAgain, nullptr);
    EXPECT_EQ(directUrl, directAgain.get());
    EXPECT_EQ(directToken, linkToken(directAgain.get()));
}

/**
 * Tells whether the node is currently served through WEBDAV.
 */
bool isServedThroughWebDav(MegaApi* api, MegaHandle nodeHandle)
{
    std::unique_ptr<MegaNodeList> nodes(api->httpServerGetWebDavAllowedNodes());
    for (int i = 0; nodes && i < nodes->size(); i++)
    {
        if (nodes->get(i)->getHandle() == nodeHandle)
        {
            return true;
        }
    }
    return false;
}

/**
 * A local link can be revoked for a single node.
 *
 * httpServerRemoveAllowedNode() drops the node from the served set and revokes the tokens minted
 * for it, without touching the links of any other node. Revoking a node and then generating a new
 * link for it must not resurrect the old link, because the old token is gone for good. The WEBDAV
 * permission goes away with the node too, so a revoked node stops being reported as served.
 */
TEST_F(SdkHttpServerTest, LocalLinkRevokedPerNode)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string revokedContent = "revoked node content";
    const std::string keptContent = "kept node content";

    std::unique_ptr<MegaNode> revokedNode = uploadFile(0, "test_http_revoked.txt", revokedContent);
    ASSERT_NE(revokedNode, nullptr);
    std::unique_ptr<MegaNode> keptNode = uploadFile(0, "test_http_kept.txt", keptContent);
    ASSERT_NE(keptNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> revokedLink(api->httpServerGetLocalLink(revokedNode.get()));
    ASSERT_NE(revokedLink, nullptr);
    const std::string revokedUrl = revokedLink.get();

    std::unique_ptr<char[]> keptLink(api->httpServerGetLocalLink(keptNode.get()));
    ASSERT_NE(keptLink, nullptr);
    const std::string keptUrl = keptLink.get();

    EXPECT_EQ(200, HttpClient::get(revokedUrl).statusCode);
    EXPECT_EQ(200, HttpClient::get(keptUrl).statusCode);

    api->httpServerRemoveAllowedNode(revokedNode->getHandle());

    EXPECT_EQ(403, HttpClient::get(revokedUrl).statusCode);

    auto keptResponse = HttpClient::get(keptUrl);
    EXPECT_EQ(200, keptResponse.statusCode);
    EXPECT_EQ(keptContent, keptResponse.body);

    // Serving the node again mints a fresh token. The revoked one stays refused, so the revocation
    // released the token and not only the authorised handle.
    std::unique_ptr<char[]> reissuedLink(api->httpServerGetLocalLink(revokedNode.get()));
    ASSERT_NE(reissuedLink, nullptr);
    const std::string reissuedUrl = reissuedLink.get();
    ASSERT_NE(revokedUrl, reissuedUrl);

    auto reissuedResponse = HttpClient::get(reissuedUrl);
    EXPECT_EQ(200, reissuedResponse.statusCode);
    EXPECT_EQ(revokedContent, reissuedResponse.body);

    EXPECT_EQ(403, HttpClient::get(revokedUrl).statusCode);

    // Serving the same node through WEBDAV and revoking it again withdraws the WEBDAV permission
    // as well, so the node is no longer reported among the ones served.
    std::unique_ptr<char[]> webDavLink(api->httpServerGetLocalWebDavLink(revokedNode.get()));
    ASSERT_NE(webDavLink, nullptr);
    const std::string webDavUrl = webDavLink.get();
    EXPECT_EQ(200, HttpClient::get(webDavUrl).statusCode);
    EXPECT_TRUE(isServedThroughWebDav(api, revokedNode->getHandle()));

    api->httpServerRemoveAllowedNode(revokedNode->getHandle());

    EXPECT_FALSE(isServedThroughWebDav(api, revokedNode->getHandle()));
    EXPECT_EQ(403, HttpClient::get(webDavUrl).statusCode);
}

/**
 * Removing one of two WEBDAV locations revokes its URL for every method.
 *
 * The WEBDAV link of a node is its plain local link with the WEBDAV permission on top, so
 * withdrawing only the permission would leave the same URL readable through GET, folder listing and
 * subpaths included. httpServerRemoveWebDavAllowedNode() revokes the node completely, while the
 * other location keeps reading and writing.
 */
TEST_F(SdkHttpServerTest, WebDavLocationRemovedIsRevoked)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    api->httpServerEnableFileServer(true);
    api->httpServerEnableFolderServer(true);

    std::unique_ptr<MegaNode> removedFolder = createFolder(0, "webdav_removed");
    ASSERT_NE(removedFolder, nullptr);
    std::unique_ptr<MegaNode> keptFolder = createFolder(0, "webdav_kept");
    ASSERT_NE(keptFolder, nullptr);

    const std::string content = "webdav location content";
    ASSERT_NE(uploadFile(0, "inside.txt", content, removedFolder.get()), nullptr);
    ASSERT_NE(uploadFile(0, "inside.txt", content, keptFolder.get()), nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> removedLink(api->httpServerGetLocalWebDavLink(removedFolder.get()));
    ASSERT_NE(removedLink, nullptr);
    const std::string removedUrl = removedLink.get();
    std::unique_ptr<char[]> keptLink(api->httpServerGetLocalWebDavLink(keptFolder.get()));
    ASSERT_NE(keptLink, nullptr);
    const std::string keptUrl = keptLink.get();

    // Positive control: both locations serve their folder and the file inside it.
    EXPECT_EQ(200, HttpClient::get(removedUrl).statusCode);
    EXPECT_EQ(content, HttpClient::get(removedUrl + "/inside.txt").body);
    EXPECT_EQ(content, HttpClient::get(keptUrl + "/inside.txt").body);

    api->httpServerRemoveWebDavAllowedNode(removedFolder->getHandle());

    EXPECT_FALSE(isServedThroughWebDav(api, removedFolder->getHandle()));
    EXPECT_TRUE(isServedThroughWebDav(api, keptFolder->getHandle()));

    // The old URL refuses the folder, the file inside it and a write below it.
    EXPECT_EQ(403, HttpClient::get(removedUrl).statusCode);
    auto removedFile = HttpClient::get(removedUrl + "/inside.txt");
    EXPECT_EQ(403, removedFile.statusCode);
    EXPECT_NE(content, removedFile.body);
    const std::string newName = "after_removal.txt";
    auto removedPut = HttpClient::request(removedUrl + "/" + newName, "PUT", {}, "payload");
    EXPECT_EQ(403, removedPut.statusCode);
    std::unique_ptr<MegaNode> notCreated(api->getChildNode(removedFolder.get(), newName.c_str()));
    EXPECT_EQ(notCreated, nullptr) << "The removed WEBDAV location still accepted a write";

    // The location that is still served keeps reading and writing.
    auto keptFile = HttpClient::get(keptUrl + "/inside.txt");
    EXPECT_EQ(200, keptFile.statusCode);
    EXPECT_EQ(content, keptFile.body);
    auto keptPut = HttpClient::request(keptUrl + "/" + newName, "PUT", {}, "payload");
    EXPECT_EQ(201, keptPut.statusCode);
}

/**
 * Logging out withdraws the WEBDAV permissions along with the local links.
 *
 * Dropping every authorisation at once has to take the WEBDAV set with it, not just the handles
 * and the tokens, so a folder shared over WEBDAV under one account is not still served under the
 * next one. While logged out no handle resolves to a node, so the served list reads empty whether
 * or not it was cleared. The token is looked up by handle alone, so it shows the logout itself.
 * The permission is checked once the session is resumed, through a new plain link of the node.
 */
TEST_F(SdkHttpServerTest, WebDavPermissionsDoNotSurviveLogout)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "webdav logout content";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_http_webdav_logout.txt", content);
    ASSERT_NE(node, nullptr);
    const MegaHandle nodeHandle = node->getHandle();

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> webDavLink(api->httpServerGetLocalWebDavLink(node.get()));
    ASSERT_NE(webDavLink, nullptr);
    const std::string webDavUrl = webDavLink.get();
    EXPECT_EQ(200, HttpClient::get(webDavUrl).statusCode);
    ASSERT_TRUE(isServedThroughWebDav(api, nodeHandle));

    std::unique_ptr<char[]> token(api->httpServerGetLocalLinkToken(nodeHandle));
    ASSERT_NE(token, nullptr);

    std::unique_ptr<char[]> session(api->dumpSession());
    ASSERT_NE(session, nullptr);

    // The server deliberately keeps running across the logout. Resuming the session logs in, and
    // that clears the links on its own, so the logout is checked before it.
    locallogout(0);
    std::unique_ptr<char[]> tokenAfterLogout(api->httpServerGetLocalLinkToken(nodeHandle));
    EXPECT_EQ(tokenAfterLogout, nullptr) << "The WEBDAV link outlived the logout";

    resumeSession(session.get(), 0);
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));

    // The handle resolves again, so a WEBDAV permission that outlived the logout would show up
    // here and the link would still be served.
    EXPECT_FALSE(isServedThroughWebDav(api, nodeHandle))
        << "The WEBDAV permission outlived the logout";
    EXPECT_EQ(403, HttpClient::get(webDavUrl).statusCode);

    // A plain link of the node reads, but does not write.
    std::unique_ptr<MegaNode> nodeAgain(api->getNodeByHandle(nodeHandle));
    ASSERT_NE(nodeAgain, nullptr);
    std::unique_ptr<char[]> plainLink(api->httpServerGetLocalLink(nodeAgain.get()));
    ASSERT_NE(plainLink, nullptr);
    EXPECT_EQ(200, HttpClient::get(plainLink.get()).statusCode);
    EXPECT_EQ(405, HttpClient::request(plainLink.get(), "DELETE").statusCode)
        << "A plain link got the WEBDAV permission from before the logout";
    std::unique_ptr<MegaNode> nodeAfterDelete(api->getNodeByHandle(nodeHandle));
    EXPECT_NE(nodeAfterDelete, nullptr);
}

/**
 * Subtitle requests keep the per-link token from the video URL.
 */
TEST_F(SdkHttpServerTest, LocalLinkTokenSubtitlesSupport)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> folder = createFolder(0, "test_http_subtitles");
    ASSERT_NE(folder, nullptr);

    const std::string videoContent = "video stream data";
    const std::string subtitleContent = "1\n00:00:01,000 --> 00:00:02,000\nSubtitle";

    std::unique_ptr<MegaNode> videoNode =
        uploadFile(0, "MyHolidays.avi", videoContent, folder.get());
    ASSERT_NE(videoNode, nullptr);

    std::unique_ptr<MegaNode> subtitleNode =
        uploadFile(0, "MyHolidays.srt", subtitleContent, folder.get());
    ASSERT_NE(subtitleNode, nullptr);

    api->httpServerEnableSubtitlesSupport(true);
    ASSERT_TRUE(api->httpServerIsSubtitlesSupportEnabled());

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(videoNode.get()));
    ASSERT_NE(link, nullptr);
    std::string videoUrl = link.get();

    auto videoResponse = HttpClient::get(videoUrl);
    EXPECT_EQ(200, videoResponse.statusCode);
    EXPECT_EQ(videoContent, videoResponse.body);

    const std::string subtitleUrl = replaceLinkExtension(videoUrl, ".srt");
    auto subtitleResponse = HttpClient::get(subtitleUrl);
    EXPECT_EQ(200, subtitleResponse.statusCode);
    EXPECT_EQ(subtitleContent, subtitleResponse.body);

    auto noTokenSubtitleResponse = HttpClient::get(linkWithoutToken(subtitleUrl));
    EXPECT_EQ(403, noTokenSubtitleResponse.statusCode);
}

/**
 * The name segment of a local link cannot select a node the link does not serve.
 *
 * A name that differs from the served node is only ever taken as a subtitles file next to a served
 * file. Without that limit a name that merely starts like the served one reached a sibling folder
 * or file, for reading and for WEBDAV changes alike.
 */
TEST_F(SdkHttpServerTest, LocalLinkNameCannotSelectSibling)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    api->httpServerEnableFileServer(true);
    api->httpServerEnableFolderServer(true);
    api->httpServerEnableSubtitlesSupport(true);

    std::unique_ptr<MegaNode> parent = createFolder(0, "name_alias_parent");
    ASSERT_NE(parent, nullptr);
    std::unique_ptr<MegaNode> served = createFolder(0, "Shared", parent.get());
    ASSERT_NE(served, nullptr);
    std::unique_ptr<MegaNode> privateFolder = createFolder(0, "SharedPrivate", parent.get());
    ASSERT_NE(privateFolder, nullptr);
    std::unique_ptr<MegaNode> deleteTarget = createFolder(0, "SharedDeleteTarget", parent.get());
    ASSERT_NE(deleteTarget, nullptr);
    const std::string canary = "outside canary";
    ASSERT_NE(uploadFile(0, "canary.txt", canary, privateFolder.get()), nullptr);
    std::unique_ptr<MegaNode> readme = uploadFile(0, "README", "served file", parent.get());
    ASSERT_NE(readme, nullptr);
    ASSERT_NE(uploadFile(0, "README_private", canary, parent.get()), nullptr);
    std::unique_ptr<MegaNode> dotFile = uploadFile(0, ".env", "served dot file", parent.get());
    ASSERT_NE(dotFile, nullptr);
    ASSERT_NE(uploadFile(0, ".netrc", canary, parent.get()), nullptr);
    std::unique_ptr<MegaNode> clip = uploadFile(0, "Clip.mp4", "clip", parent.get());
    ASSERT_NE(clip, nullptr);
    std::unique_ptr<MegaNode> clipFolder = createFolder(0, "Clip.srt", parent.get());
    ASSERT_NE(clipFolder, nullptr);
    std::unique_ptr<MegaNode> album = createFolder(0, "Album.2024", parent.get());
    ASSERT_NE(album, nullptr);
    ASSERT_NE(uploadFile(0, "Album.txt", canary, parent.get()), nullptr);
    std::unique_ptr<MegaNode> video = uploadFile(0, "Movie.mp4", "video", parent.get());
    ASSERT_NE(video, nullptr);
    const std::string subtitlesContent = "subtitles";
    ASSERT_NE(uploadFile(0, "Movie.srt", subtitlesContent, parent.get()), nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    // Replaces the name segment, the last one of a link, keeping the token and the handle.
    const auto withName = [](const std::string& link, const std::string& name)
    {
        return link.substr(0, link.rfind('/') + 1) + name;
    };

    std::unique_ptr<char[]> folderLink(api->httpServerGetLocalWebDavLink(served.get()));
    ASSERT_NE(folderLink, nullptr);
    const std::string folderUrl = folderLink.get();
    ASSERT_EQ(200, HttpClient::get(folderUrl).statusCode);

    // A sibling folder whose name starts like the served one is neither listed nor read.
    auto privateListing = HttpClient::get(withName(folderUrl, "SharedPrivate"));
    EXPECT_EQ(404, privateListing.statusCode);
    EXPECT_EQ(privateListing.body.find("canary.txt"), std::string::npos);
    auto privateFile = HttpClient::get(withName(folderUrl, "SharedPrivate") + "/canary.txt");
    EXPECT_EQ(404, privateFile.statusCode);
    EXPECT_NE(canary, privateFile.body);

    // Nor is it deleted through the WEBDAV link of the served folder.
    auto deleteResponse =
        HttpClient::request(withName(folderUrl, "SharedDeleteTarget"), "DELETE", {}, "", true);
    EXPECT_EQ(404, deleteResponse.statusCode);
    std::unique_ptr<MegaNode> stillThere(api->getNodeByHandle(deleteTarget->getHandle()));
    EXPECT_NE(stillThere, nullptr) << "The sibling folder was deleted through the served link";

    // A file without an extension does not reach a sibling whose name only starts like it.
    std::unique_ptr<char[]> readmeLink(api->httpServerGetLocalLink(readme.get()));
    ASSERT_NE(readmeLink, nullptr);
    auto readmeAlias = HttpClient::get(withName(readmeLink.get(), "README_private"));
    EXPECT_EQ(404, readmeAlias.statusCode);
    EXPECT_NE(canary, readmeAlias.body);

    // A dot file has no base name, so it does not reach a sibling dot file either.
    std::unique_ptr<char[]> dotFileLink(api->httpServerGetLocalLink(dotFile.get()));
    ASSERT_NE(dotFileLink, nullptr);
    auto dotFileAlias = HttpClient::get(withName(dotFileLink.get(), ".netrc"));
    EXPECT_EQ(404, dotFileAlias.statusCode);
    EXPECT_NE(canary, dotFileAlias.body);

    // Subtitles are files. A folder named like subtitles next to a served file is not served.
    std::unique_ptr<char[]> clipLink(api->httpServerGetLocalLink(clip.get()));
    ASSERT_NE(clipLink, nullptr);
    EXPECT_EQ(404, HttpClient::get(withName(clipLink.get(), "Clip.srt")).statusCode)
        << "A folder was served as the subtitles of a file";

    // Nor does a folder link serve a file whose name matches it like subtitles would.
    std::unique_ptr<char[]> albumLink(api->httpServerGetLocalLink(album.get()));
    ASSERT_NE(albumLink, nullptr);
    auto albumAlias = HttpClient::get(withName(albumLink.get(), "Album.txt"));
    EXPECT_EQ(404, albumAlias.statusCode) << "A folder link served a sibling file";
    EXPECT_NE(canary, albumAlias.body);

    // Positive control: subtitles next to a served video are still served, for reading only.
    std::unique_ptr<char[]> videoLink(api->httpServerGetLocalWebDavLink(video.get()));
    ASSERT_NE(videoLink, nullptr);
    const std::string subtitlesUrl = withName(videoLink.get(), "Movie.srt");
    auto subtitles = HttpClient::get(subtitlesUrl);
    EXPECT_EQ(200, subtitles.statusCode);
    EXPECT_EQ(subtitlesContent, subtitles.body);
    EXPECT_EQ(404, HttpClient::request(subtitlesUrl, "DELETE", {}, "", true).statusCode);
    std::unique_ptr<MegaNode> subtitlesNode(api->getChildNode(parent.get(), "Movie.srt"));
    EXPECT_NE(subtitlesNode, nullptr) << "The subtitles file was deleted through the video link";
}

/**
 * A local link expires after a period of inactivity, while active use keeps it alive.
 *
 * The link lifetime is shortened through MegaApi::httpServerSetLinkTtl so the idle timeout can be
 * exercised in seconds instead of the default of four hours.
 */
TEST_F(SdkHttpServerTest, LocalLinkExpiresAfterIdleTtl)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "token ttl test";
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_ttl.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    const std::chrono::seconds ttl{5};
    api->httpServerSetLinkTtl(static_cast<int>(ttl.count()));

    std::unique_ptr<char[]> link(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    // Active use keeps the link alive well past the idle timeout, because every request with a
    // valid token refreshes the deadline. The requests go on for twice the TTL, so the later ones
    // come after a link that is not refreshed would have expired. A request and the pause after it
    // take far less than the TTL, which leaves room for a slow machine or a slow request.
    const auto activeSince = std::chrono::steady_clock::now();
    int sentAfterTtl = 0;
    while (std::chrono::steady_clock::now() < activeSince + 2 * ttl)
    {
        if (std::chrono::steady_clock::now() > activeSince + ttl)
        {
            sentAfterTtl++;
        }
        auto activeResponse = HttpClient::get(url);
        EXPECT_EQ(200, activeResponse.statusCode) << "A link in use expired";
        EXPECT_EQ(testFileContent, activeResponse.body);
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    EXPECT_GT(sentAfterTtl, 0) << "No request was sent later than the TTL, the loop was too slow "
                                  "to test the refresh";

    // After staying idle longer than the timeout, the link is rejected.
    std::this_thread::sleep_for(ttl + std::chrono::seconds(3));
    auto expiredResponse = HttpClient::get(url);
    EXPECT_EQ(403, expiredResponse.statusCode);

    // A freshly created link works again, so the server itself is still serving.
    std::unique_ptr<char[]> freshLink(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(freshLink, nullptr);
    auto freshResponse = HttpClient::get(freshLink.get());
    EXPECT_EQ(200, freshResponse.statusCode);
    EXPECT_EQ(testFileContent, freshResponse.body);
}

/**
 * The WEBDAV permission ends with the link it came with.
 *
 * An expired link stays in memory until the next sweep, which runs once a minute. Until then the
 * node must already count as released: it is not listed, and a new plain link of it does not get
 * the WEBDAV permission of the expired one. The test stays well inside the sweep interval.
 */
TEST_F(SdkHttpServerTest, WebDavPermissionDoesNotOutliveItsLink)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    api->httpServerEnableFileServer(true);
    api->httpServerEnableFolderServer(true);

    std::unique_ptr<MegaNode> folder = createFolder(0, "webdav_expiry_folder");
    ASSERT_NE(folder, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    const std::chrono::seconds ttl{2};
    api->httpServerSetLinkTtl(static_cast<int>(ttl.count()));

    std::unique_ptr<char[]> webDavLink(api->httpServerGetLocalWebDavLink(folder.get()));
    ASSERT_NE(webDavLink, nullptr);
    ASSERT_TRUE(isServedThroughWebDav(api, folder->getHandle()));

    std::this_thread::sleep_for(ttl + std::chrono::seconds(3));

    EXPECT_FALSE(isServedThroughWebDav(api, folder->getHandle()))
        << "An expired WEBDAV link was still listed";
    std::unique_ptr<MegaStringList> webDavLinks(api->httpServerGetWebDavLinks());
    ASSERT_NE(webDavLinks, nullptr);
    EXPECT_EQ(0, webDavLinks->size()) << "An expired WEBDAV link was issued again";

    // The server answers a PUT only once the upload has finished, so the node would already exist.
    std::unique_ptr<char[]> plainLink(api->httpServerGetLocalLink(folder.get()));
    ASSERT_NE(plainLink, nullptr);
    EXPECT_NE(std::string(webDavLink.get()), plainLink.get());
    const std::string refusedName = "put_after_expiry.txt";
    auto refusedPut =
        HttpClient::request(std::string(plainLink.get()) + "/" + refusedName, "PUT", {}, "data");
    EXPECT_EQ(405, refusedPut.statusCode)
        << "A plain link got the WEBDAV permission of an expired link";
    std::unique_ptr<MegaNode> refused(api->getChildNode(folder.get(), refusedName.c_str()));
    EXPECT_EQ(refused, nullptr);

    // Positive control: asking for the WEBDAV link again grants the permission to the live link.
    std::unique_ptr<char[]> webDavAgain(api->httpServerGetLocalWebDavLink(folder.get()));
    ASSERT_NE(webDavAgain, nullptr);
    EXPECT_EQ(std::string(plainLink.get()), webDavAgain.get());
    const std::string acceptedName = "put_with_webdav.txt";
    auto acceptedPut =
        HttpClient::request(std::string(webDavAgain.get()) + "/" + acceptedName, "PUT", {}, "data");
    EXPECT_EQ(201, acceptedPut.statusCode);
}

/**
 * A local link with the lifetime turned off survives an idle period that ends a link with a
 * lifetime, which is what an application holding a long lived mount needs.
 *
 * Both halves of the test stay idle for the same time, so the second one passing says something
 * about the setting and not about the wait being too short.
 */
TEST_F(SdkHttpServerTest, LocalLinkNeverExpiresWhenTtlIsDisabled)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "token without ttl test";
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_no_ttl.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    const std::chrono::seconds shortTtl{3};
    // Enough over the lifetime that the check does not depend on scheduling jitter, including
    // under sanitizers.
    const auto idleGap = shortTtl + std::chrono::seconds(3);

    api->httpServerSetLinkTtl(static_cast<int>(shortTtl.count()));
    std::unique_ptr<char[]> expiringLink(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(expiringLink, nullptr);
    ASSERT_EQ(200, HttpClient::get(expiringLink.get()).statusCode);

    std::this_thread::sleep_for(idleGap);
    EXPECT_EQ(403, HttpClient::get(expiringLink.get()).statusCode)
        << "A link with a lifetime of a few seconds was still served after the idle gap";

    // The same wait once the lifetime is turned off.
    api->httpServerSetLinkTtl(MegaApi::LOCAL_LINK_TTL_NEVER);
    std::unique_ptr<char[]> permanentLink(api->httpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(permanentLink, nullptr);
    ASSERT_EQ(200, HttpClient::get(permanentLink.get()).statusCode);

    std::this_thread::sleep_for(idleGap);
    auto idleResponse = HttpClient::get(permanentLink.get());
    EXPECT_EQ(200, idleResponse.statusCode) << "A link set never to expire was refused when idle";
    EXPECT_EQ(testFileContent, idleResponse.body);
}

/**
 * The link lifetime is a setting of its own: it answers in seconds, it takes a value before the
 * server runs, and it keeps it once the server has stopped.
 */
TEST_F(SdkHttpServerTest, LocalLinkTtlSettingIsReportedInSeconds)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    // The value in force always comes back as a number of seconds, so a caller never has to work
    // out what LOCAL_LINK_TTL_DEFAULT stands for.
    const int defaultTtl = api->httpServerGetLinkTtl();
    EXPECT_GT(defaultTtl, 0);

    api->httpServerSetLinkTtl(120);
    EXPECT_EQ(120, api->httpServerGetLinkTtl());

    api->httpServerSetLinkTtl(MegaApi::LOCAL_LINK_TTL_NEVER);
    EXPECT_EQ(MegaApi::LOCAL_LINK_TTL_NEVER, api->httpServerGetLinkTtl());

    // Every negative value means the same thing. A lifetime that has already run out is not
    // something a caller can ask for.
    api->httpServerSetLinkTtl(-3600);
    EXPECT_EQ(MegaApi::LOCAL_LINK_TTL_NEVER, api->httpServerGetLinkTtl());

    api->httpServerSetLinkTtl(MegaApi::LOCAL_LINK_TTL_DEFAULT);
    EXPECT_EQ(defaultTtl, api->httpServerGetLinkTtl());

    // The setting belongs to the MegaApi object and not to a running server, so starting and
    // stopping one leaves it alone.
    api->httpServerSetLinkTtl(MegaApi::LOCAL_LINK_TTL_NEVER);
    {
        auto server = scopedHttpServer(api);
        ASSERT_TRUE(server);
        EXPECT_EQ(MegaApi::LOCAL_LINK_TTL_NEVER, api->httpServerGetLinkTtl());
    }
    EXPECT_EQ(MegaApi::LOCAL_LINK_TTL_NEVER, api->httpServerGetLinkTtl());
}

#ifdef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
/**
 * The background sweep releases expired links: once a link passes the idle timeout, the sweep drops
 * the authorised handle, its tokens and the WebDAV permission, bounding the memory the server
 * holds.
 *
 * The sweep is invoked synchronously through a testing-only hook so the test does not depend on the
 * production sweep interval.
 */
TEST_F(SdkHttpServerTest, LocalLinkSweepReleasesExpiredHandles)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::string testFileContent = "token sweep test";
    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_http_sweep.txt", testFileContent);
    ASSERT_NE(uploadedNode, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);

    const std::chrono::seconds ttl{2};
    api->httpServerSetLinkTtl(static_cast<int>(ttl.count()));

    std::unique_ptr<char[]> link(api->httpServerGetLocalWebDavLink(uploadedNode.get()));
    ASSERT_NE(link, nullptr);
    std::string url = link.get();

    auto validResponse = HttpClient::get(url);
    EXPECT_EQ(200, validResponse.statusCode);
    EXPECT_TRUE(isServedThroughWebDav(api, uploadedNode->getHandle()));

    // The freshly created link holds exactly one authorised handle. A sweep before the timeout must
    // not release it.
    EXPECT_EQ(1u, MegaApiImpl::ImplOf(api)->httpServerAllowedHandleCountForTesting());
    MegaApiImpl::ImplOf(api)->httpServerSweepExpiredLinksForTesting();
    EXPECT_EQ(1u, MegaApiImpl::ImplOf(api)->httpServerAllowedHandleCountForTesting());
    EXPECT_TRUE(isServedThroughWebDav(api, uploadedNode->getHandle()));

    // After the idle timeout the sweep releases the handle together with its tokens and WebDAV
    // permission.
    std::this_thread::sleep_for(ttl + std::chrono::seconds(3));
    MegaApiImpl::ImplOf(api)->httpServerSweepExpiredLinksForTesting();
    EXPECT_EQ(0u, MegaApiImpl::ImplOf(api)->httpServerAllowedHandleCountForTesting());
    EXPECT_FALSE(isServedThroughWebDav(api, uploadedNode->getHandle()));

    auto expiredResponse = HttpClient::get(url);
    EXPECT_EQ(403, expiredResponse.statusCode);
}

/**
 * A link in use does not expire in TCP_SERVER_ALLOW_ALL either.
 *
 * That mode does not check the token, but its requests still refresh the idle deadline of the link
 * they use. A WEBDAV link used more often than its lifetime keeps the WEBDAV permission across a
 * sweep, also when the requests carry no token, while the same link left idle loses it.
 */
TEST_F(SdkHttpServerTest, AllowAllLinkInUseKeepsWebDavPermission)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();
    api->httpServerEnableFileServer(true);
    api->httpServerEnableFolderServer(true);

    std::unique_ptr<MegaNode> folder = createFolder(0, "allow_all_ttl_folder");
    ASSERT_NE(folder, nullptr);

    auto server = scopedHttpServer(api);
    ASSERT_TRUE(server);
    api->httpServerSetRestrictedMode(MegaApi::TCP_SERVER_ALLOW_ALL);

    const std::chrono::seconds ttl{3};
    api->httpServerSetLinkTtl(static_cast<int>(ttl.count()));

    std::unique_ptr<char[]> link(api->httpServerGetLocalWebDavLink(folder.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    const auto propfind = [](const std::string& target)
    {
        return HttpClient::request(target, "PROPFIND", {{"Depth", "0"}}).statusCode;
    };

    // A request every second for twice the lifetime, then a sweep.
    const auto useFor = [&](const std::string& target)
    {
        const auto until = std::chrono::steady_clock::now() + 2 * ttl;
        while (std::chrono::steady_clock::now() < until)
        {
            EXPECT_EQ(207, propfind(target));
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        MegaApiImpl::ImplOf(api)->httpServerSweepExpiredLinksForTesting();
    };

    useFor(url);
    EXPECT_TRUE(isServedThroughWebDav(api, folder->getHandle()))
        << "A link in use lost its WEBDAV permission after its lifetime";
    EXPECT_EQ(207, propfind(url));

    // The token is optional in this mode, so requests without it keep the link of the node too.
    useFor(linkWithoutToken(url));
    EXPECT_TRUE(isServedThroughWebDav(api, folder->getHandle()))
        << "A link used without its token lost its WEBDAV permission after its lifetime";
    EXPECT_EQ(207, propfind(url));

    // Positive control: the lifetime is in force in this mode, so the link expires once idle.
    std::this_thread::sleep_for(ttl + std::chrono::seconds(3));
    MegaApiImpl::ImplOf(api)->httpServerSweepExpiredLinksForTesting();
    EXPECT_FALSE(isServedThroughWebDav(api, folder->getHandle()));
    EXPECT_EQ(405, propfind(url));
}
#endif // MEGASDK_DEBUG_TEST_HOOKS_ENABLED
}
