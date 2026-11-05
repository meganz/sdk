#include "easy_curl.h"
#include "integration_test_utils.h"
#include "mega/scoped_helpers.h"
#include "megaapi_impl.h"
#include "sdk_server_test_utils.h"
#include "sdk_test_utils.h"
#include "SdkTest_test.h"

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

// Issues a metadata-only FTP request (SIZE/MDTM through curl's NOBODY) for the given URL using the
// given curl file method. NOBODY avoids opening a data connection, so it does not reach the
// debug-only FTP streaming thread assertion, while still forcing the server to resolve and
// authorise the node behind the path. Returns the curl result: CURLE_OK means the node was reached
// and authorised, any other code means access was refused (a missing or wrong token yields 550,
// reported by curl as CURLE_REMOTE_ACCESS_DENIED).
CURLcode ftpAccess(const std::string& url, long fileMethod)
{
    auto easyCurl = sdk_test::EasyCurl();
    auto curl = easyCurl.curl();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_FTP_FILEMETHOD, fileMethod);
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    return curl_easy_perform(curl);
}

/**
 * @brief Result of an FTP exchange driven through libcurl.
 *
 * body collects the data channel payload (the LIST or NLST output). controlLog
 * collects the raw bytes the server sent on the control channel, so tests can
 * assert on the exact reply lines the client would parse.
 */
struct FtpExchange
{
    CURLcode curlCode{CURLE_OK};
    long ftpCode{0};
    std::string body;
    std::string controlLog;
    // One entry per command given to rawControlCommands(), in the order they were sent. controlLog
    // holds the same bytes joined together, so a test that has to tell one reply from another,
    // such as two commands that both answer 250, reads them here instead.
    std::vector<std::string> replies;
};

size_t ftpBodyCallback(void* contents, size_t size, size_t nmemb, void* userdata)
{
    const size_t total = size * nmemb;
    static_cast<std::string*>(userdata)->append(static_cast<const char*>(contents), total);
    return total;
}

int ftpControlCallback(CURL*, curl_infotype type, char* data, size_t size, void* userdata)
{
    // CURLINFO_HEADER_IN carries the server's control channel replies verbatim.
    if (type == CURLINFO_HEADER_IN)
    {
        static_cast<std::string*>(userdata)->append(data, size);
    }
    return 0;
}

// Feeds an in memory buffer to libcurl as the body of an FTP upload (STOR).
struct FtpUploadSource
{
    const std::string* data{nullptr};
    size_t offset{0};
    // Runs once, when libcurl first asks for data. STOR has been answered by then and the data
    // connection is open, but the server has not received anything yet.
    std::function<void()> beforeData;
};

size_t ftpReadCallback(char* buffer, size_t size, size_t nitems, void* userdata)
{
    auto* source = static_cast<FtpUploadSource*>(userdata);
    if (source->beforeData)
    {
        std::exchange(source->beforeData, nullptr)();
    }

    const size_t remaining = source->data->size() - source->offset;
    const size_t chunk = std::min(size * nitems, remaining);
    if (chunk)
    {
        std::memcpy(buffer, source->data->data() + source->offset, chunk);
        source->offset += chunk;
    }
    return chunk;
}

/**
 * @brief Minimal FTP client, built on the shared EasyCurl RAII wrapper.
 *
 * It only exposes a directory listing (LIST or NLST) and a way to run explicit
 * control commands while capturing the raw control replies.
 */
class FtpTestClient
{
public:
    // Long enough for a command that has to wait for an API request to finish.
    static constexpr size_t maxAttempts = 100;
    static constexpr std::chrono::milliseconds attemptWait{100};

    static FtpExchange list(const std::string& url)
    {
        return perform(url, false, {});
    }

    static FtpExchange nlst(const std::string& url)
    {
        return perform(url, true, {});
    }

    // Runs the given listing command instead of the LIST or NLST that the url would produce, so a
    // test can ask for a path the url cannot express on its own.
    static FtpExchange customList(const std::string& url, const std::string& command)
    {
        return perform(url, false, {}, command);
    }

    static FtpExchange runControlCommands(const std::string& baseUrl,
                                          const std::vector<std::string>& commands)
    {
        return perform(baseUrl, false, commands);
    }

    // An FTP reply ends with a line that opens with the code and a space, as
    // opposed to the dash that marks a line with more to follow.
    static bool isCompleteFtpReply(const std::string& text)
    {
        constexpr size_t shortestReplyLine = 6; // "ddd \r\n"

        if (text.size() < shortestReplyLine || text.compare(text.size() - 2, 2, "\r\n") != 0)
        {
            return false;
        }

        const size_t previousEnd = text.rfind("\r\n", text.size() - 3);
        const size_t lastLine = (previousEnd == std::string::npos) ? 0 : previousEnd + 2;
        if (text.size() - lastLine < shortestReplyLine)
        {
            return false;
        }

        const auto isDigit = [](const char c)
        {
            return c >= '0' && c <= '9';
        };

        return isDigit(text[lastLine]) && isDigit(text[lastLine + 1]) &&
               isDigit(text[lastLine + 2]) && text[lastLine + 3] == ' ';
    }

    // Downloads url via RETR, collecting the file content as the body. Used by the
    // download test, which is disabled at the bottom of this file.
    static FtpExchange download(const std::string& url)
    {
        return perform(url, false, {});
    }

    // Sends raw bytes on the control channel and returns what comes back. libcurl
    // refuses to put a lone CR or LF in a command of its own, so a malformed
    // command line has to be written to the socket as it is. The connection is
    // already logged in, so the greeting and the login replies are not returned.
    static FtpExchange rawControlCommand(const std::string& baseUrl, const std::string& command)
    {
        return rawControlCommands(baseUrl, {command});
    }

    // The same, for commands that have to share one connection, such as a PASV that
    // sets up a transfer and the command that then asks for it. afterCommand, when given, runs
    // once each command has been answered, with that reply, so a test can change the server state
    // or use the data connection in the middle of a sequence that has to stay on one connection.
    static FtpExchange rawControlCommands(
        const std::string& baseUrl,
        const std::vector<std::string>& commands,
        const std::function<void(size_t commandIndex, const std::string& reply)>& afterCommand = {})
    {
        FtpExchange exchange;
        sdk_test::EasyCurl easyCurl;
        CURL* curl = easyCurl.curl();

        curl_easy_setopt(curl, CURLOPT_URL, baseUrl.c_str());
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
        curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);

        exchange.curlCode = curl_easy_perform(curl);
        if (exchange.curlCode != CURLE_OK)
        {
            return exchange;
        }

        for (size_t commandIndex = 0; commandIndex < commands.size(); commandIndex++)
        {
            const auto& command = commands[commandIndex];

            // A socket takes what it takes, so keep offering the rest of the command.
            for (size_t offset = 0, attempt = 0; offset < command.size(); attempt++)
            {
                if (attempt >= maxAttempts)
                {
                    exchange.curlCode = CURLE_OPERATION_TIMEDOUT;
                    return exchange;
                }

                size_t sent = 0;
                const CURLcode code =
                    curl_easy_send(curl, command.data() + offset, command.size() - offset, &sent);
                if (code == CURLE_AGAIN)
                {
                    std::this_thread::sleep_for(attemptWait);
                    continue;
                }

                if (code != CURLE_OK)
                {
                    exchange.curlCode = code;
                    return exchange;
                }

                offset += sent;
            }

            // The reply of a command that creates a node arrives once the request has
            // completed, and a socket may hand it over in pieces, so collect until the
            // reply is whole or the budget runs out.
            std::string reply;
            for (size_t attempt = 0; attempt < maxAttempts && !isCompleteFtpReply(reply); attempt++)
            {
                char buffer[4096];
                size_t received = 0;
                const CURLcode code = curl_easy_recv(curl, buffer, sizeof(buffer), &received);
                if (code == CURLE_OK && received)
                {
                    reply.append(buffer, received);
                    continue;
                }

                if (code == CURLE_OK)
                {
                    // Reading nothing on a successful call means the peer is gone.
                    break;
                }

                if (code != CURLE_AGAIN)
                {
                    exchange.curlCode = code;
                    break;
                }

                std::this_thread::sleep_for(attemptWait);
            }

            if (exchange.curlCode == CURLE_OK && !isCompleteFtpReply(reply))
            {
                // Say what went wrong here rather than let the caller puzzle over half
                // of a reply.
                exchange.curlCode = CURLE_OPERATION_TIMEDOUT;
            }

            exchange.controlLog.append(reply);
            exchange.replies.push_back(reply);
            if (exchange.curlCode != CURLE_OK)
            {
                return exchange;
            }

            if (afterCommand)
            {
                afterCommand(commandIndex, reply);
            }
        }

        return exchange;
    }

    // Connects to the data port a PASV reply names and returns what the server sends on it until it
    // closes the connection or the budget runs out. libcurl only opens the TCP connection here, so
    // no byte goes to the server.
    static std::string readPassiveData(const std::string& pasvReply)
    {
        const size_t open = pasvReply.find('(');
        int fields[6];
        if (open == std::string::npos || std::sscanf(pasvReply.c_str() + open + 1,
                                                     "%d,%d,%d,%d,%d,%d",
                                                     &fields[0],
                                                     &fields[1],
                                                     &fields[2],
                                                     &fields[3],
                                                     &fields[4],
                                                     &fields[5]) != 6)
        {
            return {};
        }

        sdk_test::EasyCurl easyCurl;
        CURL* curl = easyCurl.curl();
        const std::string url =
            "http://127.0.0.1:" + std::to_string(fields[4] * 256 + fields[5]) + "/";
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
        curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
        if (curl_easy_perform(curl) != CURLE_OK)
        {
            return {};
        }

        std::string data;
        for (size_t attempt = 0; attempt < maxAttempts; attempt++)
        {
            char buffer[4096];
            size_t received = 0;
            const CURLcode code = curl_easy_recv(curl, buffer, sizeof(buffer), &received);
            if (code == CURLE_AGAIN)
            {
                std::this_thread::sleep_for(attemptWait);
                continue;
            }

            if (code != CURLE_OK || !received)
            {
                break;
            }

            data.append(buffer, received);
        }

        return data;
    }

    // Runs control commands and then lists the working directory, so a test can CWD into a folder
    // and issue a bare LIST on the same connection.
    static FtpExchange listAfterCommands(const std::string& baseUrl,
                                         const std::vector<std::string>& commands)
    {
        FtpExchange exchange;
        sdk_test::EasyCurl easyCurl;
        sdk_test::EasyCurlSlist quote;
        CURL* curl = easyCurl.curl();

        curl_easy_setopt(curl, CURLOPT_URL, baseUrl.c_str());
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, ftpBodyCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &exchange.body);
        curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
        curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, ftpControlCallback);
        curl_easy_setopt(curl, CURLOPT_DEBUGDATA, &exchange.controlLog);

        for (const auto& command: commands)
        {
            quote.append(command);
        }
        curl_easy_setopt(curl, CURLOPT_QUOTE, quote.slist());

        exchange.curlCode = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &exchange.ftpCode);
        return exchange;
    }

    // Uploads content to url via STOR. The path in url decides the target: a bare
    // filename on the base url stores into the login directory (the account root),
    // while a filename under the served folder path stores inside it. fileMethod decides whether
    // STOR names a bare file after changing into its folder, or the whole path. beforeData runs
    // once STOR has been answered, before the server receives any data.
    static FtpExchange upload(const std::string& url,
                              const std::string& content,
                              long fileMethod = CURLFTPMETHOD_DEFAULT,
                              std::function<void()> beforeData = {})
    {
        FtpExchange exchange;
        sdk_test::EasyCurl easyCurl;
        CURL* curl = easyCurl.curl();
        FtpUploadSource source{&content, 0, std::move(beforeData)};

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
        curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(curl, CURLOPT_READFUNCTION, ftpReadCallback);
        curl_easy_setopt(curl, CURLOPT_READDATA, &source);
        curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(content.size()));
        curl_easy_setopt(curl, CURLOPT_FTP_FILEMETHOD, fileMethod);
        curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
        curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, ftpControlCallback);
        curl_easy_setopt(curl, CURLOPT_DEBUGDATA, &exchange.controlLog);

        exchange.curlCode = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &exchange.ftpCode);
        return exchange;
    }

private:
    static FtpExchange perform(const std::string& url,
                               bool dirListOnly,
                               const std::vector<std::string>& quoteCommands,
                               const std::string& customRequest = {})
    {
        FtpExchange exchange;
        sdk_test::EasyCurl easyCurl;
        sdk_test::EasyCurlSlist quote;
        CURL* curl = easyCurl.curl();

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, ftpBodyCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &exchange.body);
        curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
        curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, ftpControlCallback);
        curl_easy_setopt(curl, CURLOPT_DEBUGDATA, &exchange.controlLog);

        if (dirListOnly)
        {
            curl_easy_setopt(curl, CURLOPT_DIRLISTONLY, 1L);
        }

        if (!customRequest.empty())
        {
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, customRequest.c_str());
        }

        if (!quoteCommands.empty())
        {
            for (const auto& command: quoteCommands)
            {
                quote.append(command);
            }
            // Run commands on the control channel only, no data transfer.
            curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
            curl_easy_setopt(curl, CURLOPT_QUOTE, quote.slist());
        }

        exchange.curlCode = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &exchange.ftpCode);
        return exchange;
    }
};

// Takes the file name out of an ls style listing line the way a client parses it,
// that is everything past the eight fields that precede it. Splitting on runs of
// spaces is what makes a name holding one work, and a tab rides along with it.
std::string nameFromListingLine(const std::string& line)
{
    size_t pos = 0;
    for (int field = 0; field < 8; field++)
    {
        pos = line.find(' ', pos);
        if (pos == std::string::npos)
        {
            return {};
        }

        pos = line.find_first_not_of(' ', pos);
        if (pos == std::string::npos)
        {
            return {};
        }
    }

    return line.substr(pos);
}

// Returns the first line of body holding needle, with any line ending removed.
std::string lineContaining(const std::string& body, const std::string& needle)
{
    for (size_t begin = 0; begin < body.size();)
    {
        const size_t end = body.find('\n', begin);
        std::string entry = body.substr(begin, end - begin);
        if (!entry.empty() && entry.back() == '\r')
        {
            entry.pop_back();
        }

        if (entry.find(needle) != std::string::npos)
        {
            return entry;
        }

        if (end == std::string::npos)
        {
            break;
        }

        begin = end + 1;
    }

    return {};
}

// Reads the pathname out of a 257 reply, which carries it in double quotes. The
// paths used here hold no quote of their own, so no undoubling is needed.
std::string quotedPathFromReply(const std::string& controlLog)
{
    const size_t begin = controlLog.find("257 \"");
    if (begin == std::string::npos)
    {
        return {};
    }

    const size_t pathBegin = begin + 5;
    const size_t pathEnd = controlLog.find("\" directory created", pathBegin);
    if (pathEnd == std::string::npos)
    {
        return {};
    }

    return controlLog.substr(pathBegin, pathEnd - pathBegin);
}

std::string base64Handle(MegaNode* node)
{
    std::unique_ptr<char[]> handle{node->getBase64Handle()};
    return handle ? std::string{handle.get()} : std::string{};
}

// Extracts "ftp://host:port/" from a full local FTP link.
std::string ftpBaseUrl(const std::string& link)
{
    const size_t schemeEnd = link.find("://");
    if (schemeEnd == std::string::npos)
    {
        return {};
    }
    const size_t firstSlash = link.find('/', schemeEnd + 3);
    if (firstSlash == std::string::npos)
    {
        return link + "/";
    }
    return link.substr(0, firstSlash + 1);
}

// The command a client sends to enter the token directory of a local link. The token is a session
// credential rather than a location, so once this CWD is accepted every later command on the same
// connection may name a node by its handle alone, which is what the tests below do.
std::string enterTokenCommand(const std::string& link)
{
    return "CWD " + linkToken(link);
}

// Static: a thread may still be inside log() just after the output class is switched back
sdk_test::LogCapture gFtpLogCapture{testOutputLogger()};

} // namespace

class SdkFtpServerTest: public SdkServerTest
{};

/**
 * Local FTP streaming links require a valid per-session token when the restricted mode is not
 * TCP_SERVER_ALLOW_ALL.
 *
 * The token is the leading path segment of the link. FTP clients reach a file through several
 * command patterns: curl's default multi CWD steps into every path segment in turn, single CWD
 * enters the directory part in one command, and no CWD retrieves the whole path at once. The token
 * must be honoured for all of them, and a request with no token or a wrong token must be refused on
 * every one, so knowing a handle and a name is never enough.
 */
TEST_F(SdkFtpServerTest, LocalLinkTokenRequired)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "ftp token auth test";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_ftp_token.txt", content);
    ASSERT_NE(node, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    const std::string noTokenUrl = linkWithoutToken(url);
    const std::string wrongTokenUrl = linkWithToken(url, "wrongTokenValue1234567");
    ASSERT_NE(url, noTokenUrl);
    ASSERT_NE(url, wrongTokenUrl);

    const std::vector<std::pair<std::string, long>> methods{
        {"MULTICWD", CURLFTPMETHOD_MULTICWD},
        {"NOCWD", CURLFTPMETHOD_NOCWD},
        {"SINGLECWD", CURLFTPMETHOD_SINGLECWD},
    };

    for (const auto& [name, method]: methods)
    {
        SCOPED_TRACE(name);

        EXPECT_EQ(CURLE_OK, ftpAccess(url, method));
        EXPECT_NE(CURLE_OK, ftpAccess(noTokenUrl, method));
        EXPECT_NE(CURLE_OK, ftpAccess(wrongTokenUrl, method));
    }

    // The refusals above only say that the request as a whole failed, not which command refused it.
    // A multi step client enters the token directory in a command of its own, and that command has
    // to be the one that rejects an unknown token. If it answered 250 and only the following
    // command naming the handle failed, this step would go unauthenticated and the checks above
    // would still pass. Run the CWD on its own so its own reply is what decides.
    {
        const std::string baseUrl = ftpBaseUrl(url);
        ASSERT_FALSE(baseUrl.empty());

        const FtpExchange accepted =
            FtpTestClient::runControlCommands(baseUrl, {"CWD " + linkToken(url)});
        EXPECT_NE(CURLE_QUOTE_ERROR, accepted.curlCode)
            << "Entering the token directory with the issued token was refused. Control log:\n"
            << accepted.controlLog;

        const FtpExchange refused =
            FtpTestClient::runControlCommands(baseUrl, {"CWD wrongTokenValue1234567"});
        EXPECT_EQ(CURLE_QUOTE_ERROR, refused.curlCode)
            << "Entering the token directory with an unknown token was accepted. Control log:\n"
            << refused.controlLog;
    }
}

/**
 * Local links may be minted from the API thread while the FTP server validates tokens on its loop
 * thread during client requests. ftpServerGetLocalLink() writes the token maps
 * under allowedLinksMutex, and request handling reads and refreshes them from the server thread,
 * so concurrent mint and serve must not race.
 */
