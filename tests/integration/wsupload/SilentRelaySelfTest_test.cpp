/**
 * @file SilentRelaySelfTest_test.cpp
 * @brief SilentRelaySelfTest: every SilentRelay mode against a loopback upstream stub (SDK-6775).
 *
 * No account and no network beyond loopback. The client side is a plain TCP socket that opens a
 * CONNECT tunnel through the relay; the upstream is an in-process stub that records what it
 * receives and sends or closes on request.
 */

#include "headers/SilentRelay.h"
#include "headers/SilentRelayControl.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace
{

using namespace std::chrono_literals;
using sdk_test::kRelayAbsorbAll;
using sdk_test::RelayArm;
using sdk_test::RelayMode;
using sdk_test::RelayValidity;
using sdk_test::SilentRelay;
using sdk_test::TunnelInfo;

// How long a "nothing arrives" check waits.
constexpr auto kQuiet = 300ms;
constexpr auto kTimeout = 5s;

#ifdef _WIN32
using Sock = SOCKET;
const Sock kNoSock = INVALID_SOCKET;
using PollFd = WSAPOLLFD;
constexpr short kIn = POLLRDNORM;
constexpr short kOut = POLLWRNORM;
constexpr int kShutWrite = SD_SEND;

void closeSock(Sock s)
{
    ::closesocket(s);
}

int pollSocks(PollFd* fds, std::size_t count, int timeoutMs)
{
    return ::WSAPoll(fds, static_cast<ULONG>(count), timeoutMs);
}

bool lastWouldBlock()
{
    const int e = ::WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINTR;
}

void setNonBlocking(Sock s)
{
    u_long on = 1;
    ::ioctlsocket(s, FIONBIO, &on);
}

long sendRaw(Sock s, const char* data, std::size_t len)
{
    return ::send(s, data, static_cast<int>(len), 0);
}

long recvRaw(Sock s, char* data, std::size_t len)
{
    return ::recv(s, data, static_cast<int>(len), 0);
}

void noSigpipe(Sock) {}
#else
using Sock = int;
constexpr Sock kNoSock = -1;
using PollFd = pollfd;
constexpr short kIn = POLLIN;
constexpr short kOut = POLLOUT;
constexpr int kShutWrite = SHUT_WR;
#ifdef MSG_NOSIGNAL
constexpr int kNoSignal = MSG_NOSIGNAL;
#else
constexpr int kNoSignal = 0;
#endif

void closeSock(Sock s)
{
    ::close(s);
}

int pollSocks(PollFd* fds, std::size_t count, int timeoutMs)
{
    return ::poll(fds, static_cast<nfds_t>(count), timeoutMs);
}

bool lastWouldBlock()
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

void setNonBlocking(Sock s)
{
    const int flags = ::fcntl(s, F_GETFL, 0);
    ::fcntl(s, F_SETFL, flags | O_NONBLOCK);
}

long sendRaw(Sock s, const char* data, std::size_t len)
{
    return static_cast<long>(::send(s, data, len, kNoSignal));
}

long recvRaw(Sock s, char* data, std::size_t len)
{
    return static_cast<long>(::recv(s, data, len, 0));
}

void noSigpipe([[maybe_unused]] Sock s)
{
#if !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
    int on = 1;
    ::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
}
#endif

void closeAbortively(Sock s)
{
    linger lingerOption{};
    lingerOption.l_onoff = 1;
    lingerOption.l_linger = 0;
    ::setsockopt(s,
                 SOL_SOCKET,
                 SO_LINGER,
                 reinterpret_cast<const char*>(&lingerOption),
                 static_cast<socklen_t>(sizeof(lingerOption)));
    closeSock(s);
}

void closeGracefully(Sock s)
{
    ::shutdown(s, kShutWrite);
    closeSock(s);
}

sockaddr_in loopback(std::uint16_t port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    addr.sin_port = htons(port);
    return addr;
}

std::uint16_t localPortOf(Sock s)
{
    sockaddr_in addr{};
    socklen_t len = static_cast<socklen_t>(sizeof(addr));
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
    {
        return 0;
    }
    return static_cast<std::uint16_t>(ntohs(addr.sin_port));
}

// Holds a Winsock reference for the sockets of the test itself.
class WinsockScope
{
public:
    WinsockScope()
    {
#ifdef _WIN32
        WSADATA data{};
        mStarted = ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
#endif
    }

    ~WinsockScope()
    {
#ifdef _WIN32
        if (mStarted)
        {
            ::WSACleanup();
        }
#endif
    }

    WinsockScope(const WinsockScope&) = delete;
    WinsockScope& operator=(const WinsockScope&) = delete;

private:
    [[maybe_unused]] bool mStarted{false};
};

// Deterministic bytes; a duplicated or reordered block shows as a mismatch.
std::string pattern(std::size_t size, std::uint32_t seed)
{
    std::string data(size, '\0');
    std::uint32_t x = seed * 2654435761u + 1u;
    for (char& c: data)
    {
        x = x * 1664525u + 1013904223u;
        c = static_cast<char>(x >> 24);
    }
    return data;
}

::testing::AssertionResult sameBytes(const std::string& actual, const std::string& expected)
{
    if (actual == expected)
    {
        return ::testing::AssertionSuccess();
    }
    const auto diff = std::mismatch(actual.begin(), actual.end(), expected.begin(), expected.end());
    return ::testing::AssertionFailure()
           << "got " << actual.size() << " bytes, expected " << expected.size()
           << "; first difference at offset " << (diff.first - actual.begin());
}

template<class Predicate>
bool eventually(Predicate&& predicate, std::chrono::milliseconds timeout = kTimeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate())
    {
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return predicate();
        }
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

TunnelInfo tunnelOf(const SilentRelay& relay, std::uint16_t clientPort)
{
    return relay.tunnelByClientPort(clientPort).value_or(TunnelInfo{});
}

std::string describe(const SilentRelay& relay, std::uint16_t clientPort)
{
    const auto info = relay.tunnelByClientPort(clientPort);
    return info ? sdk_test::formatTunnelLine(*info) :
                  "no tunnel for client port " + std::to_string(clientPort);
}

/**
 * Loopback upstream server: records what each connection receives, sends and closes on
 * request. One thread owns every socket.
 */
class UpstreamStub
{
public:
    UpstreamStub()
    {
        const Sock s = ::socket(AF_INET, SOCK_STREAM, 0);
        if (s == kNoSock)
        {
            return;
        }
        const sockaddr_in addr = loopback(0);
        if (::bind(s,
                   reinterpret_cast<const sockaddr*>(&addr),
                   static_cast<socklen_t>(sizeof(addr))) != 0 ||
            ::listen(s, SOMAXCONN) != 0)
        {
            closeSock(s);
            return;
        }
        setNonBlocking(s);
        mPort = localPortOf(s);
        mListen = s;
        mThread = std::thread(
            [this]
            {
                loop();
            });
    }

    ~UpstreamStub()
    {
        mStop.store(true);
        if (mThread.joinable())
        {
            mThread.join();
        }
        if (mListen != kNoSock)
        {
            closeSock(mListen);
        }
        for (const auto& conn: mConns)
        {
            if (!conn.closed)
            {
                closeSock(conn.sock);
            }
        }
    }

    UpstreamStub(const UpstreamStub&) = delete;
    UpstreamStub& operator=(const UpstreamStub&) = delete;

    bool listening() const
    {
        return mListen != kNoSock;
    }

    std::uint16_t port() const
    {
        return mPort;
    }

    std::string target() const
    {
        return "127.0.0.1:" + std::to_string(mPort);
    }

    bool waitForConnections(std::size_t count) const
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock,
                            kTimeout,
                            [this, count]
                            {
                                return mConns.size() >= count;
                            });
    }

    std::string received(std::size_t index) const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return index < mConns.size() ? mConns[index].in : std::string();
    }

    bool waitForReceived(std::size_t index, std::size_t bytes) const
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock,
                            kTimeout,
                            [this, index, bytes]
                            {
                                return index < mConns.size() && mConns[index].in.size() >= bytes;
                            });
    }

    // The relay closed (or reset) this connection.
    bool waitForPeerClosed(std::size_t index) const
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock,
                            kTimeout,
                            [this, index]
                            {
                                return index < mConns.size() && mConns[index].peerClosed;
                            });
    }

    void send(std::size_t index, const std::string& data)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (index < mConns.size())
        {
            mConns[index].out += data;
        }
    }

    // abortive: RST (SO_LINGER 0); else FIN.
    void closeConnection(std::size_t index, bool abortive)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (index < mConns.size())
        {
            mConns[index].closeRequest = abortive ? CloseRequest::Abortive : CloseRequest::Graceful;
        }
    }

