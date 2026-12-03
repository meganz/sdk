/**
 * @file SilentRelay.cpp
 * @brief See headers/SilentRelay.h. The socket layer and the CONNECT handling are forked from
 * the SDK-6515 TcpConnectRelay (tests/tcp_blackhole_listener.cpp); a follow-up unifies them.
 */

#include "headers/SilentRelay.h"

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
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <utility>

namespace sdk_test
{

namespace
{

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
using PollFd = WSAPOLLFD;
constexpr short kEvRead = POLLRDNORM;
constexpr short kEvWrite = POLLWRNORM;
// WSAPoll has no read-hangup event, and a descriptor is only polled with a non-empty event set.
constexpr short kEvRdHup = 0;
constexpr bool kPollErrorsWithoutEvents = false;
constexpr int kSendFlags = 0;
constexpr int kShutWrite = SD_SEND;

void closeNative(NativeSocket s)
{
    ::closesocket(s);
}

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
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
using PollFd = pollfd;
constexpr short kEvRead = POLLIN;
constexpr short kEvWrite = POLLOUT;
#ifdef POLLRDHUP
// Linux: the peer's FIN is reported even while unread bytes are queued before it.
constexpr short kEvRdHup = POLLRDHUP;
#else
constexpr short kEvRdHup = 0;
#endif
// POSIX poll() reports POLLERR/POLLHUP for a descriptor polled with no events.
constexpr bool kPollErrorsWithoutEvents = true;
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif
constexpr int kShutWrite = SHUT_WR;

void closeNative(NativeSocket s)
{
    ::close(s);
}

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

NativeSocket toNative(std::intptr_t s)
{
    return static_cast<NativeSocket>(s);
}

std::intptr_t fromNative(NativeSocket s)
{
    return static_cast<std::intptr_t>(s);
}

// Poll granularity of the accept loop and of the CONNECT phase; bounds how long close() waits.
constexpr int kAcceptPollMs = 100;
constexpr int kConnectPhasePollMs = 50;
// Poll slice of a tunnel pump: also the latency of applying an arm, a resume or a drop.
constexpr int kPumpPollMs = 10;
constexpr std::size_t kRelayChunk = 64 * 1024;
constexpr std::size_t kMaxConnectHead = 8 * 1024;
constexpr int kUpstreamConnectTimeoutMs = 15000;
// How long a control call waits for the pump to apply it.
constexpr std::chrono::seconds kControlAckTimeout{2};

enum class IoResult : std::uint8_t
{
    Data,
    WouldBlock,
    Eof,
    Reset, // a reset or any other hard error
};

struct Io
{
    IoResult result;
    std::size_t bytes;
};

Io recvSome(NativeSocket s, char* buf, std::size_t len, int flags = 0)
{
#ifdef _WIN32
    const int n = ::recv(s, buf, static_cast<int>(len), flags);
#else
    const ssize_t n = ::recv(s, buf, len, flags);
#endif
    if (n > 0)
    {
        return {IoResult::Data, static_cast<std::size_t>(n)};
    }
    if (n == 0)
    {
        return {IoResult::Eof, 0};
    }
    return {lastErrorIsTransient() ? IoResult::WouldBlock : IoResult::Reset, 0};
}

Io sendSome(NativeSocket s, const char* buf, std::size_t len)
{
#ifdef _WIN32
    const int n = ::send(s, buf, static_cast<int>(len), kSendFlags);
#else
    const ssize_t n = ::send(s, buf, len, kSendFlags);
#endif
    if (n > 0)
    {
        return {IoResult::Data, static_cast<std::size_t>(n)};
    }
    if (n == 0)
    {
        return {IoResult::WouldBlock, 0};
    }
    return {lastErrorIsTransient() ? IoResult::WouldBlock : IoResult::Reset, 0};
}

// Pending SO_ERROR of the socket (0 = none). Reading it clears it.
int socketError(NativeSocket s)
{
    int err = 0;
    socklen_t errLen = static_cast<socklen_t>(sizeof(err));
    if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &errLen) != 0)
    {
        return -1;
    }
    return err;
}

// FIN to the peer (mirrors an orderly close), then release the descriptor.
void closeGraceful(NativeSocket s)
{
    ::shutdown(s, kShutWrite);
    closeNative(s);
}