TEST_F(SdkFtpServerTest, FtpServerConcurrentLocalLinkMint)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "ftp concurrent local link mint";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_ftp_link_concurrent.txt", content);
    ASSERT_NE(node, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    MegaNode* nodePtr = node.get();
    std::atomic<bool> stopMinting{false};
    std::thread minter(
        [api, nodePtr, &stopMinting]()
        {
            while (!stopMinting)
            {
                std::unique_ptr<char[]> freshLink(api->ftpServerGetLocalLink(nodePtr));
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
        EXPECT_EQ(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));
    }
}

/**
 * A per-link token is bound to the node it was issued for. Presenting a valid token from one link
 * together with another node's handle and name must be rejected.
 */
TEST_F(SdkFtpServerTest, LocalLinkTokenBoundToIssuedNode)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string contentA = "ftp token node A";
    const std::string contentB = "ftp token node B";
    std::unique_ptr<MegaNode> nodeA = uploadFile(0, "test_ftp_token_a.txt", contentA);
    std::unique_ptr<MegaNode> nodeB = uploadFile(0, "test_ftp_token_b.txt", contentB);
    ASSERT_NE(nodeA, nullptr);
    ASSERT_NE(nodeB, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> linkA(api->ftpServerGetLocalLink(nodeA.get()));
    std::unique_ptr<char[]> linkB(api->ftpServerGetLocalLink(nodeB.get()));
    ASSERT_NE(linkA, nullptr);
    ASSERT_NE(linkB, nullptr);

    const std::string urlA = linkA.get();
    const std::string urlB = linkB.get();
    const std::string tokenA = linkToken(urlA);
    const std::string tokenB = linkToken(urlB);
    ASSERT_FALSE(tokenA.empty());
    ASSERT_FALSE(tokenB.empty());
    ASSERT_NE(tokenA, tokenB);

    const std::string crossNodeUrl = linkWithToken(urlB, tokenA);
    ASSERT_NE(urlB, crossNodeUrl);

    const std::vector<std::pair<std::string, long>> methods{
        {"MULTICWD", CURLFTPMETHOD_MULTICWD},
        {"NOCWD", CURLFTPMETHOD_NOCWD},
        {"SINGLECWD", CURLFTPMETHOD_SINGLECWD},
    };

    for (const auto& [name, method]: methods)
    {
        SCOPED_TRACE(name);

        EXPECT_EQ(CURLE_OK, ftpAccess(urlB, method));
        EXPECT_NE(CURLE_OK, ftpAccess(crossNodeUrl, method));
        EXPECT_EQ(CURLE_OK, ftpAccess(linkWithToken(urlB, tokenB), method));
    }
}

/**
 * A per-link token authorises only its own node. When both a parent folder and a child folder
 * inside it have local links, CDUP from the child must not expose the parent directory listing to a
 * session that holds only the child's token.
 */
TEST_F(SdkFtpServerTest, LocalLinkTokenBlocksCdUpToParentListing)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> parentFolder = createFolder(0, "ftp_cdup_parent");
    ASSERT_NE(parentFolder, nullptr);

    const std::string parentFileName = "parent_secret.txt";
    std::unique_ptr<MegaNode> parentFile =
        uploadFile(0, parentFileName, "parent secret", parentFolder.get());
    ASSERT_NE(parentFile, nullptr);

    std::unique_ptr<MegaNode> childFolder = createFolder(0, "ftp_cdup_child", parentFolder.get());
    ASSERT_NE(childFolder, nullptr);

    const std::string childFileName = "child_visible.txt";
    std::unique_ptr<MegaNode> childFile =
        uploadFile(0, childFileName, "child visible", childFolder.get());
    ASSERT_NE(childFile, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> parentLink(api->ftpServerGetLocalLink(parentFolder.get()));
    std::unique_ptr<char[]> childLink(api->ftpServerGetLocalLink(childFolder.get()));
    ASSERT_NE(parentLink, nullptr);
    ASSERT_NE(childLink, nullptr);

    const std::string childUrl = childLink.get();
    const std::string baseUrl = ftpBaseUrl(childUrl);
    const std::string childToken = linkToken(childUrl);
    const std::string childHandle = base64Handle(childFolder.get());
    ASSERT_FALSE(baseUrl.empty());
    ASSERT_FALSE(childToken.empty());
    ASSERT_FALSE(childHandle.empty());

    const FtpExchange childListing = FtpTestClient::list(childUrl + "/");
    ASSERT_EQ(CURLE_OK, childListing.curlCode)
        << "Listing the child folder failed: " << curl_easy_strerror(childListing.curlCode) << "\n"
        << childListing.controlLog;
    EXPECT_NE(childListing.body.find(childFileName), std::string::npos)
        << "Child listing is missing its own file:\n"
        << childListing.body;
    EXPECT_EQ(childListing.body.find(parentFileName), std::string::npos)
        << "Child listing leaked the parent file name:\n"
        << childListing.body;

    const FtpExchange cdUpAttempt =
        FtpTestClient::runControlCommands(baseUrl,
                                          {"CWD " + childToken, "CWD " + childHandle, "CDUP"});
    EXPECT_NE(cdUpAttempt.controlLog.find("550 Path not allowed"), std::string::npos)
        << "CDUP into the parent was accepted with the child token. Control log:\n"
        << cdUpAttempt.controlLog;

    EXPECT_NE(CURLE_OK, ftpAccess(linkWithoutToken(parentLink.get()), CURLFTPMETHOD_NOCWD));
}

/**
 * A per-link token authorises the whole served subtree, not only the served handle itself.
 * Listing and CDUP inside descendants must stay consistent with RETR and CWD, which already
 * validate the token against the served root.
 */
TEST_F(SdkFtpServerTest, LocalLinkTokenAllowsSubtreeListingAndCdup)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string rootName = "ftp_subtree_root";
    const std::string subName = "nested";
    const std::string innerName = "inner";
    const std::string fileName = "nested_file.txt";
    const std::string fileContent = "ftp subtree listing";

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, rootName);
    ASSERT_NE(servedFolder, nullptr);

    std::unique_ptr<MegaNode> subFolder = createFolder(0, subName, servedFolder.get());
    ASSERT_NE(subFolder, nullptr);

    std::unique_ptr<MegaNode> innerFolder = createFolder(0, innerName, subFolder.get());
    ASSERT_NE(innerFolder, nullptr);

    std::unique_ptr<MegaNode> nestedFile = uploadFile(0, fileName, fileContent, subFolder.get());
    ASSERT_NE(nestedFile, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(servedFolder.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    const std::string baseUrl = ftpBaseUrl(url);
    const std::string token = linkToken(url);
    const std::string handle = base64Handle(servedFolder.get());
    const std::string servedRootPath = "/" + token + "/" + handle + "/" + rootName;
    const std::string subDirPath = servedRootPath + "/" + subName;
    const std::string innerDirPath = subDirPath + "/" + innerName;
    const std::string filePath = subDirPath + "/" + fileName;
    ASSERT_FALSE(baseUrl.empty());
    ASSERT_FALSE(token.empty());
    ASSERT_FALSE(handle.empty());

    const FtpExchange pathListing = FtpTestClient::customList(baseUrl, "LIST " + subDirPath);
    ASSERT_EQ(CURLE_OK, pathListing.curlCode)
        << "Listing the nested folder by path failed: " << curl_easy_strerror(pathListing.curlCode)
        << "\n"
        << pathListing.controlLog;
    EXPECT_NE(pathListing.body.find(fileName), std::string::npos)
        << "Path LIST missed the nested file:\n"
        << pathListing.body;

    const FtpExchange cwdListing = FtpTestClient::listAfterCommands(baseUrl, {"CWD " + subDirPath});
    ASSERT_EQ(CURLE_OK, cwdListing.curlCode)
        << "Bare LIST after CWD into the nested folder failed: "
        << curl_easy_strerror(cwdListing.curlCode) << "\n"
        << cwdListing.controlLog;
    EXPECT_NE(cwdListing.body.find(fileName), std::string::npos)
        << "Bare LIST missed the nested file:\n"
        << cwdListing.body;

    const FtpExchange cdUpWithinSubtree =
        FtpTestClient::runControlCommands(baseUrl, {"CWD " + innerDirPath, "CDUP"});
    EXPECT_NE(cdUpWithinSubtree.controlLog.find("250"), std::string::npos)
        << "CDUP within the served subtree was refused. Control log:\n"
        << cdUpWithinSubtree.controlLog;

    const FtpExchange fileSize = FtpTestClient::runControlCommands(baseUrl, {"*SIZE " + filePath});
    ASSERT_EQ(CURLE_OK, fileSize.curlCode)
        << "SIZE on a nested file failed: " << curl_easy_strerror(fileSize.curlCode) << "\n"
        << fileSize.controlLog;
    EXPECT_NE(fileSize.controlLog.find("213 "), std::string::npos)
        << "SIZE did not resolve the nested file. Control log:\n"
        << fileSize.controlLog;
}

/**
 * Serving a folder and one of its own subfolders separately must not break the outer link.
 *
 * Each served folder mints a token of its own, so for a node inside the inner folder the nearest
 * served ancestor is the inner folder rather than the outer one. A session holding the outer
 * token is legitimately authorised for the whole outer subtree, inner folder included, and must
 * still be served there. The inner token must stay confined to the inner folder, so the wider
 * walk this needs does not hand out anything above the folder a session actually holds.
 */
TEST_F(SdkFtpServerTest, NestedServedFoldersHonourOuterToken)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string outerName = "ftp_outer_served";
    const std::string innerName = "ftp_inner_served";
    const std::string innerFileName = "inner_file.txt";
    const std::string outerFileName = "outer_file.txt";

    std::unique_ptr<MegaNode> outerFolder = createFolder(0, outerName);
    ASSERT_NE(outerFolder, nullptr);

    std::unique_ptr<MegaNode> innerFolder = createFolder(0, innerName, outerFolder.get());
    ASSERT_NE(innerFolder, nullptr);

    std::unique_ptr<MegaNode> innerFile =
        uploadFile(0, innerFileName, "nested content", innerFolder.get());
    ASSERT_NE(innerFile, nullptr);

    std::unique_ptr<MegaNode> outerFile =
        uploadFile(0, outerFileName, "outer content", outerFolder.get());
    ASSERT_NE(outerFile, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    // Serve both folders, the way two successive mega-ftp invocations would.
    std::unique_ptr<char[]> outerLink(api->ftpServerGetLocalLink(outerFolder.get()));
    ASSERT_NE(outerLink, nullptr);
    std::unique_ptr<char[]> innerLink(api->ftpServerGetLocalLink(innerFolder.get()));
    ASSERT_NE(innerLink, nullptr);

    const std::string baseUrl = ftpBaseUrl(outerLink.get());
    const std::string outerToken = linkToken(outerLink.get());
    const std::string innerToken = linkToken(innerLink.get());
    ASSERT_FALSE(baseUrl.empty());
    ASSERT_FALSE(outerToken.empty());
    ASSERT_FALSE(innerToken.empty());
    ASSERT_NE(outerToken, innerToken);

    const std::string outerHandle = base64Handle(outerFolder.get());
    const std::string innerHandle = base64Handle(innerFolder.get());
    const std::string outerRootPath = "/" + outerToken + "/" + outerHandle + "/" + outerName;
    const std::string innerViaOuter = outerRootPath + "/" + innerName;
    const std::string innerRootPath = "/" + innerToken + "/" + innerHandle + "/" + innerName;

    // The inner folder, reached through the outer link. This is the case the nearest ancestor
    // walk got wrong: the inner folder is served under a token this session does not hold.
    {
        const FtpExchange listing = FtpTestClient::customList(baseUrl, "LIST " + innerViaOuter);
        ASSERT_EQ(CURLE_OK, listing.curlCode)
            << "Listing the inner served folder with the outer token failed: "
            << curl_easy_strerror(listing.curlCode) << "\n"
            << listing.controlLog;
        EXPECT_NE(listing.body.find(innerFileName), std::string::npos)
            << "Listing the inner served folder with the outer token missed its file:\n"
            << listing.body;
    }

    // The same through CWD and a bare LIST, which authorises cwd rather than a resolved path.
    {
        const FtpExchange cwdListing =
            FtpTestClient::listAfterCommands(baseUrl, {"CWD " + innerViaOuter});
        ASSERT_EQ(CURLE_OK, cwdListing.curlCode)
            << "Bare LIST inside the inner served folder with the outer token failed: "
            << curl_easy_strerror(cwdListing.curlCode) << "\n"
            << cwdListing.controlLog;
        EXPECT_NE(cwdListing.body.find(innerFileName), std::string::npos)
            << "Bare LIST inside the inner served folder missed its file:\n"
            << cwdListing.body;
    }

    // The inner link keeps working on its own token.
    {
        const FtpExchange listing = FtpTestClient::customList(baseUrl, "LIST " + innerRootPath);
        ASSERT_EQ(CURLE_OK, listing.curlCode)
            << "Listing the inner served folder with its own token failed: "
            << curl_easy_strerror(listing.curlCode) << "\n"
            << listing.controlLog;
        EXPECT_NE(listing.body.find(innerFileName), std::string::npos)
            << "Listing the inner served folder with its own token missed its file:\n"
            << listing.body;
    }

    // The inner token must not reach the outer folder, by path or by walking up out of the
    // subtree it was issued for.
    {
        const std::string outerViaInner = "/" + innerToken + "/" + outerHandle + "/" + outerName;
        const FtpExchange listing = FtpTestClient::customList(baseUrl, "LIST " + outerViaInner);
        EXPECT_EQ(listing.body.find(outerFileName), std::string::npos)
            << "The inner token listed the outer folder's own content:\n"
            << listing.body;

        const FtpExchange cdUp =
            FtpTestClient::runControlCommands(baseUrl, {"CWD " + innerRootPath, "CDUP"});
        EXPECT_NE(cdUp.controlLog.find("550 Path not allowed"), std::string::npos)
            << "The inner token walked up into the outer served folder. Control log:\n"
            << cdUp.controlLog;
    }
}

/**
 * In TCP_SERVER_ALLOW_ALL mode per-link token validation is disabled. A URL without the token
 * segment must still reach the node when the handle and name are known.
 */
TEST_F(SdkFtpServerTest, LocalLinkAllowAllBypassesToken)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "ftp allow all token bypass";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_ftp_allow_all.txt", content);
    ASSERT_NE(node, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    api->ftpServerSetRestrictedMode(MegaApi::TCP_SERVER_ALLOW_ALL);
    EXPECT_EQ(MegaApi::TCP_SERVER_ALLOW_ALL, api->ftpServerGetRestrictedMode());

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    const std::string noTokenUrl = linkWithoutToken(url);
    ASSERT_NE(url, noTokenUrl);

    const std::vector<std::pair<std::string, long>> methods{
        {"MULTICWD", CURLFTPMETHOD_MULTICWD},
        {"NOCWD", CURLFTPMETHOD_NOCWD},
        {"SINGLECWD", CURLFTPMETHOD_SINGLECWD},
    };

    for (const auto& [name, method]: methods)
    {
        SCOPED_TRACE(name);
        EXPECT_EQ(CURLE_OK, ftpAccess(noTokenUrl, method));
    }
}

/**
 * At the FTP virtual root the first path segment is read as a node handle or a per-link token and
 * never as a node name, so no folder is reachable by name there whatever its name is.
 *
 * A token is recognised by its length, which a node name of the same length matches. In
 * TCP_SERVER_ALLOW_ALL token validation is disabled by definition, so the server cannot tell the
 * two apart and answers 250 to any segment of that length while staying at the virtual root. That
 * is a reply code only, nothing is entered and nothing extra is served. Validating the token here
 * regardless of the mode would refuse links that outlived a server restart, which is what
 * TCP_SERVER_ALLOW_ALL exists to keep working, so the behaviour is deliberate and pinned here.
 */
TEST_F(SdkFtpServerTest, LocalLinkAllowAllAcceptsTokenLengthCwdAtVirtualRoot)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string tokenLengthName = "MyVacationPhotos2024ab";
    const std::string ordinaryName = "ftp_ordinary_named_folder";
    const std::string insideName = "inside_the_folder.txt";
    ASSERT_EQ(22u, tokenLengthName.size());

    std::unique_ptr<MegaNode> tokenLengthFolder = createFolder(0, tokenLengthName);
    ASSERT_NE(tokenLengthFolder, nullptr);
    ASSERT_NE(uploadFile(0, insideName, "inside", tokenLengthFolder.get()), nullptr);

    std::unique_ptr<MegaNode> ordinaryFolder = createFolder(0, ordinaryName);
    ASSERT_NE(ordinaryFolder, nullptr);
    ASSERT_NE(uploadFile(0, insideName, "inside", ordinaryFolder.get()), nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    api->ftpServerSetRestrictedMode(MegaApi::TCP_SERVER_ALLOW_ALL);
    ASSERT_EQ(MegaApi::TCP_SERVER_ALLOW_ALL, api->ftpServerGetRestrictedMode());

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(tokenLengthFolder.get()));
    ASSERT_NE(link, nullptr);
    const std::string baseUrl = ftpBaseUrl(link.get());
    ASSERT_FALSE(baseUrl.empty());

    // A folder named like anything else is refused outright at the virtual root.
    {
        const FtpExchange cwd = FtpTestClient::runControlCommands(baseUrl, {"CWD " + ordinaryName});
        EXPECT_EQ(CURLE_QUOTE_ERROR, cwd.curlCode)
            << "An ordinary folder name was accepted at the virtual root. Control log:\n"
            << cwd.controlLog;
    }

    // The token length name is accepted, and the session stays where it was: the folder behind
    // that name is not entered and its contents are not listed.
    {
        const FtpExchange listing =
            FtpTestClient::listAfterCommands(baseUrl, {"CWD " + tokenLengthName});
        EXPECT_NE(CURLE_QUOTE_ERROR, listing.curlCode)
            << "A token length name was refused in ALLOW_ALL. Control log:\n"
            << listing.controlLog;
        EXPECT_EQ(listing.body.find(insideName), std::string::npos)
            << "A token length folder name entered the folder at the virtual root:\n"
            << listing.body;
    }

    // With token validation enforced the same name is refused, so the reply above is confined to
    // TCP_SERVER_ALLOW_ALL.
    {
        api->ftpServerSetRestrictedMode(MegaApi::TCP_SERVER_ALLOW_CREATED_LOCAL_LINKS);
        ASSERT_EQ(MegaApi::TCP_SERVER_ALLOW_CREATED_LOCAL_LINKS, api->ftpServerGetRestrictedMode());

        const FtpExchange cwd =
            FtpTestClient::runControlCommands(baseUrl, {"CWD " + tokenLengthName});
        EXPECT_EQ(CURLE_QUOTE_ERROR, cwd.curlCode)
            << "A name that is not an issued token was accepted while tokens are enforced. "
               "Control log:\n"
            << cwd.controlLog;
    }
}

/**
 * In TCP_SERVER_ALLOW_LAST_LOCAL_LINK mode only the last minted link's handle is allowed, but
 * per-link token validation remains enforced.
 */
TEST_F(SdkFtpServerTest, LocalLinkAllowLastRequiresToken)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string contentA = "ftp allow last node A";
    const std::string contentB = "ftp allow last node B";
    std::unique_ptr<MegaNode> nodeA = uploadFile(0, "test_ftp_allow_last_a.txt", contentA);
    std::unique_ptr<MegaNode> nodeB = uploadFile(0, "test_ftp_allow_last_b.txt", contentB);
    ASSERT_NE(nodeA, nullptr);
    ASSERT_NE(nodeB, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> linkA(api->ftpServerGetLocalLink(nodeA.get()));
    std::unique_ptr<char[]> linkB(api->ftpServerGetLocalLink(nodeB.get()));
    ASSERT_NE(linkA, nullptr);
    ASSERT_NE(linkB, nullptr);

    api->ftpServerSetRestrictedMode(MegaApi::TCP_SERVER_ALLOW_LAST_LOCAL_LINK);
    EXPECT_EQ(MegaApi::TCP_SERVER_ALLOW_LAST_LOCAL_LINK, api->ftpServerGetRestrictedMode());

    const std::string urlA = linkA.get();
    const std::string urlB = linkB.get();
    const std::string lastNoTokenUrl = linkWithoutToken(urlB);

    EXPECT_NE(CURLE_OK, ftpAccess(lastNoTokenUrl, CURLFTPMETHOD_NOCWD));
    EXPECT_EQ(CURLE_OK, ftpAccess(urlB, CURLFTPMETHOD_NOCWD));
    EXPECT_NE(CURLE_OK, ftpAccess(urlA, CURLFTPMETHOD_NOCWD));
}

/**
 * Per-link tokens live in the server instance and do not survive a stop/start cycle.
 * MegaApi::ftpServerStart clears the authorised link set whenever the server is restarted.
 * Clients often stop the server during logout before starting it again, but the invalidation
 * is caused by destroying the server, not by logout alone.
 */