private:
    enum class CloseRequest : std::uint8_t
    {
        None,
        Graceful,
        Abortive,
    };

    struct Conn
    {
        Sock sock{kNoSock};
        std::string in;
        std::string out;
        bool peerClosed{false};
        CloseRequest closeRequest{CloseRequest::None};
        bool closed{false};
    };

    void loop()
    {
        std::vector<char> buf(64 * 1024);
        constexpr std::size_t kListenOwner = ~std::size_t{0};
        while (!mStop.load())
        {
            std::vector<PollFd> fds;
            std::vector<std::size_t> owners;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                for (std::size_t i = 0; i < mConns.size(); ++i)
                {
                    Conn& conn = mConns[i];
                    if (conn.closed)
                    {
                        continue;
                    }
                    if (conn.closeRequest != CloseRequest::None)
                    {
                        if (conn.closeRequest == CloseRequest::Abortive)
                        {
                            closeAbortively(conn.sock);
                        }
                        else
                        {
                            closeGracefully(conn.sock);
                        }
                        conn.closed = true;
                        continue;
                    }
                    const int events = (conn.peerClosed ? 0 : kIn) | (conn.out.empty() ? 0 : kOut);
                    if (events == 0)
                    {
                        continue;
                    }
                    PollFd pfd{};
                    pfd.fd = conn.sock;
                    pfd.events = static_cast<short>(events);
                    fds.push_back(pfd);
                    owners.push_back(i);
                }
            }
            PollFd listenFd{};
            listenFd.fd = mListen;
            listenFd.events = kIn;
            fds.push_back(listenFd);
            owners.push_back(kListenOwner);

            if (pollSocks(fds.data(), fds.size(), 10) <= 0)
            {
                continue;
            }
            std::lock_guard<std::mutex> lock(mMutex);
            for (std::size_t k = 0; k < fds.size(); ++k)
            {
                const short rev = fds[k].revents;
                if (rev == 0)
                {
                    continue;
                }
                if (owners[k] == kListenOwner)
                {
                    const Sock accepted = ::accept(mListen, nullptr, nullptr);
                    if (accepted != kNoSock)
                    {
                        setNonBlocking(accepted);
                        noSigpipe(accepted);
                        Conn conn;
                        conn.sock = accepted;
                        mConns.push_back(std::move(conn));
                    }
                    continue;
                }
                Conn& conn = mConns[owners[k]];
                if ((rev & (kIn | POLLERR | POLLHUP)) != 0 && !conn.peerClosed)
                {
                    const long n = recvRaw(conn.sock, buf.data(), buf.size());
                    if (n > 0)
                    {
                        conn.in.append(buf.data(), static_cast<std::size_t>(n));
                    }
                    else if (n == 0 || !lastWouldBlock())
                    {
                        conn.peerClosed = true;
                    }
                }
                if (!conn.peerClosed && (rev & kOut) != 0 && !conn.out.empty())
                {
                    const long n = sendRaw(conn.sock, conn.out.data(), conn.out.size());
                    if (n > 0)
                    {
                        conn.out.erase(0, static_cast<std::size_t>(n));
                    }
                }
            }
            mCv.notify_all();
        }
    }

    WinsockScope mWinsock;
    Sock mListen{kNoSock};
    std::uint16_t mPort{0};
    std::atomic<bool> mStop{false};
    std::thread mThread;
    mutable std::mutex mMutex;
    mutable std::condition_variable mCv;
    std::vector<Conn> mConns; // guarded by mMutex; only appended
};

