/**
 * @file SilentRelayControl.cpp
 * @brief See headers/SilentRelayControl.h.
 */

#include "headers/SilentRelayControl.h"

#ifndef _WIN32
#include <sys/socket.h>
#include <sys/un.h>

#include <cerrno>
#include <cstring>
#include <poll.h>
#include <unistd.h>
#endif

#include <charconv>
#include <map>
#include <system_error>
#include <utility>

namespace sdk_test
{

namespace
{

std::vector<std::string> splitWords(const std::string& line)
{
    static const char* const kBlanks = " \t\r";
    std::vector<std::string> words;
    std::size_t pos = line.find_first_not_of(kBlanks);
    while (pos != std::string::npos)
    {
        const std::size_t end = line.find_first_of(kBlanks, pos);
        words.push_back(line.substr(pos, end == std::string::npos ? end : end - pos));
        pos = end == std::string::npos ? end : line.find_first_not_of(kBlanks, end);
    }
    return words;
}

std::optional<std::uint64_t> parseUnsigned(const std::string& text)
{
    std::uint64_t value = 0;
    const char* const first = text.data();
    const char* const last = first + text.size();
    const auto [ptr, ec] = std::from_chars(first, last, value);
    if (text.empty() || ec != std::errc{} || ptr != last)
    {
        return std::nullopt;
    }
    return value;
}

std::optional<std::uint16_t> parsePort(const std::vector<std::string>& words, std::size_t index)
{
    if (words.size() <= index)
    {
        return std::nullopt;
    }
    const auto value = parseUnsigned(words[index]);
    if (!value || *value > 65535)
    {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(*value);
}

// "<MODE> [<ABSORB> [<FORWARD_RATE>]]" as the last words of a request.
std::optional<RelayArm> parseArm(const std::vector<std::string>& words, std::size_t modeIndex)
{
    if (words.size() <= modeIndex || words.size() > modeIndex + 3)
    {
        return std::nullopt;
    }
    const auto mode = relayModeFromString(words[modeIndex]);
    if (!mode)
    {
        return std::nullopt;
    }
    RelayArm arm;
    arm.mode = *mode;
    if (words.size() == modeIndex + 2)
    {
        const auto absorb = parseAbsorbBytes(words[modeIndex + 1]);
        if (!absorb)
        {
            return std::nullopt;
        }
        arm.absorbBytes = *absorb;
    }
    if (words.size() == modeIndex + 3)
    {
        const auto rate = parseUnsigned(words[modeIndex + 2]);
        if (!rate)
        {
            return std::nullopt;
        }
        arm.forwardRateBps = *rate;
    }
    return arm;
}

std::string formatArm(const RelayArm& arm)
{
    return std::string(toString(arm.mode)) + " " + formatAbsorbBytes(arm.absorbBytes) +
           (arm.forwardRateBps ? " " + std::to_string(arm.forwardRateBps) : std::string());
}

std::string okLine(const std::string& payload = {})
{
    return payload.empty() ? std::string("OK\n") : "OK " + payload + "\n";
}

std::string errLine(const std::string& message)
{
    return "ERR " + message + "\n";
}

std::string oneLine(std::string text)
{
    for (char& c: text)
    {
        if (c == '\n' || c == '\r')
        {
            c = ' ';
        }
    }
    return text;
}

const char* flag(bool value)
{
    return value ? "1" : "0";
}

} // namespace

std::string formatAbsorbBytes(std::uint64_t bytes)
{
    return bytes == kRelayAbsorbAll ? std::string("all") : std::to_string(bytes);
}

std::optional<std::uint64_t> parseAbsorbBytes(const std::string& text)
{
    if (text == "all")
    {
        return kRelayAbsorbAll;
    }
    return parseUnsigned(text);
}

std::string formatTunnelLine(const TunnelInfo& info)
{
    std::string line = "TUNNEL";
    const auto add = [&line](const char* key, const std::string& value)
    {
        line += ' ';
        line += key;
        line += '=';
        line += value.empty() ? std::string("-") : value;
    };
    add("id", std::to_string(info.id));
    add("target", info.target);
    add("host", info.host);
    add("clientPort", std::to_string(info.clientPort));
    add("mode", toString(info.mode));
    add("absorb", formatAbsorbBytes(info.absorbBytes));
    add("rate", std::to_string(info.forwardRateBps));
    add("atConnect", flag(info.armedAtConnect));
    add("everArmed", flag(info.everArmed));
    add("live", flag(info.live));
    add("dropped", flag(info.dropped));
    add("reason", info.closeReason);
    add("clientRead", std::to_string(info.clientBytesRead));
    add("upstreamSent", std::to_string(info.upstreamBytesSent));
    add("upstreamRead", std::to_string(info.upstreamBytesRead));
    add("clientSent", std::to_string(info.clientBytesSent));
    add("absorbed", std::to_string(info.absorbedSinceArm));
    add("heldUp", std::to_string(info.heldUpBytes));
    add("heldDown", std::to_string(info.heldDownBytes));
    add("discarded", std::to_string(info.discardedBytes));
    add("creditsInHold", std::to_string(info.creditsInHold));
    add("sentAtArm", std::to_string(info.clientBytesSentAtArm));
    add("creditsPreHold", std::to_string(info.creditsPreHold));
    return line;
}

std::optional<TunnelInfo> parseTunnelLine(const std::string& line)
{
    const auto words = splitWords(line);
    if (words.empty() || words.front() != "TUNNEL")
    {
        return std::nullopt;
    }
    std::map<std::string, std::string> fields;
    for (std::size_t i = 1; i < words.size(); ++i)
    {
        const auto eq = words[i].find('=');
        if (eq == std::string::npos)
        {
            return std::nullopt;
        }
        const std::string value = words[i].substr(eq + 1);
        fields[words[i].substr(0, eq)] = value == "-" ? std::string() : value;
    }
    bool ok = true;
    const auto text = [&fields](const char* key)
    {
        const auto it = fields.find(key);
        return it == fields.end() ? std::string() : it->second;
    };
    const auto number = [&text, &ok](const char* key)
    {
        const auto value = parseUnsigned(text(key));
        ok = ok && value.has_value();
        return value.value_or(0);
    };
    const auto boolean = [&text, &ok](const char* key)
    {
        const std::string value = text(key);
        ok = ok && (value == "0" || value == "1");
        return value == "1";
    };

    TunnelInfo info;
    info.id = number("id");
    info.target = text("target");
    info.host = text("host");
    const std::uint64_t clientPort = number("clientPort");
    ok = ok && clientPort <= 65535;
    info.clientPort = static_cast<std::uint16_t>(clientPort);
    const auto mode = relayModeFromString(text("mode"));
    ok = ok && mode.has_value();
    info.mode = mode.value_or(RelayMode::Forward);
    const auto absorb = parseAbsorbBytes(text("absorb"));
    ok = ok && absorb.has_value();
    info.absorbBytes = absorb.value_or(0);
    // Optional: a relay without the Forward rate limit does not send it.
    info.forwardRateBps = parseUnsigned(text("rate")).value_or(0);
    info.armedAtConnect = boolean("atConnect");
    info.everArmed = boolean("everArmed");
    info.live = boolean("live");
    info.dropped = boolean("dropped");
    info.closeReason = text("reason");
    info.clientBytesRead = number("clientRead");
    info.upstreamBytesSent = number("upstreamSent");
    info.upstreamBytesRead = number("upstreamRead");
    info.clientBytesSent = number("clientSent");
    info.absorbedSinceArm = number("absorbed");
    info.heldUpBytes = number("heldUp");
    info.heldDownBytes = number("heldDown");
    info.discardedBytes = number("discarded");
    info.creditsInHold = number("creditsInHold");
    // Optional: a relay without the forwarded-bytes heal rule does not send them.
    info.clientBytesSentAtArm = parseUnsigned(text("sentAtArm")).value_or(0);
    info.creditsPreHold = parseUnsigned(text("creditsPreHold")).value_or(0);
    if (!ok)
    {
        return std::nullopt;
    }
    return info;
}

std::string handleSilentRelayCommand(ISilentRelay& relay, const std::string& line, bool* quit)
{
    const auto words = splitWords(line);
    if (words.empty())
    {
        return errLine("empty request");
    }
    const std::string& command = words.front();
    const std::size_t argc = words.size() - 1;

    if (command == "PING" && argc == 0)
    {
        return okLine();
    }
    if (command == "PROXY_URL" && argc == 0)
    {
        return okLine(relay.proxyUrl());
    }
    if (command == "ARM_PORT")
    {
        const auto port = parsePort(words, 1);
        const auto arm = parseArm(words, 2);
        if (!port || !arm)
        {
            return errLine("usage: ARM_PORT <port> <MODE> [<ABSORB>]");
        }
        return okLine(relay.armTunnelByClientPort(*port, *arm) ? "1" : "0");
    }
    if (command == "DROP_PORT" && argc == 1)
    {
        const auto port = parsePort(words, 1);
        if (!port)
        {
            return errLine("usage: DROP_PORT <port>");
        }
        relay.dropTunnelByClientPort(*port);
        return okLine();
    }
    if (command == "ARM_HOST_AT_CONNECT" && argc >= 2)
    {
        const auto arm = parseArm(words, 2);
        if (!arm)
        {
            return errLine("usage: ARM_HOST_AT_CONNECT <host> <MODE> [<ABSORB>]");
        }
        relay.armHostAtConnect(words[1], *arm);
        return okLine();
    }
    if (command == "DISARM_HOST" && argc == 1)
    {
        relay.disarmHost(words[1]);
        return okLine();
    }
    if (command == "RESUME" && argc <= 1)
    {
        if (argc == 0)
        {
            relay.resume();
            return okLine();
        }
        const auto id = parseUnsigned(words[1]);
        if (!id)
        {
            return errLine("usage: RESUME [<tunnel id>]");
        }
        relay.resume(*id);
        return okLine();
    }
    if (command == "REFUSE_CONNECT" && argc == 2 && (words[2] == "0" || words[2] == "1"))
    {
        relay.refuseConnect(words[1], words[2] == "1");
        return okLine();
    }
    if (command == "CREDIT" && argc == 1)
    {
        const auto port = parsePort(words, 1);
        if (!port)
        {
            return errLine("usage: CREDIT <port>");
        }
        relay.noteCreditOnArmedPort(*port);
        return okLine();
    }
    if (command == "TUNNELS" && argc == 0)
    {
        const auto list = relay.tunnels();
        std::string reply = okLine(std::to_string(list.size()));
        for (const auto& info: list)
        {
            reply += formatTunnelLine(info) + "\n";
        }
        return reply;
    }
    if (command == "VALIDITY" && argc == 0)
    {
        std::string why;
        const RelayValidity code = relay.validity(&why);
        return okLine(why.empty() ? std::string(toCode(code)) :
                                    std::string(toCode(code)) + " " + oneLine(why));
    }
    if (command == "QUIT" && argc == 0)
    {
        if (quit)
        {
            *quit = true;
        }
        return okLine();
    }
    return errLine("unknown or malformed request: " + oneLine(command));
}

#ifndef _WIN32

namespace
{

constexpr int kControlPollMs = 100;
constexpr std::size_t kMaxRequestLine = 64 * 1024;

#ifdef MSG_NOSIGNAL
constexpr int kControlSendFlags = MSG_NOSIGNAL;
#else
constexpr int kControlSendFlags = 0;
#endif

void noSigpipe([[maybe_unused]] int fd)
{
#if !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
    int on = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
}

bool sendAllBlocking(int fd, const std::string& data)
{
    std::size_t done = 0;
    while (done < data.size())
    {
        const ssize_t n = ::send(fd, data.data() + done, data.size() - done, kControlSendFlags);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

bool makeUnixAddress(const std::string& path, sockaddr_un& addr)
{
    addr = sockaddr_un{};
    if (path.empty() || path.size() >= sizeof(addr.sun_path))
    {
        return false;
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    return true;
}

} // namespace

SilentRelayControlServer::SilentRelayControlServer(ISilentRelay& relay, std::string socketPath):
    mRelay(relay),
    mPath(std::move(socketPath))
{
    sockaddr_un addr{};
    if (!makeUnixAddress(mPath, addr))
    {
        return;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return;
    }
    ::unlink(mPath.c_str());
    if (::bind(fd,
               reinterpret_cast<const sockaddr*>(&addr),
               static_cast<socklen_t>(sizeof(addr))) != 0 ||
        ::listen(fd, 16) != 0)
    {
        ::close(fd);
        return;
    }
    mListenFd = fd;
    mListening = true;
    mAcceptThread = std::thread(
        [this]
        {
            acceptLoop();
        });
}

SilentRelayControlServer::~SilentRelayControlServer()
{
    close();
}

void SilentRelayControlServer::close()
{
    mStop.store(true, std::memory_order_release);
    if (mAcceptThread.joinable())
    {
        mAcceptThread.join();
    }
    if (mListening)
    {
        ::close(mListenFd);
        mListenFd = -1;
        mListening = false;
        ::unlink(mPath.c_str());
    }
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

void SilentRelayControlServer::acceptLoop()
{
    while (!mStop.load(std::memory_order_acquire))
    {
        pollfd pfd{};
        pfd.fd = mListenFd;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, kControlPollMs) <= 0)
        {
            continue;
        }
        const int fd = ::accept(mListenFd, nullptr, nullptr);
        if (fd < 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(kControlPollMs));
            continue;
        }
        noSigpipe(fd);
        std::lock_guard<std::mutex> lock(mMutex);
        mThreads.emplace_back(
            [this, fd]
            {
                serve(fd);
            });
    }
}

void SilentRelayControlServer::serve(int fd)
{
    std::string input;
    char buf[4096];
    bool open = true;
    while (open && !mStop.load(std::memory_order_acquire))
    {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, kControlPollMs) <= 0)
        {
            continue;
        }
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
        {
            continue;
        }
        if (n <= 0)
        {
            break;
        }
        input.append(buf, static_cast<std::size_t>(n));
        std::size_t eol = 0;
        while (open && (eol = input.find('\n')) != std::string::npos)
        {
            const std::string line = input.substr(0, eol);
            input.erase(0, eol + 1);
            bool quit = false;
            open = sendAllBlocking(fd, handleSilentRelayCommand(mRelay, line, &quit));
            if (quit)
            {
                mQuit.store(true, std::memory_order_release);
            }
        }
        open = open && input.size() <= kMaxRequestLine;
    }
    ::close(fd);
}

SilentRelayControlClient::SilentRelayControlClient(std::string socketPath,
                                                   std::chrono::milliseconds replyTimeout):
    mReplyTimeout(replyTimeout)
{
    sockaddr_un addr{};
    if (!makeUnixAddress(socketPath, addr))
    {
        return;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return;
    }
    if (::connect(fd,
                  reinterpret_cast<const sockaddr*>(&addr),
                  static_cast<socklen_t>(sizeof(addr))) != 0)
    {
        ::close(fd);
        return;
    }
    noSigpipe(fd);
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mFd = fd;
    }
    if (const auto reply = request("PROXY_URL"); reply && !reply->empty())
    {
        mProxyUrl = reply->front();
    }
}