TEST_F(SdkFtpServerTest, LocalLinkTokensDoNotSurviveServerRestart)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "ftp server restart token test";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_ftp_restart_token.txt", content);
    ASSERT_NE(node, nullptr);
    const MegaHandle nodeHandle = node->getHandle();

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    const int port = api->ftpServerIsRunning();
    ASSERT_GT(port, 0);
    EXPECT_EQ(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));

    // Restart alone invalidates the previous token. Logout is not required for this.
    api->ftpServerStop();
    ASSERT_TRUE(api->ftpServerStart(true, port));
    EXPECT_NE(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));

    std::unique_ptr<char[]> session(api->dumpSession());
    ASSERT_NE(session, nullptr);

    locallogout(0);
    api->ftpServerStop();

    resumeSession(session.get(), 0);
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));

    ASSERT_TRUE(api->ftpServerStart(true, port));
    EXPECT_NE(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));

    std::unique_ptr<MegaNode> nodeAgain(api->getNodeByHandle(nodeHandle));
    ASSERT_NE(nodeAgain, nullptr);
    std::unique_ptr<char[]> freshLink(api->ftpServerGetLocalLink(nodeAgain.get()));
    ASSERT_NE(freshLink, nullptr);
    EXPECT_EQ(CURLE_OK, ftpAccess(freshLink.get(), CURLFTPMETHOD_NOCWD));
}

/**
 * The FTP counterpart of the HTTP restore test. A stored token keeps the URL of a link working
 * across a server restart. The checks on the token itself are shared with the HTTP server, so
 * only one of the refusals is repeated here.
 */
TEST_F(SdkFtpServerTest, LocalLinkRestoredAfterServerRestart)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> nodeA = uploadFile(0, "test_ftp_restore_a.txt", "ftp restore test");
    ASSERT_NE(nodeA, nullptr);
    std::unique_ptr<MegaNode> nodeB = uploadFile(0, "test_ftp_restore_b.txt", "other node");
    ASSERT_NE(nodeB, nullptr);
    const MegaHandle handleA = nodeA->getHandle();
    const MegaHandle handleB = nodeB->getHandle();

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(nodeA.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    const int port = api->ftpServerIsRunning();
    ASSERT_GT(port, 0);

    std::unique_ptr<char[]> token(api->ftpServerGetLocalLinkToken(handleA));
    ASSERT_NE(token, nullptr);
    EXPECT_EQ(linkToken(url), token.get());
    const std::string tokenA = token.get();

    api->ftpServerStop();
    ASSERT_TRUE(api->ftpServerStart(true, port));
    EXPECT_NE(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));

    EXPECT_EQ(MegaError::API_EARGS, api->ftpServerRestoreLocalLink(handleA, "short"));
    ASSERT_EQ(MegaError::API_OK, api->ftpServerRestoreLocalLink(handleA, tokenA.c_str()));
    EXPECT_EQ(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));
    std::unique_ptr<char[]> linkAgain(api->ftpServerGetLocalLink(nodeA.get()));
    ASSERT_NE(linkAgain, nullptr);
    EXPECT_EQ(url, linkAgain.get());

    EXPECT_EQ(MegaError::API_EEXIST, api->ftpServerRestoreLocalLink(handleB, tokenA.c_str()));

    api->ftpServerRemoveAllowedNode(handleA);
    EXPECT_NE(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));

    api->ftpServerStop();
    EXPECT_EQ(MegaError::API_EACCESS, api->ftpServerRestoreLocalLink(handleA, tokenA.c_str()));
}

bool isFtpAllowedNode(MegaApi* api, MegaHandle nodeHandle)
{
    std::unique_ptr<MegaNodeList> nodes(api->ftpServerGetAllowedNodes());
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
 * A local FTP link can be revoked for a single node.
 *
 * ftpServerRemoveAllowedNode() drops the node from the served set and revokes the tokens minted
 * for it, without touching the links of any other node. Revoking a node and then generating a new
 * link for it must not resurrect the old link, because the old token is gone for good.
 */
TEST_F(SdkFtpServerTest, LocalLinkRevokedPerNode)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string revokedContent = "revoked ftp node content";
    const std::string keptContent = "kept ftp node content";

    std::unique_ptr<MegaNode> revokedNode = uploadFile(0, "test_ftp_revoked.txt", revokedContent);
    ASSERT_NE(revokedNode, nullptr);
    std::unique_ptr<MegaNode> keptNode = uploadFile(0, "test_ftp_kept.txt", keptContent);
    ASSERT_NE(keptNode, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> revokedLink(api->ftpServerGetLocalLink(revokedNode.get()));
    ASSERT_NE(revokedLink, nullptr);
    const std::string revokedUrl = revokedLink.get();

    std::unique_ptr<char[]> keptLink(api->ftpServerGetLocalLink(keptNode.get()));
    ASSERT_NE(keptLink, nullptr);
    const std::string keptUrl = keptLink.get();

    EXPECT_EQ(CURLE_OK, ftpAccess(revokedUrl, CURLFTPMETHOD_NOCWD));
    EXPECT_EQ(CURLE_OK, ftpAccess(keptUrl, CURLFTPMETHOD_NOCWD));
    EXPECT_TRUE(isFtpAllowedNode(api, revokedNode->getHandle()));
    EXPECT_TRUE(isFtpAllowedNode(api, keptNode->getHandle()));

    api->ftpServerRemoveAllowedNode(revokedNode->getHandle());

    EXPECT_NE(CURLE_OK, ftpAccess(revokedUrl, CURLFTPMETHOD_NOCWD));
    EXPECT_FALSE(isFtpAllowedNode(api, revokedNode->getHandle()));
    EXPECT_TRUE(isFtpAllowedNode(api, keptNode->getHandle()));
    EXPECT_EQ(CURLE_OK, ftpAccess(keptUrl, CURLFTPMETHOD_NOCWD));

    // Serving the node again mints a fresh token. The revoked one stays refused, so the revocation
    // released the token and not only the authorised handle.
    std::unique_ptr<char[]> reissuedLink(api->ftpServerGetLocalLink(revokedNode.get()));
    ASSERT_NE(reissuedLink, nullptr);
    const std::string reissuedUrl = reissuedLink.get();
    ASSERT_NE(revokedUrl, reissuedUrl);

    EXPECT_EQ(CURLE_OK, ftpAccess(reissuedUrl, CURLFTPMETHOD_NOCWD));
    EXPECT_NE(CURLE_OK, ftpAccess(revokedUrl, CURLFTPMETHOD_NOCWD));
    EXPECT_TRUE(isFtpAllowedNode(api, revokedNode->getHandle()));
}

/**
 * Logging out must drop every local link the server issued, even when the server itself keeps
 * running across the logout.
 *
 * The server is deliberately left running here, unlike LocalLinkTokensDoNotSurviveServerRestart,
 * so that the only thing which can revoke the link is the logout itself.
 */
TEST_F(SdkFtpServerTest, LocalLinkTokensDoNotSurviveLogout)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "ftp server logout token test";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_ftp_logout_token.txt", content);
    ASSERT_NE(node, nullptr);
    const MegaHandle nodeHandle = node->getHandle();

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    EXPECT_EQ(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));
    EXPECT_TRUE(isFtpAllowedNode(api, nodeHandle));

    std::unique_ptr<char[]> token(api->ftpServerGetLocalLinkToken(nodeHandle));
    ASSERT_NE(token, nullptr);

    std::unique_ptr<char[]> session(api->dumpSession());
    ASSERT_NE(session, nullptr);

    // Neither the served set nor an FTP refusal can tell here whether the logout dropped the
    // link, because a logged out client resolves no node. The token is looked up by handle alone,
    // so it can. It has to be checked now: resuming the session logs in, and that clears the links
    // on its own.
    locallogout(0);
    std::unique_ptr<char[]> tokenAfterLogout(api->ftpServerGetLocalLinkToken(nodeHandle));
    EXPECT_EQ(tokenAfterLogout, nullptr) << "The local link outlived the logout";
    EXPECT_FALSE(isFtpAllowedNode(api, nodeHandle));
    EXPECT_NE(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));

    resumeSession(session.get(), 0);
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));

    // The node resolves again, yet the link handed out before the logout stays dead.
    EXPECT_FALSE(isFtpAllowedNode(api, nodeHandle));
    EXPECT_NE(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));

    std::unique_ptr<MegaNode> nodeAgain(api->getNodeByHandle(nodeHandle));
    ASSERT_NE(nodeAgain, nullptr);
    std::unique_ptr<char[]> freshLink(api->ftpServerGetLocalLink(nodeAgain.get()));
    ASSERT_NE(freshLink, nullptr);
    ASSERT_NE(url, std::string(freshLink.get()));
    EXPECT_EQ(CURLE_OK, ftpAccess(freshLink.get(), CURLFTPMETHOD_NOCWD));
}

/**
 * Logging in must drop every local link the server issued, the same way an explicit logout does.
 *
 * A login ends the previous session on its own, without the application asking for a logout and
 * without a logout result being produced, so the clearing cannot hang off that result alone. The
 * session is resumed here with no logout in front of it, so the login is the only thing that can
 * revoke the link.
 */
TEST_F(SdkFtpServerTest, LocalLinkTokensDoNotSurviveLogin)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "ftp server login token test";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_ftp_login_token.txt", content);
    ASSERT_NE(node, nullptr);
    const MegaHandle nodeHandle = node->getHandle();

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    EXPECT_EQ(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));
    EXPECT_TRUE(isFtpAllowedNode(api, nodeHandle));

    std::unique_ptr<char[]> session(api->dumpSession());
    ASSERT_NE(session, nullptr);

    // Logging in over the live session, with no logout in between.
    resumeSession(session.get(), 0);
    ASSERT_NO_FATAL_FAILURE(fetchnodes(0, maxTimeout));

    // The account is the same one, so the node still resolves and the served set is the direct
    // observable: an FTP refusal on its own would not say whether the authorisation was dropped.
    std::unique_ptr<MegaNode> nodeAgain(api->getNodeByHandle(nodeHandle));
    ASSERT_NE(nodeAgain, nullptr);
    EXPECT_FALSE(isFtpAllowedNode(api, nodeHandle));
    EXPECT_NE(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD));

    std::unique_ptr<char[]> freshLink(api->ftpServerGetLocalLink(nodeAgain.get()));
    ASSERT_NE(freshLink, nullptr);
    ASSERT_NE(url, std::string(freshLink.get()));
    EXPECT_EQ(CURLE_OK, ftpAccess(freshLink.get(), CURLFTPMETHOD_NOCWD));
}

/**
 * FTP streaming transfer callbacks must not expose the per-link token through getPath().
 *
 * The token is identified by comparing against the one the session validated. A node name is not
 * distinguishable from a token by its shape, so anything that only looks like one has to survive
 * in the path the listener sees, wherever in the path it sits.
 */
TEST(FtpTransferPathUtilsTest, pathForTransferListenerStripsToken)
{
    const std::string token = "AaBbCcDdEeFfGgHhIiJjKk";
    // A minted per-link token is 16 random bytes in unpadded MEGA base64, which is always 22
    // characters. splitFtpLinkTokenPath() accepts only that length as a token prefix.
    ASSERT_EQ(22u, token.size());
    const std::string handle = "12345678";
    const std::string name = "file.txt";
    const std::string pathWithToken = "/" + token + "/" + handle + "/" + name;

    EXPECT_EQ("/" + handle + "/" + name,
              MegaTCPServer::pathForTransferListener(pathWithToken, token));

    const std::string legacyPath = "/" + handle + "/" + name;
    EXPECT_EQ(legacyPath, MegaTCPServer::pathForTransferListener(legacyPath, token));

    const std::string relativeWithToken = token + "/" + handle + "/" + name;
    EXPECT_EQ("/" + handle + "/" + name,
              MegaTCPServer::pathForTransferListener(relativeWithToken, token));

    // Typical MULTICWD RETR: the client CWDs into the token and handle, then requests a bare
    // filename. It must not be mistaken for a token prefix.
    EXPECT_EQ("movie.mp4", MegaTCPServer::pathForTransferListener("movie.mp4", token));

    // An eight-character filename matches the handle length and must still survive intact.
    EXPECT_EQ("file.txt", MegaTCPServer::pathForTransferListener("file.txt", token));

    // A single-segment RETR name whose length matches a per-link token must not be stripped.
    const std::string tokenLengthName = "AaBbCcDdEeFfGgHhIiJjKk";
    ASSERT_EQ(22u, tokenLengthName.size());
    EXPECT_EQ(tokenLengthName, MegaTCPServer::pathForTransferListener(tokenLengthName, token));

    // A relative path under the current handle must not have its first segment stripped as a token.
    EXPECT_EQ("sub/file.mp4", MegaTCPServer::pathForTransferListener("sub/file.mp4", token));

    // A real folder whose name is as long as a token, in a relative path. Its length matches, but
    // it is not the token the session validated, so the folder must stay in the reported path.
    const std::string folderLikeToken = "MyVacationPhotos2024ab";
    ASSERT_EQ(token.size(), folderLikeToken.size());
    ASSERT_NE(token, folderLikeToken);
    EXPECT_EQ(folderLikeToken + "/x.jpg",
              MegaTCPServer::pathForTransferListener(folderLikeToken + "/x.jpg", token));

    // The same folder at the head of an absolute path, and followed by a name the length of a
    // handle, which is the shape a purely structural check would still get wrong.
    EXPECT_EQ("/" + folderLikeToken + "/x.jpg",
              MegaTCPServer::pathForTransferListener("/" + folderLikeToken + "/x.jpg", token));
    EXPECT_EQ(folderLikeToken + "/file.txt",
              MegaTCPServer::pathForTransferListener(folderLikeToken + "/file.txt", token));

    // A session that never adopted a token has nothing to strip, so a genuine token shaped
    // segment stays put rather than being guessed at.
    EXPECT_EQ(pathWithToken, MegaTCPServer::pathForTransferListener(pathWithToken, ""));

    // A token belonging to some other session must not be stripped either.
    const std::string otherToken = "ZzYyXxWwVvUuTtSsRrQqPp";
    ASSERT_EQ(token.size(), otherToken.size());
    EXPECT_EQ(pathWithToken, MegaTCPServer::pathForTransferListener(pathWithToken, otherToken));

    // The token on its own carries no node, so the listener is given an empty path.
    EXPECT_EQ(std::string(), MegaTCPServer::pathForTransferListener("/" + token, token));
}

/**
 * The FTP command log must not carry the per-link token. A client at the virtual root may name it
 * without the leading slash, in any command that takes a path, and the server resolves that path
 * from "/" all the same.
 */
TEST(FtpLogRedactionTest, redactedPetitionHidesTokenInRelativePaths)
{
    const std::string token = "AaBbCcDdEeFfGgHhIiJjKk";
    ASSERT_EQ(22u, token.size());
    const std::string handle = "12345678";
    const std::string tokenPath = token + "/" + handle;
    const std::string redacted = "[redacted]";

    // Relative paths at the virtual root, in the commands that resolve one.
    EXPECT_EQ("CWD " + redacted + "/" + handle,
              MegaFTPServer::redactedPetition("CWD " + tokenPath + "\r\n", true));
    EXPECT_EQ("RETR " + redacted + "/" + handle + "/file.txt",
              MegaFTPServer::redactedPetition("RETR " + tokenPath + "/file.txt\r\n", true));
    EXPECT_EQ("LIST " + redacted + "/" + handle,
              MegaFTPServer::redactedPetition("LIST " + tokenPath + "\r\n", true));
    EXPECT_EQ("SIZE " + redacted + "/" + handle + "/file.txt",
              MegaFTPServer::redactedPetition("SIZE " + tokenPath + "/file.txt\r\n", true));
    EXPECT_EQ("LIST " + redacted, MegaFTPServer::redactedPetition("LIST " + token + "\r\n", true));
    EXPECT_EQ("CWD " + redacted, MegaFTPServer::redactedPetition("CWD " + token + "\r\n", true));

    // The same paths given absolute, wherever the client is.
    EXPECT_EQ("RETR /" + redacted + "/" + handle + "/file.txt",
              MegaFTPServer::redactedPetition("RETR /" + tokenPath + "/file.txt\r\n", false));
    EXPECT_EQ("CWD /" + redacted + "/" + handle,
              MegaFTPServer::redactedPetition("CWD /" + tokenPath + "\r\n", true));

    // A handle at the virtual root stays readable, and so do commands that carry no path.
    EXPECT_EQ("CWD " + handle, MegaFTPServer::redactedPetition("CWD " + handle + "\r\n", true));
    EXPECT_EQ("RETR " + handle + "/file.txt",
              MegaFTPServer::redactedPetition("RETR " + handle + "/file.txt\r\n", true));
    EXPECT_EQ("TYPE I", MegaFTPServer::redactedPetition("TYPE I\r\n", true));

    // Below the virtual root a relative path starts with a node name, so a folder named like a
    // token stays readable.
    EXPECT_EQ("RETR " + tokenPath + "/file.txt",
              MegaFTPServer::redactedPetition("RETR " + tokenPath + "/file.txt\r\n", false));

    EXPECT_EQ("PASS " + redacted, MegaFTPServer::redactedPetition("PASS secret\r\n", false));

    // The key of a node named by its handle is hidden in any segment of any path.
    const std::string key = std::string(43, 'B');
    EXPECT_EQ("RETR folder/" + handle + "!" + redacted + "/file.txt",
              MegaFTPServer::redactedPetition("RETR folder/" + handle + "!" + key + "/file.txt\r\n",
                                              false));
    EXPECT_EQ(
        "RETR /" + redacted + "/" + handle + "!" + redacted + "/file.txt",
        MegaFTPServer::redactedPetition("RETR /" + tokenPath + "!" + key + "/file.txt\r\n", false));
}

/**
 * The FTP log does not carry the per-link token, also when a command moves the session off the
 * virtual root, when a path relative to a handle directory names it, or when the reply repeats the
 * path the command named. The client still gets its paths back, only the log leaves the token out.
 */
TEST_F(SdkFtpServerTest, LocalLinkTokenIsNotLoggedByCommandsAndReplies)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> folder = createFolder(0, "ftp_log_folder");
    ASSERT_NE(folder, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(folder.get()));
    ASSERT_NE(link, nullptr);
    const std::string token = linkToken(link.get());
    ASSERT_FALSE(token.empty());
    const std::string handle = base64Handle(folder.get());
    const std::string folderPath = "/" + token + "/" + handle + "/" + folder->getName();

    FtpExchange exchange;
    gFtpLogCapture.start();
    {
        auto stopCapture = makeScopedDestructor(
            []()
            {
                gFtpLogCapture.stop();
            });

        exchange = FtpTestClient::rawControlCommands(ftpBaseUrl(link.get()),
                                                     {"CWD " + token + "/" + handle + "\r\n",
                                                      "PASV\r\n",
                                                      "STOR " + folderPath + "/upload.txt\r\n",
                                                      "MKD " + folderPath + "/created\r\n",
                                                      // Relative to the handle directory, where
                                                      // a path starts with a node name.
                                                      "SIZE " + token + "/" + handle + "\r\n"});
    }

    ASSERT_EQ(CURLE_OK, exchange.curlCode) << exchange.controlLog;
    ASSERT_EQ(5u, exchange.replies.size()) << exchange.controlLog;
    EXPECT_EQ(0u, exchange.replies[0].rfind("250", 0)) << exchange.controlLog;
    EXPECT_EQ(0u, exchange.replies[2].rfind("150", 0)) << exchange.controlLog;
    EXPECT_EQ(0u, exchange.replies[3].rfind("257", 0)) << exchange.controlLog;
    EXPECT_NE(exchange.replies[2].find(token), std::string::npos)
        << "The STOR reply no longer repeats the path, so it proves nothing about the log";
    EXPECT_NE(exchange.replies[3].find(token), std::string::npos)
        << "The MKD reply no longer repeats the path, so it proves nothing about the log";

    for (const auto& message: gFtpLogCapture.messagesContaining(token))
    {
        ADD_FAILURE() << "Per-link token logged: " << message;
    }
}

/**
 * A failed path lookup at the virtual root must not overwrite the session token. Otherwise a bare
 * filename longer than eight characters is mistaken for a token prefix, the command is rejected,
 * and every later command on the connection fails until the client enters the token directory
 * again.
 */