// RST to the peer (mirrors a reset).
void closeAbortive(NativeSocket s)
{
    linger lingerOption{};
    lingerOption.l_onoff = 1;
    lingerOption.l_linger = 0;
    ::setsockopt(s,
                 SOL_SOCKET,
                 SO_LINGER,
                 reinterpret_cast<const char*>(&lingerOption),
                 static_cast<socklen_t>(sizeof(lingerOption)));
    closeNative(s);
}

enum class CloseStyle : std::uint8_t
{
    Plain,
    Graceful,
    Abortive,
};

void closeWith(NativeSocket s, CloseStyle style)
{
    switch (style)
    {
        case CloseStyle::Graceful:
            closeGraceful(s);
            break;
        case CloseStyle::Abortive:
            closeAbortive(s);
            break;
        case CloseStyle::Plain:
            closeNative(s);
            break;
    }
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
        if (!waitFor(s, kEvWrite, kConnectPhasePollMs))
        {
            continue;
        }
        const Io io = sendSome(s, data.data() + done, data.size() - done);
        if (io.result == IoResult::Reset)
        {
            return false;
        }
        done += io.bytes;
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
                     waited += kConnectPhasePollMs)
                {
                    if (!connectFinished(s, kConnectPhasePollMs))
                    {
                        continue;
                    }
                    ok = socketError(s) == 0;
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

std::string lowerCase(std::string text)
{
    std::transform(text.begin(),
                   text.end(),
                   text.begin(),
                   [](unsigned char c)
                   {
                       return static_cast<char>(std::tolower(c));
                   });
    return text;
}

// FIFO of bytes with O(1) amortised consumption from the front: a resume after a large absorb
// flushes megabytes in small sends.
class ByteQueue
{
public:
    bool empty() const
    {
        return mOffset == mData.size();
    }

    std::size_t size() const
    {
        return mData.size() - mOffset;
    }

    const char* data() const
    {
        return mData.data() + mOffset;
    }

    void append(const char* bytes, std::size_t count)
    {
        mData.append(bytes, count);
    }

    void consume(std::size_t count)
    {
        mOffset += count;
        if (mOffset == mData.size())
        {
            mData.clear();
            mOffset = 0;
        }
        else if (mOffset > kCompactThreshold && mOffset * 2 > mData.size())
        {
            mData.erase(0, mOffset);
            mOffset = 0;
        }
    }

    // Discards everything; returns how many bytes were discarded.
    std::uint64_t clear()
    {
        const std::uint64_t discarded = size();
        mData.clear();
        mOffset = 0;
        return discarded;
    }

private:
    static constexpr std::size_t kCompactThreshold = 1024 * 1024;
    std::string mData;
    std::size_t mOffset{0};
};

} // namespace

const char* toString(RelayMode mode)
{
    switch (mode)
    {
        case RelayMode::Forward:
            return "FORWARD";
        case RelayMode::HoldBoth:
            return "HOLD_BOTH";
        case RelayMode::HoldDown:
            return "HOLD_DOWN";
        case RelayMode::StallUp:
            return "STALL_UP";
    }
    return "UNKNOWN";
}

std::optional<RelayMode> relayModeFromString(const std::string& name)
{
    for (const RelayMode mode:
         {RelayMode::Forward, RelayMode::HoldBoth, RelayMode::HoldDown, RelayMode::StallUp})
    {
        if (name == toString(mode))
        {
            return mode;
        }
    }
    return std::nullopt;
}

const char* toCode(RelayValidity validity)
{
    switch (validity)
    {
        case RelayValidity::Valid:
            return "VALID";
        case RelayValidity::NotEngaged:
            return "INVALID_NOT_ENGAGED";
        case RelayValidity::HealedEarly:
            return "INVALID_HEALED_EARLY";
        case RelayValidity::SameHost:
            return "INVALID_SAME_HOST";
    }
    return "UNKNOWN";
}

std::optional<RelayValidity> relayValidityFromCode(const std::string& code)
{
    for (const RelayValidity validity: {RelayValidity::Valid,
                                        RelayValidity::NotEngaged,
                                        RelayValidity::HealedEarly,
                                        RelayValidity::SameHost})
    {
        if (code == toCode(validity))
        {
            return validity;
        }
    }
    return std::nullopt;
}

struct SilentRelay::Tunnel
{
    TunnelInfo info; // guarded by mMutex; the pump publishes it once per iteration
    RelayArm requested; // guarded by mMutex
    std::uint64_t requestedGen{0}; // guarded by mMutex
    std::uint64_t appliedGen{0}; // guarded by mMutex
    bool dropRequested{false}; // guarded by mMutex
};

