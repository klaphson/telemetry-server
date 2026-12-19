#include "TelemetryCodec.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using telemetry::protocol::encode;
using telemetry::protocol::Frame;
using telemetry::protocol::kFrameSize;
using telemetry::protocol::TelemetryRecord;
using Clock = std::chrono::steady_clock;

[[noreturn]] void fail(std::string_view message)
{
    throw std::runtime_error(std::string(message));
}

void require(bool condition, std::string_view message)
{
    if (!condition) {
        fail(message);
    }
}

std::string systemError(std::string_view operation)
{
    return std::string(operation) + ": " + std::strerror(errno);
}

class Descriptor
{
  public:
    explicit Descriptor(int fd = -1) : m_fd(fd) {}
    ~Descriptor()
    {
        if (m_fd >= 0) {
            close(m_fd);
        }
    }
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    Descriptor(Descriptor &&other) noexcept : m_fd(std::exchange(other.m_fd, -1)) {}
    Descriptor &operator=(Descriptor &&other) noexcept
    {
        if (this != &other) {
            if (m_fd >= 0) {
                close(m_fd);
            }
            m_fd = std::exchange(other.m_fd, -1);
        }
        return *this;
    }
    [[nodiscard]] int get() const
    {
        return m_fd;
    }

  private:
    int m_fd;
};

class TemporaryDirectory
{
  public:
    explicit TemporaryDirectory(std::string_view prefix)
    {
        std::string pattern =
            (fs::temp_directory_path() / (std::string(prefix) + "XXXXXX")).string();
        const char* const folder = mkdtemp(pattern.data());
        if (folder == nullptr) {
            fail(systemError("mkdtemp"));
        }
        m_path = folder;
    }
    ~TemporaryDirectory()
    {
        std::error_code error;
        fs::remove_all(m_path, error);
    }
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    [[nodiscard]] const fs::path &path() const
    {
        return m_path;
    }

  private:
    fs::path m_path;
};

Frame record(std::uint32_t sensor, std::uint64_t sequence)
{
    return encode(TelemetryRecord{.sensorId = sensor,
                                  .metricId = 7,
                                  .timestampNs = sequence,
                                  .value = static_cast<double>(sensor)});
}

std::vector<char> readFile(const fs::path &path)
{
    // Read a bounded snapshot in bulk, even when a child is appending.
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        fail("cannot open file " + path.string());
    }
    const auto size = static_cast<std::streamoff>(file.tellg());
    require(size >= 0, "cannot determine snapshot size");
    std::vector<char> data(static_cast<std::size_t>(size));
    file.seekg(0);
    if (!data.empty()) {
        file.read(data.data(), static_cast<std::streamsize>(data.size()));
    }
    require(static_cast<bool>(file), "cannot read complete file snapshot");
    return data;
}

void writeFile(const fs::path &path, std::span<const Frame> frames)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    require(static_cast<bool>(file), "cannot write test data file");
    for (const Frame &frame : frames) {
        file.write(reinterpret_cast<const char*>(frame.data()),
                   static_cast<std::streamsize>(frame.size()));
    }
    require(static_cast<bool>(file), "failed writing test data");
}

std::size_t verifyRecords(const fs::path &path,
                          const std::map<std::uint32_t, std::uint64_t> &expected)
{
    const auto data = readFile(path);
    std::uint64_t expectedFrames = 0;
    for (const auto &[sensor, count] : expected) {
        (void)sensor;
        expectedFrames += count;
    }
    require(data.size() == expectedFrames * kFrameSize,
            "wrong file size: expected " + std::to_string(expectedFrames * kFrameSize) + ", got " +
                std::to_string(data.size()));

    std::map<std::uint32_t, std::uint64_t> positions;
    for (std::size_t offset = 0; offset < data.size(); offset += kFrameSize) {
        const auto* const bytes = reinterpret_cast<const std::byte*>(data.data() + offset);
        const auto decoded = telemetry::protocol::decode({bytes, kFrameSize});
        if (!decoded) {
            fail("invalid protocol frame at byte " + std::to_string(offset));
        }
        const auto sensor = decoded.record.sensorId;
        if (!expected.contains(sensor)) {
            fail("unexpected sensor " + std::to_string(sensor));
        }
        const std::uint64_t next = ++positions[sensor];
        const Frame correct = record(sensor, next);
        if (std::memcmp(bytes, correct.data(), kFrameSize) != 0) {
            fail("corrupt, duplicate or out-of-order frame for sensor " + std::to_string(sensor) +
                 " at sequence " + std::to_string(next));
        }
    }
    for (const auto &[sensor, count] : expected) {
        require(positions[sensor] == count, "missing frames for sensor " + std::to_string(sensor));
    }
    return static_cast<std::size_t>(expectedFrames);
}

// Scan only complete frames in this snapshot. The test file never rotates.
bool scanForFrame(const fs::path &path, const Frame &frame, std::streamoff &offset)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        fail("cannot open probe file " + path.string());
    }
    const auto size = static_cast<std::streamoff>(file.tellg());
    require(size >= offset, "probe file shrank or tellg failed");
    constexpr auto wireSize = static_cast<std::streamoff>(kFrameSize);
    const auto end = size - size % wireSize;
    file.seekg(offset);
    require(static_cast<bool>(file), "cannot seek probe file");
    std::array<Frame, 128> batch{};
    while (offset < end) {
        const auto count = std::min(end - offset, static_cast<std::streamoff>(sizeof(batch)));
        file.read(reinterpret_cast<char*>(batch.data()), static_cast<std::streamsize>(count));
        require(static_cast<bool>(file), "cannot read complete probe snapshot");
        const auto frames = static_cast<std::size_t>(count / wireSize);
        for (std::size_t index = 0; index < frames; ++index) {
            if (batch[index] == frame) {
                offset += static_cast<std::streamoff>(index + 1) * wireSize;
                return true;
            }
        }
        offset += count;
    }
    return false;
}

// Subtract all frames expected from other clients, including pending ones,
// to avoid overestimating the hot sender's progress.
constexpr std::uint64_t kHotWindowFrames = 8192;
constexpr std::uint64_t kHotBatchFrames = 128;

std::uint64_t outstandingHotFrames(std::uint64_t sent, std::uint64_t fileBytes,
                                   std::uint64_t otherFrames)
{
    const auto completeFrames = fileBytes / kFrameSize;
    const auto observedHot = completeFrames > otherFrames ? completeFrames - otherFrames : 0;
    return sent - std::min(sent, observedHot);
}

bool hotBatchAllowed(std::uint64_t sent, std::uint64_t fileBytes, std::uint64_t otherFrames)
{
    return outstandingHotFrames(sent, fileBytes, otherFrames) <= kHotWindowFrames - kHotBatchFrames;
}