TEST_F(SdkFtpServerTest, LocalLinkTokenSurvivesFailedVirtualRootPath)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const std::string content = "ftp token survives bad retr";
    std::unique_ptr<MegaNode> node = uploadFile(0, "test_ftp_bad_retr.txt", content);
    ASSERT_NE(node, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();
    const std::string baseUrl = ftpBaseUrl(url);
    const std::string token = linkToken(url);
    const std::string handle = base64Handle(node.get());
    ASSERT_FALSE(baseUrl.empty());
    ASSERT_FALSE(token.empty());
    ASSERT_FALSE(handle.empty());

    const FtpExchange exchange =
        FtpTestClient::runControlCommands(baseUrl,
                                          {"CWD " + token, "*SIZE movie.mp4", "CWD " + handle});
    EXPECT_EQ(CURLE_OK, exchange.curlCode)
        << "Control sequence failed: " << curl_easy_strerror(exchange.curlCode) << "\n"
        << exchange.controlLog;
    EXPECT_NE(exchange.controlLog.find("550 Not Found"), std::string::npos)
        << "The bogus SIZE was not rejected. Control log:\n"
        << exchange.controlLog;
    EXPECT_NE(exchange.controlLog.find("250 Directory successfully changed"), std::string::npos)
        << "CWD into the handle failed after a rejected SIZE. Control log:\n"
        << exchange.controlLog;

    EXPECT_EQ(CURLE_OK, ftpAccess(url, CURLFTPMETHOD_NOCWD))
        << "Download through the link failed after the rejected SIZE";
}

/**
 * Link enumeration and repeat generation must reuse the live credential for each node, not mint a
 * fresh token on every call.
 */
TEST_F(SdkFtpServerTest, LocalLinkEnumerationReusesCredential)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> node = uploadFile(0, "test_ftp_enum_6401.txt", "ftp enum test");
    ASSERT_NE(node, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> directLink(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(directLink, nullptr);
    const std::string directUrl(directLink.get());
    const std::string directToken = linkToken(directUrl);
    ASSERT_FALSE(directToken.empty());

    std::unique_ptr<MegaStringList> enumeratedOnce(api->ftpServerGetLinks());
    ASSERT_NE(enumeratedOnce, nullptr);
    ASSERT_EQ(1, enumeratedOnce->size());
    EXPECT_EQ(directUrl, enumeratedOnce->get(0));
    EXPECT_EQ(directToken, linkToken(enumeratedOnce->get(0)));

    std::unique_ptr<MegaStringList> enumeratedTwice(api->ftpServerGetLinks());
    ASSERT_NE(enumeratedTwice, nullptr);
    ASSERT_EQ(1, enumeratedTwice->size());
    EXPECT_EQ(directUrl, enumeratedTwice->get(0));

    std::unique_ptr<char[]> directAgain(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(directAgain, nullptr);
    EXPECT_EQ(directUrl, directAgain.get());
    EXPECT_EQ(directToken, linkToken(directAgain.get()));
}

/**
 * The FTP server must never list the account root.
 *
 * The per-link token is the leading path segment, so a path holding only the token addresses the
 * virtual root, where a listing may show the allowed handles and nothing else. Resolving it to the
 * account root node instead handed the whole root listing to any client, either by asking for
 * "LIST /" outright, with no token at all, or by changing into the token directory and listing the
 * working directory.
 */
TEST_F(SdkFtpServerTest, LocalLinkRootNeverListed)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    // Sibling at the Cloud Drive root. No local link is created for it, so it must never show up.
    const std::string outsideName = "outside_root_listing.txt";
    std::unique_ptr<MegaNode> outsideNode = uploadFile(0, outsideName, "outside secret");
    ASSERT_NE(outsideNode, nullptr);

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_root_listing");
    ASSERT_NE(servedFolder, nullptr);

    const std::string insideName = "inside.txt";
    std::unique_ptr<MegaNode> insideNode =
        uploadFile(0, insideName, "inside allowed", servedFolder.get());
    ASSERT_NE(insideNode, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    // Generating a local link is what allows the served folder handle over FTP.
    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(servedFolder.get()));
    ASSERT_NE(link, nullptr);
    const std::string baseUrl = ftpBaseUrl(link.get());
    ASSERT_FALSE(baseUrl.empty());
    const std::string token = linkToken(link.get());
    ASSERT_FALSE(token.empty());

    // "LIST /" asks for the account root outright, without presenting a token.
    {
        const FtpExchange listing = FtpTestClient::customList(baseUrl, "LIST /");
        EXPECT_TRUE(listing.body.empty()) << "LIST / must not return a directory listing:\n"
                                          << listing.body << "\nControl log:\n"
                                          << listing.controlLog;
        EXPECT_EQ(listing.body.find(outsideName), std::string::npos)
            << "LIST / leaked the account root listing:\n"
            << listing.body << "\nControl log:\n"
            << listing.controlLog;
        EXPECT_EQ(listing.body.find(insideName), std::string::npos)
            << "LIST / leaked content from inside the served folder:\n"
            << listing.body << "\nControl log:\n"
            << listing.controlLog;
        EXPECT_NE(listing.controlLog.find("550"), std::string::npos)
            << "LIST / must be rejected. Control log:\n"
            << listing.controlLog;
    }

    // Bare LIST right after login, with no token in the path, shows the virtual root, not the
    // account root. Which handles the virtual root shows is covered by
    // LocalLinkVirtualRootListsOnlyTheSessionLink.
    {
        const FtpExchange listing = FtpTestClient::list(baseUrl);
        ASSERT_EQ(CURLE_OK, listing.curlCode)
            << "Bare LIST failed: " << curl_easy_strerror(listing.curlCode) << "\n"
            << listing.controlLog;
        EXPECT_EQ(listing.body.find(outsideName), std::string::npos)
            << "Bare LIST leaked the account root listing:\n"
            << listing.body;
        EXPECT_EQ(listing.body.find(insideName), std::string::npos)
            << "Bare LIST leaked content from inside the served folder:\n"
            << listing.body;
    }

    // Changing into the token directory must leave the client at the virtual root, not at the
    // account root, so listing the working directory shows the allowed handles and nothing else.
    {
        const FtpExchange listing = FtpTestClient::list(baseUrl + token + "/");
        EXPECT_EQ(listing.body.find(outsideName), std::string::npos)
            << "Listing the token directory leaked the account root listing:\n"
            << listing.body;
        EXPECT_EQ(listing.body.find(insideName), std::string::npos)
            << "Listing the token directory leaked content from inside the served folder:\n"
            << listing.body;
        EXPECT_NE(listing.body.find(base64Handle(servedFolder.get())), std::string::npos)
            << "The allowed handle is missing from the virtual root listing:\n"
            << listing.body;
    }

    // Positive control: the served folder is still browsable through the full link, so the
    // rejections above come from the root check and not from a broken link.
    {
        const FtpExchange listing = FtpTestClient::list(std::string(link.get()) + "/");
        ASSERT_EQ(CURLE_OK, listing.curlCode)
            << "Listing the served folder failed: " << curl_easy_strerror(listing.curlCode) << "\n"
            << listing.controlLog;
        EXPECT_NE(listing.body.find(insideName), std::string::npos)
            << "The served folder listing is missing its own file:\n"
            << listing.body;
    }

    EXPECT_EQ(API_OK, doDeleteNode(0, servedFolder.get()));
    EXPECT_EQ(API_OK, doDeleteNode(0, outsideNode.get()));
}

/**
 * The virtual root is reached without a token, so it must not tell a client which nodes are being
 * served. It lists only the handle of the token the session changed into, and nothing before that.
 * With TCP_SERVER_ALLOW_ALL, where tokens are not used, it keeps listing every allowed handle.
 */
TEST_F(SdkFtpServerTest, LocalLinkVirtualRootListsOnlyTheSessionLink)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> folderA = createFolder(0, "virtual_root_a");
    ASSERT_NE(folderA, nullptr);
    std::unique_ptr<MegaNode> folderB = createFolder(0, "virtual_root_b");
    ASSERT_NE(folderB, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> linkA(api->ftpServerGetLocalLink(folderA.get()));
    ASSERT_NE(linkA, nullptr);
    std::unique_ptr<char[]> linkB(api->ftpServerGetLocalLink(folderB.get()));
    ASSERT_NE(linkB, nullptr);
    const std::string baseUrl = ftpBaseUrl(linkA.get());
    ASSERT_FALSE(baseUrl.empty());
    const std::string tokenA = linkToken(linkA.get());
    const std::string tokenB = linkToken(linkB.get());
    ASSERT_FALSE(tokenA.empty());
    ASSERT_FALSE(tokenB.empty());

    const std::string handleA = base64Handle(folderA.get());
    const std::string handleB = base64Handle(folderB.get());

    // Without a token the virtual root lists nothing.
    {
        const FtpExchange listing = FtpTestClient::list(baseUrl);
        ASSERT_EQ(CURLE_OK, listing.curlCode)
            << "Bare LIST failed: " << curl_easy_strerror(listing.curlCode) << "\n"
            << listing.controlLog;
        EXPECT_EQ(listing.body.find(handleA), std::string::npos)
            << "Bare LIST revealed a served handle:\n"
            << listing.body;
        EXPECT_EQ(listing.body.find(handleB), std::string::npos)
            << "Bare LIST revealed a served handle:\n"
            << listing.body;
    }

    // Each token directory lists its own handle only.
    {
        const FtpExchange listing = FtpTestClient::list(baseUrl + tokenA + "/");
        ASSERT_EQ(CURLE_OK, listing.curlCode)
            << "LIST in the token directory failed: " << curl_easy_strerror(listing.curlCode)
            << "\n"
            << listing.controlLog;
        EXPECT_NE(listing.body.find(handleA), std::string::npos)
            << "The token directory did not list its own handle:\n"
            << listing.body;
        EXPECT_EQ(listing.body.find(handleB), std::string::npos)
            << "The token directory listed the handle of another link:\n"
            << listing.body;
    }
    {
        const FtpExchange listing = FtpTestClient::list(baseUrl + tokenB + "/");
        ASSERT_EQ(CURLE_OK, listing.curlCode)
            << "LIST in the token directory failed: " << curl_easy_strerror(listing.curlCode)
            << "\n"
            << listing.controlLog;
        EXPECT_NE(listing.body.find(handleB), std::string::npos)
            << "The token directory did not list its own handle:\n"
            << listing.body;
        EXPECT_EQ(listing.body.find(handleA), std::string::npos)
            << "The token directory listed the handle of another link:\n"
            << listing.body;
    }

    // Tokens are not used in TCP_SERVER_ALLOW_ALL, so the virtual root lists every allowed handle.
    api->ftpServerSetRestrictedMode(MegaApi::TCP_SERVER_ALLOW_ALL);
    {
        const FtpExchange listing = FtpTestClient::list(baseUrl);
        ASSERT_EQ(CURLE_OK, listing.curlCode)
            << "Bare LIST failed: " << curl_easy_strerror(listing.curlCode) << "\n"
            << listing.controlLog;
        EXPECT_NE(listing.body.find(handleA), std::string::npos)
            << "An allowed handle is missing in TCP_SERVER_ALLOW_ALL:\n"
            << listing.body;
        EXPECT_NE(listing.body.find(handleB), std::string::npos)
            << "An allowed handle is missing in TCP_SERVER_ALLOW_ALL:\n"
            << listing.body;
    }
    api->ftpServerSetRestrictedMode(MegaApi::TCP_SERVER_ALLOW_CREATED_LOCAL_LINKS);

    EXPECT_EQ(API_OK, doDeleteNode(0, folderA.get()));
    EXPECT_EQ(API_OK, doDeleteNode(0, folderB.get()));
}

/**
 * Test for FTP server using port 0, which also consist of:
 * - start two FTP servers from a thread and no ports conflicting
 * - stop FTP servers from a different thread, to allow TSAN to report any data races
 */
TEST_F(SdkTest, FtpServerCanUsePort0)
{
    CASE_info << "started";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(2, false));

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    ASSERT_TRUE(megaApi[1]->ftpServerStart(true, 0));
    ASSERT_TRUE(megaApi[0]->ftpServerIsRunning());
    ASSERT_TRUE(megaApi[1]->ftpServerIsRunning());

    std::async(std::launch::async,
               [&api = megaApi]()
               {
                   api[0]->ftpServerStop();
                   api[1]->ftpServerStop();
               })
        .get();

    CASE_info << "finished";
}

/**
 * @brief Checks that the FTP server survives connections it cannot set up after accepting them
 *
 * The FTP control server shares the accept path with the HTTP and WebDAV servers, so a
 * connection that fails right after being accepted used to free its context while the libuv
 * close callbacks were still pending. Running this test under ASAN reports that use after free.
 */
TEST_F(SdkTest, FtpServerDropsConnectionsThatCannotBeSetUp)
{
#ifndef MEGASDK_DEBUG_TEST_HOOKS_ENABLED
    GTEST_SKIP() << "Requires MEGASDK_DEBUG_TEST_HOOKS_ENABLED";
#else
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    const int port = megaApi[0]->ftpServerIsRunning();
    ASSERT_GT(port, 0);

    const std::string baseUrl = "ftp://127.0.0.1:" + std::to_string(port) + "/";

    constexpr int failures = 3;
    const ScopedTcpServerAcceptFailure acceptFailure{failures};

    // A dropped connection never reaches the greeting, because the server closes it before
    // it answers anything
    for (int i = 0; i < failures; i++)
    {
        const FtpExchange exchange = FtpTestClient::runControlCommands(baseUrl, {"NOOP"});
        EXPECT_NE(CURLE_OK, exchange.curlCode) << "the server answered a dropped connection";
        EXPECT_EQ(std::string::npos, exchange.controlLog.find("220 "))
            << "the server greeted a dropped connection. Control log:\n"
            << exchange.controlLog;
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
    const FtpExchange served = FtpTestClient::runControlCommands(baseUrl, {"NOOP"});
    EXPECT_NE(std::string::npos, served.controlLog.find("220 "))
        << "the server stopped accepting connections. Control log:\n"
        << served.controlLog;
#endif
}

/**
 * The FTP server must not resolve a path outside the served folder.
 *
 * For an absolute FTP path the server only validates the handle of the first
 * segment (the served folder) and then resolves the remainder with getNodeByPath,
 * which honours "..". An absolute path never triggers the ".." guard (that only
 * fires when the path literally starts with ".."), so a request like
 * "/<servedHandle>/<servedName>/../<outsideName>" used to reach a sibling node
 * outside the served subtree.
 *
 * SIZE and RNFR are single control-channel commands routed through the same
 * getNodeByFtpPath() chokepoint as LIST/NLST/RETR/STOR/DELE/RMD/MKD, so they let
 * us assert the boundary without a data channel and without mutating anything:
 * a resolved node inside the served folder answers 213/350, while one that
 * escapes it must be rejected with 550.
 */
TEST_F(SdkTest, FtpServerRejectsPathTraversalOutsideServedFolder)
{
    CASE_info << "started";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    // Secret sibling at the Cloud Drive root. No local link is created for it, so
    // its handle is never in the served allow-list. It must stay unreachable.
    const std::string outsideName = "outside_secret.txt";
    auto outsideNode = sdk_test::uploadFile(megaApi[0].get(),
                                            sdk_test::LocalTempFile{outsideName, "outside secret"},
                                            rootNode.get(),
                                            outsideName.c_str());
    ASSERT_TRUE(outsideNode);

    const std::string servedName = "served_folder";
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    const std::string insideName = "inside.txt";
    auto insideNode = sdk_test::uploadFile(megaApi[0].get(),
                                           sdk_test::LocalTempFile{insideName, "inside allowed"},
                                           servedNode.get(),
                                           insideName.c_str());
    ASSERT_TRUE(insideNode);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link is what allows the served folder handle over FTP.
    std::unique_ptr<char[]> servedLink{megaApi[0]->ftpServerGetLocalLink(servedNode.get())};
    ASSERT_TRUE(servedLink);
    const std::string baseUrl = ftpBaseUrl(servedLink.get());
    ASSERT_FALSE(baseUrl.empty());

    const std::string token = linkToken(servedLink.get());
    ASSERT_FALSE(token.empty());
    const std::string servedRoot =
        "/" + token + "/" + base64Handle(servedNode.get()) + "/" + servedName;
    const std::string insidePath = servedRoot + "/" + insideName;
    const std::string traversalPath = servedRoot + "/../" + outsideName;

    // Positive control: a legitimate path inside the served folder resolves, so the
    // rejections below are due to the boundary check, not a broken server or link.
    {
        const FtpExchange size =
            FtpTestClient::runControlCommands(baseUrl, {"*SIZE " + insidePath});
        ASSERT_EQ(CURLE_OK, size.curlCode)
            << "SIZE inside failed: " << curl_easy_strerror(size.curlCode) << "\n"
            << size.controlLog;
        EXPECT_NE(size.controlLog.find("213 "), std::string::npos)
            << "SIZE did not resolve a file inside the served folder. Control log:\n"
            << size.controlLog;
    }

    // SIZE on a path that escapes the served folder must be rejected, never leak the size.
    {
        const FtpExchange size =
            FtpTestClient::runControlCommands(baseUrl, {"*SIZE " + traversalPath});
        ASSERT_EQ(CURLE_OK, size.curlCode)
            << "SIZE traversal failed: " << curl_easy_strerror(size.curlCode) << "\n"
            << size.controlLog;
        EXPECT_NE(size.controlLog.find("550"), std::string::npos)
            << "SIZE outside the served folder was not rejected. Control log:\n"
            << size.controlLog;
        EXPECT_EQ(size.controlLog.find("213 "), std::string::npos)
            << "SIZE leaked a node outside the served folder. Control log:\n"
            << size.controlLog;
    }

    // RNFR (rename source lookup) must not select a node outside the served folder.
    {
        const FtpExchange rnfr =
            FtpTestClient::runControlCommands(baseUrl, {"*RNFR " + traversalPath});
        ASSERT_EQ(CURLE_OK, rnfr.curlCode)
            << "RNFR traversal failed: " << curl_easy_strerror(rnfr.curlCode) << "\n"
            << rnfr.controlLog;
        EXPECT_NE(rnfr.controlLog.find("550"), std::string::npos)
            << "RNFR outside the served folder was not rejected. Control log:\n"
            << rnfr.controlLog;
        EXPECT_EQ(rnfr.controlLog.find("350"), std::string::npos)
            << "RNFR selected a node outside the served folder. Control log:\n"
            << rnfr.controlLog;
    }

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));
    EXPECT_EQ(API_OK, doDeleteNode(0, outsideNode.get()));

    CASE_info << "finished";
}

/**
 * STOR and MKD with a bare name must not write outside the served folder.
 *
 * The server must reject the write when cwd is outside every served subtree,
 * while still accepting a legitimate upload made inside the served folder.
 */
