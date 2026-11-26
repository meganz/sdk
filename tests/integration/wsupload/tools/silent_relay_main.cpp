/**
 * @file silent_relay_main.cpp
 * @brief Standalone SilentRelay process for the shaped SDK-6775 cells (POSIX only).
 *
 * Runs outside the client's network namespace, so the shaped link lies between the client and
 * the relay (with the relay inside the namespace the client-to-relay leg is loopback and the
 * client never sees the slow link). The test drives it through SilentRelayControlClient over the
 * AF_UNIX control socket; see headers/SilentRelayControl.h for the protocol.
 *
 * Usage:
 *   silent_relay --control <socket path> [--bind <IPv4>] [--port <n>] [--advertise <host>]
 *                [--sockbuf <bytes>]
 *
 * Prints "SILENT_RELAY_READY proxy=<url> port=<n> control=<path>" once listening, runs until
 * QUIT on the control socket or SIGINT/SIGTERM, then prints one TUNNEL line per tunnel.
 */

#include "wsupload/headers/SilentRelay.h"
#include "wsupload/headers/SilentRelayControl.h"

#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <thread>

namespace
{

volatile std::sig_atomic_t gSignalled = 0;

void onSignal(int)
{
    gSignalled = 1;
}

std::optional<std::uint64_t> parseNumber(const std::string& text, std::uint64_t maxValue)
{
    std::uint64_t value = 0;
    const char* const last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), last, value);
    if (text.empty() || ec != std::errc{} || ptr != last || value > maxValue)
    {
        return std::nullopt;
    }
    return value;
}

int usage(const char* message)
{
    std::cerr << "silent_relay: " << message << "\n"
              << "usage: silent_relay --control <socket path> [--bind <IPv4>] [--port <n>]"
                 " [--advertise <host>] [--sockbuf <bytes>]\n";
    return 2;
}

} // namespace

int main(int argc, char** argv)
{
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    sdk_test::SilentRelayOptions options;
    std::string controlPath;
    for (int i = 1; i < argc; ++i)
    {
        const std::string option = argv[i];
        if (i + 1 >= argc)
        {
            return usage("missing value");
        }
        const std::string value = argv[++i];
        if (option == "--control")
        {
            controlPath = value;
        }
        else if (option == "--bind")
        {
            options.bindAddress = value;
        }
        else if (option == "--advertise")
        {
            options.advertiseHost = value;
        }
        else if (option == "--port")
        {
            const auto port = parseNumber(value, 65535);
            if (!port)
            {
                return usage("bad --port");
            }
            options.port = static_cast<std::uint16_t>(*port);
        }
        else if (option == "--sockbuf")
        {
            const auto bytes = parseNumber(value, 64 * 1024 * 1024);
            if (!bytes)
            {
                return usage("bad --sockbuf");
            }
            options.socketBufferBytes = static_cast<int>(*bytes);
        }
        else
        {
            return usage("unknown option");
        }
    }
    if (controlPath.empty())
    {
        return usage("--control is required");
    }

    sdk_test::SilentRelay relay(options);
    if (!relay.listening())
    {
        std::cerr << "silent_relay: cannot listen on " << options.bindAddress << ":" << options.port
                  << "\n";
        return 1;
    }
    sdk_test::SilentRelayControlServer control(relay, controlPath);
    if (!control.listening())
    {
        std::cerr << "silent_relay: cannot listen on control socket " << controlPath << "\n";
        return 1;
    }
    std::cout << "SILENT_RELAY_READY proxy=" << relay.proxyUrl() << " port=" << relay.port()
              << " control=" << controlPath << std::endl;

    while (!gSignalled && !control.quitRequested())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    control.close();
    relay.close();
    for (const auto& info: relay.tunnels())
    {
        std::cout << sdk_test::formatTunnelLine(info) << "\n";
    }
    std::string why;
    const auto validity = relay.validity(&why);
    std::cout << "SILENT_RELAY_EXIT validity=" << sdk_test::toCode(validity)
              << (why.empty() ? std::string() : " why=" + why) << std::endl;
    return 0;
}
