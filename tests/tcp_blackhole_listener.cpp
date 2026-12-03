#include "tcp_blackhole_listener.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace sdk_test
{

namespace
{

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;

void closeNative(NativeSocket s)
{
    ::closesocket(s);
}

int pollReadable(NativeSocket s, int timeoutMs)
{
    WSAPOLLFD pfd{};
    pfd.fd = s;
    pfd.events = POLLRDNORM;
    return ::WSAPoll(&pfd, 1, timeoutMs);
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;

void closeNative(NativeSocket s)
{
    ::close(s);
}

int pollReadable(NativeSocket s, int timeoutMs)
{
    pollfd pfd{};
    pfd.fd = s;
    pfd.events = POLLIN;
    return ::poll(&pfd, 1, timeoutMs);
}
#endif

NativeSocket toNative(std::intptr_t s)
{
    return static_cast<NativeSocket>(s);
}

std::intptr_t fromNative(NativeSocket s)
{
    return static_cast<std::intptr_t>(s);
}

// Poll granularity of the accept loop; bounds how long close() waits for the thread.
constexpr int kAcceptPollMs = 100;

} // namespace

TcpBlackholeListener::TcpBlackholeListener()
{
#ifdef _WIN32
    WSADATA wsaData{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
    {
        return;
    }
    mWinsockStarted = true;
#endif
    const NativeSocket s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kInvalidSocket)
    {
        return;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; // ephemeral
    const socklen_t addrLen = sizeof(addr);
    if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), addrLen) != 0 ||
        ::listen(s, SOMAXCONN) != 0)
    {
        closeNative(s);
        return;
    }

    sockaddr_in bound{};
    socklen_t boundLen = sizeof(bound);
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &boundLen) != 0)
    {
        closeNative(s);
        return;
    }

    mPort = ntohs(bound.sin_port);
    mListenSocket = fromNative(s);
    mListening = true;
    mAcceptThread = std::thread(
        [this]
        {
            acceptLoop();
        });
}

TcpBlackholeListener::~TcpBlackholeListener()
{
    close();
#ifdef _WIN32
    if (mWinsockStarted)
    {
        ::WSACleanup();
    }
#endif
}

std::string TcpBlackholeListener::url(const std::string& scheme, const std::string& path) const
{
    return scheme + "://127.0.0.1:" + std::to_string(mPort) + path;
}

bool TcpBlackholeListener::waitForAccept(std::chrono::milliseconds timeout,
                                         std::size_t minCount) const
{
    std::unique_lock<std::mutex> lock(mMutex);
    return mCv.wait_for(lock,
                        timeout,
                        [this, minCount]
                        {
                            return mAcceptedCount >= minCount;
                        });
}

std::size_t TcpBlackholeListener::acceptedCount() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mAcceptedCount;
}

void TcpBlackholeListener::close()
{
    mStop.store(true, std::memory_order_release);
    if (mAcceptThread.joinable())
    {
        mAcceptThread.join();
    }
    if (mListening)
    {
        closeNative(toNative(mListenSocket));
        mListenSocket = -1;
        mListening = false;
    }
    std::vector<std::intptr_t> accepted;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        accepted.swap(mAccepted);
    }
    for (const auto s: accepted)
    {
        closeNative(toNative(s));
    }
}

void TcpBlackholeListener::acceptLoop()
{
    const NativeSocket listenSocket = toNative(mListenSocket);
    while (!mStop.load(std::memory_order_acquire))
    {
        if (pollReadable(listenSocket, kAcceptPollMs) <= 0)
        {
            continue; // timeout or transient error: re-check mStop
        }
        const NativeSocket accepted = ::accept(listenSocket, nullptr, nullptr);
        if (accepted == kInvalidSocket)
        {
            // e.g. EMFILE with the connection still queued: never re-poll without a delay.
            std::this_thread::sleep_for(std::chrono::milliseconds(kAcceptPollMs));
            continue;
        }
        // Hold the connection open and stay silent: never read, never write.
        std::lock_guard<std::mutex> lock(mMutex);
        mAccepted.push_back(fromNative(accepted));
        ++mAcceptedCount;
        mCv.notify_all();
    }
}

// ========== TcpConnectRelay (SDK-6515) ==========

