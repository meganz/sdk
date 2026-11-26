/**
 * @file SilentRelay.h
 * @brief HTTP CONNECT relay with silent-server modes, for the SDK-6775 REAL cells.
 *
 * Forked from the SDK-6515 TcpConnectRelay (tests/tcp_blackhole_listener.*); a follow-up unifies
 * them. It is standalone on purpose (new files, no include of the original) so that the same
 * commits merge into release lines without SDK-6515.
 *
 * Set it as a MegaApi's custom proxy (proxyUrl()): every HTTPS/WSS connection becomes a CONNECT
 * tunnel through it, with TLS end to end. Each tunnel is pumped by its own thread over
 * non-blocking sockets and can be put into one of the RelayMode modes:
 *
 * | Mode               | client -> upstream                     | upstream -> client |
 * |--------------------|----------------------------------------|--------------------|
 * | Forward            | forwarded (at most forwardRateBps/s)   | forwarded          |
 * | HoldBoth(absorb=B) | read and buffer <= B bytes, then stop  | read and held      |
 * |                    | reading; nothing is forwarded          |                    |
 * | HoldDown           | forwarded                              | read and held      |
 * | StallUp            | not read (zero window)                 | forwarded          |
 *
 * resume() switches tunnels back to Forward: the buffered bytes then flow in order, once.
 * A Forward arm with forwardRateBps > 0 reads the client at that rate at most: a slow uplink with
 * no packet loss (the client's send buffer fills and its sends slow down or block).
 *
 * Targeting: a tunnel is identified by the client port of its client-to-relay TCP connection,
 * which is the client's CURLINFO_LOCAL_PORT. The harness arms the tunnels of its target URL
 * from the connection-open observer (armTunnelByClientPort) and mirrors the SDK's close of a
 * connection (dropTunnelByClientPort), so absorbed bytes of a dead connection are never
 * replayed. armHostAtConnect() arms tunnels at CONNECT time, before TLS (S-pin-hs only).
 *
 * Close mirroring: a client close is mirrored upstream and an upstream close or reset is
 * mirrored to the client in every mode. While client bytes are held, a client close discards
 * them. The relay detects a client close behind unread bytes only on Linux (POLLRDHUP), and not
 * when a zero window keeps the client's FIN in its send queue: that is what
 * dropTunnelByClientPort() is for.
 */