TEST_F(SdkTest, FtpServerRejectsWriteToUnservedWorkingDirectory)
{
    CASE_info << "started";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string servedName = "served_folder";
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Only the served folder handle is allowed over FTP; the account root is not.
    std::unique_ptr<char[]> servedLink{megaApi[0]->ftpServerGetLocalLink(servedNode.get())};
    ASSERT_TRUE(servedLink);
    const std::string baseUrl = ftpBaseUrl(servedLink.get());
    ASSERT_FALSE(baseUrl.empty());

    // Test: a bare filename stored while the client is at the FTP root. cwd is
    // the Cloud Drive root, which was never served, so it must be rejected and
    // nothing may be created at the root.
    const std::string outsideUpload = "escaped_upload.txt";
    {
        const FtpExchange stor = FtpTestClient::upload(baseUrl + outsideUpload, "payload");
        EXPECT_NE(stor.controlLog.find("550"), std::string::npos)
            << "STOR of a bare name at the account root was not rejected. Control log:\n"
            << stor.controlLog;
        EXPECT_EQ(stor.controlLog.find("150 Opening data connection for storing"),
                  std::string::npos)
            << "STOR opened a data connection to write outside the served folder. Control log:\n"
            << stor.controlLog;

        auto escaped =
            makeUniqueFrom(megaApi[0]->getChildNode(rootNode.get(), outsideUpload.c_str()));
        EXPECT_FALSE(escaped)
            << "STOR created a file at the Cloud Drive root from a link serving only a subfolder";
    }

    // MKD of a bare name at the FTP root must be rejected too.
    {
        const FtpExchange mkd = FtpTestClient::runControlCommands(baseUrl, {"MKD escaped_folder"});
        EXPECT_NE(mkd.controlLog.find("550"), std::string::npos)
            << "MKD of a bare name at the account root was not rejected. Control log:\n"
            << mkd.controlLog;

        auto escaped = makeUniqueFrom(megaApi[0]->getChildNode(rootNode.get(), "escaped_folder"));
        EXPECT_FALSE(escaped)
            << "MKD created a folder at the Cloud Drive root from a link serving only a subfolder";
    }

    // An upload made inside the served folder must still be
    // accepted, proving the check does not block legitimate writes.
    {
        const std::string servedPath = servedLink.get();
        const FtpExchange stor =
            FtpTestClient::upload(servedPath + "/allowed_upload.txt", "payload");
        EXPECT_NE(stor.controlLog.find("150 Opening data connection for storing"),
                  std::string::npos)
            << "A legitimate STOR inside the served folder was rejected. Control log:\n"
            << stor.controlLog;
    }

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));

    CASE_info << "finished";
}

/**
 * The FTP server must neutralize CR/LF (and other control bytes) in node names
 * before reflecting them into FTP responses. Otherwise a node name
 * carrying "\r\n" injects extra lines: a forged entry on the data channel (LIST /
 * NLST) or a rogue reply on the control channel (PWD).
 *
 * This drives the running server with libcurl and asserts the injected sequences
 * are escaped in place instead of splitting a response into extra lines.
 */
TEST_F(SdkTest, FtpServerSanitizesControlCharactersInResponses)
{
    CASE_info << "started";

    // The CR/LF inside these names is what an attacker would use to inject a
    // second listing entry / control reply. The fix must escape it as %0D%0A.
    const std::string forgedListingLine =
        "-rw-r--r-- 1 1000 1000 9 Jan 01 00:00 FORGED_invoice.pdf";
    const std::string injectedFileName = "list_injection_cafe_é\r\n" + forgedListingLine;
    const std::string injectedPasvReply = "227 Entering Passive Mode (1,2,3,4,5,6)";
    const std::string injectedFolderName = "pwd_injection_cafe_é\r\n" + injectedPasvReply;
    const std::string sanitizedCrlf = "%0D%0A";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string parentName = "ftp_sanitize_" + std::to_string(m_time());
    const MegaHandle parentHandle = createFolder(0, parentName.c_str(), rootNode.get());
    ASSERT_NE(parentHandle, UNDEF);
    auto parentNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(parentHandle));
    ASSERT_TRUE(parentNode);

    const MegaHandle injectedFolderHandle =
        createFolder(0, injectedFolderName.c_str(), parentNode.get());
    ASSERT_NE(injectedFolderHandle, UNDEF);
    auto injectedFolderNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(injectedFolderHandle));
    ASSERT_TRUE(injectedFolderNode);

    // A child of the injected folder lets us reach the PWD sink deterministically:
    // entering the child and issuing CDUP rebuilds cwdpath from the parent node name.
    const MegaHandle childHandle = createFolder(0, "child", injectedFolderNode.get());
    ASSERT_NE(childHandle, UNDEF);
    auto childNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(childHandle));
    ASSERT_TRUE(childNode);

    auto injectedFile =
        sdk_test::uploadFile(megaApi[0].get(),
                             sdk_test::LocalTempFile{"ftp_sanitize_upload.txt", "test"},
                             parentNode.get(),
                             injectedFileName.c_str());
    ASSERT_TRUE(injectedFile);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> parentFtpLink{megaApi[0]->ftpServerGetLocalLink(parentNode.get())};
    ASSERT_TRUE(parentFtpLink);
    std::unique_ptr<char[]> injectedFolderFtpLink{
        megaApi[0]->ftpServerGetLocalLink(injectedFolderNode.get())};
    ASSERT_TRUE(injectedFolderFtpLink);
    const std::string listUrl = std::string{parentFtpLink.get()} + "/";
    const std::string baseUrl = ftpBaseUrl(parentFtpLink.get());
    ASSERT_FALSE(baseUrl.empty());

    // 1. Data channel, LIST: the injected file name must render on a single line.
    {
        const FtpExchange list = FtpTestClient::list(listUrl);
        ASSERT_EQ(CURLE_OK, list.curlCode)
            << "LIST failed: " << curl_easy_strerror(list.curlCode) << "\n"
            << list.controlLog;

        EXPECT_NE(list.body.find("list_injection_cafe_é" + sanitizedCrlf), std::string::npos)
            << "File name CR/LF was not escaped in the LIST output. Body:\n"
            << list.body;
        EXPECT_EQ(list.body.find("\r\n" + forgedListingLine), std::string::npos)
            << "Injected LIST entry appeared as its own line. Body:\n"
            << list.body;
        EXPECT_EQ(list.body.find("\r\n" + injectedPasvReply), std::string::npos)
            << "Injected folder name split the LIST output. Body:\n"
            << list.body;
    }

    // 2. Data channel, NLST: the injected file name must render on a single line.
    {
        const FtpExchange nlst = FtpTestClient::nlst(listUrl);
        ASSERT_EQ(CURLE_OK, nlst.curlCode)
            << "NLST failed: " << curl_easy_strerror(nlst.curlCode) << "\n"
            << nlst.controlLog;

        EXPECT_NE(nlst.body.find(sanitizedCrlf), std::string::npos)
            << "Node name CR/LF was not escaped in the NLST output. Body:\n"
            << nlst.body;
        EXPECT_EQ(nlst.body.find("\r\n" + forgedListingLine), std::string::npos)
            << "Injected NLST entry appeared as its own line. Body:\n"
            << nlst.body;
    }

    // 3. Control channel, PWD: entering the child then CDUP rebuilds cwdpath from
    //    the injected folder name, which PWD reflects into its 257 reply.
    {
        // This is the only reply that carries a path the server builds itself instead of echoing
        // what the client sent, and reaching it means entering the folder from below. A token
        // authorises its own handle alone, so under the default mode that would take naming the
        // folder in a CWD argument, which a CR/LF name cannot survive: it would end the command
        // line. Allowing every node for this block reaches the sink by handle instead. What is
        // under test here is how the reply is escaped, not who may ask for it, and the token
        // rules are covered by tests of their own.
        megaApi[0]->ftpServerSetRestrictedMode(MegaApi::TCP_SERVER_ALLOW_ALL);
        const auto restrictedMode = makeScopedDestructor(
            [&api = megaApi]()
            {
                api[0]->ftpServerSetRestrictedMode(MegaApi::TCP_SERVER_ALLOW_CREATED_LOCAL_LINKS);
            });

        const std::vector<std::string> commands{
            "*CWD /" + base64Handle(childNode.get()),
            "*CDUP",
            "*PWD",
        };
        const FtpExchange pwd = FtpTestClient::runControlCommands(baseUrl, commands);
        ASSERT_EQ(CURLE_OK, pwd.curlCode)
            << "Control commands failed: " << curl_easy_strerror(pwd.curlCode) << "\n"
            << pwd.controlLog;

        EXPECT_NE(pwd.controlLog.find(sanitizedCrlf + injectedPasvReply), std::string::npos)
            << "PWD reply did not reflect the escaped folder name. Control log:\n"
            << pwd.controlLog;
        EXPECT_EQ(pwd.controlLog.find("\r\n" + injectedPasvReply), std::string::npos)
            << "Injected 227 reply appeared as a standalone control line. Control log:\n"
            << pwd.controlLog;
    }

    EXPECT_EQ(API_OK, doDeleteNode(0, parentNode.get()));

    CASE_info << "finished";
}

/**
 * A name that a client is expected to send back must survive the round trip.
 *
 * Both forms of listing feed a name back into a later command, a scripted client
 * taking it from NLST and a graphical one out of the LIST line it parses, and the
 * PWD path is meant to be reused as a CWD argument. A tab survives all three: it
 * reaches the server intact inside a command argument, and node names are matched
 * byte for byte, so escaping it would make the listed name unusable.
 *
 * SIZE resolves its argument through the same chokepoint as RETR, which lets the
 * reuse be asserted on the control channel alone.
 */
TEST_F(SdkTest, FtpServerKeepsListedNamesUsableAsCommandArguments)
{
    CASE_info << "started";

    const std::string tabbedFileName = "roundtrip_cafe_é\treport.pdf";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string servedName = "ftp_roundtrip_" + std::to_string(m_time());
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    auto tabbedFile =
        sdk_test::uploadFile(megaApi[0].get(),
                             sdk_test::LocalTempFile{"ftp_roundtrip_upload.txt", "test"},
                             servedNode.get(),
                             tabbedFileName.c_str());
    ASSERT_TRUE(tabbedFile);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> servedLink{megaApi[0]->ftpServerGetLocalLink(servedNode.get())};
    ASSERT_TRUE(servedLink);
    const std::string listUrl = std::string{servedLink.get()} + "/";
    const std::string baseUrl = ftpBaseUrl(servedLink.get());
    ASSERT_FALSE(baseUrl.empty());

    // NLST must hand back the name byte for byte.
    std::string listedName;
    {
        const FtpExchange nlst = FtpTestClient::nlst(listUrl);
        ASSERT_EQ(CURLE_OK, nlst.curlCode)
            << "NLST failed: " << curl_easy_strerror(nlst.curlCode) << "\n"
            << nlst.controlLog;

        listedName = lineContaining(nlst.body, "roundtrip_cafe_");

        ASSERT_FALSE(listedName.empty()) << "NLST did not list the file. Body:\n" << nlst.body;
        EXPECT_EQ(listedName, tabbedFileName)
            << "NLST altered a name that a client is expected to send back. Body:\n"
            << nlst.body;
    }

    // The listed name, used verbatim as a command argument, must still resolve.
    {
        const std::string listedPath =
            "/" + base64Handle(servedNode.get()) + "/" + servedName + "/" + listedName;
        const FtpExchange size = FtpTestClient::runControlCommands(
            baseUrl,
            {enterTokenCommand(servedLink.get()), "*SIZE " + listedPath});
        ASSERT_EQ(CURLE_OK, size.curlCode)
            << "SIZE failed: " << curl_easy_strerror(size.curlCode) << "\n"
            << size.controlLog;
        EXPECT_NE(size.controlLog.find("213 "), std::string::npos)
            << "The name taken from NLST no longer resolves. Control log:\n"
            << size.controlLog;
    }

    // A graphical client parses the LIST line instead, and the name it takes from
    // there has to work as a command argument just as an NLST entry does.
    {
        const FtpExchange list = FtpTestClient::list(listUrl);
        ASSERT_EQ(CURLE_OK, list.curlCode)
            << "LIST failed: " << curl_easy_strerror(list.curlCode) << "\n"
            << list.controlLog;

        const std::string listedLine = lineContaining(list.body, "roundtrip_cafe_");
        ASSERT_FALSE(listedLine.empty()) << "LIST did not list the file. Body:\n" << list.body;

        const std::string nameFromList = nameFromListingLine(listedLine);
        EXPECT_EQ(nameFromList, tabbedFileName)
            << "LIST altered the name a client parses out of the line. Body:\n"
            << list.body;

        const std::string listedPath =
            "/" + base64Handle(servedNode.get()) + "/" + servedName + "/" + nameFromList;
        const FtpExchange size = FtpTestClient::runControlCommands(
            baseUrl,
            {enterTokenCommand(servedLink.get()), "*SIZE " + listedPath});
        ASSERT_EQ(CURLE_OK, size.curlCode)
            << "SIZE failed: " << curl_easy_strerror(size.curlCode) << "\n"
            << size.controlLog;
        EXPECT_NE(size.controlLog.find("213 "), std::string::npos)
            << "The name taken from the LIST line no longer resolves. Control log:\n"
            << size.controlLog;
    }

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));

    CASE_info << "finished";
}

/**
 * A pathname reply must survive a double quote in a node name.
 *
 * A 257 reply carries the pathname wrapped in double quotes, and RFC 959
 * Appendix II requires an embedded double quote to be doubled. Without that a
 * folder named foo" bar closes the quoted string early, so a client parsing the
 * PWD reply keeps only the truncated pathname and no longer knows where it is.
 * That is the same desynchronization CR/LF used to cause, reached through the
 * quote grammar instead.
 */
TEST_F(SdkTest, FtpServerDoublesQuotesInPathnameReplies)
{
    CASE_info << "started";

    const std::string quotedFolderName = "pwd_quote_cafe_é\" injection";
    const std::string truncatingReply = quotedFolderName + "\"";
    const std::string doubledReply = "pwd_quote_cafe_é\"\" injection\"";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string parentName = "ftp_quote_" + std::to_string(m_time());
    const MegaHandle parentHandle = createFolder(0, parentName.c_str(), rootNode.get());
    ASSERT_NE(parentHandle, UNDEF);
    auto parentNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(parentHandle));
    ASSERT_TRUE(parentNode);

    const MegaHandle quotedFolderHandle =
        createFolder(0, quotedFolderName.c_str(), parentNode.get());
    ASSERT_NE(quotedFolderHandle, UNDEF);
    auto quotedFolderNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(quotedFolderHandle));
    ASSERT_TRUE(quotedFolderNode);

    // Entering the child and issuing CDUP rebuilds cwdpath from the folder name,
    // which PWD then reflects into its 257 reply.
    const MegaHandle childHandle = createFolder(0, "child", quotedFolderNode.get());
    ASSERT_NE(childHandle, UNDEF);
    auto childNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(childHandle));
    ASSERT_TRUE(childNode);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> parentFtpLink{megaApi[0]->ftpServerGetLocalLink(parentNode.get())};
    ASSERT_TRUE(parentFtpLink);
    std::unique_ptr<char[]> quotedFolderFtpLink{
        megaApi[0]->ftpServerGetLocalLink(quotedFolderNode.get())};
    ASSERT_TRUE(quotedFolderFtpLink);

    const std::string baseUrl = ftpBaseUrl(parentFtpLink.get());
    ASSERT_FALSE(baseUrl.empty());

    // A token authorises its own handle, so the session enters through the quoted folder rather
    // than through the child. The CDUP back is what makes the server rebuild the path from the
    // node name, which is the reply under test.
    const std::vector<std::string> commands{
        enterTokenCommand(quotedFolderFtpLink.get()),
        "*CWD /" + base64Handle(quotedFolderNode.get()) + "/" + quotedFolderName + "/child",
        "*CDUP",
        "*PWD",
    };
    const FtpExchange pwd = FtpTestClient::runControlCommands(baseUrl, commands);
    ASSERT_EQ(CURLE_OK, pwd.curlCode)
        << "Control commands failed: " << curl_easy_strerror(pwd.curlCode) << "\n"
        << pwd.controlLog;

    EXPECT_NE(pwd.controlLog.find(doubledReply), std::string::npos)
        << "PWD reply did not double the quote in the folder name. Control log:\n"
        << pwd.controlLog;
    EXPECT_EQ(pwd.controlLog.find(truncatingReply), std::string::npos)
        << "PWD reply closed the pathname early on the quote. Control log:\n"
        << pwd.controlLog;

    EXPECT_EQ(API_OK, doDeleteNode(0, parentNode.get()));

    CASE_info << "finished";
}

/**
 * A LIST issued at the virtual root lists the served handle the session token
 * covers instead of a node's children, which is a separate branch of the LIST
 * handler. It is also the only place that names a listing entry after the handle
 * rather than after the node, so nothing else covers that path.
 */
TEST_F(SdkTest, FtpServerListsServedHandlesAtRoot)
{
    CASE_info << "started";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string servedName = "ftp_root_" + std::to_string(m_time());
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> servedLink{megaApi[0]->ftpServerGetLocalLink(servedNode.get())};
    ASSERT_TRUE(servedLink);
    const std::string baseUrl = ftpBaseUrl(servedLink.get());
    ASSERT_FALSE(baseUrl.empty());

    // Changing into the token directory leaves the server at the virtual root, which lists the
    // handle that token serves.
    const std::string token = linkToken(servedLink.get());
    ASSERT_FALSE(token.empty());
    const FtpExchange list = FtpTestClient::list(baseUrl + token + "/");
    ASSERT_EQ(CURLE_OK, list.curlCode)
        << "LIST at the root failed: " << curl_easy_strerror(list.curlCode) << "\n"
        << list.controlLog;

    ASSERT_FALSE(list.body.empty()) << "The root listing came back empty. Control log:\n"
                                    << list.controlLog;

    EXPECT_NE(list.body.find(base64Handle(servedNode.get())), std::string::npos)
        << "The served handle was not listed at the root. Body:\n"
        << list.body;
    EXPECT_EQ(list.body.front(), 'd') << "The served folder was not listed as a directory. Body:\n"
                                      << list.body;

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));

    CASE_info << "finished";
}

/**
 * The reply to MKD must name the path the client can refer to the new folder by,
 * quoted, as RFC 959 Appendix II requires, and a name in it must not be able to
 * break the line framing.
 *
 * The command parser only requires the first CRLF pair to sit at the end of the
 * buffer, so a lone LF travels inside an argument untouched and a folder can be
 * created with one in its name. Such a path is escaped and stops being usable,
 * which is unavoidable: no argument can carry that byte back. A tab can, so the
 * path of a folder named with one has to come back whole and still resolve.

 */
TEST_F(SdkTest, FtpServerAnswersMkdWithAQuotedUsablePath)
{
    CASE_info << "started";

    const std::string escapedFolderName = "mkd_cafe_é\nfolder";
    const std::string reusableFolderName = "mkd_cafe_é\tfolder";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string servedName = "ftp_reply_" + std::to_string(m_time());
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> servedLink{megaApi[0]->ftpServerGetLocalLink(servedNode.get())};
    ASSERT_TRUE(servedLink);
    const std::string baseUrl = ftpBaseUrl(servedLink.get());
    ASSERT_FALSE(baseUrl.empty());

    const std::string servedRoot = "/" + base64Handle(servedNode.get()) + "/" + servedName;

    // A name holding a line feed: the path comes back escaped and on one line.
    {
        const std::string escapedPath = servedRoot + "/" + escapedFolderName;
        const FtpExchange mkd = FtpTestClient::rawControlCommands(
            baseUrl,
            {enterTokenCommand(servedLink.get()) + "\r\n", "MKD " + escapedPath + "\r\n"});
        ASSERT_EQ(CURLE_OK, mkd.curlCode)
            << "MKD failed: " << curl_easy_strerror(mkd.curlCode) << "\n"
            << mkd.controlLog;

        const std::string expected =
            "257 \"" + servedRoot + "/mkd_cafe_é%0Afolder\" directory created\r\n";
        EXPECT_NE(mkd.controlLog.find(expected), std::string::npos)
            << "The 257 reply did not quote the escaped path. Control log:\n"
            << mkd.controlLog;
        EXPECT_EQ(mkd.controlLog.find("\nfolder"), std::string::npos)
            << "The 257 reply was split by the name it carries. Control log:\n"
            << mkd.controlLog;

        auto createdNode =
            makeUniqueFrom(megaApi[0]->getChildNode(servedNode.get(), escapedFolderName.c_str()));
        EXPECT_TRUE(createdNode) << "MKD did not create the folder, so the reply proves nothing.";
    }

    // A name holding a tab: the path comes back whole and has to still resolve.
    {
        const std::string reusablePath = servedRoot + "/" + reusableFolderName;
        const FtpExchange mkd = FtpTestClient::rawControlCommands(
            baseUrl,
            {enterTokenCommand(servedLink.get()) + "\r\n", "MKD " + reusablePath + "\r\n"});
        ASSERT_EQ(CURLE_OK, mkd.curlCode)
            << "MKD failed: " << curl_easy_strerror(mkd.curlCode) << "\n"
            << mkd.controlLog;

        const std::string answeredPath = quotedPathFromReply(mkd.controlLog);
        ASSERT_FALSE(answeredPath.empty()) << "The 257 reply carried no quoted path. Control log:\n"
                                           << mkd.controlLog;
        EXPECT_EQ(answeredPath, reusablePath)
            << "The 257 reply altered a path that has to stay usable. Control log:\n"
            << mkd.controlLog;

        // The whole point of the reply: the client can refer to the folder by it.
        const FtpExchange cwd = FtpTestClient::rawControlCommands(
            baseUrl,
            {enterTokenCommand(servedLink.get()) + "\r\n", "CWD " + answeredPath + "\r\n"});
        ASSERT_EQ(CURLE_OK, cwd.curlCode)
            << "CWD failed: " << curl_easy_strerror(cwd.curlCode) << "\n"
            << cwd.controlLog;
        // Entering the token directory answers 250 as well, so read the reply of the CWD under
        // test rather than look for a 250 anywhere in the log.
        ASSERT_EQ(2u, cwd.replies.size()) << "Control log:\n" << cwd.controlLog;
        EXPECT_NE(cwd.replies.back().find("250 "), std::string::npos)
            << "The path from the 257 reply did not resolve. Control log:\n"
            << cwd.controlLog;
    }

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));

    CASE_info << "finished";
}

