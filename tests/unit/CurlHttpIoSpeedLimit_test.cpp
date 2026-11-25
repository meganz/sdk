/**
 * (c) 2026 by MEGA Privacy Kft, Csomad, Hungary
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * A transfer that goes over the speed limit pauses itself in its write callback. The other
 * requests of the same direction must keep running meanwhile, above all new connections, which
 * have a connect timeout. This test drives a bare CurlHttpIO against a local HTTP server.
 */

#include "mega.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{

using namespace std::chrono_literals;

// The server sends an empty response in parts, with a short sleep after each one. On some CI agents
// a short sleep takes far longer than asked, so such a response needs a wide margin.
constexpr auto kSlowResponseTimeout = 5s;

// Never block inside send(): a paused client stops reading, and a blocked server thread would no
// longer notice mStop.
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL | MSG_DONTWAIT;
#else
constexpr int kSendFlags = MSG_DONTWAIT;
#endif

// A plain HTTP server on 127.0.0.1. A request for /stream gets a body that never ends, as fast as
// the client reads it. Any other request gets an empty 200 response, sent in small parts with a
// pause between them, so the client has to read the socket many times to get it.
class LocalHttpServer
{
public:
    LocalHttpServer()
    {
        mListenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (mListenFd < 0)
        {
            return;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        socklen_t addrLen = sizeof(addr);
        if (::bind(mListenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) ||
            ::listen(mListenFd, 16) ||
            ::getsockname(mListenFd, reinterpret_cast<sockaddr*>(&addr), &addrLen))
        {
            return;
        }

        mPort = ntohs(addr.sin_port);
        mAcceptThread = std::thread(
            [this]()
            {
                acceptConnections();
            });
    }

    ~LocalHttpServer()
    {
        mStop = true;
        if (mAcceptThread.joinable())
        {
            mAcceptThread.join();
        }

        std::lock_guard<std::mutex> lock(mMutex);
        for (auto& connection: mConnections)
        {
            connection.join();
        }

        if (mListenFd >= 0)
        {
            ::close(mListenFd);
        }
    }

    int port() const
    {
        return mPort;
    }

    std::string url(const std::string& path) const
    {
        return "http://127.0.0.1:" + std::to_string(mPort) + path;
    }

private:
    // Waits up to 50 ms, so every loop notices mStop soon.
    static bool waitFor(int fd, short events)
    {
        pollfd p{fd, events, 0};
        return ::poll(&p, 1, 50) > 0;
    }

    void acceptConnections()
    {
        while (!mStop)
        {
            if (!waitFor(mListenFd, POLLIN))
            {
                continue;
            }

            const int fd = ::accept(mListenFd, nullptr, nullptr);
            if (fd < 0)
            {
                continue;
            }

#ifdef SO_NOSIGPIPE
            const int one = 1;
            ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            std::lock_guard<std::mutex> lock(mMutex);
            mConnections.emplace_back(
                [this, fd]()
                {
                    serve(fd);
                    ::close(fd);
                });
        }
    }

    bool sendAll(int fd, const std::string& data)
    {
        size_t sent = 0;
        while (sent < data.size() && !mStop)
        {
            if (!waitFor(fd, POLLOUT))
            {
                continue;
            }

            const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, kSendFlags);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            {
                continue;
            }
            if (n <= 0)
            {
                return false;
            }
            sent += static_cast<size_t>(n);
        }
        return sent == data.size();
    }

    void serve(int fd)
    {
        std::string head;
        while (head.find("\r\n\r\n") == std::string::npos)
        {
            if (mStop)
            {
                return;
            }

            if (!waitFor(fd, POLLIN))
            {
                continue;
            }

            char buffer[1024];
            const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0)
            {
                return;
            }
            head.append(buffer, static_cast<size_t>(n));
        }

        if (head.find(" /stream ") == std::string::npos)
        {
            const int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            std::vector<std::string> parts{"HTTP/1.1 200 OK\r\n", "Content-Length: 0\r\n"};
            for (int i = 0; i < 6; i++)
            {
                parts.push_back("X-Part: " + std::to_string(i) + "\r\n");
            }
            parts.push_back("\r\n");

            for (const auto& part: parts)
            {
                if (!sendAll(fd, part))
                {
                    return;
                }
                std::this_thread::sleep_for(25ms);
            }
            return;
        }