void verifierSelfTest()
{
    TemporaryDirectory directory("telemetry-multi-self-");
    const fs::path path = directory.path() / "records.bin";
    const std::array good{record(101, 1), record(102, 1), record(101, 2)};
    const std::map<std::uint32_t, std::uint64_t> expected{{101, 2}, {102, 1}};
    writeFile(path, good);
    require(verifyRecords(path, expected) == 3, "valid interleaved records were rejected");

    const auto rejects = [&](std::span<const Frame> frames) {
        writeFile(path, frames);
        try {
            (void)verifyRecords(path, expected);
        } catch (const std::runtime_error &) {
            return;
        }
        fail("verifier accepted damaged records");
    };
    rejects(std::span{good}.first(2));
    const std::array duplicate{good[0], good[1], good[1]};
    rejects(duplicate);
    const std::array reordered{good[2], good[1], good[0]};
    rejects(reordered);
    const std::array mutated{good[0], good[1], record(101, 3)};
    rejects(mutated);

    writeFile(path, good);
    fs::resize_file(path, 2 * kFrameSize + 17);
    try {
        (void)verifyRecords(path, expected);
        fail("verifier accepted truncated last frame");
    } catch (const std::runtime_error &error) {
        require(std::string_view(error.what()).find("wrong file size") != std::string_view::npos,
                "unexpected self-test error");
    }
    // An incomplete tail must not be skipped when more bytes arrive.
    writeFile(path, good);
    fs::resize_file(path, 2 * kFrameSize + 17);
    std::streamoff offset = 0;
    require(!scanForFrame(path, good[2], offset), "partial probe was accepted");
    require(offset == static_cast<std::streamoff>(2 * kFrameSize), "wrong probe cursor");
    {
        std::ofstream file(path, std::ios::binary | std::ios::app);
        file.write(reinterpret_cast<const char*>(good[2].data() + 17),
                   static_cast<std::streamsize>(kFrameSize - 17));
        require(static_cast<bool>(file), "cannot complete probe frame");
    }
    require(scanForFrame(path, good[2], offset), "completed probe was not found");
    require(offset == static_cast<std::streamoff>(3 * kFrameSize), "wrong final probe cursor");
    require(!scanForFrame(path, good[2], offset), "probe scanner revisited old bytes");
    // Credit is granted only for complete frames beyond the non-hot allowance.
    constexpr std::uint64_t other = 3166;
    require(outstandingHotFrames(128, 0, other) == 128, "empty file credit");
    require(outstandingHotFrames(128, other * kFrameSize + 31, other) == 128,
            "partial frame granted credit");
    require(hotBatchAllowed(kHotWindowFrames - kHotBatchFrames, 0, other),
            "last batch should fit the window");
    require(!hotBatchAllowed(kHotWindowFrames, 0, other), "full window granted credit");
    require(!hotBatchAllowed(kHotWindowFrames, (other + 127) * kFrameSize + 31, other),
            "incomplete batch credit");
    require(hotBatchAllowed(kHotWindowFrames, (other + 128) * kFrameSize, other),
            "written batch did not release credit");
    require(outstandingHotFrames(128, (other + 256) * kFrameSize, other) == 0,
            "outstanding counter underflow");
    std::cout << "multi-client C++20 verifier self-test: PASS\n";
}