/**
 * An ordinary name must reach the client untouched in every reply that carries
 * one. Without this a sanitizer that grows too broad, or an escape applied twice,
 * would pass the tests that only look for escaped sequences.
 */
TEST_F(SdkTest, FtpServerRendersOrdinaryNamesVerbatim)
{
    CASE_info << "started";

    const std::string plainFolderName = "plain_folder_café";
    const std::string plainFileName = "plain_report_café.pdf";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string parentName = "ftp_plain_" + std::to_string(m_time());
    const MegaHandle parentHandle = createFolder(0, parentName.c_str(), rootNode.get());
    ASSERT_NE(parentHandle, UNDEF);
    auto parentNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(parentHandle));
    ASSERT_TRUE(parentNode);

    const MegaHandle plainFolderHandle = createFolder(0, plainFolderName.c_str(), parentNode.get());
    ASSERT_NE(plainFolderHandle, UNDEF);
    auto plainFolderNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(plainFolderHandle));
    ASSERT_TRUE(plainFolderNode);

    auto plainFile = sdk_test::uploadFile(megaApi[0].get(),
                                          sdk_test::LocalTempFile{"ftp_plain_upload.txt", "test"},
                                          plainFolderNode.get(),
                                          plainFileName.c_str());
    ASSERT_TRUE(plainFile);

    // Entering the child and issuing CDUP rebuilds cwdpath from the folder name,
    // which PWD then reflects into its 257 reply.
    const MegaHandle childHandle = createFolder(0, "child", plainFolderNode.get());
    ASSERT_NE(childHandle, UNDEF);
    auto childNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(childHandle));
    ASSERT_TRUE(childNode);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> parentFtpLink{megaApi[0]->ftpServerGetLocalLink(parentNode.get())};
    ASSERT_TRUE(parentFtpLink);
    std::unique_ptr<char[]> plainFolderFtpLink{
        megaApi[0]->ftpServerGetLocalLink(plainFolderNode.get())};
    ASSERT_TRUE(plainFolderFtpLink);

    const std::string listUrl = std::string{plainFolderFtpLink.get()} + "/";
    const std::string baseUrl = ftpBaseUrl(parentFtpLink.get());
    ASSERT_FALSE(baseUrl.empty());

    {
        const FtpExchange list = FtpTestClient::list(listUrl);
        ASSERT_EQ(CURLE_OK, list.curlCode)
            << "LIST failed: " << curl_easy_strerror(list.curlCode) << "\n"
            << list.controlLog;

        EXPECT_NE(list.body.find(plainFileName), std::string::npos)
            << "LIST altered an ordinary name. Body:\n"
            << list.body;
        EXPECT_EQ(list.body.find('%'), std::string::npos)
            << "LIST escaped something in a listing of ordinary names. Body:\n"
            << list.body;
    }

    {
        const FtpExchange nlst = FtpTestClient::nlst(listUrl);
        ASSERT_EQ(CURLE_OK, nlst.curlCode)
            << "NLST failed: " << curl_easy_strerror(nlst.curlCode) << "\n"
            << nlst.controlLog;

        EXPECT_NE(nlst.body.find(plainFileName), std::string::npos)
            << "NLST altered an ordinary name. Body:\n"
            << nlst.body;
        EXPECT_EQ(nlst.body.find('%'), std::string::npos)
            << "NLST escaped something in a listing of ordinary names. Body:\n"
            << nlst.body;
    }

    {
        // A token authorises its own handle, so the session enters through the plain folder rather
        // than through the child. The CDUP back is what makes the server rebuild the path from the
        // node name, which is the reply under test.
        const std::vector<std::string> commands{
            enterTokenCommand(plainFolderFtpLink.get()),
            "*CWD /" + base64Handle(plainFolderNode.get()) + "/" + plainFolderName + "/child",
            "*CDUP",
            "*PWD",
        };
        const FtpExchange pwd = FtpTestClient::runControlCommands(baseUrl, commands);
        ASSERT_EQ(CURLE_OK, pwd.curlCode)
            << "Control commands failed: " << curl_easy_strerror(pwd.curlCode) << "\n"
            << pwd.controlLog;

        const std::string expectedReply =
            "257 \"/" + base64Handle(plainFolderNode.get()) + "/" + plainFolderName + "\"";
        EXPECT_NE(pwd.controlLog.find(expectedReply), std::string::npos)
            << "PWD altered an ordinary path. Control log:\n"
            << pwd.controlLog;
    }

    EXPECT_EQ(API_OK, doDeleteNode(0, parentNode.get()));

    CASE_info << "finished";
}

/**
 * FEAT is the one reply that spans several lines by design, so it is the case
 * that the single line guard has to let through. With assertions enabled a guard
 * that stopped exempting it would abort here instead of failing quietly.
 */
TEST_F(SdkTest, FtpServerKeepsMultiLineFeatReply)
{
    CASE_info << "started";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string servedName = "ftp_feat_" + std::to_string(m_time());
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> servedLink{megaApi[0]->ftpServerGetLocalLink(servedNode.get())};
    ASSERT_TRUE(servedLink);
    const std::string baseUrl = ftpBaseUrl(servedLink.get());
    ASSERT_FALSE(baseUrl.empty());

    const FtpExchange feat = FtpTestClient::runControlCommands(baseUrl, {"*FEAT"});
    ASSERT_EQ(CURLE_OK, feat.curlCode)
        << "FEAT failed: " << curl_easy_strerror(feat.curlCode) << "\n"
        << feat.controlLog;

    EXPECT_NE(feat.controlLog.find("211-Features:\r\n"), std::string::npos)
        << "FEAT did not open a multi-line reply. Control log:\n"
        << feat.controlLog;
    EXPECT_NE(feat.controlLog.find("\r\n UTF8 ON\r\n"), std::string::npos)
        << "FEAT lost a feature line. Control log:\n"
        << feat.controlLog;
    EXPECT_NE(feat.controlLog.find("\r\n211 End\r\n"), std::string::npos)
        << "FEAT did not close the multi-line reply. Control log:\n"
        << feat.controlLog;

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));

    CASE_info << "finished";
}

/**
 * A command argument echoed back into a reply must not be able to split it.
 *
 * The command parser only checks that the first CRLF pair ends the buffer, so a
 * lone LF reaches an argument intact, and OPTS echoes its arguments back with no
 * node involved at all. Any client that can connect can therefore reach this
 * reply, which is why the escaping matters even though the client is splitting
 * a reply addressed to itself.
 */
TEST_F(SdkTest, FtpServerEscapesEchoedCommandArguments)
{
    CASE_info << "started";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string servedName = "ftp_echo_" + std::to_string(m_time());
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> servedLink{megaApi[0]->ftpServerGetLocalLink(servedNode.get())};
    ASSERT_TRUE(servedLink);
    const std::string baseUrl = ftpBaseUrl(servedLink.get());
    ASSERT_FALSE(baseUrl.empty());

    // The lone LF passes the parser, so it lands in the argument the reply echoes.
    const FtpExchange opts = FtpTestClient::rawControlCommand(baseUrl, "OPTS a\nb ON\r\n");
    ASSERT_EQ(CURLE_OK, opts.curlCode)
        << "OPTS failed: " << curl_easy_strerror(opts.curlCode) << "\n"
        << opts.controlLog;

    EXPECT_NE(opts.controlLog.find("501 Unrecognized OPTS A%0AB ON\r\n"), std::string::npos)
        << "The line feed was not escaped in the echoed argument. Control log:\n"
        << opts.controlLog;
    EXPECT_EQ(opts.controlLog.find("\nB ON"), std::string::npos)
        << "The reply was split by the argument it echoes. Control log:\n"
        << opts.controlLog;

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));

    CASE_info << "finished";
}

/**
 * A LIST issued at the handle itself, without the name segment that usually
 * follows it, lists the served node rather than its children. That is a third
 * branch of the LIST handler, and no other test reaches it.
 */
TEST_F(SdkTest, FtpServerListsTheServedFolderAtItsHandle)
{
    CASE_info << "started";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string servedName = "ftp_handle_" + std::to_string(m_time());
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> servedLink{megaApi[0]->ftpServerGetLocalLink(servedNode.get())};
    ASSERT_TRUE(servedLink);
    const std::string baseUrl = ftpBaseUrl(servedLink.get());
    ASSERT_FALSE(baseUrl.empty());

    // The path stops at the handle, so the working directory is the handle itself.
    const FtpExchange list = FtpTestClient::listAfterCommands(
        baseUrl,
        {enterTokenCommand(servedLink.get()), "CWD /" + base64Handle(servedNode.get())});
    ASSERT_EQ(CURLE_OK, list.curlCode)
        << "LIST at the handle failed: " << curl_easy_strerror(list.curlCode) << "\n"
        << list.controlLog;

    const std::string listedLine = lineContaining(list.body, servedName);
    ASSERT_FALSE(listedLine.empty()) << "The served folder was not listed at its handle. Body:\n"
                                     << list.body;
    EXPECT_EQ(nameFromListingLine(listedLine), servedName)
        << "LIST altered the name at the handle. Body:\n"
        << list.body;
    EXPECT_EQ(listedLine.front(), 'd') << "The served folder was not listed as a directory. Body:\n"
                                       << list.body;

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));

    CASE_info << "finished";
}

/**
 * The reply that announces a download carries the node name, so a control byte in
 * it has to be escaped like anywhere else.
 *
 * A download cannot be driven to completion here: the streaming callbacks fire
 * from the FTP server thread and trip a thread assertion in the SDK. It does not
 * have to be. The server answers RETR on the control channel and only then looks
 * for a data connection to write to, so a client that asks for the transfer
 * without ever opening that connection sees the reply and nothing starts.
 */
TEST_F(SdkTest, FtpServerEscapesTheNameThatAnnouncesADownload)
{
    CASE_info << "started";

    const std::string retrFileName = "retr_cafe_é\treport.pdf";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string servedName = "ftp_retr_" + std::to_string(m_time());
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    auto retrFile = sdk_test::uploadFile(megaApi[0].get(),
                                         sdk_test::LocalTempFile{"ftp_retr_upload.txt", "test"},
                                         servedNode.get(),
                                         retrFileName.c_str());
    ASSERT_TRUE(retrFile);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> servedLink{megaApi[0]->ftpServerGetLocalLink(servedNode.get())};
    ASSERT_TRUE(servedLink);
    const std::string baseUrl = ftpBaseUrl(servedLink.get());
    ASSERT_FALSE(baseUrl.empty());

    // PASV opens the transfer, RETR answers on the control channel. The port PASV
    // hands out is deliberately left alone, so no byte of the file is ever sent.
    const std::string retrPath =
        "/" + base64Handle(servedNode.get()) + "/" + servedName + "/" + retrFileName;
    const FtpExchange retr = FtpTestClient::rawControlCommands(
        baseUrl,
        {enterTokenCommand(servedLink.get()) + "\r\n", "PASV\r\n", "RETR " + retrPath + "\r\n"});
    ASSERT_EQ(CURLE_OK, retr.curlCode)
        << "RETR failed: " << curl_easy_strerror(retr.curlCode) << "\n"
        << retr.controlLog;

    EXPECT_NE(retr.controlLog.find("227 "), std::string::npos)
        << "PASV did not open a transfer. Control log:\n"
        << retr.controlLog;
    EXPECT_NE(retr.controlLog.find("150 Here comes the file: retr_cafe_é%09report.pdf\r\n"),
              std::string::npos)
        << "The tab was not escaped in the reply that announces the download. Control log:\n"
        << retr.controlLog;

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));

    CASE_info << "finished";
}

// A download over FTP cannot run in a build with assertions enabled. The streaming
// callbacks are fired from the FTP server thread, while
// MegaApiImpl::fireOnFtpStreamingStart() asserts that it runs on the SDK thread,
// so the very first transferred file aborts the process:
//
//   megaapi_impl.cpp: void mega::MegaApiImpl::fireOnFtpStreamingStart(...):
//   Assertion `threadId == std::this_thread::get_id()' failed.
//
// The reply that announces a transfer is covered by the test above, which stops
// before a byte is sent. What is missing is the transfer itself, which is what
// this test does. Enable it once those callbacks reach the SDK thread.
#if 0
TEST_F(SdkTest, FtpServerDownloadsAFile)
{
    CASE_info << "started";

    const std::string downloadedFileName = "download_cafe_é.txt";
    const std::string downloadedContent = "the bytes that have to come back";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string servedName = "ftp_download_" + std::to_string(m_time());
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    auto downloadedFile =
        sdk_test::uploadFile(megaApi[0].get(),
                             sdk_test::LocalTempFile{"ftp_download_upload.txt", downloadedContent},
                             servedNode.get(),
                             downloadedFileName.c_str());
    ASSERT_TRUE(downloadedFile);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> fileLink{megaApi[0]->ftpServerGetLocalLink(downloadedFile.get())};
    ASSERT_TRUE(fileLink);

    const FtpExchange retr = FtpTestClient::download(fileLink.get());
    ASSERT_EQ(CURLE_OK, retr.curlCode)
        << "RETR failed: " << curl_easy_strerror(retr.curlCode) << "\n"
        << retr.controlLog;

    EXPECT_EQ(retr.body, downloadedContent) << "The file content did not transfer.";
    EXPECT_NE(retr.controlLog.find("150 Here comes the file: " + downloadedFileName),
              std::string::npos)
        << "The transfer was not announced with the name of the file. Control log:\n"
        << retr.controlLog;
    EXPECT_NE(retr.controlLog.find("226 "), std::string::npos)
        << "The transfer was not reported as complete. Control log:\n"
        << retr.controlLog;

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));

    CASE_info << "finished";
}
#endif

/**
 * A data port range handed over the wrong way round has to keep working.
 *
 * Nothing validates the two bounds, neither the SDK nor the callers that take
 * them from a command line, so a range that begins after it ends does reach the
 * server. It gets one attempt at the port it begins with, which is what it got
 * before the server started walking the range.
 */
TEST_F(SdkTest, FtpServerAcceptsADataPortRangeGivenTheWrongWayRound)
{
    CASE_info << "started";

    // Outside the range every other test uses, so a worker running one of those
    // cannot take this port first.
    constexpr int dataPortBegin = 1699;
    constexpr int dataPortEnd = 1698;

    const std::string listedFileName = "reversed_range_café.txt";

    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    auto rootNode = makeUniqueFrom(megaApi[0]->getRootNode());
    ASSERT_TRUE(rootNode);

    const std::string servedName = "ftp_reversed_" + std::to_string(m_time());
    const MegaHandle servedHandle = createFolder(0, servedName.c_str(), rootNode.get());
    ASSERT_NE(servedHandle, UNDEF);
    auto servedNode = makeUniqueFrom(megaApi[0]->getNodeByHandle(servedHandle));
    ASSERT_TRUE(servedNode);

    auto listedFile = sdk_test::uploadFile(megaApi[0].get(),
                                           sdk_test::LocalTempFile{"ftp_reversed_upload.txt", "t"},
                                           servedNode.get(),
                                           listedFileName.c_str());
    ASSERT_TRUE(listedFile);

    ASSERT_TRUE(megaApi[0]->ftpServerStart(true, 0, dataPortBegin, dataPortEnd));
    const auto ftpServer = makeScopedDestructor(
        [&api = megaApi]()
        {
            api[0]->ftpServerStop();
        });

    // Generating a local link also allows the handle to be served over FTP.
    std::unique_ptr<char[]> servedLink{megaApi[0]->ftpServerGetLocalLink(servedNode.get())};
    ASSERT_TRUE(servedLink);

    // Any listing needs a data channel, so it fails if no port was ever tried.
    const FtpExchange list = FtpTestClient::list(std::string{servedLink.get()} + "/");
    ASSERT_EQ(CURLE_OK, list.curlCode)
        << "LIST failed: " << curl_easy_strerror(list.curlCode) << "\n"
        << list.controlLog;

    EXPECT_EQ(list.controlLog.find("421 "), std::string::npos)
        << "The data channel was refused. Control log:\n"
        << list.controlLog;
    EXPECT_NE(list.body.find(listedFileName), std::string::npos)
        << "The file was not listed. Body:\n"
        << list.body;

    EXPECT_EQ(API_OK, doDeleteNode(0, servedNode.get()));

    CASE_info << "finished";
}

/**
 * STOR and MKD with a bare name must present a valid token, even when the served node is the
 * account root itself.
 *
 * Both commands write to cwd without routing through getNodeByFtpPath, so they carry their own
 * authorization check. PASS accepts any credentials and parks the session at the account root
 * holding no token, so when the root is the served node, which is what serving "/" produces, an
 * ancestor-only check authorizes that session and any local process can write there.
 * FtpServerRejectsWriteToUnservedWorkingDirectory covers the case where the root was never
 * served and the ancestor walk already refuses the write. This one covers the case where the
 * ancestor walk succeeds and only the token can separate an authorized client from an
 * unauthorized one.
 */
TEST_F(SdkFtpServerTest, LocalLinkTokenRequiredForBareNameWrites)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    auto rootNode = makeUniqueFrom(api->getRootNode());
    ASSERT_TRUE(rootNode);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    // Serve the account root, so every session's default cwd already sits on a served handle.
    std::unique_ptr<char[]> rootLink(api->ftpServerGetLocalLink(rootNode.get()));
    ASSERT_NE(rootLink, nullptr);
    const std::string servedPath = rootLink.get();
    const std::string baseUrl = ftpBaseUrl(servedPath);
    ASSERT_FALSE(baseUrl.empty());

    const std::string uploadName = "untokenized_upload.txt";
    const std::string folderName = "untokenized_folder";

    // A bare filename on the base url stores into the login directory, so the session never
    // presents the token and never leaves the account root.
    {
        const FtpExchange stor = FtpTestClient::upload(baseUrl + uploadName, "payload");
        EXPECT_NE(stor.controlLog.find("550"), std::string::npos)
            << "STOR of a bare name without a token was not rejected. Control log:\n"
            << stor.controlLog;
        EXPECT_EQ(stor.controlLog.find("150 Opening data connection for storing"),
                  std::string::npos)
            << "STOR opened a data connection without a token. Control log:\n"
            << stor.controlLog;

        auto created = makeUniqueFrom(api->getChildNode(rootNode.get(), uploadName.c_str()));
        EXPECT_FALSE(created) << "STOR without a token created a file at the served root";
    }

    {
        const FtpExchange mkd = FtpTestClient::runControlCommands(baseUrl, {"MKD " + folderName});
        EXPECT_NE(mkd.controlLog.find("550"), std::string::npos)
            << "MKD of a bare name without a token was not rejected. Control log:\n"
            << mkd.controlLog;

        auto created = makeUniqueFrom(api->getChildNode(rootNode.get(), folderName.c_str()));
        EXPECT_FALSE(created) << "MKD without a token created a folder at the served root";
    }

    // The same two writes through the tokenised link must still be accepted, so what the checks
    // above refuse is the missing credential and not the write itself.
    const std::string allowedUpload = "tokenized_upload.txt";
    const std::string allowedFolder = "tokenized_folder";
    {
        const FtpExchange stor = FtpTestClient::upload(servedPath + "/" + allowedUpload, "payload");
        EXPECT_NE(stor.controlLog.find("150 Opening data connection for storing"),
                  std::string::npos)
            << "A tokenised STOR into the served root was rejected. Control log:\n"
            << stor.controlLog;
    }

    {
        // CURLOPT_QUOTE runs before curl navigates, so the session has to be walked into the
        // served folder explicitly for MKD to be issued with the token in hand.
        const std::string servedRootPath = "/" + linkToken(servedPath) + "/" +
                                           base64Handle(rootNode.get()) + "/" +
                                           std::string{rootNode->getName()};
        const FtpExchange mkd =
            FtpTestClient::runControlCommands(baseUrl,
                                              {"CWD " + servedRootPath, "MKD " + allowedFolder});
        EXPECT_EQ(mkd.controlLog.find("550"), std::string::npos)
            << "A tokenised MKD into the served root was rejected. Control log:\n"
            << mkd.controlLog;

        auto created = makeUniqueFrom(api->getChildNode(rootNode.get(), allowedFolder.c_str()));
        EXPECT_TRUE(created) << "A tokenised MKD into the served root created nothing";
        if (created)
        {
            EXPECT_EQ(API_OK, doDeleteNode(0, created.get()));
        }
    }

    auto uploaded = makeUniqueFrom(api->getChildNode(rootNode.get(), allowedUpload.c_str()));
    EXPECT_TRUE(uploaded) << "A tokenised STOR into the served root created nothing";
    if (uploaded)
    {
        EXPECT_EQ(API_OK, doDeleteNode(0, uploaded.get()));
    }
}

