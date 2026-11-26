/**
 * @file SilentRelayControl.h
 * @brief Control protocol of the standalone silent_relay process (SDK-6775 shaped cells).
 *
 * Shaped cells run the relay outside the client's network namespace, so the shaped link lies
 * between the client and the relay, and drive it over an AF_UNIX socket (path sockets work
 * across network namespaces). The client port the relay sees must be the client's own port:
 * shaped runs must not SNAT the client-to-relay leg.
 *
 * One request line, one reply line ("OK[ ...]" or "ERR <message>"); TUNNELS is followed by one
 * "TUNNEL k=v ..." line per tunnel. MODE is FORWARD, HOLD_BOTH, HOLD_DOWN or STALL_UP; ABSORB
 * is a byte count or "all" (default 0).
 *
 *   PING                                        -> OK
 *   PROXY_URL                                   -> OK <url>
 *   ARM_PORT <port> <MODE> [<ABSORB>]           -> OK 1 | OK 0
 *   DROP_PORT <port>                            -> OK
 *   ARM_HOST_AT_CONNECT <host> <MODE> [<ABSORB>] -> OK
 *   DISARM_HOST <host>                          -> OK
 *   RESUME [<tunnel id>]                        -> OK
 *   REFUSE_CONNECT <host> <0|1>                 -> OK
 *   CREDIT <port>                               -> OK
 *   TUNNELS                                     -> OK <n>, then n TUNNEL lines
 *   VALIDITY                                    -> OK <CODE>[ <why>]
 *   QUIT                                        -> OK (the server reports quitRequested())
 *
 * The protocol helpers are portable; the AF_UNIX server and client are POSIX only, like the
 * silent_relay executable.
 */

#ifndef TESTS_INTEGRATION_WSUPLOAD_SILENT_RELAY_CONTROL_H
#define TESTS_INTEGRATION_WSUPLOAD_SILENT_RELAY_CONTROL_H

#include "SilentRelay.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace sdk_test
{

// A byte count or "all" (kRelayAbsorbAll).
std::string formatAbsorbBytes(std::uint64_t bytes);
std::optional<std::uint64_t> parseAbsorbBytes(const std::string& text);

// One "TUNNEL k=v ..." line (no line break), and back.
std::string formatTunnelLine(const TunnelInfo& info);
std::optional<TunnelInfo> parseTunnelLine(const std::string& line);

// Executes one request line on `relay` and returns the whole reply, each line ending in '\n'.
// Sets *quit on QUIT.
std::string handleSilentRelayCommand(ISilentRelay& relay, const std::string& line, bool* quit);

#ifndef _WIN32

// Serves the protocol for `relay` on an AF_UNIX stream socket at `socketPath` (replaced if it
// exists), one thread per control connection.
class SilentRelayControlServer
{
public:
    SilentRelayControlServer(ISilentRelay& relay, std::string socketPath);
    ~SilentRelayControlServer();

    SilentRelayControlServer(const SilentRelayControlServer&) = delete;
    SilentRelayControlServer& operator=(const SilentRelayControlServer&) = delete;

    bool listening() const
    {
        return mListening;
    }

    const std::string& socketPath() const
    {
        return mPath;
    }

    bool quitRequested() const
    {
        return mQuit.load(std::memory_order_acquire);
    }

    // Stops accepting, ends every control connection, joins and removes the socket file.
    void close();

private:
    void acceptLoop();
    void serve(int fd);

    ISilentRelay& mRelay;
    std::string mPath;
    int mListenFd{-1};
    bool mListening{false};
    std::atomic<bool> mStop{false};
    std::atomic<bool> mQuit{false};
    std::thread mAcceptThread;
    std::mutex mMutex;
    std::vector<std::thread> mThreads; // guarded by mMutex
};

// ISilentRelay over the control socket of a silent_relay process. One connection, one request
// at a time (calls from several threads are serialised). On a transport failure the calls
// fail safe: arms return false, lists are empty, validity() is NotEngaged.
class SilentRelayControlClient final: public ISilentRelay
{
public:
    explicit SilentRelayControlClient(
        std::string socketPath,
        std::chrono::milliseconds replyTimeout = std::chrono::milliseconds(10000));
    ~SilentRelayControlClient() override;

    SilentRelayControlClient(const SilentRelayControlClient&) = delete;
    SilentRelayControlClient& operator=(const SilentRelayControlClient&) = delete;

    bool connected() const;
    bool ping();
    // Asks the process to exit.
    bool quit();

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

private:
    // The reply lines (the first one without its "OK" / "OK "), or nullopt on "ERR" or a
    // transport failure.
    std::optional<std::vector<std::string>> request(const std::string& line) const;
    std::optional<std::string> readLineLocked() const;
    void disconnectLocked() const;

    const std::chrono::milliseconds mReplyTimeout;
    std::string mProxyUrl;
    mutable std::mutex mMutex;
    mutable int mFd{-1}; // guarded by mMutex
    mutable std::string mInput; // guarded by mMutex; bytes received after the last line
};

#endif // _WIN32

} // namespace sdk_test

#endif // TESTS_INTEGRATION_WSUPLOAD_SILENT_RELAY_CONTROL_H