SilentRelay::SilentRelay(SilentRelayOptions options):
    mOptions(std::move(options))
{
#ifdef _WIN32
    WSADATA wsaData{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
    {
        return;
    }
    mWinsockStarted = true;
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(mOptions.port);
    if (::inet_pton(AF_INET, mOptions.bindAddress.c_str(), &addr.sin_addr) != 1)
    {
        return;
    }

    const NativeSocket s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kInvalidSocket)
    {
        return;
    }
#ifndef _WIN32
    if (mOptions.port != 0)
    {
        // A fixed port (standalone process): rebinding while old tunnels sit in TIME_WAIT.
        int on = 1;
        ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    }
#endif
    if (mOptions.socketBufferBytes > 0)
    {
        // Set before listen() so accepted sockets inherit it (and the TCP window is negotiated
        // from it): a held or stalled tunnel then backs up into the client after a few KiB.
        const int bytes = mOptions.socketBufferBytes;
        ::setsockopt(s,
                     SOL_SOCKET,
                     SO_RCVBUF,
                     reinterpret_cast<const char*>(&bytes),
                     static_cast<socklen_t>(sizeof(bytes)));
        ::setsockopt(s,
                     SOL_SOCKET,
                     SO_SNDBUF,
                     reinterpret_cast<const char*>(&bytes),
                     static_cast<socklen_t>(sizeof(bytes)));
    }

    if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), static_cast<socklen_t>(sizeof(addr))) !=
            0 ||
        ::listen(s, SOMAXCONN) != 0)
    {
        closeNative(s);
        return;
    }

    sockaddr_in bound{};
    socklen_t boundLen = static_cast<socklen_t>(sizeof(bound));
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &boundLen) != 0)
    {
        closeNative(s);
        return;
    }

    mPort = static_cast<std::uint16_t>(ntohs(bound.sin_port));
    mListenSocket = fromNative(s);
    mListening = true;
    mAcceptThread = std::thread(
        [this]
        {
            acceptLoop();
        });
}

SilentRelay::~SilentRelay()
{
    close();
#ifdef _WIN32
    if (mWinsockStarted)
    {
        ::WSACleanup();
    }
#endif
}

std::string SilentRelay::proxyUrl() const
{
    std::string host = mOptions.advertiseHost;
    if (host.empty())
    {
        host = mOptions.bindAddress == "0.0.0.0" ? "127.0.0.1" : mOptions.bindAddress;
    }
    return "http://" + host + ":" + std::to_string(mPort);
}

std::shared_ptr<SilentRelay::Tunnel> SilentRelay::findLiveLocked(std::uint16_t port) const
{
    for (auto it = mTunnels.rbegin(); it != mTunnels.rend(); ++it)
    {
        if ((*it)->info.live && (*it)->info.clientPort == port)
        {
            return *it;
        }
    }
    return nullptr;
}

void SilentRelay::noteInvalidLocked(RelayValidity code, const std::string& why)
{
    if (mValidity == RelayValidity::Valid)
    {
        mValidity = code;
    }
    if (!mValidityWhy.empty())
    {
        mValidityWhy += "; ";
    }
    mValidityWhy += std::string(toCode(code)) + ": " + why;
}

bool SilentRelay::armTunnelByClientPort(std::uint16_t port, RelayArm arm)
{
    std::unique_lock<std::mutex> lock(mMutex);
    const auto tunnel = findLiveLocked(port);
    if (!tunnel)
    {
        noteInvalidLocked(RelayValidity::NotEngaged,
                          std::string("arm ") + toString(arm.mode) + " on client port " +
                              std::to_string(port) + ": no live tunnel");
        return false;
    }
    tunnel->requested = arm;
    const std::uint64_t gen = ++tunnel->requestedGen;
    if (arm.mode != RelayMode::Forward)
    {
        tunnel->info.everArmed = true;
    }
    mCv.wait_for(lock,
                 kControlAckTimeout,
                 [&tunnel, gen]
                 {
                     return tunnel->appliedGen >= gen || !tunnel->info.live;
                 });
    if (tunnel->appliedGen >= gen)
    {
        return true;
    }
    noteInvalidLocked(RelayValidity::NotEngaged,
                      std::string("arm ") + toString(arm.mode) + " on client port " +
                          std::to_string(port) + ": not applied by tunnel #" +
                          std::to_string(tunnel->info.id));
    return false;
}