#ifndef TESTS_INTEGRATION_WSUPLOAD_SILENT_RELAY_H
#define TESTS_INTEGRATION_WSUPLOAD_SILENT_RELAY_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace sdk_test
{

enum class RelayMode : std::uint8_t
{
    Forward,
    HoldBoth,
    HoldDown,
    StallUp,
};

// HoldBoth: absorb every client byte (the client never blocks).
inline constexpr std::uint64_t kRelayAbsorbAll = ~std::uint64_t{0};

struct RelayArm
{
    RelayMode mode{RelayMode::Forward};
    // HoldBoth only: client bytes read (and buffered) after the arm before the relay stops
    // reading. 0 = none, kRelayAbsorbAll = everything.
    std::uint64_t absorbBytes{0};
    // Forward only: client bytes read per second at most (0 = no limit).
    std::uint64_t forwardRateBps{0};
};

// "FORWARD", "HOLD_BOTH", "HOLD_DOWN", "STALL_UP".
const char* toString(RelayMode mode);
std::optional<RelayMode> relayModeFromString(const std::string& name);

enum class RelayValidity : std::uint8_t
{
    Valid,
    // An arm that did not engage: armTunnelByClientPort() found no live tunnel, or a host arm
    // matched no CONNECT.
    NotEngaged,
    // Bytes reached the client through a hold: the pump sent some in HOLD_BOTH/HOLD_DOWN, or
    // noteCreditOnArmedPort() found bytes forwarded since the arm.
    HealedEarly,
    // Computed by the harness from the E1 URLs at arm time (S-pin-hs); never set by the relay.
    SameHost,
};

// "VALID", "INVALID_NOT_ENGAGED", "INVALID_HEALED_EARLY", "INVALID_SAME_HOST".
const char* toCode(RelayValidity validity);
std::optional<RelayValidity> relayValidityFromCode(const std::string& code);

struct TunnelInfo
{
    std::uint64_t id{0}; // 1, 2, ... in CONNECT order
    std::string target; // "host:port" of the CONNECT request
    std::string host;
    std::uint16_t clientPort{0}; // peer port of the client-to-relay connection
    RelayMode mode{RelayMode::Forward}; // as applied by the pump
    std::uint64_t absorbBytes{0};
    std::uint64_t forwardRateBps{0}; // Forward: the client read rate limit (0 = none)
    bool armedAtConnect{false};
    bool everArmed{false};
    bool live{false}; // still pumping
    bool dropped{false}; // ended by dropTunnelByClientPort()
    std::string closeReason; // empty while live, else e.g. "client-eof", "dropped"
    std::uint64_t clientBytesRead{0}; // tunnel payload read from the client
    std::uint64_t upstreamBytesSent{0};
    std::uint64_t upstreamBytesRead{0};
    std::uint64_t clientBytesSent{0};
    std::uint64_t absorbedSinceArm{0}; // client bytes read since the last applied arm
    std::uint64_t heldUpBytes{0}; // buffered client bytes not yet sent upstream
    std::uint64_t heldDownBytes{0}; // buffered upstream bytes not yet sent to the client
    std::uint64_t discardedBytes{0}; // buffered bytes discarded by a drop or a mirrored close
    std::uint64_t creditsInHold{0}; // noteCreditOnArmedPort() calls while in a hold
    std::uint64_t clientBytesSentAtArm{0}; // clientBytesSent when the applied arm took effect
    std::uint64_t creditsPreHold{0}; // credits noted in a hold with no byte forwarded since its arm
};

// A credit seen on a tunnel that is not forwarding is a heal through the relay only if the relay
// sent bytes to the client since the arm took effect.
inline bool creditIsHealThroughHold(const RelayMode mode,
                                    const std::uint64_t clientSentNow,
                                    const std::uint64_t clientSentAtArm) noexcept
{
    return mode != RelayMode::Forward && clientSentNow > clientSentAtArm;
}

// Implemented in process (SilentRelay) and over the control socket of the standalone
// silent_relay process (SilentRelayControlClient, POSIX).
class ISilentRelay
{
public:
    virtual ~ISilentRelay() = default;

    virtual std::string proxyUrl() const = 0;
    // Arms the live tunnel whose client port is `port`; returns after its pump applied the arm
    // (false: no live tunnel, recorded as NotEngaged, or the pump did not ack in time).
    virtual bool armTunnelByClientPort(std::uint16_t port, RelayArm arm) = 0;
    // Mirrors an SDK-side close: discards the tunnel's buffers and closes both sides. Returns
    // after the pump ended (no-op if no live tunnel has that port).
    virtual void dropTunnelByClientPort(std::uint16_t port) = 0;
    // Tunnels whose CONNECT host matches (case-insensitive) start in `arm`, before TLS.
    virtual void armHostAtConnect(const std::string& host, RelayArm arm) = 0;
    // Stops arming new tunnels to `host` at CONNECT; tunnels already armed keep their mode.
    virtual void disarmHost(const std::string& host) = 0;
    // Switches one live tunnel (by id), or every live tunnel, back to Forward.
    virtual void resume(std::optional<std::uint64_t> tunnelId = {}) = 0;
    // While on, CONNECTs to `host` are answered "502 Bad Gateway".
    virtual void refuseConnect(const std::string& host, bool refuse) = 0;
    virtual std::vector<TunnelInfo> tunnels() const = 0;
    // The harness saw a credit (ack) on the connection with this local port.
    virtual void noteCreditOnArmedPort(std::uint16_t port) = 0;
    virtual RelayValidity validity(std::string* why = nullptr) const = 0;
};

struct SilentRelayOptions
{
    // IPv4 address to listen on. The standalone process listens outside the shaped network
    // namespace; the in-process relay uses loopback.
    std::string bindAddress{"127.0.0.1"};
    std::uint16_t port{0}; // 0 = ephemeral
    // SO_RCVBUF / SO_SNDBUF of the listening socket (accepted sockets inherit it): small, so a
    // hold or a stall backs up into the client quickly. <= 0 keeps the system default.
    int socketBufferBytes{8 * 1024};
    // Host written into proxyUrl(); empty = bindAddress (127.0.0.1 for a wildcard bind).
    std::string advertiseHost;
};

class SilentRelay final: public ISilentRelay
{
public:
    explicit SilentRelay(SilentRelayOptions options = {});
    ~SilentRelay() override;

    SilentRelay(const SilentRelay&) = delete;
    SilentRelay& operator=(const SilentRelay&) = delete;

    bool listening() const
    {
        return mListening;
    }

    std::uint16_t port() const
    {
        return mPort;
    }

    // "http://<host>:<port>", the form MegaProxy::setProxyURL() expects.
    std::string proxyUrl() const override;
    bool armTunnelByClientPort(std::uint16_t port, RelayArm arm) override;
    void dropTunnelByClientPort(std::uint16_t port) override;
    void armHostAtConnect(const std::string& host, RelayArm arm) override;
    void disarmHost(const std::string& host) override;
    void resume(std::optional<std::uint64_t> tunnelId = {}) override;
    void refuseConnect(const std::string& host, bool refuse) override;
    std::vector<TunnelInfo> tunnels() const override;
    void noteCreditOnArmedPort(std::uint16_t port) override;
    RelayValidity validity(std::string* why = nullptr) const override;

    // The newest tunnel with this client port, live ones first.
    std::optional<TunnelInfo> tunnelByClientPort(std::uint16_t port) const;
    // Tunnels that got "200 Connection established", and how many still pump.
    std::size_t tunnelCount() const;
    std::size_t activeTunnelCount() const;
    // Requests refused: not CONNECT, malformed, upstream unreachable, or refuseConnect().
    std::size_t rejectedCount() const;
    // Of those, the ones refused by refuseConnect().
    std::size_t refusedCount() const;
    // "host:port" of every CONNECT request received, in arrival order.
    std::vector<std::string> connectTargets() const;

    // Stops accepting, ends every tunnel and joins. Idempotent; the destructor calls it.
    void close();

private:
    struct Tunnel;

    struct HostArm
    {
        RelayArm arm;
        std::uint64_t matched{0};
    };

    void acceptLoop();
    void serveConnection(std::intptr_t clientSocket, std::uint16_t clientPort);
    void pump(const std::shared_ptr<Tunnel>& tunnel,
              std::intptr_t clientSocket,
              std::intptr_t upstreamSocket,
              std::string pendingUp);
    std::shared_ptr<Tunnel> findLiveLocked(std::uint16_t port) const;
    void noteInvalidLocked(RelayValidity code, const std::string& why);

    SilentRelayOptions mOptions;
    // Windows only: WSAStartup succeeded (paired with WSACleanup in the destructor), so
    // libcurl's WSACleanup() cannot tear Winsock down under the tunnels.
    [[maybe_unused]] bool mWinsockStarted{false};
    // Native socket handles are kept as std::intptr_t so this header stays free of platform
    // socket includes (int on POSIX, SOCKET on Windows).
    std::intptr_t mListenSocket{-1};
    std::uint16_t mPort{0};
    bool mListening{false};
    std::atomic<bool> mStop{false};
    std::thread mAcceptThread;

    mutable std::mutex mMutex;
    mutable std::condition_variable mCv; // a pump applied a control request or ended
    std::vector<std::thread> mThreads; // guarded by mMutex
    std::vector<std::shared_ptr<Tunnel>> mTunnels; // guarded by mMutex, in id order
    std::map<std::string, HostArm> mHostArms; // guarded by mMutex; key = lower-case host
    std::vector<std::string> mUnmatchedDisarmedHosts; // guarded by mMutex
    std::set<std::string> mRefusedHosts; // guarded by mMutex; lower-case
    std::vector<std::string> mConnectTargets; // guarded by mMutex
    std::size_t mRejectedCount{0}; // guarded by mMutex
    std::size_t mRefusedCount{0}; // guarded by mMutex
    RelayValidity mValidity{RelayValidity::Valid}; // guarded by mMutex; first invalidity wins
    std::string mValidityWhy; // guarded by mMutex; every invalidity, "; "-separated
};

} // namespace sdk_test

#endif // TESTS_INTEGRATION_WSUPLOAD_SILENT_RELAY_H