namespace
{

constexpr int kRelayPollMs = 50;
constexpr std::size_t kRelayChunk = 64 * 1024;
constexpr std::size_t kMaxConnectHead = 8 * 1024;
constexpr int kUpstreamConnectTimeoutMs = 15000;

#ifdef _WIN32
using PollFd = WSAPOLLFD;
constexpr short kEvRead = POLLRDNORM;
constexpr short kEvWrite = POLLWRNORM;
constexpr int kSendFlags = 0;

int pollMany(PollFd* fds, unsigned count, int timeoutMs)
{
    return ::WSAPoll(fds, static_cast<ULONG>(count), timeoutMs);
}

bool lastErrorIsTransient()
{
    const int e = ::WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINTR;
}

bool setNonBlocking(NativeSocket s)
{
    u_long on = 1;
    return ::ioctlsocket(s, FIONBIO, &on) == 0;
}

void suppressSigpipe(NativeSocket) {}
#else
using PollFd = pollfd;
constexpr short kEvRead = POLLIN;
constexpr short kEvWrite = POLLOUT;
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

int pollMany(PollFd* fds, unsigned count, int timeoutMs)
{
    return ::poll(fds, static_cast<nfds_t>(count), timeoutMs);
}

bool lastErrorIsTransient()
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EINTR;
}

bool setNonBlocking(NativeSocket s)
{
    const int flags = ::fcntl(s, F_GETFL, 0);
    return flags >= 0 && ::fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}

void suppressSigpipe([[maybe_unused]] NativeSocket s)
{
#if !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
    int on = 1;
    ::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
}
#endif

// > 0: bytes read; 0: nothing available yet; -1: orderly EOF or a hard error.
long recvSome(NativeSocket s, char* buf, std::size_t len)
{
#ifdef _WIN32
    const int n = ::recv(s, buf, static_cast<int>(len), 0);
#else
    const ssize_t n = ::recv(s, buf, len, 0);
#endif
    if (n > 0)
    {
        return static_cast<long>(n);
    }
    if (n == 0)
    {
        return -1;
    }
    return lastErrorIsTransient() ? 0 : -1;
}

// >= 0: bytes accepted (0 = the socket is full); -1: hard error.
long sendSome(NativeSocket s, const char* buf, std::size_t len)
{
#ifdef _WIN32
    const int n = ::send(s, buf, static_cast<int>(len), kSendFlags);
#else
    const ssize_t n = ::send(s, buf, len, kSendFlags);
#endif
    if (n >= 0)
    {
        return static_cast<long>(n);
    }
    return lastErrorIsTransient() ? 0 : -1;
}

bool waitFor(NativeSocket s, short events, int timeoutMs)
{
    PollFd pfd{};
    pfd.fd = s;
    pfd.events = events;
    return pollMany(&pfd, 1, timeoutMs) > 0;
}

// A non-blocking connect() finished (true) or not yet (false). WSAPoll does not report a FAILED
// connect before Windows 10 2004, so Windows uses select() with an except set.
bool connectFinished(NativeSocket s, int timeoutMs)
{
#ifdef _WIN32
    fd_set writable;
    fd_set failed;
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    FD_SET(s, &writable);
    FD_SET(s, &failed);
    timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = timeoutMs * 1000;
    return ::select(0, nullptr, &writable, &failed, &tv) > 0;
#else
    return waitFor(s, kEvWrite, timeoutMs);
#endif
}