SilentRelayControlClient::~SilentRelayControlClient()
{
    std::lock_guard<std::mutex> lock(mMutex);
    disconnectLocked();
}

void SilentRelayControlClient::disconnectLocked() const
{
    if (mFd >= 0)
    {
        ::close(mFd);
        mFd = -1;
    }
    mInput.clear();
}

std::optional<std::string> SilentRelayControlClient::readLineLocked() const
{
    const auto deadline = std::chrono::steady_clock::now() + mReplyTimeout;
    for (;;)
    {
        const std::size_t eol = mInput.find('\n');
        if (eol != std::string::npos)
        {
            std::string line = mInput.substr(0, eol);
            mInput.erase(0, eol + 1);
            return line;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0)
        {
            return std::nullopt;
        }
        pollfd pfd{};
        pfd.fd = mFd;
        pfd.events = POLLIN;
        const int ready = ::poll(&pfd, 1, static_cast<int>(left.count()));
        if (ready < 0 && errno == EINTR)
        {
            continue;
        }
        if (ready <= 0)
        {
            return std::nullopt;
        }
        char buf[4096];
        const ssize_t n = ::recv(mFd, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n <= 0)
        {
            return std::nullopt;
        }
        mInput.append(buf, static_cast<std::size_t>(n));
    }
}