std::uint16_t allocatePort()
{
    Descriptor sock(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    require(sock.get() >= 0, systemError("socket"));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    require(bind(sock.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
            systemError("bind"));
    socklen_t size = sizeof(address);
    require(getsockname(sock.get(), reinterpret_cast<sockaddr*>(&address), &size) == 0,
            systemError("getsockname"));
    return ntohs(address.sin_port);
}

Descriptor connectClient(std::uint16_t port, const char* host = "127.0.0.1")
{
    Descriptor sock(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    require(sock.get() >= 0, systemError("socket client"));
    timeval timeout{5, 0};
    require(setsockopt(sock.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0,
            systemError("setsockopt"));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    require(inet_pton(AF_INET, host, &address.sin_addr) == 1, "invalid test IPv4 address");
    require(connect(sock.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
            systemError("connect"));
    return sock;
}

void sendAll(int socketFd, std::span<const std::byte> bytes)
{
    while (!bytes.empty()) {
        const ssize_t count = send(socketFd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            fail(systemError("send"));
        }
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
}

void sendFrame(int socketFd, const Frame &frame)
{
    sendAll(socketFd, frame);
}

enum class Behavior { Fast, Slow, Fragmented, Partial, Invalid, Idle };
struct ClientSpec {
    std::uint32_t sensor;
    unsigned count;
    Behavior behavior;
};

void sendClient(int socketFd, ClientSpec spec)
{
    if (spec.behavior == Behavior::Idle) {
        std::this_thread::sleep_for(150ms);
    }
    for (unsigned first = 1; first <= spec.count; first += 64) {
        const unsigned n = std::min(64U, spec.count - first + 1);
        if (spec.behavior == Behavior::Slow || spec.behavior == Behavior::Fragmented) {
            for (unsigned i = 0; i < n; ++i) {
                const Frame frame = record(spec.sensor, first + i);
                if (spec.behavior == Behavior::Fragmented) {
                    sendAll(socketFd, std::span{frame}.first(7));
                    std::this_thread::sleep_for(500us);
                    sendAll(socketFd, std::span{frame}.subspan(7, 12));
                    sendAll(socketFd, std::span{frame}.subspan(19));
                } else {
                    sendFrame(socketFd, frame);
                    std::this_thread::sleep_for(3ms);
                }
            }
        } else {
            std::array<Frame, 64> frames{};
            for (unsigned i = 0; i < n; ++i) {
                frames[i] = record(spec.sensor, first + i);
            }
            sendAll(socketFd, std::as_bytes(std::span{frames}.first(n)));
        }
    }
    if (spec.behavior == Behavior::Partial) {
        const Frame last = record(spec.sensor, spec.count + 1);
        sendAll(socketFd, std::span{last}.first(17));
    } else if (spec.behavior == Behavior::Invalid) {
        sendFrame(socketFd, Frame{});
    }
}

void sendConcurrent(std::uint16_t port, const std::vector<ClientSpec> &specs)
{
    // Connect first so a failed connection cannot leave workers waiting.
    std::vector<Descriptor> connections;
    connections.reserve(specs.size());
    for (std::size_t i = 0; i < specs.size(); ++i) {
        connections.emplace_back(connectClient(port));
    }
    // If thread creation fails, release waiting workers with launch still false.
    std::latch gate(1);
    bool launch = false;
    std::vector<std::exception_ptr> errors(specs.size());
    std::vector<std::jthread> workers;
    workers.reserve(specs.size());
    try {
        for (std::size_t index = 0; index < specs.size(); ++index) {
            workers.emplace_back([&, index] {
                gate.wait();
                if (!launch) {
                    return;
                }
                try {
                    sendClient(connections[index].get(), specs[index]);
                } catch (...) {
                    errors[index] = std::current_exception();
                }
            });
        }
    } catch (...) {
        gate.count_down();
        throw;
    }
    launch = true;
    gate.count_down();
    for (auto &worker : workers) {
        worker.join();
    }
    for (const auto &error : errors) {
        if (error) {
            std::rethrow_exception(error);
        }
    }
}

std::string logContents(const fs::path &path)
{
    const auto content = readFile(path);
    return {content.begin(), content.end()};
}

class ServerProcess
{
  public:
    ServerProcess(const fs::path &binary, std::string_view mode, std::uint16_t port,
                  const fs::path &data, const fs::path &logPath, std::uint32_t statsIntervalMs = 0,
                  std::uint64_t syncBytes = 1024 * 1024, unsigned maxClients = 256,
                  rlim_t fdLimit = 0, std::string_view bindAddress = {})
        : m_logPath(logPath)
    {
        const std::string argPort = std::to_string(port);
        const std::string argMode(mode);
        const std::string argData = data.string();
        const std::string argStats = std::to_string(statsIntervalMs);
        const std::string argSync = std::to_string(syncBytes);
        const std::string argClients = std::to_string(maxClients);
        std::vector<std::string> arguments{binary.string(), "--reader-mode", argMode};
        arguments.insert(arguments.end(), {"--port", argPort, "--data-file", argData, "--quiet"});
        arguments.insert(arguments.end(), {"--stats-interval-ms", argStats});
        arguments.insert(arguments.end(), {"--sync-bytes", argSync});
        arguments.insert(arguments.end(), {"--max-clients", argClients});
        if (!bindAddress.empty()) {
            arguments.emplace_back("--bind-address");
            arguments.emplace_back(bindAddress);
        }
        std::vector<char*> argv;
        for (auto &argument : arguments) {
            argv.push_back(argument.data());
        }
        argv.push_back(nullptr);
        Descriptor log(openLog(logPath));
        const pid_t expectedParent = getpid();
        const pid_t pid = fork();
        require(pid >= 0, systemError("fork"));
        if (pid == 0) {
            // Terminate the Server if CTest kills the harness before cleanup.
            if (prctl(PR_SET_PDEATHSIG, SIGKILL) == -1 || getppid() != expectedParent ||
                setsid() == -1) {
                _exit(127);
            }
            if (dup2(log.get(), STDOUT_FILENO) < 0 || dup2(log.get(), STDERR_FILENO) < 0) {
                _exit(127);
            }
            if (fdLimit != 0) {
                rlimit limits{};
                if (getrlimit(RLIMIT_NOFILE, &limits) == -1 || limits.rlim_max < fdLimit) {
                    _exit(127);
                }
                limits.rlim_cur = fdLimit;
                if (setrlimit(RLIMIT_NOFILE, &limits) == -1) {
                    _exit(127);
                }
            }
            execv(argv.front(), argv.data());
            _exit(127);
        }
        m_pid = pid;
    }
    ~ServerProcess()
    {
        if (m_pid > 0) {
            if (!m_cleanShutdown) {
                // Also kill Reader when the Server process has already exited.
                (void)kill(-m_pid, SIGKILL);
                if (!m_reaped) {
                    (void)kill(m_pid, SIGKILL);
                }
            }
            if (!m_reaped) {
                int status = 0;
                while (waitpid(m_pid, &status, 0) < 0 && errno == EINTR) {
                }
            }
        }
    }
    ServerProcess(const ServerProcess &) = delete;
    ServerProcess &operator=(const ServerProcess &) = delete;
    [[nodiscard]] pid_t pid() const noexcept
    {
        return m_pid;
    }

    [[nodiscard]] bool running()
    {
        if (m_reaped) {
            return false;
        }
        int status = 0;
        const pid_t code = waitpid(m_pid, &status, WNOHANG);
        if (code == 0) {
            return true;
        }
        if (code == m_pid) {
            m_reaped = true;
            m_status = status;
            return false;
        }
        fail(systemError("waitpid"));
    }
    void waitReady()
    {
        const auto deadline = Clock::now() + 10s;
        while (Clock::now() < deadline) {
            const std::string logs = logContents(m_logPath);
            if (logs.find("[server] listening on") != std::string::npos &&
                logs.find("[reader] reading telemetry from shared memory") != std::string::npos) {
                return;
            }
            require(running(), "server exited before listening");
            std::this_thread::sleep_for(20ms);
        }
        fail("server startup timeout");
    }
    int waitExit(std::chrono::seconds timeout)
    {
        const auto deadline = Clock::now() + timeout;
        while (running() && Clock::now() < deadline) {
            std::this_thread::sleep_for(20ms);
        }
        require(!running(), "server did not exit after fault injection");
        return m_status;
    }

    // Only after checking the expected exit and any adopted Reader.
    void acceptCrashCleanup() noexcept
    {
        m_cleanShutdown = true;
    }

    void stopGracefully()
    {
        require(running(), "server exited before graceful shutdown");
        require(kill(m_pid, SIGTERM) == 0, systemError("SIGTERM"));
        const auto deadline = Clock::now() + 12s;
        while (running() && Clock::now() < deadline) {
            std::this_thread::sleep_for(20ms);
        }
        require(!running(), "server did not exit after SIGTERM");
        require(WIFEXITED(m_status) && WEXITSTATUS(m_status) == 0,
                "server did not exit successfully");
        m_cleanShutdown = true;
    }

  private:
    static int openLog(const fs::path &path)
    {
        const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        require(fd >= 0, systemError("open log"));
        return fd;
    }
    pid_t m_pid = -1;
    bool m_reaped = false;
    bool m_cleanShutdown = false;
    int m_status = -1;
    fs::path m_logPath;
};

void waitForFile(const fs::path &path, std::uint64_t expectedBytes, ServerProcess &server,
                 std::chrono::seconds timeout = 12s)
{
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        require(server.running(), "server exited before persistence completed");
        std::error_code error;
        if (fs::exists(path, error) && fs::file_size(path, error) >= expectedBytes && !error) {
            return;
        }
        std::this_thread::sleep_for(20ms);
    }
    std::error_code error;
    const auto actual = fs::file_size(path, error);
    fail("timed out waiting for all persisted bytes: expected=" + std::to_string(expectedBytes) +
         " actual=" + (error ? "unavailable (" + error.message() + ")" : std::to_string(actual)));
}

void runMode(const fs::path &binary, std::string_view mode)
{
    TemporaryDirectory directory("telemetry-multi-");
    const auto logPath = directory.path() / "server.log";
    const auto dataPath = directory.path() / "records.bin";
    const std::uint16_t port = allocatePort();
    try {
        ServerProcess server(binary, mode, port, dataPath, logPath);
        server.waitReady();
        std::cout << "phase=concurrent_clients" << std::endl;

        const std::vector<ClientSpec> clients{
            {101, 1024, Behavior::Fast},     {102, 1024, Behavior::Fast},
            {103, 1024, Behavior::Fast},     {201, 24, Behavior::Slow},
            {202, 16, Behavior::Fragmented}, {203, 32, Behavior::Partial},
            {204, 8, Behavior::Invalid},     {205, 3, Behavior::Idle}};
        sendConcurrent(port, clients);
        std::map<std::uint32_t, std::uint64_t> expected;
        for (const auto &client : clients) {
            expected[client.sensor] = client.count;
        }
        // A bad client must not prevent a subsequent valid connection.
        auto reconnect = connectClient(port);
        sendClient(reconnect.get(), {206, 10, Behavior::Fast});
        expected[206] = 10;

        // Include the probe in the sender's allowance from the start.
        std::uint64_t otherFrames = 1;
        for (const auto &[sensor, count] : expected) {
            (void)sensor;
            otherFrames += count;
        }
        std::cout << "phase=hot_client_probe hot_window_frames=" << kHotWindowFrames << std::endl;
        std::atomic<std::uint64_t> hotSent{0};
        std::exception_ptr hotError;
        std::jthread hot([&](std::stop_token stop) {
            try {
                auto sock = connectClient(port);
                while (!stop.stop_requested()) {
                    const std::uint64_t base = hotSent.load(std::memory_order_relaxed);
                    std::error_code error;
                    const auto fileBytes = fs::file_size(dataPath, error);
                    if (error) {
                        fail("hot sender cannot inspect output: " + error.message());
                    }
                    if (!hotBatchAllowed(base, fileBytes, otherFrames)) {
                        std::this_thread::sleep_for(2ms);
                        continue;
                    }
                    std::array<Frame, kHotBatchFrames> frames{};
                    for (std::size_t i = 0; i < frames.size(); ++i) {
                        frames[i] = record(301, base + i + 1);
                    }
                    sendAll(sock.get(), std::as_bytes(std::span{frames}));
                    hotSent.store(base + frames.size(), std::memory_order_release);
                    std::this_thread::sleep_for(500us);
                }
            } catch (...) {
                hotError = std::current_exception();
            }
        });
        try {
            const auto started = Clock::now() + 5s;
            while (hotSent.load(std::memory_order_acquire) == 0 && Clock::now() < started) {
                require(server.running(), "server died while hot client was connecting");
                std::this_thread::sleep_for(10ms);
            }
            require(hotSent.load(std::memory_order_acquire) > 0, "hot sender did not start");
            const Frame probe = record(302, 1);
            {
                auto sock = connectClient(port);
                sendAll(sock.get(), std::span{probe}.first(11));
                std::this_thread::sleep_for(2ms);
                sendAll(sock.get(), std::span{probe}.subspan(11));
            }
            const auto probeDeadline = Clock::now() + 8s;
            std::streamoff probeOffset = 0;
            bool found = false;
            while (Clock::now() < probeDeadline) {
                require(server.running(), "server died during slow probe");
                if (scanForFrame(dataPath, probe, probeOffset)) {
                    found = true;
                    break;
                }
                std::this_thread::sleep_for(20ms);
            }
            require(found, "probe was not persisted while the hot client was active");
            const std::uint64_t progress = hotSent.load(std::memory_order_acquire);
            const auto progressDeadline = Clock::now() + 3s;
            while (hotSent.load(std::memory_order_acquire) < progress + 256 &&
                   Clock::now() < progressDeadline) {
                std::this_thread::sleep_for(10ms);
            }
            const auto current = hotSent.load(std::memory_order_acquire);
            require(current >= progress + 256, "hot client stopped progressing");
            std::cout << "phase=hot_client_progress_complete hot_sent=" << current << std::endl;
        } catch (...) {
            hot.request_stop();
            hot.join();
            throw;
        }
        hot.request_stop();
        hot.join();
        if (hotError) {
            std::rethrow_exception(hotError);
        }
        const std::uint64_t hotCount = hotSent.load(std::memory_order_relaxed);
        expected[301] = hotCount;
        expected[302] = 1;

        std::uint64_t total = 0;
        for (const auto &[sensor, count] : expected) {
            (void)sensor;
            total += count;
        }
        std::cout << "phase=wait_for_persistence frames=" << total << std::endl;
        waitForFile(dataPath, total * kFrameSize, server);
        std::cout << "phase=graceful_shutdown" << std::endl;
        server.stopGracefully();
        const std::string logs = logContents(logPath);
        require(logs.find("[reader] EOF") != std::string::npos, "Reader did not log EOF");
        require(logs.find("protocol error") != std::string::npos,
                "malformed client was not rejected");
        if (std::getenv("TELEMETRY_SANITIZER_CAPTURE") != nullptr) {
            std::cout << logs << '\n';
        }
        std::cout << "phase=verify_records" << std::endl;
        const auto verified = verifyRecords(dataPath, expected);
        std::cout << "mode=" << mode << " clients=" << expected.size() << " frames=" << verified
                  << " hot_frames=" << hotCount << " verified=PASS\n";
    } catch (...) {
        try {
            std::cerr << "Server log (" << mode << "):\n" << logContents(logPath) << '\n';
        } catch (...) {
        }
        throw;
    }
}

// Wait for the peer to close before opening the next connection. TLRY has no ACK.
void waitForPeerClose(int fd, bool allowReset, long timeoutSeconds = 5)
{
    const timeval timeout{timeoutSeconds, 0};
    require(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
            systemError("setsockopt receive timeout"));
    char byte{};
    ssize_t count = 0;
    do {
        count = recv(fd, &byte, 1, 0);
    } while (count < 0 && errno == EINTR);
    const int error = errno;
    if (count < 0 && !(allowReset && error == ECONNRESET)) {
        fail(systemError("waiting for peer close"));
    }
    require(count == 0 || (count < 0 && allowReset && error == ECONNRESET),
            "unexpected server response");
}

void finishClient(int fd, long timeoutSeconds = 5)
{
    require(shutdown(fd, SHUT_WR) == 0, systemError("shutdown client"));
    waitForPeerClose(fd, false, timeoutSeconds);
}

void runV1Compatibility(const fs::path &binary, std::string_view mode)
{
    // Keep both frames independent of the current codec and its frame-size constant.
    constexpr unsigned char bytes[] = {
        0x54, 0x4c, 0x52, 0x59, 0x00, 0x01, 0x00, 0x20, // TLRY v1, 32 bytes
        0x00, 0x00, 0x00, 0x2c, 0x00, 0x00, 0x00, 0x07, // quick-start IDs
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, // timestamp 1
        0x40, 0x46, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // value 44.0
        0x54, 0x4c, 0x52, 0x59, 0x00, 0x01, 0x00, 0x20, // second TLRY v1 frame
        0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, // IDs
        0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, // timestamp
        0x7f, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x12, 0x34, // NaN with payload 0x1234
    };
    static_assert(sizeof(bytes) == 64);
    TemporaryDirectory directory("telemetry-v1-");
    const auto data = directory.path() / "records.bin";
    const auto log = directory.path() / "server.log";
    {
        // Simulate a v1 file interrupted seven bytes into the next frame.
        std::ofstream file(data, std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes), 32 + 7);
        file.close();
        require(file.good(), "could not prepare v1 file");
    }

    try {
        const auto port = allocatePort();
        ServerProcess server(binary, mode, port, data, log);
        server.waitReady();
        require(fs::file_size(data) == 32, "v1 recovery did not trim only the incomplete tail");
        auto socket = connectClient(port);
        sendAll(socket.get(), std::as_bytes(std::span{bytes}).subspan(32));
        finishClient(socket.get());
        waitForFile(data, sizeof(bytes), server);
        server.stopGracefully();
        const auto stored = readFile(data);
        require(stored.size() == sizeof(bytes) &&
                    std::memcmp(stored.data(), bytes, sizeof(bytes)) == 0,
                "v1 file prefix or appended TCP frame changed");
        if (std::getenv("TELEMETRY_SANITIZER_CAPTURE") != nullptr) {
            std::cout << logContents(log) << '\n';
        }
        std::cout << "v1 compatibility mode=" << mode << " verified=PASS\n";
    } catch (...) {
        std::cerr << "v1 server log (" << mode << "):\n" << logContents(log) << '\n';
        throw;
    }
}

void runProtocolMode(const fs::path &binary, std::string_view mode)
{
    TemporaryDirectory directory("telemetry-protocol-");
    const auto logPath = directory.path() / "server.log";
    const auto dataPath = directory.path() / "records.bin";
    try {
        const auto port = allocatePort();
        ServerProcess server(binary, mode, port, dataPath, logPath);
        server.waitReady();
        std::map<std::uint32_t, std::uint64_t> expected;

        std::cout << "phase=fragmented_frames" << std::endl;
        for (std::size_t split = 1; split < kFrameSize; ++split) {
            const auto sensor = static_cast<std::uint32_t>(400 + split);
            const auto frame = record(sensor, 1);
            auto sock = connectClient(port);
            // TCP can merge or split these writes across recv() calls.
            sendAll(sock.get(), std::span{frame}.first(split));
            sendAll(sock.get(), std::span{frame}.subspan(split));
            finishClient(sock.get());
            expected[sensor] = 1;
        }

        std::cout << "phase=malformed_headers" << std::endl;
        for (std::size_t offset = 0; offset < 8; ++offset) {
            const auto sensor = static_cast<std::uint32_t>(500 + offset);
            std::array frames{record(sensor, 1), record(sensor, 2), record(sensor, 3)};
            frames[1][offset] ^= std::byte{1};
            auto sock = connectClient(port);
            sendAll(sock.get(), std::as_bytes(std::span{frames}));
            // Invalid input can cause a TCP reset if unread data remains.
            waitForPeerClose(sock.get(), true);
            expected[sensor] = 1;
            require(server.running(), "malformed frame stopped server");
        }

        std::cout << "phase=truncated_eof" << std::endl;
        constexpr std::array<std::size_t, 5> tails{1, 7, 8, 17, 31};
        for (const auto tail : tails) {
            const auto sensor = static_cast<std::uint32_t>(600 + tail);
            auto sock = connectClient(port);
            sendFrame(sock.get(), record(sensor, 1));
            const auto incomplete = record(sensor, 2);
            sendAll(sock.get(), std::span{incomplete}.first(tail));
            finishClient(sock.get());
            expected[sensor] = 1;
        }

        // Reconnect after all malformed streams and verify normal traffic.
        std::cout << "phase=reconnect" << std::endl;
        {
            auto sock = connectClient(port);
            const std::array frames{record(700, 1), record(700, 2)};
            sendAll(sock.get(), std::as_bytes(std::span{frames}));
            finishClient(sock.get());
            expected[700] = frames.size();
        }

        std::uint64_t total = 0;
        for (const auto &[sensor, count] : expected) {
            (void)sensor;
            total += count;
        }
        waitForFile(dataPath, total * kFrameSize, server);
        server.stopGracefully();
        const auto logs = logContents(logPath);
        require(logs.find("protocol error: invalid magic") != std::string::npos,
                "missing invalid magic diagnostic");
        require(logs.find("protocol error: unsupported version") != std::string::npos,
                "missing invalid version diagnostic");
        require(logs.find("protocol error: invalid declared frame size") != std::string::npos,
                "missing invalid length diagnostic");
        require(logs.find("disconnected with partial frame:") != std::string::npos,
                "missing truncated EOF diagnostic");
        require(logs.find("[reader] EOF") != std::string::npos, "Reader did not log EOF");
        if (std::getenv("TELEMETRY_SANITIZER_CAPTURE") != nullptr) {
            std::cout << logs << '\n';
        }
        const auto verified = verifyRecords(dataPath, expected);
        std::cout << "protocol mode=" << mode << " frames=" << verified << " verified=PASS\n";
    } catch (...) {
        try {
            std::cerr << "Protocol server log (" << mode << "):\n" << logContents(logPath) << '\n';
        } catch (...) {
        }
        throw;
    }
}

// Keep each workload below the rotation threshold so one file holds all records.
constexpr unsigned kBurstFrames = 131072;
constexpr unsigned kPauseFrames = 3 * 1024 * 1024 / kFrameSize;
constexpr unsigned kSoakFramesPerClient = 4096;
constexpr unsigned kSoakClients = 4;
constexpr unsigned kMaxSoakRounds = 64;
constexpr unsigned kDefaultSoakRounds = 16;

pid_t readerPid(ServerProcess &server)
{
    const auto pid = std::to_string(server.pid());
    std::ifstream input(fs::path("/proc") / pid / "task" / pid / "children");
    pid_t child = 0;
    require(static_cast<bool>(input >> child) && child > 0, "cannot locate Reader PID");
    return child;
}

void waitForLog(ServerProcess &server, const fs::path &path, std::string_view marker,
                std::chrono::seconds timeout)
{
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        require(server.running(), "server exited before log marker");
        if (logContents(path).find(marker) != std::string::npos) {
            return;
        }
        std::this_thread::sleep_for(50ms);
    }
    fail("missing log marker: " + std::string(marker));
}

// RSS and descriptor counts fluctuate, so report samples without enforcing limits.
void reportResources(pid_t pid, std::string_view role, unsigned round)
{
    const auto proc = fs::path("/proc") / std::to_string(pid);
    std::ifstream status(proc / "status");
    std::string line;
    std::string rss = "unavailable";
    while (std::getline(status, line)) {
        if (line.starts_with("VmRSS:")) {
            rss = line.substr(6);
            break;
        }
    }
    std::error_code error;
    std::size_t count = 0;
    for (fs::directory_iterator it(proc / "fd", error), end; !error && it != end;
         it.increment(error)) {
        ++count;
    }
    std::cout << "resources round=" << round << " role=" << role << " pid=" << pid << " rss=" << rss
              << " fds=" << (error ? "unavailable" : std::to_string(count)) << std::endl;
}

void verifyLongRun(ServerProcess &server, const fs::path &dataPath, const fs::path &logPath,
                   const std::map<std::uint32_t, std::uint64_t> &expected,
                   std::string_view scenario, std::string_view mode)
{
    std::uint64_t total = 0;
    for (const auto &[sensor, count] : expected) {
        (void)sensor;
        total += count;
    }
    waitForFile(dataPath, total * kFrameSize, server, 60s);
    server.stopGracefully();
    const auto logs = logContents(logPath);
    require(logs.find("[reader] EOF") != std::string::npos, "Reader did not log EOF");
    const auto verified = verifyRecords(dataPath, expected);
    std::cout << logs << '\n';
    std::cout << "scenario=" << scenario << " mode=" << mode << " frames=" << verified
              << " verified=PASS\n";
}

void runLongMode(const fs::path &binary, std::string_view mode, std::string_view scenario,
                 unsigned rounds)
{
    TemporaryDirectory directory("telemetry-stress-");
    const auto logPath = directory.path() / "server.log";
    const auto dataPath = directory.path() / "records.bin";
    try {
        const auto port = allocatePort();
        ServerProcess server(binary, mode, port, dataPath, logPath, 1000);
        server.waitReady();
        const auto reader = mode == "process" ? readerPid(server) : server.pid();
        std::map<std::uint32_t, std::uint64_t> expected;
        if (scenario == "--stress") {
            std::cout << "phase=finite_burst frames=" << kBurstFrames << std::endl;
            std::atomic<bool> started{false};
            std::atomic<bool> finished{false};
            std::exception_ptr senderError;
            std::jthread sender([&](std::stop_token stop) {
                try {
                    auto sock = connectClient(port);
                    std::array<Frame, 128> batch{};
                    for (unsigned first = 0; first < kBurstFrames; first += 128) {
                        if (stop.stop_requested()) {
                            break;
                        }
                        for (std::size_t index = 0; index < batch.size(); ++index) {
                            batch[index] = record(801, first + index + 1);
                        }
                        sendAll(sock.get(), std::as_bytes(std::span{batch}));
                        started.store(true, std::memory_order_release);
                    }
                    // Exclude the wait for peer closure from the overlap measurement.
                    finished.store(true, std::memory_order_release);
                    finishClient(sock.get(), 60);
                } catch (...) {
                    senderError = std::current_exception();
                    finished.store(true, std::memory_order_release);
                }
            });
            const auto deadline = Clock::now() + 10s;
            while (!started.load(std::memory_order_acquire) &&
                   !finished.load(std::memory_order_acquire) && Clock::now() < deadline) {
                require(server.running(), "server exited during burst startup");
                std::this_thread::sleep_for(1ms);
            }
            require(started.load(std::memory_order_acquire), "burst sender did not start");
            const auto begin = Clock::now();
            const bool activeBefore = !finished.load(std::memory_order_acquire);
            {
                auto probe = connectClient(port);
                sendFrame(probe.get(), record(802, 1));
                finishClient(probe.get(), 60);
            }
            const bool activeAfter = !finished.load(std::memory_order_acquire);
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count();
            std::cout << "probe_close_ms=" << elapsed << " hot_active_before=" << activeBefore
                      << " hot_active_after=" << activeAfter << std::endl;
            sender.join();
            if (senderError) {
                std::rethrow_exception(senderError);
            }
            expected[801] = kBurstFrames;
            expected[802] = 1;
        } else if (scenario == "--backpressure") {
            require(mode == "process", "forced backpressure requires process Reader");
            std::cout << "phase=force_high_watermark frames=" << kPauseFrames << std::endl;
            require(kill(reader, SIGSTOP) == 0, systemError("stop Reader"));
            // SIGSTOP is asynchronous. Confirm the Reader has stopped before sending.
            const auto stopDeadline = Clock::now() + 10s;
            bool stopped = false;
            while (Clock::now() < stopDeadline && !stopped) {
                require(server.running(), "server exited while stopping Reader");
                std::ifstream status(fs::path("/proc") / std::to_string(reader) / "status");
                std::string line;
                while (std::getline(status, line)) {
                    if (line.starts_with("State:")) {
                        stopped = line.find("T (stopped)") != std::string::npos;
                        break;
                    }
                }
                if (!stopped) {
                    std::this_thread::sleep_for(20ms);
                }
            }
            require(stopped, "Reader did not enter stopped state");
            auto hot = connectClient(port);
            sendClient(hot.get(), {803, kPauseFrames, Behavior::Fast});
            waitForLog(server, logPath, "[server] ingress paused", 60s);
            // The listener is paused, but TCP can queue a new connection.
            auto probe = connectClient(port);
            sendFrame(probe.get(), record(804, 1));
            require(kill(reader, SIGCONT) == 0, systemError("resume Reader"));
            waitForLog(server, logPath, "[server] ingress resumed", 60s);
            finishClient(hot.get(), 60);
            finishClient(probe.get(), 60);
            expected[803] = kPauseFrames;
            expected[804] = 1;
        } else {
            reportResources(server.pid(), "server", 0);
            if (mode == "process") {
                reportResources(reader, "reader", 0);
            }
            for (unsigned round = 1; round <= rounds; ++round) {
                const auto begin = Clock::now();
                std::vector<ClientSpec> clients;
                for (unsigned index = 0; index < kSoakClients; ++index) {
                    const auto sensor = 1000U + (round - 1) * kSoakClients + index;
                    clients.push_back({sensor, kSoakFramesPerClient, Behavior::Fast});
                    expected[sensor] = kSoakFramesPerClient;
                }
                sendConcurrent(port, clients);
                const auto total =
                    static_cast<std::uint64_t>(round) * kSoakClients * kSoakFramesPerClient;
                waitForFile(dataPath, total * kFrameSize, server, 60s);
                std::cout << "soak round=" << round << '/' << rounds << " frames=" << total
                          << " file_bytes=" << total * kFrameSize << std::endl;
                reportResources(server.pid(), "server", round);
                if (mode == "process") {
                    reportResources(reader, "reader", round);
                }
                std::this_thread::sleep_until(begin + 1s);
            }
        }
        verifyLongRun(server, dataPath, logPath, expected, scenario.substr(2), mode);
    } catch (...) {
        try {
            std::cerr << "Stress server log (" << mode << "):\n" << logContents(logPath) << '\n';
        } catch (...) {
        }
        throw;
    }
}

// Ignore the last line until the writer finishes it.
bool metricEquals(std::string_view logs, std::string_view tag, std::string_view key,
                  std::uint64_t expected)
{
    while (!logs.empty()) {
        const auto newline = logs.find('\n');
        if (newline == std::string_view::npos) {
            break;
        }
        const auto line = logs.substr(0, newline);
        logs.remove_prefix(newline + 1);
        if (!line.starts_with(tag)) {
            continue;
        }
        const std::string field = " " + std::string(key) + "=";
        const auto position = line.find(field);
        if (position == std::string_view::npos) {
            continue;
        }
        const auto value = line.substr(position + field.size());
        const auto end = value.find(' ');
        const auto number = value.substr(0, end);
        std::uint64_t parsed = 0;
        const auto result = std::from_chars(number.data(), number.data() + number.size(), parsed);
        if (result.ec == std::errc{} && result.ptr == number.data() + number.size() &&
            parsed == expected) {
            return true;
        }
    }
    return false;
}

void waitForMetric(ServerProcess &server, const fs::path &log, std::string_view tag,
                   std::string_view key, std::uint64_t value)
{
    const auto deadline = Clock::now() + 30s;
    while (Clock::now() < deadline) {
        require(server.running(), "server exited before expected metric");
        if (metricEquals(logContents(log), tag, key, value)) {
            return;
        }
        std::this_thread::sleep_for(20ms);
    }
    fail("missing metric " + std::string(key) + "=" + std::to_string(value));
}

void stopReaderForCrash(ServerProcess &server, pid_t reader)
{
    require(kill(reader, SIGSTOP) == 0, systemError("stop crash-test Reader"));
    const auto deadline = Clock::now() + 10s;
    while (Clock::now() < deadline) {
        require(server.running(), "server exited while stopping Reader");
        std::ifstream status(fs::path("/proc") / std::to_string(reader) / "status");
        std::string line;
        while (std::getline(status, line)) {
            if (line.starts_with("State:") && line.find("T (stopped)") != std::string::npos) {
                return;
            }
        }
        std::this_thread::sleep_for(20ms);
    }
    fail("Reader did not enter stopped state before crash");
}

void reapCrashedReader(pid_t reader)
{
    const auto deadline = Clock::now() + 10s;
    while (Clock::now() < deadline) {
        int status = 0;
        const auto result = waitpid(reader, &status, WNOHANG);
        if (result == reader) {
            require(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
                    "orphan Reader did not terminate by SIGKILL");
            return;
        }
        if (result < 0 && errno != EINTR) {
            fail(systemError("waitpid adopted Reader"));
        }
        std::this_thread::sleep_for(20ms);
    }
    fail("orphan Reader did not terminate after Server crash");
}

constexpr unsigned kCrashBaseline = 2048;
constexpr unsigned kCrashQueued = 4096;
constexpr unsigned kCrashExtra = 128;
constexpr unsigned kRestartFrames = 1024;
constexpr std::uint64_t kCrashSyncBytes = kCrashBaseline * kFrameSize;

// The synced prefix must survive. Any partial tail must match the next frame.
std::size_t verifyCrashImage(std::span<const char> image, unsigned maxHotFrames)
{
    const auto baselineBytes = kCrashBaseline * kFrameSize;
    require(image.size() >= baselineBytes, "synced baseline was lost");
    require(image.size() <= baselineBytes + maxHotFrames * kFrameSize,
            "crash image contains unexpected extra bytes");
    for (std::size_t offset = 0; offset < image.size(); offset += kFrameSize) {
        const auto index = offset / kFrameSize;
        const auto frame = index < kCrashBaseline ? record(901, index + 1)
                                                  : record(902, index - kCrashBaseline + 1);
        const auto count = std::min(kFrameSize, image.size() - offset);
        if (std::memcmp(image.data() + offset, frame.data(), count) != 0) {
            fail("crash image mismatch at byte " + std::to_string(offset));
        }
    }
    return (image.size() - baselineBytes) / kFrameSize;
}

void runCrashRestart(const fs::path &binary, std::string_view mode, bool killReader)
{
    require(!killReader || mode == "process", "Reader-only crash requires process mode");
    // Adopt the orphaned Reader so the harness can verify its exit and reap it.
    require(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0, systemError("set child subreaper"));
    TemporaryDirectory directory("telemetry-crash-restart-");
    const auto dataPath = directory.path() / "records.bin";
    const auto crashLog = directory.path() / "before-crash.log";
    const auto restartLog = directory.path() / "after-restart.log";
    std::size_t survivingHot = 0;
    std::vector<char> image;
    const auto port = allocatePort();
    try {
        {
            ServerProcess server(binary, mode, port, dataPath, crashLog, 100, kCrashSyncBytes);
            server.waitReady();
            const auto reader = mode == "process" ? readerPid(server) : server.pid();
            {
                auto baseline = connectClient(port);
                sendClient(baseline.get(), {901, kCrashBaseline, Behavior::Fast});
                finishClient(baseline.get(), 30);
            }
            waitForMetric(server, crashLog, "[reader-metrics]", "synced_bytes_total",
                          kCrashSyncBytes);
            require(verifyRecords(dataPath, {{901, kCrashBaseline}}) == kCrashBaseline,
                    "baseline verification failed");
            std::cout << "phase=baseline_synced bytes=" << kCrashSyncBytes << std::endl;

            if (mode == "process") {
                stopReaderForCrash(server, reader);
            }
            auto hot = connectClient(port);
            sendClient(hot.get(), {902, kCrashQueued, Behavior::Fast});
            waitForMetric(server, crashLog, "[metrics]", "accepted_total",
                          kCrashBaseline + kCrashQueued);
            if (mode == "process") {
                require(fs::file_size(dataPath) == kCrashSyncBytes,
                        "stopped Reader unexpectedly wrote queued frames");
            } else {
                std::array<Frame, kCrashExtra> extra{};
                for (std::size_t index = 0; index < extra.size(); ++index) {
                    extra[index] = record(902, kCrashQueued + index + 1);
                }
                sendAll(hot.get(), std::as_bytes(std::span{extra}));
                const auto tail = record(902, kCrashQueued + kCrashExtra + 1);
                sendAll(hot.get(), std::span{tail}.first(17));
            }

            std::cout << "phase=inject_crash mode=" << mode
                      << " target=" << (killReader ? "reader" : "server") << std::endl;
            require(kill(killReader ? reader : server.pid(), SIGKILL) == 0,
                    systemError("inject SIGKILL"));
            const auto status = server.waitExit(15s);
            if (killReader) {
                require(WIFEXITED(status) && WEXITSTATUS(status) != EXIT_SUCCESS,
                        "Server did not report Reader crash as failure");
                require(logContents(crashLog).find("[main] reader terminated by signal=") !=
                            std::string::npos,
                        "Reader crash not reported");
            } else {
                require(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
                        "Server did not die by SIGKILL");
                if (mode == "process") {
                    reapCrashedReader(reader);
                }
            }
            server.acceptCrashCleanup();
        }

        image = readFile(dataPath);
        const auto maxHot = kCrashQueued + (mode == "thread" ? kCrashExtra : 0U);
        survivingHot = verifyCrashImage(image, maxHot);
        if (mode == "process") {
            require(image.size() == kCrashSyncBytes, "queued IPC survived stopped Reader crash");
        }
        std::cout << "crash_image_bytes=" << image.size() << " hot_survived=" << survivingHot
                  << " hot_not_in_complete_image=" << maxHot - survivingHot
                  << " partial_tail_bytes=" << image.size() % kFrameSize << std::endl;

        // SIGKILL can leave an aligned file. Add a partial tail to exercise recovery.
        const auto completeBytes = image.size() - image.size() % kFrameSize;
        if (image.size() == completeBytes) {
            const auto tail = record(902, survivingHot + 1);
            std::ofstream output(dataPath, std::ios::binary | std::ios::app);
            require(static_cast<bool>(output), "cannot open synthetic tail");
            output.write(reinterpret_cast<const char*>(tail.data()), 17);
            output.close();
            require(static_cast<bool>(output), "cannot inject synthetic tail");
            require(fs::file_size(dataPath) == completeBytes + 17, "wrong synthetic tail size");
            std::cout << "phase=synthetic_partial_tail bytes=17" << std::endl;
        }
        image.resize(completeBytes);

        {
            ServerProcess server(binary, mode, port, dataPath, restartLog, 100, kCrashSyncBytes);
            server.waitReady();
            require(fs::file_size(dataPath) == completeBytes, "restart did not truncate tail");
            require(readFile(dataPath) == image, "restart modified complete crash prefix");
            require(logContents(restartLog).find("[storage] truncating partial tail:") !=
                        std::string::npos,
                    "missing tail recovery diagnostic");
            std::cout << "phase=restart_recovered bytes=" << completeBytes << std::endl;
            auto next = connectClient(port);
            sendClient(next.get(), {903, kRestartFrames, Behavior::Fast});
            finishClient(next.get(), 30);
            waitForFile(dataPath, completeBytes + kRestartFrames * kFrameSize, server, 30s);
            server.stopGracefully();
        }
        std::map<std::uint32_t, std::uint64_t> expected{{901, kCrashBaseline},
                                                        {903, kRestartFrames}};
        if (survivingHot != 0) {
            expected[902] = survivingHot;
        }
        const auto verified = verifyRecords(dataPath, expected);
        const auto finalImage = readFile(dataPath);
        require(std::equal(image.begin(), image.end(), finalImage.begin()),
                "restart did not preserve the exact crash prefix");
        const auto logs = logContents(restartLog);
        require(logs.find("[reader] EOF") != std::string::npos, "restarted Reader did not log EOF");
        require(metricEquals(logs, "[reader-metrics]", "synced_bytes_total",
                             kRestartFrames * kFrameSize),
                "restart did not report final sync of new records");
        std::cout << logContents(crashLog) << '\n' << logs << '\n';
        std::cout << "crash_restart mode=" << mode
                  << " target=" << (killReader ? "reader" : "server") << " frames=" << verified
                  << " verified=PASS\n";
    } catch (...) {
        for (const auto &path : {crashLog, restartLog}) {
            if (fs::exists(path)) {
                try {
                    std::cerr << path << ":\n" << logContents(path) << '\n';
                } catch (...) {
                }
            }
        }
        throw;
    }
}

void runClientLimit(const fs::path &binary, std::string_view mode, bool lowFdLimit)
{
    TemporaryDirectory directory("telemetry-client-limit-");
    const auto dataPath = directory.path() / "records.bin";
    const auto logPath = directory.path() / "server.log";
    try {
        const auto port = allocatePort();
        const unsigned limit = lowFdLimit ? 32U : 2U;
        ServerProcess server(binary, mode, port, dataPath, logPath, 100, 1024 * 1024,
                             lowFdLimit ? 4096U : 2U, lowFdLimit ? 64 : 0);
        server.waitReady();
        waitForMetric(server, logPath, "[metrics]", "clients_limit", limit);
        std::vector<Descriptor> clients;
        std::map<std::uint32_t, std::uint64_t> expected;
        for (unsigned index = 0; index < limit; ++index) {
            const auto sensor = 100U + index;
            clients.emplace_back(connectClient(port));
            sendFrame(clients.back().get(), record(sensor, 1));
            expected[sensor] = 1;
        }
        waitForMetric(server, logPath, "[metrics]", "accepted_total", limit);
        waitForMetric(server, logPath, "[metrics]", "clients_active", limit);

        // A successful TCP handshake is not admission to the application.
        for (unsigned index = 0; index < 3; ++index) {
            auto excess = connectClient(port);
            waitForPeerClose(excess.get(), true);
        }
        waitForMetric(server, logPath, "[metrics]", "clients_rejected_total", 3);
        // Existing connections remain usable at the limit.
        sendFrame(clients.back().get(), record(100U + limit - 1, 2));
        ++expected[100U + limit - 1];
        finishClient(clients.front().get());
        clients.erase(clients.begin());
        {
            auto replacement = connectClient(port);
            sendFrame(replacement.get(), record(500, 1));
            finishClient(replacement.get());
            expected[500] = 1;
        }
        for (const auto &client : clients) {
            finishClient(client.get());
        }
        waitForFile(dataPath, (static_cast<std::uint64_t>(limit) + 2) * kFrameSize, server);
        server.stopGracefully();
        const auto logs = logContents(logPath);
        require(metricEquals(logs, "[metrics]", "clients_rejected_total", 3),
                "incorrect rejected connection count");
        require(logs.find("descriptor exhaustion during accept") == std::string::npos,
                "connection limit failed to preserve descriptor headroom");
        const auto verified = verifyRecords(dataPath, expected);
        std::cout << logs << '\n'
                  << "client_limit mode=" << mode << " limit=" << limit
                  << " rejected=3 frames=" << verified << " verified=PASS\n";
    } catch (...) {
        try {
            std::cerr << logContents(logPath) << '\n';
        } catch (...) {
        }
        throw;
    }
}

void expectConnectionRefused(std::uint16_t port, const char* host)
{
    Descriptor sock(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    require(sock.get() >= 0, systemError("socket refusal probe"));
    timeval timeout{5, 0};
    require(setsockopt(sock.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0,
            systemError("setsockopt"));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    require(inet_pton(AF_INET, host, &address.sin_addr) == 1, "invalid refusal probe address");
    const int result = connect(sock.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address));
    const int error = errno;
    require(result == -1 && error == ECONNREFUSED, "connection was not refused on unbound address");
}

void runBindAddress(const fs::path &binary, std::string_view mode)
{
    struct Scenario {
        const char* option;
        const char* expectedAddress;
        const char* allowed;
        const char* second;
        bool wildcard;
    };
    const Scenario scenarios[] = {
        {"", "127.0.0.1", "127.0.0.1", "127.0.0.2", false},
        {"127.0.0.2", "127.0.0.2", "127.0.0.2", "127.0.0.1", false},
        {"0.0.0.0", "0.0.0.0", "127.0.0.1", "127.0.0.2", true},
    };
    for (const auto &scenario : scenarios) {
        TemporaryDirectory directory("telemetry-bind-");
        const auto dataPath = directory.path() / "records.bin";
        const auto logPath = directory.path() / "server.log";
        try {
            const auto port = allocatePort();
            ServerProcess server(binary, mode, port, dataPath, logPath, 0, 1024 * 1024, 256, 0,
                                 scenario.option);
            server.waitReady();
            const auto expectedLog = std::string("[server] listening on ") +
                                     scenario.expectedAddress + ":" + std::to_string(port);
            require(logContents(logPath).find(expectedLog) != std::string::npos,
                    "incorrect listening address log");
            std::map<std::uint32_t, std::uint64_t> expected{{701, 1}};
            {
                auto client = connectClient(port, scenario.allowed);
                sendFrame(client.get(), record(701, 1));
                finishClient(client.get());
            }
            if (scenario.wildcard) {
                auto client = connectClient(port, scenario.second);
                sendFrame(client.get(), record(702, 1));
                finishClient(client.get());
                expected[702] = 1;
            } else {
                expectConnectionRefused(port, scenario.second);
            }
            waitForFile(dataPath, expected.size() * kFrameSize, server);
            server.stopGracefully();
            const auto verified = verifyRecords(dataPath, expected);
            const auto logs = logContents(logPath);
            require(logs.find(" from 127.") != std::string::npos, "missing IPv4 peer address");
            require(logs.find(" from unknown:") == std::string::npos, "unexpected peer fallback");
            std::cout << logs << '\n'
                      << "bind_address mode=" << mode << " address=" << scenario.expectedAddress
                      << " frames=" << verified << " verified=PASS\n";
        } catch (...) {
            try {
                std::cerr << logContents(logPath) << '\n';
            } catch (...) {
            }
            throw;
        }
    }
}

unsigned parseRounds(std::string_view input)
{
    unsigned rounds = 0;
    const auto result = std::from_chars(input.data(), input.data() + input.size(), rounds);
    require(result.ec == std::errc{} && result.ptr == input.data() + input.size() && rounds >= 1 &&
                rounds <= kMaxSoakRounds,
            "soak rounds must be in 1..64");
    return rounds;
}

} // namespace

int main(int argc, char* argv[])
{
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--self-test") {
            verifierSelfTest();
            return 0;
        }
        const auto scenario = argc >= 3 ? std::string_view(argv[2]) : std::string_view{};
        if ((argc != 4 && !(argc == 5 && scenario == "--soak")) ||
            (scenario != "--mode" && scenario != "--protocol" && scenario != "--stress" &&
             scenario != "--soak" && scenario != "--backpressure" &&
             scenario != "--crash-restart" && scenario != "--reader-crash-restart" &&
             scenario != "--client-limit" && scenario != "--fd-limit" &&
             scenario != "--bind-address" && scenario != "--compat-v1")) {
            std::cerr
                << "Usage: telemetry-multi-client-test [--self-test | SERVER "
                   "--mode|--protocol|--stress|--soak|--backpressure|--crash-restart|"
                   "--reader-crash-restart|--client-limit|--fd-limit|--bind-address|--compat-v1 "
                   "process|thread "
                   "[SOAK_ROUNDS]]\n";
            return 2;
        }
        const fs::path binary = fs::absolute(argv[1]);
        require(fs::is_regular_file(binary), "compiled Server binary not found");
        const std::string_view mode = argv[3];
        require(mode == "process" || mode == "thread", "invalid Reader mode");
        if (scenario == "--compat-v1") {
            runV1Compatibility(binary, mode);
        } else if (scenario == "--protocol") {
            runProtocolMode(binary, mode);
        } else if (scenario == "--mode") {
            runMode(binary, mode);
        } else if (scenario == "--crash-restart" || scenario == "--reader-crash-restart") {
            runCrashRestart(binary, mode, scenario == "--reader-crash-restart");
        } else if (scenario == "--client-limit" || scenario == "--fd-limit") {
            runClientLimit(binary, mode, scenario == "--fd-limit");
        } else if (scenario == "--bind-address") {
            runBindAddress(binary, mode);
        } else {
            const unsigned rounds = argc == 5 ? parseRounds(argv[4]) : kDefaultSoakRounds;
            runLongMode(binary, mode, scenario, rounds);
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "multi-client C++20 integration test FAILED: " << error.what() << '\n';
        return 1;
    }
}