        if (!sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 1000000000\r\n\r\n"))
        {
            return;
        }

        const std::string chunk(16384, 'x');
        while (!mStop && sendAll(fd, chunk))
        {}
    }

    int mListenFd{-1};
    int mPort{0};
    std::atomic<bool> mStop{false};
    std::thread mAcceptThread;
    std::mutex mMutex;
    std::vector<std::thread> mConnections;
};

// Tells whether the speed limit has paused a download. That state is protected in CurlHttpIO.
class ObservedCurlHttpIO: public mega::CurlHttpIO
{
public:
    bool isDownloadPaused() const
    {
        return arerequestspaused[mega::GET];
    }
};

// A download request as a transfer slot sends it: a binary POST without a body, which CurlHttpIO
// runs in the GET direction.
std::unique_ptr<mega::HttpReq> makeDownloadRequest(mega::HttpIO& io, const std::string& url)
{
    auto req = std::make_unique<mega::HttpReq>(true);
    req->type = mega::REQ_BINARY;
    req->posturl = url;
    req->httpio = &io;
    req->method = mega::METHOD_POST;
    return req;
}

class CurlHttpIoSpeedLimit: public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_GT(mServer.port(), 0) << "The local HTTP server could not listen";
        // A bare CurlHttpIO has proxytype AUTO, which lets libcurl follow *_proxy environment
        // variables on CI hosts. The requests must go to the local server directly.
        mega::Proxy noProxy;
        noProxy.setProxyType(mega::Proxy::NONE);
        mIo.setproxy(noProxy);
    }

    // Runs the loop of the client thread until done() or the timeout. mSawDownloadPaused records
    // whether the speed limit paused a download after any pass.
    bool driveUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!done())
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return false;
            }

            mega::Waiter::bumpds();
            mWaiter.init(1);
            mWaiter.wakeupby(&mIo, mega::Waiter::NEEDEXEC);
            mWaiter.wait();
            mega::Waiter::bumpds();
            mIo.doio();
            mSawDownloadPaused = mSawDownloadPaused || mIo.isDownloadPaused();
        }
        return true;
    }

    // The server is declared first, so it stops after the HttpIO has closed its connections.
    LocalHttpServer mServer;
    mega::PosixWaiter mWaiter;
    ObservedCurlHttpIO mIo;
    bool mSawDownloadPaused{false};
};

TEST_F(CurlHttpIoSpeedLimit, PausedDownloadDoesNotStallANewConnection)
{
    // Positive control: the server and the loop complete a request when nothing is throttled.
    auto control = makeDownloadRequest(mIo, mServer.url("/control"));
    mIo.post(control.get());
    ASSERT_TRUE(driveUntil(
        [&control]()
        {
            return control->status != mega::REQ_INFLIGHT;
        },
        kSlowResponseTimeout));
    ASSERT_EQ(control->status, mega::REQ_SUCCESS);

    // The stream is always ready to read, so it goes over this limit in every pass and stays
    // paused for most of the time.
    mIo.setmaxdownloadspeed(1000);
    auto throttled = makeDownloadRequest(mIo, mServer.url("/stream"));
    mIo.post(throttled.get());
    ASSERT_TRUE(driveUntil(
        [this]()
        {
            return mIo.isDownloadPaused();
        },
        5s))
        << "The speed limit never paused the stream";
    ASSERT_GT(throttled->bufpos, 0);

    // A request that needs a new connection while the stream is paused. Its response has no
    // body, so the speed limit itself never holds it back.
    mSawDownloadPaused = false;
    auto newConnection = makeDownloadRequest(mIo, mServer.url("/new"));
    mIo.post(newConnection.get());
    EXPECT_TRUE(driveUntil(
        [&newConnection]()
        {
            return newConnection->status != mega::REQ_INFLIGHT;
        },
        kSlowResponseTimeout))
        << "A new connection stalled while another download was paused by the speed limit";
    EXPECT_EQ(newConnection->status, mega::REQ_SUCCESS);
    EXPECT_TRUE(mSawDownloadPaused) << "The stream was not paused while the new request ran";
    EXPECT_EQ(throttled->status, mega::REQ_INFLIGHT);
}

} // namespace
