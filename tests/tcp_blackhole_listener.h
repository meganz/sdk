#ifndef INCLUDE_TESTS_TCP_BLACKHOLE_LISTENER_H_
#define INCLUDE_TESTS_TCP_BLACKHOLE_LISTENER_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sdk_test
{

/**
 * @brief Loopback TCP endpoint that accepts every connection and never reads or writes a byte.
 *
 * Models a black-holed storage node or proxy: the TCP handshake completes, so a client moves on
 * to its TLS / HTTP-upgrade phase and blocks there until its own timeout fires. Binds 127.0.0.1
 * on an ephemeral port (safe under parallel test instances). Accepted sockets are held open
 * until close()/destruction so the peer never observes EOF or RST.
 */
class TcpBlackholeListener
{
public:
    TcpBlackholeListener();
    ~TcpBlackholeListener();

    TcpBlackholeListener(const TcpBlackholeListener&) = delete;
    TcpBlackholeListener& operator=(const TcpBlackholeListener&) = delete;

    // False when the listening socket could not be created, bound or put into listen state.
    bool listening() const
    {
        return mListening;
    }

    std::uint16_t port() const
    {
        return mPort;
    }

    // Convenience: "<scheme>://127.0.0.1:<port><path>", e.g. url("wss", "/ul/blackhole").
    std::string url(const std::string& scheme, const std::string& path) const;

    // Blocks until at least minCount connections have been accepted or the timeout elapses.
    bool waitForAccept(std::chrono::milliseconds timeout, std::size_t minCount = 1) const;

    std::size_t acceptedCount() const;

    // Stops accepting and closes the listening socket plus every held connection (peers now
    // see EOF/RST and fail fast). Idempotent; the destructor calls it.
    void close();

private:
    void acceptLoop();

    // Native socket handles are kept as std::intptr_t so this header stays free of
    // platform socket includes (int on POSIX, SOCKET on Windows).
    // Windows only: WSAStartup succeeded (paired with WSACleanup in the destructor).
    [[maybe_unused]] bool mWinsockStarted{false};
    std::intptr_t mListenSocket{-1};
    std::uint16_t mPort{0};
    bool mListening{false};
    std::atomic<bool> mStop{false};
    std::thread mAcceptThread;

    mutable std::mutex mMutex;
    mutable std::condition_variable mCv;
    std::vector<std::intptr_t> mAccepted; // guarded by mMutex
    std::size_t mAcceptedCount{0}; // guarded by mMutex
};

/**
 * @brief Loopback HTTP CONNECT proxy ("relay") whose client-to-upstream direction can be stalled.
 *
 * SDK-6515: set it as a MegaApi's custom proxy (MegaProxy::PROXY_CUSTOM, proxyUrl()) and every
 * HTTPS/WSS connection of that MegaApi becomes a CONNECT tunnel through it; TLS stays end to end.
 * stall() stops reading tunnel payload from the clients while every socket stays open, so the
 * client's TCP send path fills up and a Windows/Schannel curl_ws_send() blocks for real (the
 * MEGAsync quit-crash trigger); resume() lets the bytes flow again. Only the CONNECT method is
 * served (anything else gets 501 and is counted). One pump thread per tunnel over non-blocking
 * sockets polled in short slices, so close() is bounded. Holds its own WSAStartup reference on
 * Windows, like TcpBlackholeListener, so libcurl's WSACleanup() in curl_global_cleanup() cannot
 * tear Winsock down under the tunnels. Binds 127.0.0.1 on an ephemeral port.
 */
class TcpConnectRelay
{
public:
    // socketBufferBytes is requested as SO_RCVBUF/SO_SNDBUF on the listening socket (accepted
    // sockets inherit it): small, so that a stall backs up into the client quickly.
    explicit TcpConnectRelay(int socketBufferBytes = 8 * 1024);
    ~TcpConnectRelay();

    TcpConnectRelay(const TcpConnectRelay&) = delete;
    TcpConnectRelay& operator=(const TcpConnectRelay&) = delete;

    bool listening() const
    {
        return mListening;
    }

    std::uint16_t port() const
    {
        return mPort;
    }

    // "http://127.0.0.1:<port>", the form MegaProxy::setProxyURL() expects.
    std::string proxyUrl() const;

    // Stop / restart reading tunnel payload from the clients. Upstream-to-client keeps flowing.
    void stall();
    void resume();
    bool stalled() const;

    // Tunnel payload bytes read from the clients so far (CONNECT headers excluded).
    std::uint64_t clientBytes() const;
    // Tunnels that got "200 Connection established", and how many of them are still pumping.
    std::size_t tunnelCount() const;
    std::size_t activeTunnelCount() const;
    // Requests refused (not CONNECT, malformed, or upstream unreachable).
    std::size_t rejectedCount() const;
    // "host:port" of every CONNECT request received, in arrival order.
    std::vector<std::string> connectTargets() const;

    // Stops accepting, ends every tunnel (closing only the relay's own sockets) and joins.
    void close();

private:
    void acceptLoop();
    void serveTunnel(std::intptr_t clientSocket);

    [[maybe_unused]] bool mWinsockStarted{false};
    std::intptr_t mListenSocket{-1};
    std::uint16_t mPort{0};
    bool mListening{false};
    std::atomic<bool> mStop{false};
    std::atomic<bool> mStalled{false};
    std::atomic<std::uint64_t> mClientBytes{0};
    std::thread mAcceptThread;

    mutable std::mutex mMutex;
    std::vector<std::thread> mTunnelThreads; // guarded by mMutex
    std::vector<std::string> mConnectTargets; // guarded by mMutex
    std::size_t mTunnelCount{0}; // guarded by mMutex
    std::size_t mActiveTunnels{0}; // guarded by mMutex
    std::size_t mRejectedCount{0}; // guarded by mMutex
};

} // namespace sdk_test

#endif // INCLUDE_TESTS_TCP_BLACKHOLE_LISTENER_H_