// Writes all of data, polling in short slices so a stop request is honoured.
bool sendAllSliced(NativeSocket s, const std::string& data, const std::atomic<bool>& stop)
{
    std::size_t done = 0;
    while (done < data.size())
    {
        if (stop.load(std::memory_order_acquire))
        {
            return false;
        }
        if (!waitFor(s, kEvWrite, kRelayPollMs))
        {
            continue;
        }
        const long n = sendSome(s, data.data() + done, data.size() - done);
        if (n < 0)
        {
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

NativeSocket connectUpstreamFamily(const std::string& host,
                                   const std::string& port,
                                   int family,
                                   const std::atomic<bool>& stop)
{
    addrinfo hints{};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &results) != 0 || !results)
    {
        return kInvalidSocket;
    }
    NativeSocket connected = kInvalidSocket;
    for (const addrinfo* ai = results; ai && connected == kInvalidSocket; ai = ai->ai_next)
    {
        const NativeSocket s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == kInvalidSocket)
        {
            continue;
        }
        bool ok = false;
        if (setNonBlocking(s))
        {
            suppressSigpipe(s);
            const int rc = ::connect(s, ai->ai_addr, static_cast<socklen_t>(ai->ai_addrlen));
            if (rc == 0)
            {
                ok = true;
            }
            else if (lastErrorIsTransient())
            {
                for (int waited = 0;
                     waited < kUpstreamConnectTimeoutMs && !stop.load(std::memory_order_acquire);
                     waited += kRelayPollMs)
                {
                    if (!connectFinished(s, kRelayPollMs))
                    {
                        continue;
                    }
                    int err = 0;
                    socklen_t errLen = sizeof(err);
                    ok = ::getsockopt(s,
                                      SOL_SOCKET,
                                      SO_ERROR,
                                      reinterpret_cast<char*>(&err),
                                      &errLen) == 0 &&
                         err == 0;
                    break;
                }
            }
        }
        if (ok)
        {
            connected = s;
        }
        else
        {
            closeNative(s);
        }
    }
    ::freeaddrinfo(results);
    return connected;
}

// IPv4 first: an IPv6 address without a route would otherwise cost a full connect timeout.
NativeSocket connectUpstream(const std::string& host,
                             const std::string& port,
                             const std::atomic<bool>& stop)
{
    const NativeSocket s = connectUpstreamFamily(host, port, AF_INET, stop);
    return s != kInvalidSocket ? s : connectUpstreamFamily(host, port, AF_INET6, stop);
}

} // namespace

TcpConnectRelay::TcpConnectRelay(int socketBufferBytes)
{
#ifdef _WIN32
    WSADATA wsaData{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
    {
        return;
    }
    mWinsockStarted = true;
#endif
    const NativeSocket s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kInvalidSocket)
    {
        return;
    }
    if (socketBufferBytes > 0)
    {
        // Set before listen() so accepted sockets inherit it (and the TCP window is negotiated
        // from it): a stalled tunnel then backs up into the client after a few KiB.
        ::setsockopt(s,
                     SOL_SOCKET,
                     SO_RCVBUF,
                     reinterpret_cast<const char*>(&socketBufferBytes),
                     sizeof(socketBufferBytes));
        ::setsockopt(s,
                     SOL_SOCKET,
                     SO_SNDBUF,
                     reinterpret_cast<const char*>(&socketBufferBytes),
                     sizeof(socketBufferBytes));
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; // ephemeral
    const socklen_t addrLen = sizeof(addr);
    if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), addrLen) != 0 ||
        ::listen(s, SOMAXCONN) != 0)
    {
        closeNative(s);
        return;
    }

    sockaddr_in bound{};
    socklen_t boundLen = sizeof(bound);
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &boundLen) != 0)
    {
        closeNative(s);
        return;
    }

    mPort = ntohs(bound.sin_port);
    mListenSocket = fromNative(s);
    mListening = true;
    mAcceptThread = std::thread(
        [this]
        {
            acceptLoop();
        });
}

TcpConnectRelay::~TcpConnectRelay()
{
    close();
#ifdef _WIN32
    if (mWinsockStarted)
    {
        ::WSACleanup();
    }
#endif
}

std::string TcpConnectRelay::proxyUrl() const
{
    return "http://127.0.0.1:" + std::to_string(mPort);
}

void TcpConnectRelay::stall()
{
    mStalled.store(true, std::memory_order_release);
}

void TcpConnectRelay::resume()
{
    mStalled.store(false, std::memory_order_release);
}

bool TcpConnectRelay::stalled() const
{
    return mStalled.load(std::memory_order_acquire);
}

std::uint64_t TcpConnectRelay::clientBytes() const
{
    return mClientBytes.load(std::memory_order_acquire);
}

std::size_t TcpConnectRelay::tunnelCount() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mTunnelCount;
}

std::size_t TcpConnectRelay::activeTunnelCount() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mActiveTunnels;
}

std::size_t TcpConnectRelay::rejectedCount() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mRejectedCount;
}

std::vector<std::string> TcpConnectRelay::connectTargets() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mConnectTargets;
}