/**
 * Client end of a CONNECT tunnel through the relay (non-blocking socket).
 */
class TunnelClient
{
public:
    enum class End : std::uint8_t
    {
        Open,
        Eof,
        Reset,
    };

    struct Pushed
    {
        std::size_t bytes{0};
        bool wouldBlock{false};
    };

    // sendBufferBytes > 0 sets SO_SNDBUF, so a stalled relay blocks the client quickly.
    TunnelClient(std::uint16_t relayPort, const std::string& target, int sendBufferBytes = 0)
    {
        mSock = ::socket(AF_INET, SOCK_STREAM, 0);
        if (mSock == kNoSock)
        {
            return;
        }
        noSigpipe(mSock);
        if (sendBufferBytes > 0)
        {
            ::setsockopt(mSock,
                         SOL_SOCKET,
                         SO_SNDBUF,
                         reinterpret_cast<const char*>(&sendBufferBytes),
                         static_cast<socklen_t>(sizeof(sendBufferBytes)));
        }
        const sockaddr_in addr = loopback(relayPort);
        if (::connect(mSock,
                      reinterpret_cast<const sockaddr*>(&addr),
                      static_cast<socklen_t>(sizeof(addr))) != 0)
        {
            return;
        }
        setNonBlocking(mSock);
        mLocalPort = localPortOf(mSock);
        if (!sendAll("CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n\r\n"))
        {
            return;
        }
        std::string head;
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (head.find("\r\n\r\n") == std::string::npos &&
               std::chrono::steady_clock::now() < deadline)
        {
            head += receive(1, 50ms);
            if (mEnd != End::Open)
            {
                break;
            }
        }
        mStatusLine = head.substr(0, head.find("\r\n"));
        mOk = mStatusLine.compare(0, 12, "HTTP/1.1 200") == 0;
    }

    ~TunnelClient()
    {
        closeNow();
    }

    TunnelClient(const TunnelClient&) = delete;
    TunnelClient& operator=(const TunnelClient&) = delete;

    bool ok() const
    {
        return mOk;
    }

    const std::string& statusLine() const
    {
        return mStatusLine;
    }

    std::uint16_t localPort() const
    {
        return mLocalPort;
    }

    bool sendAll(const std::string& data)
    {
        std::size_t done = 0;
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (done < data.size() && std::chrono::steady_clock::now() < deadline)
        {
            const long n = sendRaw(mSock, data.data() + done, data.size() - done);
            if (n > 0)
            {
                done += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && !lastWouldBlock())
            {
                return false;
            }
            PollFd pfd{};
            pfd.fd = mSock;
            pfd.events = kOut;
            pollSocks(&pfd, 1, 10);
        }
        return done == data.size();
    }

    // Sends `data` until the socket would block and stays blocked for kQuiet (a zero window, not
    // a transient full buffer), or until all of it is sent.
    Pushed pushUntilBlocked(const std::string& data)
    {
        Pushed pushed;
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (pushed.bytes < data.size() && std::chrono::steady_clock::now() < deadline)
        {
            const std::size_t len = std::min<std::size_t>(16 * 1024, data.size() - pushed.bytes);
            const long n = sendRaw(mSock, data.data() + pushed.bytes, len);
            if (n > 0)
            {
                pushed.bytes += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && !lastWouldBlock())
            {
                return pushed;
            }
            PollFd pfd{};
            pfd.fd = mSock;
            pfd.events = kOut;
            if (pollSocks(&pfd, 1, static_cast<int>(kQuiet.count())) == 0)
            {
                pushed.wouldBlock = true;
                return pushed;
            }
        }
        return pushed;
    }

    // Up to `want` bytes within `timeout`.
    std::string receive(std::size_t want, std::chrono::milliseconds timeout)
    {
        std::string out;
        std::vector<char> buf(64 * 1024);
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (out.size() < want && mEnd == End::Open)
        {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0)
            {
                break;
            }
            PollFd pfd{};
            pfd.fd = mSock;
            pfd.events = kIn;
            if (pollSocks(&pfd, 1, static_cast<int>(std::min<long long>(left.count(), 50))) <= 0)
            {
                continue;
            }
            const long n = recvRaw(mSock, buf.data(), std::min(buf.size(), want - out.size()));
            if (n > 0)
            {
                out.append(buf.data(), static_cast<std::size_t>(n));
            }
            else if (n == 0)
            {
                mEnd = End::Eof;
            }
            else if (!lastWouldBlock())
            {
                mEnd = End::Reset;
            }
        }
        return out;
    }

    // Reads (and discards) until the tunnel ends or the timeout elapses.
    End waitForEnd(std::chrono::milliseconds timeout = kTimeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (mEnd == End::Open && std::chrono::steady_clock::now() < deadline)
        {
            receive(64 * 1024, 50ms);
        }
        return mEnd;
    }

    void closeNow()
    {
        if (mSock != kNoSock)
        {
            closeSock(mSock);
            mSock = kNoSock;
        }
    }

private:
    WinsockScope mWinsock;
    Sock mSock{kNoSock};
    std::uint16_t mLocalPort{0};
    bool mOk{false};
    std::string mStatusLine;
    End mEnd{End::Open};
};

#define ASSERT_TUNNEL_OPEN(client) \
    ASSERT_TRUE((client).ok()) << "CONNECT failed: " << (client).statusLine()

} // namespace

