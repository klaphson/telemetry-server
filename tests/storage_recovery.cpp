// Stage 27: deterministic Linux storage restart and write-failure scenarios.
#include "FileStore.hpp"
#include "TelemetryCodec.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using telemetry::protocol::encode;
using telemetry::protocol::Frame;
using telemetry::protocol::kFrameSize;
using telemetry::protocol::TelemetryRecord;
using namespace std::chrono_literals;

void check(bool condition, std::string_view message)
{
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

class TemporaryDirectory
{
  public:
    TemporaryDirectory()
    {
        std::string path = (fs::temp_directory_path() / "telemetry-recovery-XXXXXX").string();
        check(mkdtemp(path.data()) != nullptr, "mkdtemp failed");
        m_path = path;
    }
    ~TemporaryDirectory()
    {
        std::error_code error;
        fs::remove_all(m_path, error);
    }
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    [[nodiscard]] fs::path file(std::string_view name) const
    {
        return m_path / std::string(name);
    }
    [[nodiscard]] const fs::path &path() const
    {
        return m_path;
    }

  private:
    fs::path m_path;
};

Frame frame(std::uint64_t sequence)
{
    return encode(TelemetryRecord{.sensorId = 7,
                                  .metricId = 3,
                                  .timestampNs = sequence,
                                  .value = static_cast<double>(sequence)});
}

std::vector<std::byte> readBytes(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    check(static_cast<bool>(input), "cannot read persisted file");
    const std::vector<char> raw{std::istreambuf_iterator<char>{input},
                                std::istreambuf_iterator<char>{}};
    std::vector<std::byte> bytes(raw.size());
    std::transform(raw.begin(), raw.end(), bytes.begin(),
                   [](char value) { return static_cast<std::byte>(value); });
    return bytes;
}

void expectFrames(const fs::path &path, std::span<const std::uint64_t> sequences)
{
    const auto bytes = readBytes(path);
    check(bytes.size() == sequences.size() * kFrameSize, "unexpected file length");
    for (std::size_t i = 0; i < sequences.size(); ++i) {
        const auto expected = frame(sequences[i]);
        check(std::memcmp(bytes.data() + i * kFrameSize, expected.data(), kFrameSize) == 0,
              "unexpected record bytes or order");
    }
}

// The subprocess calls _exit() to emulate an abrupt process death.
void runChild(int (*function)(const fs::path &), const fs::path &path)
{
    const pid_t pid = fork();
    check(pid >= 0, "fork failed");
    if (pid == 0) {
        try {
            _exit(function(path));
        } catch (...) {
            _exit(99);
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    int status = 0;
    while (true) {
        const pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid) {
            check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                  "fault-injection subprocess failed");
            return;
        }
        check(result == 0 || (result == -1 && errno == EINTR), "waitpid failed");
        if (std::chrono::steady_clock::now() >= deadline) {
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            throw std::runtime_error("fault-injection subprocess timed out");
        }
        std::this_thread::sleep_for(10ms);
    }
}

int childWritesPartialTail(const fs::path &path)
{
    FileStore store{
        FileStoreConfig{.maxSegmentBytes = 4 * kFrameSize, .syncEveryBytes = kFrameSize}};
    if (!store.openFile(path.string()) || !store.appendFrame(frame(1)) || !store.sync()) {
        return 1;
    }
    const int fd = open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd == -1) {
        return 2;
    }
    const Frame incomplete = frame(2);
    const bool partial = write(fd, incomplete.data(), 11) == 11;
    const bool synced = fsync(fd) == 0;
    close(fd);
    return partial && synced ? 0 : 3;
}

void restartRecovery()
{
    TemporaryDirectory directory;
    const auto path = directory.file("telemetry.bin");
    runChild(childWritesPartialTail, path);
    check(fs::file_size(path) == kFrameSize + 11, "truncated tail was not created");

    {
        FileStore store{
            FileStoreConfig{.maxSegmentBytes = 4 * kFrameSize, .syncEveryBytes = kFrameSize}};
        check(store.openFile(path.string()), "FileStore failed to reopen a partial file");
        check(fs::file_size(path) == kFrameSize, "partial tail was not removed");
        check(store.appendFrame(frame(2)), "append after recovery failed");
        check(store.sync(), "sync after recovery failed");
    }
    const std::array<std::uint64_t, 2> expected{1, 2};
    expectFrames(path, expected);
}