/**
 * A pending rename belongs to the session that started it, and RNTO has to be authorized again
 * when it arrives.
 *
 * A rename is two commands. RNFR names the node and the server remembers it, then RNTO completes
 * the rename starting from that remembered handle, so it never routes through getNodeByFtpPath(),
 * which is what authorizes every path a command carries. Two things follow. The pending node has
 * to be kept per session, or a session that presented no token finishes a rename that another
 * session started. And the authorization has to be checked again when RNTO arrives, because the
 * link can be revoked between the two commands.
 */
TEST_F(SdkFtpServerTest, RenameNeedsAnAuthorizedSessionAtBothCommands)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_rename");
    ASSERT_NE(servedFolder, nullptr);
    const MegaHandle servedHandle = servedFolder->getHandle();

    const std::string crossSessionName = "cross_session.txt";
    const std::string allowedName = "allowed.txt";
    const std::string revokedName = "revoked.txt";

    std::unique_ptr<MegaNode> crossSessionNode =
        uploadFile(0, crossSessionName, "cross session payload", servedFolder.get());
    ASSERT_NE(crossSessionNode, nullptr);
    std::unique_ptr<MegaNode> allowedNode =
        uploadFile(0, allowedName, "allowed payload", servedFolder.get());
    ASSERT_NE(allowedNode, nullptr);
    std::unique_ptr<MegaNode> revokedNode =
        uploadFile(0, revokedName, "revoked payload", servedFolder.get());
    ASSERT_NE(revokedNode, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(servedFolder.get()));
    ASSERT_NE(link, nullptr);
    const std::string baseUrl = ftpBaseUrl(link.get());
    ASSERT_FALSE(baseUrl.empty());
    const std::string servedPath = "/" + linkToken(link.get()) + "/" +
                                   base64Handle(servedFolder.get()) + "/" +
                                   std::string{servedFolder->getName()};

    const auto nameOf = [api](const MegaHandle nodeHandle)
    {
        auto node = makeUniqueFrom(api->getNodeByHandle(nodeHandle));
        const char* name = node ? node->getName() : nullptr;
        return name ? std::string{name} : std::string{};
    };

    // A second connection shares nothing with the first one but the server itself, so the node the
    // first one named must be out of its reach.
    {
        const FtpExchange rnfr = FtpTestClient::rawControlCommands(
            baseUrl,
            {"CWD " + servedPath + "\r\n", "RNFR " + crossSessionName + "\r\n"});
        ASSERT_EQ(CURLE_OK, rnfr.curlCode)
            << "RNFR failed: " << curl_easy_strerror(rnfr.curlCode) << "\n"
            << rnfr.controlLog;
        ASSERT_NE(rnfr.controlLog.find("350"), std::string::npos)
            << "RNFR through the tokenised link was rejected. Control log:\n"
            << rnfr.controlLog;

        // The connection above is closed by now, and this one presents no token at all.
        const FtpExchange rnto = FtpTestClient::rawControlCommand(baseUrl, "RNTO stolen.txt\r\n");
        ASSERT_EQ(CURLE_OK, rnto.curlCode)
            << "RNTO failed: " << curl_easy_strerror(rnto.curlCode) << "\n"
            << rnto.controlLog;
        EXPECT_NE(rnto.controlLog.find("503"), std::string::npos)
            << "RNTO finished a rename another session had started. Control log:\n"
            << rnto.controlLog;
        EXPECT_EQ(crossSessionName, nameOf(crossSessionNode->getHandle()))
            << "An unauthorized session renamed the node";
    }

    // Positive control: both commands on one authorized connection still rename, so what the
    // checks here refuse is the missing authorization and not the rename itself.
    const std::string renamedName = "renamed.txt";
    {
        const FtpExchange rename =
            FtpTestClient::rawControlCommands(baseUrl,
                                              {"CWD " + servedPath + "\r\n",
                                               "RNFR " + allowedName + "\r\n",
                                               "RNTO " + renamedName + "\r\n"});
        ASSERT_EQ(CURLE_OK, rename.curlCode)
            << "Rename failed: " << curl_easy_strerror(rename.curlCode) << "\n"
            << rename.controlLog;
        EXPECT_NE(rename.controlLog.find("250"), std::string::npos)
            << "An authorized rename was rejected. Control log:\n"
            << rename.controlLog;
        EXPECT_EQ(renamedName, nameOf(allowedNode->getHandle()))
            << "An authorized rename changed no name";
    }

    // Revoking the link between the two commands leaves the session holding a token the server no
    // longer honours, so the rename it already started must not go through.
    {
        const FtpExchange rename = FtpTestClient::rawControlCommands(
            baseUrl,
            {"CWD " + servedPath + "\r\n",
             "RNFR " + revokedName + "\r\n",
             "RNTO revoked_rename.txt\r\n"},
            [api, servedHandle](const size_t commandIndex, const std::string&)
            {
                constexpr size_t rnfrIndex = 1;
                if (commandIndex == rnfrIndex)
                {
                    api->ftpServerRemoveAllowedNode(servedHandle);
                }
            });
        ASSERT_EQ(CURLE_OK, rename.curlCode)
            << "Rename failed: " << curl_easy_strerror(rename.curlCode) << "\n"
            << rename.controlLog;
        EXPECT_NE(rename.controlLog.find("553"), std::string::npos)
            << "RNTO renamed a node whose link had been revoked. Control log:\n"
            << rename.controlLog;
        EXPECT_EQ(revokedName, nameOf(revokedNode->getHandle()))
            << "A revoked session renamed the node";
    }
}

/**
 * An RNTO that fails still consumes the node RNFR left pending.
 *
 * RNTO answers for itself whatever the outcome, and the pending node goes with the answer. Leaving
 * it behind lets the next RNTO rename that node with no RNFR of its own, so a command acts on a
 * node it never named and the client gets a rename it did not ask for.
 */
TEST_F(SdkFtpServerTest, FailedRenameConsumesThePendingNode)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_pending_rename");
    ASSERT_NE(servedFolder, nullptr);

    const std::string originalName = "pending.txt";
    std::unique_ptr<MegaNode> fileNode =
        uploadFile(0, originalName, "pending payload", servedFolder.get());
    ASSERT_NE(fileNode, nullptr);
    const MegaHandle fileHandle = fileNode->getHandle();

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(servedFolder.get()));
    ASSERT_NE(link, nullptr);
    const std::string baseUrl = ftpBaseUrl(link.get());
    ASSERT_FALSE(baseUrl.empty());
    const std::string servedPath = "/" + linkToken(link.get()) + "/" +
                                   base64Handle(servedFolder.get()) + "/" +
                                   std::string{servedFolder->getName()};

    // A destination of "/x" puts the new parent at the virtual root, which is refused. The RNTO
    // that follows carries a name the server would otherwise accept, so it renames the node unless
    // the refusal above took the pending node with it.
    const std::string orphanedName = "orphaned_rename.txt";
    const FtpExchange exchange =
        FtpTestClient::rawControlCommands(baseUrl,
                                          {"CWD " + servedPath + "\r\n",
                                           "RNFR " + originalName + "\r\n",
                                           "RNTO /x\r\n",
                                           "RNTO " + orphanedName + "\r\n"});
    ASSERT_EQ(CURLE_OK, exchange.curlCode)
        << "Rename sequence failed: " << curl_easy_strerror(exchange.curlCode) << "\n"
        << exchange.controlLog;
    ASSERT_NE(exchange.controlLog.find("350"), std::string::npos)
        << "RNFR through the tokenised link was rejected. Control log:\n"
        << exchange.controlLog;
    EXPECT_NE(exchange.controlLog.find("553"), std::string::npos)
        << "RNTO to an invalid destination was accepted. Control log:\n"
        << exchange.controlLog;
    EXPECT_NE(exchange.controlLog.find("503"), std::string::npos)
        << "The second RNTO reused the node the failed one had left pending. Control log:\n"
        << exchange.controlLog;

    auto node = makeUniqueFrom(api->getNodeByHandle(fileHandle));
    ASSERT_TRUE(node);
    ASSERT_NE(node->getName(), nullptr);
    EXPECT_EQ(originalName, std::string{node->getName()})
        << "An RNTO with no RNFR of its own renamed the node";
}

/**
 * Renaming a file to the name it already has keeps the file.
 *
 * RNTO deletes a node that already sits at the destination once the rename succeeds, so the
 * rename replaces it. When the destination is the renamed node itself there is nothing to replace,
 * and deleting it would remove the file the client only renamed.
 */
TEST_F(SdkFtpServerTest, RenameToTheSameNameKeepsTheNode)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_self_rename");
    ASSERT_NE(servedFolder, nullptr);

    const std::string fileName = "self.txt";
    std::unique_ptr<MegaNode> fileNode =
        uploadFile(0, fileName, "self rename payload", servedFolder.get());
    ASSERT_NE(fileNode, nullptr);
    const MegaHandle fileHandle = fileNode->getHandle();

    const std::string replacedName = "replaced.txt";
    std::unique_ptr<MegaNode> replacedNode =
        uploadFile(0, replacedName, "replaced payload", servedFolder.get());
    ASSERT_NE(replacedNode, nullptr);
    const MegaHandle replacedHandle = replacedNode->getHandle();

    const std::string folderName = "self_folder";
    std::unique_ptr<MegaNode> folderNode = createFolder(0, folderName, servedFolder.get());
    ASSERT_NE(folderNode, nullptr);
    ASSERT_NE(uploadFile(0, "child.txt", "child payload", folderNode.get()), nullptr);

    // A node per spelling of the destination, so a case that deletes its node leaves the others
    // to show what they do.
    const std::string dotName = "self_dot.txt";
    std::unique_ptr<MegaNode> dotNode = uploadFile(0, dotName, "dot payload", servedFolder.get());
    ASSERT_NE(dotNode, nullptr);
    const std::string absoluteName = "self_absolute.txt";
    std::unique_ptr<MegaNode> absoluteNode =
        uploadFile(0, absoluteName, "absolute payload", servedFolder.get());
    ASSERT_NE(absoluteNode, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(servedFolder.get()));
    ASSERT_NE(link, nullptr);
    const std::string baseUrl = ftpBaseUrl(link.get());
    ASSERT_FALSE(baseUrl.empty());
    const std::string servedPath = "/" + linkToken(link.get()) + "/" +
                                   base64Handle(servedFolder.get()) + "/" +
                                   std::string{servedFolder->getName()};

    const auto rename = [&](const std::string& from, const std::string& to)
    {
        return FtpTestClient::rawControlCommands(
            baseUrl,
            {"CWD " + servedPath + "\r\n", "RNFR " + from + "\r\n", "RNTO " + to + "\r\n"});
    };

    // The destination is the node itself: a file named plainly, through a relative path and
    // through an absolute path with the token, and a folder, which would take its subtree along.
    const std::vector<std::tuple<std::string, std::string, MegaHandle>> selfRenames{
        {fileName, fileName, fileHandle},
        {dotName, "./" + dotName, dotNode->getHandle()},
        {absoluteName, servedPath + "/" + absoluteName, absoluteNode->getHandle()},
        {folderName, folderName, folderNode->getHandle()},
    };
    for (const auto& [name, destination, handle]: selfRenames)
    {
        SCOPED_TRACE("RNTO " + destination);
        const FtpExchange exchange = rename(name, destination);
        EXPECT_EQ(CURLE_OK, exchange.curlCode) << exchange.controlLog;
        if (exchange.replies.size() != 3u)
        {
            ADD_FAILURE() << exchange.controlLog;
            continue;
        }
        EXPECT_EQ(0u, exchange.replies[1].rfind("350", 0)) << exchange.controlLog;
        EXPECT_EQ(0u, exchange.replies[2].rfind("250", 0)) << exchange.controlLog;

        auto node = makeUniqueFrom(api->getNodeByHandle(handle));
        if (!node)
        {
            ADD_FAILURE() << "Renaming " << name << " to " << destination << " deleted it";
            continue;
        }
        EXPECT_EQ(servedFolder->getHandle(), node->getParentHandle());
        EXPECT_EQ(name, std::string{node->getName() ? node->getName() : ""});
    }
    std::unique_ptr<MegaNodeList> children(api->getChildren(folderNode.get()));
    ASSERT_NE(children, nullptr);
    EXPECT_EQ(1, children->size()) << "The folder renamed to its own name lost its children";

    // Positive control: a rename onto another file still replaces that file.
    const FtpExchange replace = rename(fileName, replacedName);
    ASSERT_EQ(CURLE_OK, replace.curlCode) << replace.controlLog;
    ASSERT_EQ(3u, replace.replies.size()) << replace.controlLog;
    EXPECT_EQ(0u, replace.replies[1].rfind("350", 0)) << replace.controlLog;
    EXPECT_EQ(0u, replace.replies[2].rfind("250", 0)) << replace.controlLog;
    auto renamed = makeUniqueFrom(api->getNodeByHandle(fileHandle));
    ASSERT_TRUE(renamed);
    ASSERT_NE(renamed->getName(), nullptr);
    EXPECT_EQ(replacedName, std::string{renamed->getName()});
    auto replaced = makeUniqueFrom(api->getNodeByHandle(replacedHandle));
    EXPECT_FALSE(replaced) << "A rename onto an existing file no longer replaces it";
}

/**
 * A rename or move that fails forgets the node at its destination.
 *
 * RNTO keeps the node it found at the destination, to delete it once the rename succeeds. A
 * rename that fails must not leave it behind, or the next rename on the connection that succeeds
 * deletes it, a node that this rename never named.
 */
TEST_F(SdkFtpServerTest, FailedRenameDoesNotDeleteItsDestinationLater)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> servedFolder = createFolder(0, "served_failed_destination");
    ASSERT_NE(servedFolder, nullptr);
    std::unique_ptr<MegaNode> subFolder = createFolder(0, "sub", servedFolder.get());
    ASSERT_NE(subFolder, nullptr);
    std::unique_ptr<MegaNode> innerNode =
        uploadFile(0, "inner.txt", "inner payload", subFolder.get());
    ASSERT_NE(innerNode, nullptr);
    std::unique_ptr<MegaNode> fileNode = uploadFile(0, "a.txt", "a payload", servedFolder.get());
    ASSERT_NE(fileNode, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(servedFolder.get()));
    ASSERT_NE(link, nullptr);
    const std::string baseUrl = ftpBaseUrl(link.get());
    ASSERT_FALSE(baseUrl.empty());
    const std::string servedPath = "/" + linkToken(link.get()) + "/" +
                                   base64Handle(servedFolder.get()) + "/" +
                                   std::string{servedFolder->getName()};

    // Moving a folder into itself fails, after RNTO found sub/inner.txt at the destination. The
    // rename that follows succeeds.
    const FtpExchange exchange = FtpTestClient::rawControlCommands(baseUrl,
                                                                   {"CWD " + servedPath + "\r\n",
                                                                    "RNFR sub\r\n",
                                                                    "RNTO sub/inner.txt\r\n",
                                                                    "RNFR a.txt\r\n",
                                                                    "RNTO b.txt\r\n"});
    ASSERT_EQ(CURLE_OK, exchange.curlCode) << exchange.controlLog;
    ASSERT_EQ(5u, exchange.replies.size()) << exchange.controlLog;
    EXPECT_EQ(0u, exchange.replies[1].rfind("350", 0)) << exchange.controlLog;
    EXPECT_NE(0u, exchange.replies[2].rfind("250", 0))
        << "Moving a folder into itself succeeded. Control log:\n"
        << exchange.controlLog;
    EXPECT_EQ(0u, exchange.replies[4].rfind("250", 0)) << exchange.controlLog;

    auto renamed = makeUniqueFrom(api->getNodeByHandle(fileNode->getHandle()));
    ASSERT_TRUE(renamed);
    EXPECT_EQ("b.txt", std::string{renamed->getName() ? renamed->getName() : ""});
    auto inner = makeUniqueFrom(api->getNodeByHandle(innerNode->getHandle()));
    EXPECT_TRUE(inner) << "A later rename deleted the destination of a rename that failed";
}

/**
 * A command sent without its argument names no node.
 *
 * Without an argument the path is empty, and an empty path used to resolve to the working
 * directory without the checks every other path goes through. So once the link of the working
 * directory was revoked, DELE, RMD and SIZE without an argument still acted on it.
 */
TEST_F(SdkFtpServerTest, ArgumentlessCommandsDoNotReachARevokedWorkingDirectory)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> file = uploadFile(0, "argumentless_file.txt", "argumentless");
    ASSERT_NE(file, nullptr);
    std::unique_ptr<MegaNode> folder = createFolder(0, "argumentless_folder");
    ASSERT_NE(folder, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    // Changes into the link of node, revokes it once the server has answered, then sends the
    // remaining commands on the same connection.
    const auto runAfterRevoking = [api](MegaNode* node, const std::vector<std::string>& commands)
    {
        std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(node));
        EXPECT_NE(link, nullptr);
        if (!link)
        {
            return FtpExchange{};
        }

        std::vector<std::string> sequence{"CWD /" + linkToken(link.get()) + "/" +
                                          base64Handle(node) + "\r\n"};
        sequence.insert(sequence.end(), commands.begin(), commands.end());
        const MegaHandle handle = node->getHandle();
        return FtpTestClient::rawControlCommands(
            ftpBaseUrl(link.get()),
            sequence,
            [api, handle](const size_t commandIndex, const std::string&)
            {
                if (commandIndex == 0)
                {
                    api->ftpServerRemoveAllowedNode(handle);
                }
            });
    };

    const FtpExchange onFile = runAfterRevoking(file.get(), {"SIZE\r\n", "DELE\r\n"});
    ASSERT_EQ(CURLE_OK, onFile.curlCode) << onFile.controlLog;
    ASSERT_EQ(3u, onFile.replies.size()) << onFile.controlLog;
    EXPECT_EQ(0u, onFile.replies[0].rfind("250", 0)) << onFile.controlLog;
    EXPECT_EQ(0u, onFile.replies[1].rfind("550", 0)) << "SIZE reached the revoked file:\n"
                                                     << onFile.controlLog;
    EXPECT_EQ(0u, onFile.replies[2].rfind("550", 0)) << "DELE reached the revoked file:\n"
                                                     << onFile.controlLog;
    std::unique_ptr<MegaNode> fileAfter(api->getNodeByHandle(file->getHandle()));
    EXPECT_NE(fileAfter, nullptr) << "DELE deleted the revoked file";

    const FtpExchange onFolder = runAfterRevoking(folder.get(), {"RMD\r\n"});
    ASSERT_EQ(CURLE_OK, onFolder.curlCode) << onFolder.controlLog;
    ASSERT_EQ(2u, onFolder.replies.size()) << onFolder.controlLog;
    EXPECT_EQ(0u, onFolder.replies[1].rfind("550", 0)) << "RMD reached the revoked folder:\n"
                                                       << onFolder.controlLog;
    std::unique_ptr<MegaNode> folderAfter(api->getNodeByHandle(folder->getHandle()));
    EXPECT_NE(folderAfter, nullptr) << "RMD deleted the revoked folder";
}