void SilentRelay::dropTunnelByClientPort(std::uint16_t port)
{
    std::unique_lock<std::mutex> lock(mMutex);
    const auto tunnel = findLiveLocked(port);
    if (!tunnel)
    {
        return;
    }
    tunnel->dropRequested = true;
    mCv.wait_for(lock,
                 kControlAckTimeout,
                 [&tunnel]
                 {
                     return !tunnel->info.live;
                 });
}

void SilentRelay::armHostAtConnect(const std::string& host, RelayArm arm)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mHostArms[lowerCase(host)].arm = arm;
}

void SilentRelay::disarmHost(const std::string& host)
{
    std::lock_guard<std::mutex> lock(mMutex);
    const auto it = mHostArms.find(lowerCase(host));
    if (it == mHostArms.end())
    {
        return;
    }
    if (it->second.matched == 0)
    {
        mUnmatchedDisarmedHosts.push_back(it->first);
    }
    mHostArms.erase(it);
}

void SilentRelay::resume(std::optional<std::uint64_t> tunnelId)
{
    std::unique_lock<std::mutex> lock(mMutex);
    std::vector<std::pair<std::shared_ptr<Tunnel>, std::uint64_t>> pending;
    for (const auto& tunnel: mTunnels)
    {
        if (!tunnel->info.live || (tunnelId && tunnel->info.id != *tunnelId))
        {
            continue;
        }
        tunnel->requested = RelayArm{};
        pending.emplace_back(tunnel, ++tunnel->requestedGen);
    }
    mCv.wait_for(lock,
                 kControlAckTimeout,
                 [&pending]
                 {
                     return std::all_of(pending.begin(),
                                        pending.end(),
                                        [](const auto& entry)
                                        {
                                            return entry.first->appliedGen >= entry.second ||
                                                   !entry.first->info.live;
                                        });
                 });
}

void SilentRelay::refuseConnect(const std::string& host, bool refuse)
{
    std::lock_guard<std::mutex> lock(mMutex);
    if (refuse)
    {
        mRefusedHosts.insert(lowerCase(host));
    }
    else
    {
        mRefusedHosts.erase(lowerCase(host));
    }
}

std::vector<TunnelInfo> SilentRelay::tunnels() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    std::vector<TunnelInfo> infos;
    infos.reserve(mTunnels.size());
    for (const auto& tunnel: mTunnels)
    {
        infos.push_back(tunnel->info);
    }
    return infos;
}

void SilentRelay::noteCreditOnArmedPort(std::uint16_t port)
{
    std::lock_guard<std::mutex> lock(mMutex);
    const auto tunnel = findLiveLocked(port);
    if (!tunnel || tunnel->info.mode == RelayMode::Forward)
    {
        return;
    }
    if (!creditIsHealThroughHold(tunnel->info.mode,
                                 tunnel->info.clientBytesSent,
                                 tunnel->info.clientBytesSentAtArm))
    {
        ++tunnel->info.creditsPreHold;
        return;
    }
    ++tunnel->info.creditsInHold;
    noteInvalidLocked(
        RelayValidity::HealedEarly,
        "credit on client port " + std::to_string(port) + " (tunnel #" +
            std::to_string(tunnel->info.id) + ") in " + toString(tunnel->info.mode) + " after " +
            std::to_string(tunnel->info.clientBytesSent - tunnel->info.clientBytesSentAtArm) +
            " B forwarded to the client since its arm");
}

RelayValidity SilentRelay::validity(std::string* why) const
{
    std::lock_guard<std::mutex> lock(mMutex);
    RelayValidity code = mValidity;
    std::string text = mValidityWhy;
    const auto add = [&code, &text](const std::string& message)
    {
        if (code == RelayValidity::Valid)
        {
            code = RelayValidity::NotEngaged;
        }
        if (!text.empty())
        {
            text += "; ";
        }
        text += std::string(toCode(RelayValidity::NotEngaged)) + ": " + message;
    };
    for (const auto& host: mUnmatchedDisarmedHosts)
    {
        add("host arm " + host + " matched no CONNECT before disarm");
    }
    for (const auto& [host, hostArm]: mHostArms)
    {
        if (hostArm.matched == 0)
        {
            add("host arm " + host + " matched no CONNECT yet");
        }
    }
    if (why)
    {
        *why = text;
    }
    return code;
}

std::optional<TunnelInfo> SilentRelay::tunnelByClientPort(std::uint16_t port) const
{
    std::lock_guard<std::mutex> lock(mMutex);
    if (const auto live = findLiveLocked(port))
    {
        return live->info;
    }
    for (auto it = mTunnels.rbegin(); it != mTunnels.rend(); ++it)
    {
        if ((*it)->info.clientPort == port)
        {
            return (*it)->info;
        }
    }
    return std::nullopt;
}