void rotationAcrossRestarts()
{
    TemporaryDirectory directory;
    const auto path = directory.file("telemetry.bin");
    const FileStoreConfig config{.maxSegmentBytes = 2 * kFrameSize, .syncEveryBytes = kFrameSize};
    for (std::uint64_t first = 1; first <= 5; first += 2) {
        FileStore store(config);
        check(store.openFile(path.string()), "rotation reopen failed");
        check(store.appendFrame(frame(first)), "rotation append failed");
        if (first < 5) {
            check(store.appendFrame(frame(first + 1)), "rotation second append failed");
        }
        check(store.sync(), "rotation sync failed");
    }

    const std::array<std::uint64_t, 1> active{5};
    expectFrames(path, active);
    std::vector<std::vector<std::byte>> archives;
    for (const auto &entry : fs::directory_iterator(directory.path())) {
        const auto name = entry.path().filename().string();
        if (name.starts_with("telemetry.bin.") && name.ends_with(".segment")) {
            archives.push_back(readBytes(entry.path()));
        }
    }
    check(archives.size() == 2, "missing rotated archives after restarts");
    const auto expectedArchive = [&](std::uint64_t first) {
        std::vector<std::byte> bytes;
        for (const auto number : {first, first + 1}) {
            const Frame record = frame(number);
            bytes.insert(bytes.end(), record.begin(), record.end());
        }
        return bytes;
    };
    const auto firstArchive = expectedArchive(1);
    const auto secondArchive = expectedArchive(3);
    check(std::find(archives.begin(), archives.end(), firstArchive) != archives.end(),
          "first archive missing or corrupted");
    check(std::find(archives.begin(), archives.end(), secondArchive) != archives.end(),
          "second archive missing or corrupted");
}

int childRunsIntoFileLimit(const fs::path &path)
{
    FileStore store{FileStoreConfig{.maxSegmentBytes = 4 * kFrameSize, .syncEveryBytes = 0}};
    if (!store.openFile(path.string())) {
        return 1;
    }
    if (signal(SIGXFSZ, SIG_IGN) == SIG_ERR) {
        return 2;
    }
    const rlimit limit{static_cast<rlim_t>(kFrameSize + 11), static_cast<rlim_t>(kFrameSize + 11)};
    if (setrlimit(RLIMIT_FSIZE, &limit) != 0) {
        return 3;
    }
    std::array<Frame, 3> records{frame(1), frame(2), frame(3)};
    const auto batch = std::as_bytes(std::span{records});
    // A partial write followed by EFBIG must be reported, not accepted.
    return store.appendFrames(batch) ? 4 : 0;
}

void recoverAfterWriteFailure()
{
    TemporaryDirectory directory;
    const auto path = directory.file("telemetry.bin");
    runChild(childRunsIntoFileLimit, path);
    check(fs::file_size(path) == kFrameSize + 11, "RLIMIT_FSIZE did not produce a truncated frame");
    {
        FileStore store{
            FileStoreConfig{.maxSegmentBytes = 4 * kFrameSize, .syncEveryBytes = kFrameSize}};
        check(store.openFile(path.string()), "recover after write error failed");
        check(fs::file_size(path) == kFrameSize, "write error tail was not truncated");
        check(store.appendFrame(frame(2)), "append after write failure recovery failed");
        check(store.sync(), "sync after write failure recovery failed");
    }
    const std::array<std::uint64_t, 2> expected{1, 2};
    expectFrames(path, expected);
}