std::optional<std::vector<std::string>>
    SilentRelayControlClient::request(const std::string& line) const
{
    std::lock_guard<std::mutex> lock(mMutex);
    if (mFd < 0)
    {
        return std::nullopt;
    }
    if (!sendAllBlocking(mFd, line + "\n"))
    {
        disconnectLocked();
        return std::nullopt;
    }
    const auto first = readLineLocked();
    if (!first)
    {
        disconnectLocked(); // a late reply would desynchronise the next request
        return std::nullopt;
    }
    if (first->compare(0, 2, "OK") != 0 || (first->size() > 2 && (*first)[2] != ' '))
    {
        return std::nullopt;
    }
    std::vector<std::string> lines{first->size() > 3 ? first->substr(3) : std::string()};
    if (line == "TUNNELS")
    {
        const auto count = parseUnsigned(lines.front());
        if (!count)
        {
            disconnectLocked();
            return std::nullopt;
        }
        for (std::uint64_t i = 0; i < *count; ++i)
        {
            auto next = readLineLocked();
            if (!next)
            {
                disconnectLocked();
                return std::nullopt;
            }
            lines.push_back(std::move(*next));
        }
    }
    return lines;
}

bool SilentRelayControlClient::connected() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mFd >= 0;
}

bool SilentRelayControlClient::ping()
{
    return request("PING").has_value();
}