std::size_t SilentRelay::tunnelCount() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mTunnels.size();
}

std::size_t SilentRelay::activeTunnelCount() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return static_cast<std::size_t>(std::count_if(mTunnels.begin(),
                                                  mTunnels.end(),
                                                  [](const auto& tunnel)
                                                  {
                                                      return tunnel->info.live;
                                                  }));
}

std::size_t SilentRelay::rejectedCount() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mRejectedCount;
}

std::size_t SilentRelay::refusedCount() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mRefusedCount;
}

std::vector<std::string> SilentRelay::connectTargets() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mConnectTargets;
}

void SilentRelay::close()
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
    // No new connection thread can start once the accept thread is joined. Every connection
    // thread polls in short slices, sees mStop and closes its own sockets.
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        threads.swap(mThreads);
    }
    for (auto& t: threads)
    {
        if (t.joinable())
        {
            t.join();
        }
    }
}

void SilentRelay::acceptLoop()
{
    const NativeSocket listenSocket = toNative(mListenSocket);
    while (!mStop.load(std::memory_order_acquire))
    {
        if (!waitFor(listenSocket, kEvRead, kAcceptPollMs))
        {
            continue; // timeout or transient error: re-check mStop
        }
        sockaddr_in peer{};
        socklen_t peerLen = static_cast<socklen_t>(sizeof(peer));
        const NativeSocket accepted =
            ::accept(listenSocket, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (accepted == kInvalidSocket)
        {
            // e.g. EMFILE with the connection still queued: never re-poll without a delay.
            std::this_thread::sleep_for(std::chrono::milliseconds(kAcceptPollMs));
            continue;
        }
        const auto clientPort = static_cast<std::uint16_t>(ntohs(peer.sin_port));
        std::lock_guard<std::mutex> lock(mMutex);
        mThreads.emplace_back(
            [this, handle = fromNative(accepted), clientPort]
            {
                serveConnection(handle, clientPort);
            });
    }
}

void SilentRelay::serveConnection(std::intptr_t clientHandle, std::uint16_t clientPort)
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
    const auto reject = [this, &client, &finish](const std::string& statusLine, bool refused)
    {
        (void)sendAllSliced(client, statusLine + "\r\nContent-Length: 0\r\n\r\n", mStop);
        {
            std::lock_guard<std::mutex> lock(mMutex);
            ++mRejectedCount;
            if (refused)
            {
                ++mRefusedCount;
            }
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
    std::string pendingUp;
    for (;;)
    {
        if (mStop.load(std::memory_order_acquire))
        {
            finish();
            return;
        }
        if (!waitFor(client, kEvRead, kConnectPhasePollMs))
        {
            continue;
        }
        const Io io = recvSome(client, buf.data(), buf.size());
        if (io.result == IoResult::Eof || io.result == IoResult::Reset)
        {
            finish();
            return;
        }
        head.append(buf.data(), io.bytes);
        const auto headEnd = head.find("\r\n\r\n");
        if (headEnd != std::string::npos)
        {
            pendingUp = head.substr(headEnd + 4);
            head.resize(headEnd);
            break;
        }
        if (head.size() > kMaxConnectHead)
        {
            reject("HTTP/1.1 400 Bad Request", false);
            return;
        }
    }

    // 2. "CONNECT host:port HTTP/1.1"
    const std::string requestLine = head.substr(0, head.find("\r\n"));
    static const std::string kConnect = "CONNECT ";
    const auto targetEnd = requestLine.find(' ', kConnect.size());
    if (requestLine.compare(0, kConnect.size(), kConnect) != 0 || targetEnd == std::string::npos)
    {
        reject("HTTP/1.1 501 Not Implemented", false);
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
        reject("HTTP/1.1 400 Bad Request", false);
        return;
    }
    std::string host = target.substr(0, colon);
    if (host.size() > 2 && host.front() == '[' && host.back() == ']')
    {
        host = host.substr(1, host.size() - 2); // IPv6 literal
    }
    bool refused = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        refused = mRefusedHosts.count(lowerCase(host)) != 0;
    }
    if (refused)
    {
        reject("HTTP/1.1 502 Bad Gateway", true);
        return;
    }

    // 3. Upstream.
    upstream = connectUpstream(host, target.substr(colon + 1), mStop);
    if (upstream == kInvalidSocket)
    {
        reject("HTTP/1.1 502 Bad Gateway", false);
        return;
    }

    // 4. Register the tunnel before the 200, so it is visible before the client can use it. A
    //    host arm applies here, before the first TLS byte.
    auto tunnel = std::make_shared<Tunnel>();
    {
        std::lock_guard<std::mutex> lock(mMutex);
        tunnel->info.id = static_cast<std::uint64_t>(mTunnels.size()) + 1;
        tunnel->info.target = target;
        tunnel->info.host = host;
        tunnel->info.clientPort = clientPort;
        tunnel->info.live = true;
        const auto hostArm = mHostArms.find(lowerCase(host));
        if (hostArm != mHostArms.end())
        {
            tunnel->info.mode = hostArm->second.arm.mode;
            tunnel->info.absorbBytes = hostArm->second.arm.absorbBytes;
            tunnel->info.forwardRateBps = hostArm->second.arm.forwardRateBps;
            tunnel->info.armedAtConnect = true;
            tunnel->info.everArmed = tunnel->info.mode != RelayMode::Forward;
            ++hostArm->second.matched;
        }
        mTunnels.push_back(tunnel);
    }
    if (!sendAllSliced(client, "HTTP/1.1 200 Connection established\r\n\r\n", mStop))
    {
        finish();
        {
            std::lock_guard<std::mutex> lock(mMutex);
            tunnel->info.live = false;
            tunnel->info.closeReason = "client-gone-at-connect";
        }
        mCv.notify_all();
        return;
    }

    pump(tunnel, fromNative(client), fromNative(upstream), std::move(pendingUp));
}

void SilentRelay::pump(const std::shared_ptr<Tunnel>& tunnel,
                       std::intptr_t clientHandle,
                       std::intptr_t upstreamHandle,
                       std::string pendingUp)
{
    const NativeSocket client = toNative(clientHandle);
    const NativeSocket upstream = toNative(upstreamHandle);
    std::vector<char> buf(kRelayChunk);

    ByteQueue up; // client -> upstream
    ByteQueue down; // upstream -> client
    up.append(pendingUp.data(), pendingUp.size());

    RelayMode mode = RelayMode::Forward;
    std::uint64_t absorbLimit = 0;
    // Forward rate limit: a token bucket of client bytes, refilled at forwardRate per second and
    // holding at most one read chunk.
    std::uint64_t forwardRate = 0;
    double forwardTokens = 0;
    auto forwardRefillAt = std::chrono::steady_clock::now();
    std::uint64_t absorbed = pendingUp.size();
    std::uint64_t clientRead = pendingUp.size();
    std::uint64_t upstreamSent = 0;
    std::uint64_t upstreamRead = 0;
    std::uint64_t clientSent = 0;
    std::uint64_t discarded = 0;
    std::uint64_t sentAtArm = 0;
    bool leakNoted = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mode = tunnel->info.mode;
        absorbLimit = tunnel->info.absorbBytes;
        forwardRate = tunnel->info.forwardRateBps;
    }

    bool clientEof = false;
    bool upstreamEof = false;
    bool clientReset = false;
    bool upstreamReset = false;
    // A hold probed the client and found unread bytes: a FIN would sit behind them, so the
    // probe stops (POLLRDHUP still reports it on Linux).
    bool peekBlocked = false;

    std::string endReason;
    bool dropped = false;
    CloseStyle clientClose = CloseStyle::Plain;
    CloseStyle upstreamClose = CloseStyle::Plain;

    for (;;)
    {
        // 1. Control requests, publication and the end of the tunnel.
        bool applied = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            Tunnel& t = *tunnel;
            if (t.appliedGen != t.requestedGen)
            {
                mode = t.requested.mode;
                absorbLimit = t.requested.absorbBytes;
                forwardRate = t.requested.forwardRateBps;
                forwardTokens = 0;
                forwardRefillAt = std::chrono::steady_clock::now();
                absorbed = 0;
                sentAtArm = clientSent;
                t.info.clientBytesSentAtArm = clientSent;
                peekBlocked = false;
                t.appliedGen = t.requestedGen;
                t.info.mode = mode;
                t.info.absorbBytes = absorbLimit;
                t.info.forwardRateBps = forwardRate;
                applied = true;
            }
            const bool downFlows = mode == RelayMode::Forward || mode == RelayMode::StallUp;
            if (mStop.load(std::memory_order_acquire))
            {
                discarded += up.clear() + down.clear();
                endReason = "relay-closed";
            }
            else if (t.dropRequested)
            {
                discarded += up.clear() + down.clear();
                endReason = "dropped";
                dropped = true;
                upstreamClose = CloseStyle::Graceful;
            }
            else if (clientReset)
            {
                discarded += up.clear() + down.clear();
                endReason = "client-reset";
                upstreamClose = CloseStyle::Abortive;
            }
            else if (upstreamReset)
            {
                discarded += up.clear() + down.clear();
                endReason = "upstream-reset";
                clientClose = CloseStyle::Abortive;
            }
            else if (clientEof && (mode == RelayMode::HoldBoth || up.empty()))
            {
                // Held client bytes are stale once the client is gone: never forward them.
                endReason = mode == RelayMode::HoldBoth ? "client-closed-in-hold" : "client-eof";
                discarded += up.clear() + down.clear();
                upstreamClose = CloseStyle::Graceful;
            }
            else if (upstreamEof && (!downFlows || down.empty()))
            {
                endReason = downFlows ? "upstream-eof" : "upstream-closed-in-hold";
                discarded += up.clear() + down.clear();
                clientClose = CloseStyle::Graceful;
            }

            t.info.clientBytesRead = clientRead;
            t.info.upstreamBytesSent = upstreamSent;
            t.info.upstreamBytesRead = upstreamRead;
            t.info.clientBytesSent = clientSent;
            if (!leakNoted && (mode == RelayMode::HoldBoth || mode == RelayMode::HoldDown) &&
                clientSent > sentAtArm)
            {
                leakNoted = true;
                noteInvalidLocked(RelayValidity::HealedEarly,
                                  "tunnel #" + std::to_string(t.info.id) + " forwarded " +
                                      std::to_string(clientSent - sentAtArm) +
                                      " B to the client in " + toString(mode));
            }
            t.info.absorbedSinceArm = absorbed;
            t.info.heldUpBytes = up.size();
            t.info.heldDownBytes = down.size();
            t.info.discardedBytes = discarded;
        }
        if (applied)
        {
            mCv.notify_all();
        }
        if (!endReason.empty())
        {
            break;
        }

        // 2. What each side may do in this mode.
        const bool rateLimited = mode == RelayMode::Forward && forwardRate > 0;
        if (rateLimited)
        {
            const auto now = std::chrono::steady_clock::now();
            const double elapsedS = std::chrono::duration<double>(now - forwardRefillAt).count();
            forwardRefillAt = now;
            forwardTokens = std::min(static_cast<double>(kRelayChunk),
                                     forwardTokens + elapsedS * static_cast<double>(forwardRate));
        }
        const bool upFlows = mode != RelayMode::HoldBoth;
        const bool downFlows = mode == RelayMode::Forward || mode == RelayMode::StallUp;
        bool readClient = false;
        if (!clientEof)
        {
            switch (mode)
            {
                case RelayMode::Forward:
                    readClient = up.empty() && (!rateLimited || forwardTokens >= 1.0);
                    break;
                case RelayMode::HoldDown:
                    readClient = up.empty();
                    break;
                case RelayMode::HoldBoth:
                    readClient = absorbLimit == kRelayAbsorbAll || absorbed < absorbLimit;
                    break;
                case RelayMode::StallUp:
                    readClient = false;
                    break;
            }
        }
        // While the relay deliberately does not read the client, it still watches for its close.
        const bool probeClient = !readClient && !clientEof &&
                                 (mode == RelayMode::HoldBoth || mode == RelayMode::StallUp);
        const bool readUpstream = !upstreamEof && (!downFlows || down.empty());
        const bool sendUp = upFlows && !up.empty();
        const bool sendDown = downFlows && !down.empty();

        int clientEvents = 0;
        if (readClient)
        {
            clientEvents |= kEvRead;
        }
        else if (probeClient)
        {
            clientEvents |= peekBlocked ? kEvRdHup : kEvRead;
        }
        if (sendDown)
        {
            clientEvents |= kEvWrite;
        }
        const int upstreamEvents = (readUpstream ? kEvRead : 0) | (sendUp ? kEvWrite : 0);

        PollFd fds[2]{};
        unsigned count = 0;
        int clientIdx = -1;
        int upstreamIdx = -1;
        if (clientEvents != 0 || (kPollErrorsWithoutEvents && !clientEof))
        {
            clientIdx = static_cast<int>(count);
            fds[count].fd = client;
            fds[count].events = static_cast<short>(clientEvents);
            ++count;
        }
        if (upstreamEvents != 0 || (kPollErrorsWithoutEvents && !upstreamEof))
        {
            upstreamIdx = static_cast<int>(count);
            fds[count].fd = upstream;
            fds[count].events = static_cast<short>(upstreamEvents);
            ++count;
        }
        if (count == 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(kPumpPollMs));
            continue;
        }
        if (pollMany(fds, count, kPumpPollMs) <= 0)
        {
            continue;
        }

        // 3. Client side.
        if (clientIdx >= 0)
        {
            const short rev = fds[clientIdx].revents;
            if (readClient && (rev & (kEvRead | POLLERR | POLLHUP)))
            {
                std::size_t want = buf.size();
                if (mode == RelayMode::HoldBoth && absorbLimit != kRelayAbsorbAll)
                {
                    want = static_cast<std::size_t>(
                        std::min<std::uint64_t>(want, absorbLimit - absorbed));
                }
                if (rateLimited)
                {
                    want = std::min(want, static_cast<std::size_t>(forwardTokens));
                }
                const Io io = recvSome(client, buf.data(), want);
                if (io.result == IoResult::Data)
                {
                    up.append(buf.data(), io.bytes);
                    clientRead += io.bytes;
                    absorbed += io.bytes;
                    if (rateLimited)
                    {
                        forwardTokens -= static_cast<double>(io.bytes);
                    }
                }
                clientEof = io.result == IoResult::Eof;
                clientReset = io.result == IoResult::Reset;
            }
            else if (probeClient && (rev & (kEvRead | kEvRdHup | POLLERR | POLLHUP)))
            {
                if ((rev & POLLERR) != 0 || socketError(client) != 0)
                {
                    clientReset = true;
                }
                else if (kEvRdHup != 0 && (rev & kEvRdHup) != 0)
                {
                    clientEof = true;
                }
                else if (!peekBlocked)
                {
                    char probe = 0;
                    const Io io = recvSome(client, &probe, 1, MSG_PEEK);
                    peekBlocked = io.result == IoResult::Data;
                    clientEof = io.result == IoResult::Eof;
                    clientReset = io.result == IoResult::Reset;
                }
                else if ((rev & POLLHUP) != 0)
                {
                    clientEof = true;
                }
            }
            else if ((rev & (POLLERR | POLLHUP)) != 0)
            {
                // Polled for errors (or to write) only. POLLHUP alone: a later read sees the EOF
                // after the queued bytes.
                clientReset = (rev & POLLERR) != 0 || socketError(client) != 0;
            }
            if (!clientReset && sendDown && (rev & kEvWrite))
            {
                const Io io = sendSome(client, down.data(), down.size());
                if (io.result == IoResult::Data)
                {
                    down.consume(io.bytes);
                    clientSent += io.bytes;
                }
                clientReset = io.result == IoResult::Reset;
            }
        }

        // 4. Upstream side.
        if (!clientReset && upstreamIdx >= 0)
        {
            const short rev = fds[upstreamIdx].revents;
            if (readUpstream && (rev & (kEvRead | POLLERR | POLLHUP)))
            {
                const Io io = recvSome(upstream, buf.data(), buf.size());
                if (io.result == IoResult::Data)
                {
                    down.append(buf.data(), io.bytes);
                    upstreamRead += io.bytes;
                }
                upstreamEof = io.result == IoResult::Eof;
                upstreamReset = io.result == IoResult::Reset;
            }
            else if ((rev & (POLLERR | POLLHUP)) != 0)
            {
                upstreamReset = (rev & POLLERR) != 0 || socketError(upstream) != 0;
            }
            if (!upstreamReset && sendUp && (rev & kEvWrite))
            {
                const Io io = sendSome(upstream, up.data(), up.size());
                if (io.result == IoResult::Data)
                {
                    up.consume(io.bytes);
                    upstreamSent += io.bytes;
                }
                upstreamReset = io.result == IoResult::Reset;
            }
        }
    }

    closeWith(upstream, upstreamClose);
    closeWith(client, clientClose);
    {
        std::lock_guard<std::mutex> lock(mMutex);
        tunnel->info.live = false;
        tunnel->info.dropped = dropped;
        tunnel->info.closeReason = endReason;
        tunnel->info.heldUpBytes = 0;
        tunnel->info.heldDownBytes = 0;
        tunnel->info.discardedBytes = discarded;
    }
    mCv.notify_all();
}

} // namespace sdk_test