/**
 * The data connection streams only the file the last RETR named, and only while its link is
 * authorized.
 *
 * Streaming starts when the client connects to the data port, after RETR has answered. A RETR
 * that failed used to leave the file of an earlier RETR in place, and a link revoked in between
 * was not checked again, so either way the data connection could still deliver a file the session
 * was no longer allowed to read.
 *
 * Nothing is streamed when the test passes. Streaming is what aborts a build with assertions, see
 * FtpServerDownloadsAFile, so without the fix the test crashes instead of failing an expectation.
 */
TEST_F(SdkFtpServerTest, DataConnectionStreamsOnlyAnAuthorizedDownload)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> folder = createFolder(0, "data_connection_folder");
    ASSERT_NE(folder, nullptr);
    const std::string canary = "data connection canary";
    ASSERT_NE(uploadFile(0, "canary.txt", canary, folder.get()), nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    // Runs the commands on one connection. After command dataIndex, revokes the folder when asked,
    // then reads the data port that the PASV at index 1 opened.
    const auto readAfter = [api, &folder](const std::vector<std::string>& commands,
                                          const size_t dataIndex,
                                          const bool revoke,
                                          std::string& data)
    {
        std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(folder.get()));
        EXPECT_NE(link, nullptr);
        if (!link)
        {
            return FtpExchange{};
        }

        // The handle directory holds the folder by name, its files are one level below.
        std::vector<std::string> sequence{"CWD /" + linkToken(link.get()) + "/" +
                                              base64Handle(folder.get()) + "/" + folder->getName() +
                                              "\r\n",
                                          "PASV\r\n"};
        sequence.insert(sequence.end(), commands.begin(), commands.end());
        std::string pasvReply;
        const MegaHandle handle = folder->getHandle();
        return FtpTestClient::rawControlCommands(
            ftpBaseUrl(link.get()),
            sequence,
            [&, handle](const size_t commandIndex, const std::string& reply)
            {
                if (commandIndex == 1)
                {
                    pasvReply = reply;
                }

                if (commandIndex == dataIndex)
                {
                    if (revoke)
                    {
                        api->ftpServerRemoveAllowedNode(handle);
                    }
                    data = FtpTestClient::readPassiveData(pasvReply);
                }
            });
    };

    // The link is revoked between RETR and the data connection.
    {
        std::string data;
        const FtpExchange exchange = readAfter({"RETR canary.txt\r\n"}, 2, true, data);
        ASSERT_EQ(CURLE_OK, exchange.curlCode) << exchange.controlLog;
        EXPECT_NE(exchange.controlLog.find("150 "), std::string::npos) << exchange.controlLog;
        EXPECT_EQ(data.find(canary), std::string::npos) << "A revoked download was streamed";
    }

    // A RETR that fails after one that succeeded.
    {
        std::string data;
        const FtpExchange exchange =
            readAfter({"RETR canary.txt\r\n", "RETR missing.txt\r\n"}, 3, false, data);
        ASSERT_EQ(CURLE_OK, exchange.curlCode) << exchange.controlLog;
        ASSERT_EQ(4u, exchange.replies.size()) << exchange.controlLog;
        EXPECT_EQ(0u, exchange.replies[3].rfind("550", 0)) << exchange.controlLog;
        EXPECT_EQ(data.find(canary), std::string::npos)
            << "A failed RETR streamed the file of the RETR before it";
    }
}

/**
 * STOR is authorized again when its upload starts.
 *
 * STOR only names the destination folder. The data comes later on the data connection, and the
 * upload starts when that connection closes. The link may be revoked or expire in between, and the
 * upload must then be refused, the same way a download is refused when its link goes away before
 * streaming starts. Both forms of STOR are covered: a bare name after changing into the folder,
 * authorized by the token of the session, and a whole path, authorized by the token it carries.
 */
TEST_F(SdkFtpServerTest, StorIsAuthorizedAgainWhenItsUploadStarts)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> folder = createFolder(0, "stor_reauthorized_folder");
    ASSERT_NE(folder, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    const MegaHandle handle = folder->getHandle();
    const std::string content = "stor reauthorization payload";
    const auto store = [&](const std::string& name, const long fileMethod, const bool revoke)
    {
        std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(folder.get()));
        EXPECT_NE(link, nullptr);
        if (!link)
        {
            return FtpExchange{};
        }

        return FtpTestClient::upload(std::string(link.get()) + "/" + name,
                                     content,
                                     fileMethod,
                                     [api, handle, revoke]()
                                     {
                                         if (revoke)
                                         {
                                             api->ftpServerRemoveAllowedNode(handle);
                                         }
                                     });
    };

    for (const long fileMethod: {CURLFTPMETHOD_MULTICWD, CURLFTPMETHOD_NOCWD})
    {
        SCOPED_TRACE(fileMethod == CURLFTPMETHOD_NOCWD ? "STOR of a whole path" :
                                                         "STOR of a bare name");
        const std::string suffix = std::to_string(fileMethod) + ".txt";

        // The final reply comes once the upload has finished, so the node would already exist.
        const std::string revokedName = "revoked_" + suffix;
        const FtpExchange revoked = store(revokedName, fileMethod, true);
        EXPECT_NE(revoked.controlLog.find("150 Opening data connection for storing"),
                  std::string::npos)
            << revoked.controlLog;
        EXPECT_EQ(550, revoked.ftpCode) << revoked.controlLog;
        std::unique_ptr<MegaNode> revokedNode(api->getChildNode(folder.get(), revokedName.c_str()));
        EXPECT_EQ(revokedNode, nullptr) << "STOR uploaded into a folder revoked after STOR";

        // Positive control: the same upload without the revoke is stored.
        const std::string keptName = "kept_" + suffix;
        const FtpExchange kept = store(keptName, fileMethod, false);
        EXPECT_EQ(250, kept.ftpCode) << kept.controlLog;
        std::unique_ptr<MegaNode> keptNode(api->getChildNode(folder.get(), keptName.c_str()));
        EXPECT_NE(keptNode, nullptr) << "An authorized STOR stored nothing";
    }
}

/**
 * One control connection can use a second local link without losing the link it works in.
 *
 * A command whose path carries the token of another link is authorized by that token for that
 * command only. If the token replaced the one of the session, every later command relative to the
 * working directory, which sits under the first link, would be refused. A client that named a node
 * of a second link once could then no longer reach the folder it is in. A rename that starts with
 * a path under the second link still has to complete, because RNTO checks the node against the
 * token RNFR was authorized with.
 */
TEST_F(SdkFtpServerTest, SecondLinkOnOneConnectionKeepsTheWorkingLink)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> workingFolder = createFolder(0, "served_working_link");
    ASSERT_NE(workingFolder, nullptr);
    std::unique_ptr<MegaNode> otherFolder = createFolder(0, "served_other_link");
    ASSERT_NE(otherFolder, nullptr);

    const std::string workingName = "working.txt";
    const std::string workingContent = "working link payload";
    ASSERT_NE(uploadFile(0, workingName, workingContent, workingFolder.get()), nullptr);

    // A different size than the working file, so each SIZE reply shows which file it measured.
    const std::string otherName = "other.txt";
    const std::string otherContent = "payload of the other link, longer";
    std::unique_ptr<MegaNode> otherNode = uploadFile(0, otherName, otherContent, otherFolder.get());
    ASSERT_NE(otherNode, nullptr);

    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> workingLink(api->ftpServerGetLocalLink(workingFolder.get()));
    ASSERT_NE(workingLink, nullptr);
    std::unique_ptr<char[]> otherLink(api->ftpServerGetLocalLink(otherFolder.get()));
    ASSERT_NE(otherLink, nullptr);
    ASSERT_NE(linkToken(workingLink.get()), linkToken(otherLink.get()));

    const std::string baseUrl = ftpBaseUrl(workingLink.get());
    ASSERT_FALSE(baseUrl.empty());
    const std::string workingPath = "/" + linkToken(workingLink.get()) + "/" +
                                    base64Handle(workingFolder.get()) + "/" +
                                    std::string{workingFolder->getName()};
    const std::string otherPath = "/" + linkToken(otherLink.get()) + "/" +
                                  base64Handle(otherFolder.get()) + "/" +
                                  std::string{otherFolder->getName()};

    const std::string newFolderName = "made_in_working_link";
    const std::string renamedName = "other_renamed.txt";
    const FtpExchange exchange =
        FtpTestClient::rawControlCommands(baseUrl,
                                          {"CWD " + workingPath + "\r\n",
                                           "SIZE " + otherPath + "/" + otherName + "\r\n",
                                           "SIZE " + workingName + "\r\n",
                                           "MKD " + newFolderName + "\r\n",
                                           "RNFR " + otherPath + "/" + otherName + "\r\n",
                                           "RNTO " + renamedName + "\r\n",
                                           "SIZE " + workingName + "\r\n"});
    ASSERT_EQ(CURLE_OK, exchange.curlCode)
        << "Control sequence failed: " << curl_easy_strerror(exchange.curlCode) << "\n"
        << exchange.controlLog;
    ASSERT_EQ(exchange.replies.size(), 7u) << exchange.controlLog;

    const auto startsWith = [](const std::string& reply, const std::string& prefix)
    {
        return reply.compare(0, prefix.size(), prefix) == 0;
    };
    const std::string workingSize = "213 " + std::to_string(workingContent.size());

    EXPECT_TRUE(startsWith(exchange.replies[0], "250"))
        << "CWD into the working link failed. Control log:\n"
        << exchange.controlLog;
    EXPECT_TRUE(startsWith(exchange.replies[1], "213 " + std::to_string(otherContent.size())))
        << "SIZE through the other link failed. Control log:\n"
        << exchange.controlLog;
    EXPECT_TRUE(startsWith(exchange.replies[2], workingSize))
        << "A relative path in the working link was refused after the other link was used. "
           "Control log:\n"
        << exchange.controlLog;
    EXPECT_TRUE(startsWith(exchange.replies[3], "257"))
        << "MKD in the working directory was refused after the other link was used. Control log:\n"
        << exchange.controlLog;
    EXPECT_TRUE(startsWith(exchange.replies[4], "350"))
        << "RNFR through the other link was refused. Control log:\n"
        << exchange.controlLog;
    EXPECT_TRUE(startsWith(exchange.replies[5], "250"))
        << "RNTO of a node named through the other link was refused. Control log:\n"
        << exchange.controlLog;
    EXPECT_TRUE(startsWith(exchange.replies[6], workingSize))
        << "The rename through the other link moved the session away from the working link. "
           "Control log:\n"
        << exchange.controlLog;

    std::unique_ptr<MegaNode> newFolder{
        api->getChildNode(workingFolder.get(), newFolderName.c_str())};
    EXPECT_NE(newFolder, nullptr) << "MKD did not create the folder in the working directory";

    std::unique_ptr<MegaNode> renamedNode{api->getNodeByHandle(otherNode->getHandle())};
    ASSERT_NE(renamedNode, nullptr);
    ASSERT_NE(renamedNode->getName(), nullptr);
    EXPECT_EQ(renamedName, std::string{renamedNode->getName()})
        << "The node named through the other link was not renamed";
    EXPECT_EQ(otherFolder->getHandle(), renamedNode->getParentHandle())
        << "The rename moved the node out of its folder";
}

/**
 * A local link with the lifetime turned off survives an idle period that ends a link with a
 * lifetime. This is what an application holding a long lived FTP mount needs.
 *
 * The lifetime is set before the server starts, which is also how such an application does it, so
 * the test covers the setting reaching a server that did not exist when it was made.
 */
TEST_F(SdkFtpServerTest, LocalLinkNeverExpiresWhenTtlIsDisabled)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> uploadedNode = uploadFile(0, "test_ftp_no_ttl.txt", "no ttl content");
    ASSERT_NE(uploadedNode, nullptr);

    const std::chrono::seconds shortTtl{3};
    // Enough over the lifetime that the check does not depend on scheduling jitter, including
    // under sanitizers.
    const auto idleGap = shortTtl + std::chrono::seconds(3);

    api->ftpServerSetLinkTtl(static_cast<int>(shortTtl.count()));
    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> expiringLink(api->ftpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(expiringLink, nullptr);
    const std::string expiringUrl = expiringLink.get();
    ASSERT_EQ(CURLE_OK, ftpAccess(expiringUrl, CURLFTPMETHOD_NOCWD));

    std::this_thread::sleep_for(idleGap);
    EXPECT_NE(CURLE_OK, ftpAccess(expiringUrl, CURLFTPMETHOD_NOCWD))
        << "A link with a lifetime of a few seconds was still served after the idle gap";

    // The same wait once the lifetime is turned off.
    api->ftpServerSetLinkTtl(MegaApi::LOCAL_LINK_TTL_NEVER);
    std::unique_ptr<char[]> permanentLink(api->ftpServerGetLocalLink(uploadedNode.get()));
    ASSERT_NE(permanentLink, nullptr);
    const std::string permanentUrl = permanentLink.get();
    ASSERT_EQ(CURLE_OK, ftpAccess(permanentUrl, CURLFTPMETHOD_NOCWD));

    std::this_thread::sleep_for(idleGap);
    EXPECT_EQ(CURLE_OK, ftpAccess(permanentUrl, CURLFTPMETHOD_NOCWD))
        << "A link set never to expire was refused when idle";
}

/**
 * A local link expires after a period of inactivity, while active use keeps it alive.
 *
 * The FTP counterpart of the HTTP test of the same name, in the mode that requires the token. A
 * path that carries the token and changing into the token directory refresh the link in different
 * places, so each of them keeps the link alive on its own for twice the TTL.
 */
TEST_F(SdkFtpServerTest, LocalLinkExpiresAfterIdleTtl)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> node = uploadFile(0, "test_ftp_ttl.txt", "ftp ttl content");
    ASSERT_NE(node, nullptr);

    const std::chrono::seconds ttl{5};
    api->ftpServerSetLinkTtl(static_cast<int>(ttl.count()));
    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    const auto throughPath = [&url]()
    {
        return ftpAccess(url, CURLFTPMETHOD_NOCWD) == CURLE_OK;
    };
    const auto intoTokenDirectory = [&url]()
    {
        return FtpTestClient::runControlCommands(ftpBaseUrl(url), {enterTokenCommand(url)})
                   .curlCode == CURLE_OK;
    };

    // Uses the link every second for twice the TTL, so the later uses come after a link that is
    // not refreshed would have expired.
    const auto useFor = [ttl](const std::string& how, const std::function<bool()>& use)
    {
        SCOPED_TRACE(how);
        const auto activeSince = std::chrono::steady_clock::now();
        int sentAfterTtl = 0;
        while (std::chrono::steady_clock::now() < activeSince + 2 * ttl)
        {
            if (std::chrono::steady_clock::now() > activeSince + ttl)
            {
                sentAfterTtl++;
            }
            EXPECT_TRUE(use()) << "A link in use expired";
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        EXPECT_GT(sentAfterTtl, 0) << "No request was sent later than the TTL, the loop was too "
                                      "slow to test the refresh";
    };
    useFor("path with the token", throughPath);
    useFor("CWD into the token directory", intoTokenDirectory);

    // After staying idle longer than the timeout, the link is rejected both ways.
    std::this_thread::sleep_for(ttl + std::chrono::seconds(3));
    EXPECT_FALSE(throughPath());
    EXPECT_FALSE(intoTokenDirectory());

    // A freshly created link works again, so the server itself is still serving.
    std::unique_ptr<char[]> freshLink(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(freshLink, nullptr);
    EXPECT_EQ(CURLE_OK, ftpAccess(freshLink.get(), CURLFTPMETHOD_NOCWD));
}

/**
 * A link in use does not expire in TCP_SERVER_ALLOW_ALL either.
 *
 * That mode does not check the token, but its requests still refresh the idle deadline of the link
 * they use. Two ways of using the link are covered: a path that carries the token, and changing
 * into the link first, so later commands use the token of the session.
 */
TEST_F(SdkFtpServerTest, AllowAllLinkInUseDoesNotExpire)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    std::unique_ptr<MegaNode> node = uploadFile(0, "test_ftp_allow_all_ttl.txt", "allow all ttl");
    ASSERT_NE(node, nullptr);

    const std::chrono::seconds ttl{3};
    api->ftpServerSetLinkTtl(static_cast<int>(ttl.count()));
    auto server = scopedFtpServer(api);
    ASSERT_TRUE(server);
    api->ftpServerSetRestrictedMode(MegaApi::TCP_SERVER_ALLOW_ALL);

    std::unique_ptr<char[]> link(api->ftpServerGetLocalLink(node.get()));
    ASSERT_NE(link, nullptr);
    const std::string url = link.get();

    // Uses the link every second for twice the lifetime.
    const auto useFor = [&url, ttl](const long fileMethod)
    {
        const auto until = std::chrono::steady_clock::now() + 2 * ttl;
        while (std::chrono::steady_clock::now() < until)
        {
            EXPECT_EQ(CURLE_OK, ftpAccess(url, fileMethod));
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    };

    useFor(CURLFTPMETHOD_NOCWD);
    EXPECT_TRUE(isFtpAllowedNode(api, node->getHandle()))
        << "A link used through paths with its token expired";

    useFor(CURLFTPMETHOD_MULTICWD);
    EXPECT_TRUE(isFtpAllowedNode(api, node->getHandle()))
        << "A link used through the working directory expired";

    // Positive control: the lifetime is in force in this mode, so the link expires once idle.
    std::this_thread::sleep_for(ttl + std::chrono::seconds(3));
    EXPECT_FALSE(isFtpAllowedNode(api, node->getHandle()));
}

/**
 * The FTP link lifetime is a setting of its own: it answers in seconds, it takes a value before the
 * server runs, it keeps it once the server has stopped, and it is separate from the one of the HTTP
 * server.
 */
TEST_F(SdkFtpServerTest, LocalLinkTtlSettingIsReportedInSeconds)
{
    ASSERT_NO_FATAL_FAILURE(getAccountsForTest(1));

    MegaApi* api = megaApi[0].get();

    const int defaultTtl = api->ftpServerGetLinkTtl();
    EXPECT_GT(defaultTtl, 0);

    api->ftpServerSetLinkTtl(120);
    EXPECT_EQ(120, api->ftpServerGetLinkTtl());
    EXPECT_EQ(defaultTtl, api->httpServerGetLinkTtl()) << "The FTP setting changed the HTTP one";

    api->ftpServerSetLinkTtl(MegaApi::LOCAL_LINK_TTL_NEVER);
    EXPECT_EQ(MegaApi::LOCAL_LINK_TTL_NEVER, api->ftpServerGetLinkTtl());

    api->ftpServerSetLinkTtl(-3600);
    EXPECT_EQ(MegaApi::LOCAL_LINK_TTL_NEVER, api->ftpServerGetLinkTtl());

    api->ftpServerSetLinkTtl(MegaApi::LOCAL_LINK_TTL_DEFAULT);
    EXPECT_EQ(defaultTtl, api->ftpServerGetLinkTtl());

    api->ftpServerSetLinkTtl(MegaApi::LOCAL_LINK_TTL_NEVER);
    {
        auto server = scopedFtpServer(api);
        ASSERT_TRUE(server);
        EXPECT_EQ(MegaApi::LOCAL_LINK_TTL_NEVER, api->ftpServerGetLinkTtl());
    }
    EXPECT_EQ(MegaApi::LOCAL_LINK_TTL_NEVER, api->ftpServerGetLinkTtl());
}