// FORWARD: bytes flow both ways unchanged; the tunnel records its target and client port.
TEST(SilentRelaySelfTest, ForwardRoundTrip)
{
    UpstreamStub stub;
    SilentRelay relay;
    ASSERT_TRUE(stub.listening());
    ASSERT_TRUE(relay.listening());
    EXPECT_EQ(relay.proxyUrl(), "http://127.0.0.1:" + std::to_string(relay.port()));

    TunnelClient client(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(client);
    ASSERT_TRUE(stub.waitForConnections(1));

    const std::string up = pattern(256 * 1024, 1);
    ASSERT_TRUE(client.sendAll(up));
    ASSERT_TRUE(stub.waitForReceived(0, up.size()));
    EXPECT_TRUE(sameBytes(stub.received(0), up));

    const std::string down = pattern(256 * 1024, 2);
    stub.send(0, down);
    EXPECT_TRUE(sameBytes(client.receive(down.size(), kTimeout), down));

    const auto port = client.localPort();
    ASSERT_TRUE(eventually(
        [&]
        {
            return tunnelOf(relay, port).clientBytesSent == down.size();
        }))
        << describe(relay, port);
    const TunnelInfo info = tunnelOf(relay, port);
    EXPECT_EQ(info.id, 1u);
    EXPECT_EQ(info.target, stub.target());
    EXPECT_EQ(info.host, "127.0.0.1");
    EXPECT_TRUE(info.live);
    EXPECT_EQ(info.mode, RelayMode::Forward);
    EXPECT_FALSE(info.everArmed);
    EXPECT_EQ(info.clientBytesRead, up.size());
    EXPECT_EQ(info.upstreamBytesSent, up.size());
    EXPECT_EQ(info.upstreamBytesRead, down.size());
    EXPECT_EQ(relay.connectTargets(), std::vector<std::string>{stub.target()});
    EXPECT_EQ(relay.tunnelCount(), 1u);
    EXPECT_EQ(relay.activeTunnelCount(), 1u);
    EXPECT_EQ(relay.validity(), RelayValidity::Valid);
}

// HOLD_BOTH(absorb=B): the relay reads exactly B bytes, then stops reading, so the client's
// send path fills; nothing reaches the upstream and nothing reaches the client.
TEST(SilentRelaySelfTest, HoldBothAbsorbSmallStopsReading)
{
    constexpr std::uint64_t kAbsorb = 16 * 1024;
    UpstreamStub stub;
    SilentRelay relay;
    TunnelClient client(relay.port(), stub.target(), 16 * 1024);
    ASSERT_TUNNEL_OPEN(client);
    ASSERT_TRUE(stub.waitForConnections(1));
    const auto port = client.localPort();
    ASSERT_TRUE(relay.armTunnelByClientPort(port, RelayArm{RelayMode::HoldBoth, kAbsorb}));

    const std::string up = pattern(16 * 1024 * 1024, 3);
    const auto pushed = client.pushUntilBlocked(up);
    EXPECT_TRUE(pushed.wouldBlock) << "sent " << pushed.bytes << " bytes without blocking";
    EXPECT_GT(pushed.bytes, kAbsorb);
    ASSERT_TRUE(eventually(
        [&]
        {
            return tunnelOf(relay, port).absorbedSinceArm == kAbsorb;
        }))
        << describe(relay, port);

    stub.send(0, pattern(4 * 1024, 4));
    std::this_thread::sleep_for(kQuiet);
    const TunnelInfo info = tunnelOf(relay, port);
    EXPECT_EQ(info.mode, RelayMode::HoldBoth);
    EXPECT_EQ(info.absorbedSinceArm, kAbsorb) << "the relay kept reading past B";
    EXPECT_EQ(info.clientBytesRead, kAbsorb);
    EXPECT_EQ(info.heldUpBytes, kAbsorb);
    EXPECT_EQ(info.upstreamBytesSent, 0u);
    EXPECT_EQ(info.heldDownBytes, 4u * 1024);
    EXPECT_EQ(info.clientBytesSent, 0u);
    EXPECT_TRUE(stub.received(0).empty());
    EXPECT_TRUE(client.receive(1, kQuiet).empty());
    // Still blocked: a few bytes may trickle in as the relay's kernel compacts its receive
    // queue, but the client hits EAGAIN again and the relay reads nothing more.
    const auto again = client.pushUntilBlocked(up.substr(pushed.bytes));
    EXPECT_TRUE(again.wouldBlock) << "sent " << again.bytes << " more bytes without blocking";
    EXPECT_EQ(tunnelOf(relay, port).absorbedSinceArm, kAbsorb) << describe(relay, port);
}

// HOLD_BOTH(absorb=all): the relay absorbs everything, so the client never blocks; still
// nothing reaches the upstream or the client.
TEST(SilentRelaySelfTest, HoldBothAbsorbAllNeverBlocks)
{
    UpstreamStub stub;
    SilentRelay relay;
    TunnelClient client(relay.port(), stub.target(), 16 * 1024);
    ASSERT_TUNNEL_OPEN(client);
    ASSERT_TRUE(stub.waitForConnections(1));
    const auto port = client.localPort();
    ASSERT_TRUE(relay.armTunnelByClientPort(port, RelayArm{RelayMode::HoldBoth, kRelayAbsorbAll}));

    // 4 MiB through a 16 KiB send buffer: completes only because the relay keeps reading.
    const std::string up = pattern(4 * 1024 * 1024, 5);
    ASSERT_TRUE(client.sendAll(up)) << describe(relay, port);
    ASSERT_TRUE(eventually(
        [&]
        {
            return tunnelOf(relay, port).absorbedSinceArm == up.size();
        }))
        << describe(relay, port);

    stub.send(0, pattern(1024, 6));
    std::this_thread::sleep_for(kQuiet);
    const TunnelInfo info = tunnelOf(relay, port);
    EXPECT_EQ(info.heldUpBytes, up.size());
    EXPECT_EQ(info.upstreamBytesSent, 0u);
    EXPECT_EQ(info.heldDownBytes, 1024u);
    EXPECT_TRUE(stub.received(0).empty());
    EXPECT_TRUE(client.receive(1, kQuiet).empty());
}

// HOLD_DOWN: the upstream receives everything, the client receives nothing until RESUME.
TEST(SilentRelaySelfTest, HoldDownForwardsUpstreamOnly)
{
    UpstreamStub stub;
    SilentRelay relay;
    TunnelClient client(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(client);
    ASSERT_TRUE(stub.waitForConnections(1));
    const auto port = client.localPort();
    ASSERT_TRUE(relay.armTunnelByClientPort(port, RelayArm{RelayMode::HoldDown, 0}));

    const std::string up = pattern(64 * 1024, 7);
    ASSERT_TRUE(client.sendAll(up));
    ASSERT_TRUE(stub.waitForReceived(0, up.size()));
    EXPECT_TRUE(sameBytes(stub.received(0), up));

    const std::string down = pattern(32 * 1024, 8);
    stub.send(0, down);
    ASSERT_TRUE(eventually(
        [&]
        {
            return tunnelOf(relay, port).heldDownBytes == down.size();
        }))
        << describe(relay, port);
    EXPECT_TRUE(client.receive(1, kQuiet).empty());
    EXPECT_EQ(tunnelOf(relay, port).clientBytesSent, 0u);

    relay.resume();
    EXPECT_TRUE(sameBytes(client.receive(down.size(), kTimeout), down));
}

// STALL_UP: the relay reads nothing, the client's send path fills and a non-blocking send gets
// EAGAIN; the downstream still flows. RESUME delivers what the client queued, in order.
TEST(SilentRelaySelfTest, StallUpFillsClientSendBuffer)
{
    UpstreamStub stub;
    SilentRelay relay;
    TunnelClient client(relay.port(), stub.target(), 16 * 1024);
    ASSERT_TUNNEL_OPEN(client);
    ASSERT_TRUE(stub.waitForConnections(1));
    const auto port = client.localPort();
    ASSERT_TRUE(relay.armTunnelByClientPort(port, RelayArm{RelayMode::StallUp, 0}));

    const std::string up = pattern(16 * 1024 * 1024, 9);
    const auto pushed = client.pushUntilBlocked(up);
    ASSERT_TRUE(pushed.wouldBlock) << "sent " << pushed.bytes << " bytes without blocking";
    // Still blocked: a few bytes may trickle in as the relay's kernel compacts its receive
    // queue, but the client hits EAGAIN again and the relay reads nothing.
    const auto again = client.pushUntilBlocked(up.substr(pushed.bytes));
    EXPECT_TRUE(again.wouldBlock) << "sent " << again.bytes << " more bytes without blocking";
    const std::size_t queued = pushed.bytes + again.bytes;
    EXPECT_EQ(tunnelOf(relay, port).clientBytesRead, 0u) << describe(relay, port);
    EXPECT_TRUE(stub.received(0).empty());

    stub.send(0, "pong");
    EXPECT_EQ(client.receive(4, kTimeout), "pong");

    relay.resume();
    ASSERT_TRUE(stub.waitForReceived(0, queued)) << describe(relay, port);
    std::this_thread::sleep_for(kQuiet);
    EXPECT_TRUE(sameBytes(stub.received(0), up.substr(0, queued)));
}

// RESUME: held bytes are flushed in order, exactly once; later bytes follow them and a second
// RESUME replays nothing.
TEST(SilentRelaySelfTest, ResumeFlushesInOrderOnce)
{
    UpstreamStub stub;
    SilentRelay relay;
    TunnelClient client(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(client);
    ASSERT_TRUE(stub.waitForConnections(1));
    const auto port = client.localPort();
    ASSERT_TRUE(relay.armTunnelByClientPort(port, RelayArm{RelayMode::HoldBoth, kRelayAbsorbAll}));

    const std::string up1 = pattern(1024 * 1024, 10);
    ASSERT_TRUE(client.sendAll(up1));
    const std::string down = pattern(48 * 1024, 11);
    stub.send(0, down);
    ASSERT_TRUE(eventually(
        [&]
        {
            const TunnelInfo info = tunnelOf(relay, port);
            return info.heldUpBytes == up1.size() && info.heldDownBytes == down.size();
        }))
        << describe(relay, port);
    EXPECT_TRUE(stub.received(0).empty());

    relay.resume();
    EXPECT_TRUE(sameBytes(client.receive(down.size(), kTimeout), down));
    ASSERT_TRUE(stub.waitForReceived(0, up1.size()));
    std::this_thread::sleep_for(kQuiet);
    EXPECT_TRUE(sameBytes(stub.received(0), up1));

    const std::string up2 = pattern(64 * 1024, 12);
    ASSERT_TRUE(client.sendAll(up2));
    ASSERT_TRUE(stub.waitForReceived(0, up1.size() + up2.size()));
    relay.resume();
    std::this_thread::sleep_for(kQuiet);
    EXPECT_TRUE(sameBytes(stub.received(0), up1 + up2));
    EXPECT_TRUE(client.receive(1, kQuiet).empty());

    const TunnelInfo info = tunnelOf(relay, port);
    EXPECT_EQ(info.mode, RelayMode::Forward);
    EXPECT_EQ(info.heldUpBytes, 0u);
    EXPECT_EQ(info.heldDownBytes, 0u);
    EXPECT_EQ(info.discardedBytes, 0u);
    EXPECT_TRUE(info.everArmed);
}

// A client close while its bytes are held is mirrored upstream at once, and the absorbed bytes
// are discarded, so a later RESUME replays nothing (relay-side detection, absorb=all).
TEST(SilentRelaySelfTest, ClientCloseInHoldIsMirroredWithoutReplay)
{
    UpstreamStub stub;
    SilentRelay relay;
    TunnelClient client(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(client);
    ASSERT_TRUE(stub.waitForConnections(1));
    const auto port = client.localPort();
    ASSERT_TRUE(relay.armTunnelByClientPort(port, RelayArm{RelayMode::HoldBoth, kRelayAbsorbAll}));

    const std::string up = pattern(256 * 1024, 13);
    ASSERT_TRUE(client.sendAll(up));
    ASSERT_TRUE(eventually(
        [&]
        {
            return tunnelOf(relay, port).heldUpBytes == up.size();
        }))
        << describe(relay, port);

    client.closeNow();
    ASSERT_TRUE(stub.waitForPeerClosed(0)) << describe(relay, port);
    ASSERT_TRUE(eventually(
        [&]
        {
            return !tunnelOf(relay, port).live;
        }))
        << describe(relay, port);
    const TunnelInfo info = tunnelOf(relay, port);
    EXPECT_EQ(info.closeReason, "client-closed-in-hold");
    EXPECT_EQ(info.discardedBytes, up.size());
    EXPECT_FALSE(info.dropped);

    relay.resume();
    std::this_thread::sleep_for(kQuiet);
    EXPECT_TRUE(stub.received(0).empty()) << "stale bytes replayed after RESUME";
}

// The client closes while the relay has stopped reading (absorb=B): its FIN sits behind
// bytes a zero window never lets through, so the harness mirrors the close with
// dropTunnelByClientPort(); the absorbed bytes are discarded and never replayed by RESUME.
TEST(SilentRelaySelfTest, DropByClientPortDiscardsAbsorbedBytes)
{
    constexpr std::uint64_t kAbsorb = 16 * 1024;
    UpstreamStub stub;
    SilentRelay relay;
    TunnelClient client(relay.port(), stub.target(), 16 * 1024);
    ASSERT_TUNNEL_OPEN(client);
    ASSERT_TRUE(stub.waitForConnections(1));
    const auto port = client.localPort();
    ASSERT_TRUE(relay.armTunnelByClientPort(port, RelayArm{RelayMode::HoldBoth, kAbsorb}));
    ASSERT_TRUE(client.pushUntilBlocked(pattern(16 * 1024 * 1024, 14)).wouldBlock);
    ASSERT_TRUE(eventually(
        [&]
        {
            return tunnelOf(relay, port).absorbedSinceArm == kAbsorb;
        }))
        << describe(relay, port);

    client.closeNow(); // the SDK closes the connection ...
    relay.dropTunnelByClientPort(port); // ... and its onWsConnClosed observer mirrors it

    const TunnelInfo info = tunnelOf(relay, port);
    EXPECT_FALSE(info.live) << describe(relay, port);
    EXPECT_TRUE(info.dropped);
    EXPECT_EQ(info.closeReason, "dropped");
    EXPECT_EQ(info.discardedBytes, kAbsorb);
    ASSERT_TRUE(stub.waitForPeerClosed(0));

    relay.resume();
    std::this_thread::sleep_for(kQuiet);
    EXPECT_TRUE(stub.received(0).empty()) << "stale bytes replayed after RESUME";
    relay.dropTunnelByClientPort(port); // no live tunnel: no-op
    EXPECT_EQ(relay.validity(), RelayValidity::Valid);
}

// An upstream RST is mirrored to the client as a RST, in FORWARD and inside a hold; an upstream
// FIN is mirrored as a FIN.
TEST(SilentRelaySelfTest, UpstreamResetIsMirroredToClient)
{
    UpstreamStub stub;
    SilentRelay relay;

    TunnelClient forwarded(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(forwarded);
    ASSERT_TRUE(stub.waitForConnections(1));
    TunnelClient held(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(held);
    ASSERT_TRUE(stub.waitForConnections(2));
    ASSERT_TRUE(relay.armTunnelByClientPort(held.localPort(),
                                            RelayArm{RelayMode::HoldBoth, kRelayAbsorbAll}));
    TunnelClient finished(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(finished);
    ASSERT_TRUE(stub.waitForConnections(3));

    stub.closeConnection(0, true);
    EXPECT_EQ(forwarded.waitForEnd(), TunnelClient::End::Reset);
    stub.closeConnection(1, true);
    EXPECT_EQ(held.waitForEnd(), TunnelClient::End::Reset);
    stub.closeConnection(2, false);
    EXPECT_EQ(finished.waitForEnd(), TunnelClient::End::Eof);

    ASSERT_TRUE(eventually(
        [&]
        {
            return relay.activeTunnelCount() == 0;
        }));
    EXPECT_EQ(tunnelOf(relay, forwarded.localPort()).closeReason, "upstream-reset");
    EXPECT_EQ(tunnelOf(relay, held.localPort()).closeReason, "upstream-reset");
    EXPECT_EQ(tunnelOf(relay, finished.localPort()).closeReason, "upstream-eof");
}

// Arming by client port affects only that tunnel.
TEST(SilentRelaySelfTest, ArmTargetsOnlyThatClientPort)
{
    UpstreamStub stub;
    SilentRelay relay;
    TunnelClient target(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(target);
    ASSERT_TRUE(stub.waitForConnections(1));
    TunnelClient sibling(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(sibling);
    ASSERT_TRUE(stub.waitForConnections(2));
    ASSERT_NE(target.localPort(), sibling.localPort());

    ASSERT_TRUE(relay.armTunnelByClientPort(target.localPort(),
                                            RelayArm{RelayMode::HoldBoth, kRelayAbsorbAll}));
    const std::string up = pattern(32 * 1024, 15);
    ASSERT_TRUE(target.sendAll(up));
    ASSERT_TRUE(sibling.sendAll(up));
    ASSERT_TRUE(stub.waitForReceived(1, up.size()));
    std::this_thread::sleep_for(kQuiet);
    EXPECT_TRUE(stub.received(0).empty());
    EXPECT_TRUE(sameBytes(stub.received(1), up));

    const TunnelInfo armed = tunnelOf(relay, target.localPort());
    const TunnelInfo other = tunnelOf(relay, sibling.localPort());
    EXPECT_EQ(armed.mode, RelayMode::HoldBoth);
    EXPECT_TRUE(armed.everArmed);
    EXPECT_EQ(other.mode, RelayMode::Forward);
    EXPECT_FALSE(other.everArmed);

    relay.resume(armed.id);
    ASSERT_TRUE(stub.waitForReceived(0, up.size()));
    EXPECT_TRUE(sameBytes(stub.received(0), up));
}

// Host scope: armHostAtConnect() holds new tunnels to that host from the CONNECT on (before any
// payload), not tunnels to another host; disarmHost() stops arming new tunnels and leaves the
// armed ones held. refuseConnect() answers 502.
TEST(SilentRelaySelfTest, HostScopeArmsAtConnectUntilDisarmed)
{
    UpstreamStub stub;
    SilentRelay relay;
    const std::string port = std::to_string(stub.port());
    relay.armHostAtConnect("127.0.0.1", RelayArm{RelayMode::HoldBoth, 0});

    TunnelClient armed(relay.port(), "127.0.0.1:" + port);
    ASSERT_TUNNEL_OPEN(armed);
    ASSERT_TRUE(stub.waitForConnections(1));
    TunnelClient otherHost(relay.port(), "localhost:" + port);
    ASSERT_TUNNEL_OPEN(otherHost);
    ASSERT_TRUE(stub.waitForConnections(2));

    const std::string up = pattern(1024, 16);
    ASSERT_TRUE(armed.sendAll(up));
    ASSERT_TRUE(otherHost.sendAll(up));
    ASSERT_TRUE(stub.waitForReceived(1, up.size()));
    std::this_thread::sleep_for(kQuiet);
    EXPECT_TRUE(stub.received(0).empty());

    TunnelInfo info = tunnelOf(relay, armed.localPort());
    EXPECT_TRUE(info.armedAtConnect);
    EXPECT_EQ(info.mode, RelayMode::HoldBoth);
    EXPECT_EQ(info.absorbBytes, 0u);
    EXPECT_EQ(info.clientBytesRead, 0u);
    info = tunnelOf(relay, otherHost.localPort());
    EXPECT_FALSE(info.armedAtConnect);
    EXPECT_EQ(info.mode, RelayMode::Forward);

    relay.disarmHost("127.0.0.1");
    TunnelClient afterDisarm(relay.port(), "127.0.0.1:" + port);
    ASSERT_TUNNEL_OPEN(afterDisarm);
    ASSERT_TRUE(stub.waitForConnections(3));
    ASSERT_TRUE(afterDisarm.sendAll(up));
    ASSERT_TRUE(stub.waitForReceived(2, up.size()));
    EXPECT_FALSE(tunnelOf(relay, afterDisarm.localPort()).armedAtConnect);
    EXPECT_EQ(tunnelOf(relay, armed.localPort()).mode, RelayMode::HoldBoth);
    EXPECT_TRUE(stub.received(0).empty());

    relay.refuseConnect("LocalHost", true);
    TunnelClient refused(relay.port(), "localhost:" + port);
    EXPECT_FALSE(refused.ok());
    EXPECT_EQ(refused.statusLine(), "HTTP/1.1 502 Bad Gateway");
    EXPECT_EQ(relay.refusedCount(), 1u);
    relay.refuseConnect("localhost", false);
    TunnelClient allowed(relay.port(), "localhost:" + port);
    ASSERT_TUNNEL_OPEN(allowed);

    std::string why;
    EXPECT_EQ(relay.validity(&why), RelayValidity::Valid) << why;
}

// Validity codes: NOT_ENGAGED for an arm without a live tunnel or a host arm that never
// matched; HEALED_EARLY for a credit inside a hold; credits outside a hold are normal.
TEST(SilentRelaySelfTest, ValidityCodes)
{
    for (const auto code: {RelayValidity::Valid,
                           RelayValidity::NotEngaged,
                           RelayValidity::HealedEarly,
                           RelayValidity::SameHost})
    {
        EXPECT_EQ(sdk_test::relayValidityFromCode(sdk_test::toCode(code)), code);
    }
    for (const auto mode:
         {RelayMode::Forward, RelayMode::HoldBoth, RelayMode::HoldDown, RelayMode::StallUp})
    {
        EXPECT_EQ(sdk_test::relayModeFromString(sdk_test::toString(mode)), mode);
    }
    EXPECT_STREQ(sdk_test::toCode(RelayValidity::HealedEarly), "INVALID_HEALED_EARLY");

    {
        SilentRelay relay;
        std::string why = "unset";
        EXPECT_EQ(relay.validity(&why), RelayValidity::Valid);
        EXPECT_TRUE(why.empty());
        EXPECT_FALSE(relay.armTunnelByClientPort(1, RelayArm{RelayMode::HoldBoth, 0}));
        EXPECT_EQ(relay.validity(&why), RelayValidity::NotEngaged);
        EXPECT_NE(why.find("no live tunnel"), std::string::npos) << why;
    }
    {
        SilentRelay relay;
        relay.armHostAtConnect("never.invalid", RelayArm{RelayMode::HoldBoth, 0});
        EXPECT_EQ(relay.validity(), RelayValidity::NotEngaged);
    }
    {
        UpstreamStub stub;
        SilentRelay relay;
        TunnelClient client(relay.port(), stub.target());
        ASSERT_TUNNEL_OPEN(client);
        ASSERT_TRUE(stub.waitForConnections(1));
        const auto port = client.localPort();
        relay.noteCreditOnArmedPort(port); // FORWARD: a normal credit
        ASSERT_TRUE(relay.armTunnelByClientPort(port, RelayArm{RelayMode::StallUp, 0}));
        relay.resume();
        relay.noteCreditOnArmedPort(port); // after RESUME: normal
        EXPECT_EQ(relay.validity(), RelayValidity::Valid);

        ASSERT_TRUE(relay.armTunnelByClientPort(port, RelayArm{RelayMode::HoldBoth, 0}));
        stub.send(0, pattern(4 * 1024, 9)); // held: nothing reaches the client
        ASSERT_TRUE(eventually(
            [&]
            {
                return tunnelOf(relay, port).heldDownBytes == 4u * 1024;
            }))
            << describe(relay, port);
        relay.noteCreditOnArmedPort(port); // seen by E1, no byte forwarded in the hold
        EXPECT_EQ(relay.validity(), RelayValidity::Valid);
        EXPECT_EQ(tunnelOf(relay, port).creditsPreHold, 1u);
        EXPECT_EQ(tunnelOf(relay, port).creditsInHold, 0u);

        // Bytes forwarded since the arm: the 4 KiB held above flow once the downstream opens.
        ASSERT_TRUE(relay.armTunnelByClientPort(port, RelayArm{RelayMode::StallUp, 0}));
        ASSERT_TRUE(eventually(
            [&]
            {
                const TunnelInfo i = tunnelOf(relay, port);
                return i.clientBytesSent > i.clientBytesSentAtArm;
            }))
            << describe(relay, port);
        relay.noteCreditOnArmedPort(port);
        std::string why;
        EXPECT_EQ(relay.validity(&why), RelayValidity::HealedEarly);
        EXPECT_NE(why.find(sdk_test::toString(RelayMode::StallUp)), std::string::npos) << why;
        EXPECT_EQ(tunnelOf(relay, port).creditsInHold, 1u);
    }

    TunnelInfo info;
    info.id = 7;
    info.target = "gfs.example:443";
    info.host = "gfs.example";
    info.clientPort = 50123;
    info.mode = RelayMode::HoldBoth;
    info.absorbBytes = kRelayAbsorbAll;
    info.everArmed = true;
    info.closeReason = "dropped";
    info.dropped = true;
    info.heldUpBytes = 12345;
    info.creditsInHold = 2;
    info.clientBytesSentAtArm = 9;
    info.creditsPreHold = 3;
    const auto parsed = sdk_test::parseTunnelLine(sdk_test::formatTunnelLine(info));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(sdk_test::formatTunnelLine(*parsed), sdk_test::formatTunnelLine(info));
}

// A credit on a tunnel that is not forwarding is a heal only with bytes forwarded since the arm.
TEST(SilentRelaySelfTest, HealThroughHoldNeedsForwardedBytes)
{
    using sdk_test::creditIsHealThroughHold;
    EXPECT_FALSE(creditIsHealThroughHold(RelayMode::Forward, 10, 0));
    EXPECT_FALSE(creditIsHealThroughHold(RelayMode::HoldBoth, 5, 5));
    EXPECT_TRUE(creditIsHealThroughHold(RelayMode::HoldBoth, 6, 5));
    EXPECT_TRUE(creditIsHealThroughHold(RelayMode::HoldDown, 6, 5));
    EXPECT_FALSE(creditIsHealThroughHold(RelayMode::StallUp, 5, 5));
}

#ifndef _WIN32
// The control protocol of the standalone silent_relay process, end to end over AF_UNIX.
TEST(SilentRelaySelfTest, ControlChannelDrivesTheRelay)
{
    UpstreamStub stub;
    SilentRelay relay;
    const char* tmp = std::getenv("TMPDIR");
    std::string dir = tmp && *tmp && std::string(tmp).size() < 60 ? tmp : "/tmp";
    if (dir.back() != '/')
    {
        dir += '/';
    }
    const std::string path = dir + "srelay-" + std::to_string(::getpid()) + ".sock";
    sdk_test::SilentRelayControlServer server(relay, path);
    ASSERT_TRUE(server.listening()) << path;
    sdk_test::SilentRelayControlClient control(path);
    ASSERT_TRUE(control.connected());
    EXPECT_TRUE(control.ping());
    EXPECT_EQ(control.proxyUrl(), relay.proxyUrl());

    TunnelClient client(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(client);
    ASSERT_TRUE(stub.waitForConnections(1));
    const auto port = client.localPort();
    EXPECT_FALSE(control.armTunnelByClientPort(1, RelayArm{RelayMode::HoldDown, 0}));
    ASSERT_TRUE(
        control.armTunnelByClientPort(port, RelayArm{RelayMode::HoldBoth, kRelayAbsorbAll}));

    const std::string up = pattern(16 * 1024, 17);
    ASSERT_TRUE(client.sendAll(up));
    ASSERT_TRUE(eventually(
        [&]
        {
            for (const auto& info: control.tunnels())
            {
                if (info.clientPort == port)
                {
                    return info.mode == RelayMode::HoldBoth &&
                           info.absorbBytes == kRelayAbsorbAll && info.heldUpBytes == up.size();
                }
            }
            return false;
        }))
        << describe(relay, port);
    EXPECT_TRUE(stub.received(0).empty());

    control.noteCreditOnArmedPort(port);
    std::string why;
    EXPECT_EQ(control.validity(&why), RelayValidity::NotEngaged);
    EXPECT_EQ(why.find("INVALID_HEALED_EARLY"), std::string::npos) << why;
    EXPECT_TRUE(eventually(
        [&]
        {
            return tunnelOf(relay, port).creditsPreHold == 1;
        }));

    control.dropTunnelByClientPort(port);
    EXPECT_EQ(tunnelOf(relay, port).closeReason, "dropped");
    control.resume();
    EXPECT_TRUE(stub.received(0).empty());

    control.refuseConnect("127.0.0.1", true);
    TunnelClient refused(relay.port(), stub.target());
    EXPECT_EQ(refused.statusLine(), "HTTP/1.1 502 Bad Gateway");
    control.refuseConnect("127.0.0.1", false);
    control.armHostAtConnect("127.0.0.1", RelayArm{RelayMode::StallUp, 0});
    TunnelClient armed(relay.port(), stub.target());
    ASSERT_TUNNEL_OPEN(armed);
    EXPECT_EQ(tunnelOf(relay, armed.localPort()).mode, RelayMode::StallUp);
    control.disarmHost("127.0.0.1");
    control.resume(tunnelOf(relay, armed.localPort()).id);
    EXPECT_EQ(tunnelOf(relay, armed.localPort()).mode, RelayMode::Forward);

    EXPECT_FALSE(server.quitRequested());
    EXPECT_TRUE(control.quit());
    EXPECT_TRUE(server.quitRequested());
}
#endif