void storagePathSafety()
{
    TemporaryDirectory directory;
    const auto target = directory.file("original.bin");
    {
        FileStore store;
        check(store.openFile(target.string()), "cannot create target");
        check(store.appendFrame(frame(1)), "cannot write target");
        check(store.sync(), "cannot sync target");
    }
    // Unsafe inodes must be rejected before recovery can truncate their tail.
    {
        std::ofstream output(target, std::ios::binary | std::ios::app);
        const auto incomplete = frame(2);
        output.write(reinterpret_cast<const char*>(incomplete.data()), 11);
        output.close();
        check(static_cast<bool>(output), "cannot create partial target tail");
    }
    const auto original = readBytes(target);
    check(original.size() == kFrameSize + 11, "missing partial tail");
    const auto reject = [&](const fs::path &path) {
        FileStore store;
        check(!store.openFile(path.string()), "unsafe path was accepted");
        check(!store.appendFrame(frame(2)), "failed open left writable descriptor");
        check(readBytes(target) == original, "rejected path modified original file");
    };

    const auto symlink = directory.file("symlink.bin");
    fs::create_symlink(target, symlink);
    reject(symlink);
    const auto missing = directory.file("missing.bin");
    const auto dangling = directory.file("dangling.bin");
    fs::create_symlink(missing, dangling);
    reject(dangling);
    check(!fs::exists(missing), "dangling symlink target was created");

    const auto hardlink = directory.file("hardlink.bin");
    fs::create_hard_link(target, hardlink);
    reject(hardlink);
    reject(target);
    fs::remove(hardlink);

    const auto fifo = directory.file("fifo");
    check(mkfifo(fifo.c_str(), 0600) == 0, "cannot create FIFO");
    reject(fifo);
    const int reader = open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    check(reader >= 0, "cannot open FIFO reader");
    {
        FileStore store;
        const bool opened = store.openFile(fifo.string());
        const bool appended = store.appendFrame(frame(2));
        close(reader);
        check(!opened && !appended, "FIFO with reader was accepted");
    }

    check(chmod(target.c_str(), 0660) == 0, "cannot set group write");
    reject(target);
    check(chmod(target.c_str(), 0642) == 0, "cannot set world write");
    reject(target);
    check(chmod(target.c_str(), 0640) == 0, "cannot restore permissions");
    {
        FileStore store;
        check(store.openFile(target.string()), "safe file could not be reopened");
        check(fs::file_size(target) == kFrameSize, "safe recovery did not truncate tail");
        check(store.appendFrame(frame(2)), "safe file append failed");
        check(store.sync(), "safe file sync failed");
    }
    const std::array<std::uint64_t, 2> expected{1, 2};
    expectFrames(target, expected);

    // Check new active and rotated segment permissions under a permissive umask.
    const auto rotating = directory.file("rotating.bin");
    const mode_t previous = umask(0);
    {
        const FileStoreConfig config{.maxSegmentBytes = kFrameSize, .syncEveryBytes = kFrameSize};
        FileStore store{config};
        const bool success = store.openFile(rotating.string()) && store.appendFrame(frame(1)) &&
                             store.appendFrame(frame(2)) && store.sync();
        umask(previous);
        check(success, "permission rotation failed");
    }
    unsigned count = 0;
    for (const auto &entry : fs::directory_iterator(directory.path())) {
        if (entry.path().filename().string().starts_with("rotating.bin")) {
            struct stat status {
            };
            check(stat(entry.path().c_str(), &status) == 0, "stat failed");
            check((status.st_mode & 0777) == 0640, "unexpected new segment permissions");
            ++count;
        }
    }
    check(count == 2, "expected active and archived segment");
}

} // namespace

int main(int argc, char* argv[])
{
    try {
        if (argc != 2) {
            std::cerr << "Usage: telemetry-storage-recovery-test "
                         "restart|rotation|write-failure|path-safety\n";
            return 2;
        }
        const std::string_view scenario{argv[1]};
        if (scenario == "restart") {
            restartRecovery();
        } else if (scenario == "rotation") {
            rotationAcrossRestarts();
        } else if (scenario == "write-failure") {
            recoverAfterWriteFailure();
        } else if (scenario == "path-safety") {
            storagePathSafety();
        } else {
            throw std::runtime_error("unknown test scenario");
        }
        std::cout << "scenario=" << scenario << " PASS\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "storage recovery test FAILED: " << error.what() << '\n';
        return 1;
    }
}
