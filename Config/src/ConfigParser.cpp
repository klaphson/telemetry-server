#include "ConfigParser.hpp"
#include "AppConfig.hpp"
#include "TelemetryCodec.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <charconv>
#include <concepts>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <system_error>

namespace telemetry::config
{

namespace
{

template <std::unsigned_integral T> bool parseUnsigned(std::string_view text, T &result)
{
    if (text.empty()) {
        return false;
    }

    T parsed = 0;

    const char* begin = text.data();
    const char* end = begin + text.size();

    const auto [ptr, error] = std::from_chars(begin, end, parsed);

    if (error != std::errc{} || ptr != end) {
        return false;
    }

    result = parsed;

    return true;
}

bool validate(const AppConfig &config, std::ostream &errorOutput)
{
    using telemetry::protocol::kFrameSize;

    in_addr address{};
    if (config.bindAddress.find('\0') != std::string::npos ||
        inet_pton(AF_INET, config.bindAddress.c_str(), &address) != 1) {
        errorOutput << "invalid bind address (expected numeric IPv4 address)\n";
        return false;
    }

    if (config.port == 0) {
        errorOutput << "port must be between 1 and 65535\n";

        return false;
    }

    if (config.dataFilePath.empty()) {
        errorOutput << "data file path cannot be empty\n";

        return false;
    }

    if (config.maxSegmentBytes < kFrameSize) {
        errorOutput << "segment size must be at least " << kFrameSize << " bytes\n";

        return false;
    }

    if (config.maxSegmentBytes % kFrameSize != 0) {
        errorOutput << "segment size must be a multiple of " << kFrameSize << " bytes\n";

        return false;
    }

    if (config.syncEveryBytes != 0 && config.syncEveryBytes > config.maxSegmentBytes) {

        errorOutput << "sync interval cannot exceed " << "segment size\n";

        return false;
    }

    return true;
}

} // namespace

ParseStatus parseArguments(int argc, char* const argv[], AppConfig &config,
                           std::ostream &errorOutput)
{
    for (int index = 1; index < argc; ++index) {

        const std::string_view argument{argv[index]};

        if (argument == "--help" || argument == "-h") {
            return ParseStatus::HelpRequested;
        }

        if (argument == "--version") {
            return ParseStatus::VersionRequested;
        }

        if (argument == "--quiet") {
            config.quiet = true;
            continue;
        }

        auto nextValue = [&]() -> std::optional<std::string_view> {
            if (index + 1 >= argc) {
                errorOutput << "missing value for " << argument << '\n';

                return std::nullopt;
            }

            ++index;

            return std::string_view{argv[index]};
        };

        if (argument == "--reader-mode") {
            const auto value = nextValue();
            if (!value) {
                return ParseStatus::Error;
            }

            if (*value == "process") {
                config.readerMode = ReaderMode::Process;
            } else if (*value == "thread") {
                config.readerMode = ReaderMode::Thread;
            } else {
                errorOutput << "invalid reader mode: " << *value << '\n';
                return ParseStatus::Error;
            }

            continue;
        }

        if (argument == "--bind-address") {
            const auto value = nextValue();
            if (!value) {
                return ParseStatus::Error;
            }
            config.bindAddress = *value;
            in_addr address{};
            if (inet_pton(AF_INET, config.bindAddress.c_str(), &address) != 1) {
                errorOutput << "invalid bind address (expected numeric IPv4 address)\n";
                return ParseStatus::Error;
            }
            continue;
        }

        if (argument == "--port") {
            const auto value = nextValue();

            if (!value) {
                return ParseStatus::Error;
            }

            if (!parseUnsigned(*value, config.port) || config.port == 0) {

                errorOutput << "invalid port: " << *value << '\n';

                return ParseStatus::Error;
            }

            continue;
        }

        if (argument == "--max-clients") {
            const auto value = nextValue();
            if (!value || !parseUnsigned(*value, config.maxClients) || config.maxClients == 0 ||
                config.maxClients > 4096) {
                errorOutput << "invalid max clients (expected 1..4096)\n";
                return ParseStatus::Error;
            }
            continue;
        }

        if (argument == "--data-file") {
            const auto value = nextValue();

            if (!value || value->empty()) {
                errorOutput << "invalid data file path\n";

                return ParseStatus::Error;
            }

            config.dataFilePath = *value;

            continue;
        }

        if (argument == "--segment-bytes") {
            const auto value = nextValue();

            if (!value || !parseUnsigned(*value, config.maxSegmentBytes)) {

                errorOutput << "invalid segment size\n";

                return ParseStatus::Error;
            }

            continue;
        }

        if (argument == "--sync-bytes") {
            const auto value = nextValue();

            if (!value || !parseUnsigned(*value, config.syncEveryBytes)) {

                errorOutput << "invalid sync interval\n";

                return ParseStatus::Error;
            }

            continue;
        }

        if (argument == "--stats-interval-ms") {
            const auto value = nextValue();
            if (!value || !parseUnsigned(*value, config.statsIntervalMs) ||
                (config.statsIntervalMs != 0 &&
                 (config.statsIntervalMs < 100 || config.statsIntervalMs > 60000))) {
                errorOutput << "invalid stats interval (expected 0 or 100..60000 ms)\n";
                return ParseStatus::Error;
            }
            continue;
        }

        errorOutput << "unknown argument: " << argument << '\n';

        return ParseStatus::Error;
    }

    if (!validate(config, errorOutput)) {
        return ParseStatus::Error;
    }

    return ParseStatus::Success;
}

void printUsage(std::ostream &output, std::string_view programName)
{
    const AppConfig defaults;
    output << "usage: " << programName << " [options]\n\n"
           << "options:\n"
           << "  --reader-mode process|thread (default: process)\n"
           << "  --bind-address IPv4 (default: " << defaults.bindAddress << ")\n"
           << "  --port PORT (1..65535, default: " << defaults.port << ")\n"
           << "  --max-clients N (1..4096, default: " << defaults.maxClients << ")\n"
           << "  --data-file PATH (default: " << defaults.dataFilePath << ")\n"
           << "  --segment-bytes BYTES (positive multiple of " << telemetry::protocol::kFrameSize
           << ", default: " << defaults.maxSegmentBytes << ")\n"
           << "  --sync-bytes BYTES (0 disables threshold, at most segment size, default: "
           << defaults.syncEveryBytes << ")\n"
           << "  --stats-interval-ms N (0=off, otherwise 100..60000, default: "
           << defaults.statsIntervalMs << ")\n"
           << "  --quiet (suppress per-record logs)\n"
           << "  --version (print server version and exit)\n"
           << "  -h, --help\n";
}

} // namespace telemetry::config