void TcpConnectRelay::close()
{
    mStop.store(true, std::memory_order_release);
    if (mAcceptThread.joinable())
    {
        mAcceptThread.join();
    }
    if (mListening)
    {
        closeNative(toNative(mListenSocket));
        mListenSocket = -1;
        mListening = false;
    }
    // No new tunnel thread can start once the accept thread is joined. Every tunnel thread
    // polls in kRelayPollMs slices, sees mStop and closes its own two sockets.
    std::vector<std::thread> tunnels;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        tunnels.swap(mTunnelThreads);
    }
    for (auto& t: tunnels)
    {
        if (t.joinable())
        {
            t.join();
        }
    }
}

void TcpConnectRelay::acceptLoop()
{
    const NativeSocket listenSocket = toNative(mListenSocket);
    while (!mStop.load(std::memory_order_acquire))
    {
        if (pollReadable(listenSocket, kAcceptPollMs) <= 0)
        {
            continue; // timeout or transient error: re-check mStop
        }
        const NativeSocket accepted = ::accept(listenSocket, nullptr, nullptr);
        if (accepted == kInvalidSocket)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(kAcceptPollMs));
            continue;
        }
        std::lock_guard<std::mutex> lock(mMutex);
        mTunnelThreads.emplace_back(
            [this, handle = fromNative(accepted)]
            {
                serveTunnel(handle);
            });
    }
}