bool SilentRelayControlClient::quit()
{
    return request("QUIT").has_value();
}

std::string SilentRelayControlClient::proxyUrl() const
{
    return mProxyUrl;
}

bool SilentRelayControlClient::armTunnelByClientPort(std::uint16_t port, RelayArm arm)
{
    const auto reply = request("ARM_PORT " + std::to_string(port) + " " + formatArm(arm));
    return reply && reply->front() == "1";
}

void SilentRelayControlClient::dropTunnelByClientPort(std::uint16_t port)
{
    (void)request("DROP_PORT " + std::to_string(port));
}

void SilentRelayControlClient::armHostAtConnect(const std::string& host, RelayArm arm)
{
    (void)request("ARM_HOST_AT_CONNECT " + host + " " + formatArm(arm));
}

void SilentRelayControlClient::disarmHost(const std::string& host)
{
    (void)request("DISARM_HOST " + host);
}

void SilentRelayControlClient::resume(std::optional<std::uint64_t> tunnelId)
{
    (void)request(tunnelId ? "RESUME " + std::to_string(*tunnelId) : std::string("RESUME"));
}

void SilentRelayControlClient::refuseConnect(const std::string& host, bool refuse)
{
    (void)request("REFUSE_CONNECT " + host + (refuse ? " 1" : " 0"));
}

std::vector<TunnelInfo> SilentRelayControlClient::tunnels() const
{
    std::vector<TunnelInfo> infos;
    const auto reply = request("TUNNELS");
    if (!reply)
    {
        return infos;
    }
    for (std::size_t i = 1; i < reply->size(); ++i)
    {
        if (auto info = parseTunnelLine((*reply)[i]))
        {
            infos.push_back(std::move(*info));
        }
    }
    return infos;
}

void SilentRelayControlClient::noteCreditOnArmedPort(std::uint16_t port)
{
    (void)request("CREDIT " + std::to_string(port));
}

RelayValidity SilentRelayControlClient::validity(std::string* why) const
{
    const auto reply = request("VALIDITY");
    const std::string payload = reply ? reply->front() : std::string();
    const auto space = payload.find(' ');
    const auto code = relayValidityFromCode(payload.substr(0, space));
    if (!code)
    {
        if (why)
        {
            *why = "control channel: no valid VALIDITY reply";
        }
        return RelayValidity::NotEngaged;
    }
    if (why)
    {
        *why = space == std::string::npos ? std::string() : payload.substr(space + 1);
    }
    return *code;
}

#endif // _WIN32

} // namespace sdk_test