void TcpConnectRelay::serveTunnel(std::intptr_t clientHandle)
{
    const NativeSocket client = toNative(clientHandle);
    NativeSocket upstream = kInvalidSocket;
    const auto finish = [&client, &upstream]()
    {
        closeNative(client);
        if (upstream != kInvalidSocket)
        {
            closeNative(upstream);
        }
    };
    const auto reject = [this, &client, &finish](const std::string& statusLine)
    {
        (void)sendAllSliced(client, statusLine + "\r\nContent-Length: 0\r\n\r\n", mStop);
        {
            std::lock_guard<std::mutex> lock(mMutex);
            ++mRejectedCount;
        }
        finish();
    };

    if (!setNonBlocking(client))
    {
        finish();
        return;
    }
    suppressSigpipe(client);
    std::vector<char> buf(kRelayChunk);

    // 1. The CONNECT request head. libcurl sends nothing else before the 200.
    std::string head;
    std::string clientToUpstream;
    for (;;)
    {
        if (mStop.load(std::memory_order_acquire))
        {
            finish();
            return;
        }
        if (!waitFor(client, kEvRead, kRelayPollMs))
        {
            continue;
        }
        const long n = recvSome(client, buf.data(), buf.size());
        if (n < 0)
        {
            finish();
            return;
        }
        head.append(buf.data(), static_cast<std::size_t>(n));
        const auto headEnd = head.find("\r\n\r\n");
        if (headEnd != std::string::npos)
        {
            clientToUpstream = head.substr(headEnd + 4);
            head.resize(headEnd);
            break;
        }
        if (head.size() > kMaxConnectHead)
        {
            reject("HTTP/1.1 400 Bad Request");
            return;
        }
    }

    // 2. "CONNECT host:port HTTP/1.1"
    const std::string requestLine = head.substr(0, head.find("\r\n"));
    static const std::string kConnect = "CONNECT ";
    const auto targetEnd = requestLine.find(' ', kConnect.size());
    if (requestLine.compare(0, kConnect.size(), kConnect) != 0 || targetEnd == std::string::npos)
    {
        reject("HTTP/1.1 501 Not Implemented");
        return;
    }
    const std::string target = requestLine.substr(kConnect.size(), targetEnd - kConnect.size());
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mConnectTargets.push_back(target);
    }
    const auto colon = target.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 == target.size())
    {
        reject("HTTP/1.1 400 Bad Request");
        return;
    }
    std::string host = target.substr(0, colon);
    if (host.size() > 2 && host.front() == '[' && host.back() == ']')
    {
        host = host.substr(1, host.size() - 2); // IPv6 literal
    }

    // 3. Upstream.
    upstream = connectUpstream(host, target.substr(colon + 1), mStop);
    if (upstream == kInvalidSocket)
    {
        reject("HTTP/1.1 502 Bad Gateway");
        return;
    }
    if (!sendAllSliced(client, "HTTP/1.1 200 Connection established\r\n\r\n", mStop))
    {
        finish();
        return;
    }
    mClientBytes.fetch_add(clientToUpstream.size(), std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(mMutex);
        ++mTunnelCount;
        ++mActiveTunnels;
    }

    // 4. Pump both directions until either side ends (after flushing what it already sent).
    std::string upstreamToClient;
    bool clientEof = false;
    bool upstreamEof = false;
    while (!mStop.load(std::memory_order_acquire))
    {
        if ((clientEof && clientToUpstream.empty()) || (upstreamEof && upstreamToClient.empty()))
        {
            break;
        }
        const bool readClient =
            !clientEof && clientToUpstream.empty() && !mStalled.load(std::memory_order_acquire);
        const bool readUpstream = !upstreamEof && upstreamToClient.empty();

        PollFd fds[2]{};
        unsigned count = 0;
        int clientIdx = -1;
        int upstreamIdx = -1;
        const short clientEvents = static_cast<short>((readClient ? kEvRead : 0) |
                                                      (upstreamToClient.empty() ? 0 : kEvWrite));
        const short upstreamEvents = static_cast<short>((readUpstream ? kEvRead : 0) |
                                                        (clientToUpstream.empty() ? 0 : kEvWrite));
        if (clientEvents)
        {
            clientIdx = static_cast<int>(count);
            fds[count].fd = client;
            fds[count].events = clientEvents;
            ++count;
        }
        if (upstreamEvents)
        {
            upstreamIdx = static_cast<int>(count);
            fds[count].fd = upstream;
            fds[count].events = upstreamEvents;
            ++count;
        }
        if (count == 0)
        {
            // Stalled with nothing pending in either direction: just wait for resume/stop.
            std::this_thread::sleep_for(std::chrono::milliseconds(kRelayPollMs));
            continue;
        }
        if (pollMany(fds, count, kRelayPollMs) <= 0)
        {
            continue;
        }

        bool broken = false;
        if (clientIdx >= 0)
        {
            const short rev = fds[clientIdx].revents;
            if (readClient && (rev & (kEvRead | POLLERR | POLLHUP)))
            {
                const long n = recvSome(client, buf.data(), buf.size());
                if (n < 0)
                {
                    clientEof = true;
                }
                else if (n > 0)
                {
                    clientToUpstream.append(buf.data(), static_cast<std::size_t>(n));
                    mClientBytes.fetch_add(static_cast<std::uint64_t>(n),
                                           std::memory_order_acq_rel);
                }
            }
            else if (!readClient && (rev & (POLLERR | POLLHUP)) && !(rev & kEvWrite))
            {
                broken = true; // the client went away while we were not reading it
            }
            if (!broken && !upstreamToClient.empty() && (rev & kEvWrite))
            {
                const long n = sendSome(client, upstreamToClient.data(), upstreamToClient.size());
                if (n < 0)
                {
                    broken = true;
                }
                else
                {
                    upstreamToClient.erase(0, static_cast<std::size_t>(n));
                }
            }
        }
        if (!broken && upstreamIdx >= 0)
        {
            const short rev = fds[upstreamIdx].revents;
            if (readUpstream && (rev & (kEvRead | POLLERR | POLLHUP)))
            {
                const long n = recvSome(upstream, buf.data(), buf.size());
                if (n < 0)
                {
                    upstreamEof = true;
                }
                else if (n > 0)
                {
                    upstreamToClient.append(buf.data(), static_cast<std::size_t>(n));
                }
            }
            else if (!readUpstream && (rev & (POLLERR | POLLHUP)) && !(rev & kEvWrite))
            {
                broken = true; // the upstream went away while we were not reading it
            }
            if (!broken && !clientToUpstream.empty() && (rev & kEvWrite))
            {
                const long n = sendSome(upstream, clientToUpstream.data(), clientToUpstream.size());
                if (n < 0)
                {
                    broken = true;
                }
                else
                {
                    clientToUpstream.erase(0, static_cast<std::size_t>(n));
                }
            }
        }
        if (broken)
        {
            break;
        }
    }

    {
        std::lock_guard<std::mutex> lock(mMutex);
        --mActiveTunnels;
    }
    finish();
}

} // namespace sdk_test
