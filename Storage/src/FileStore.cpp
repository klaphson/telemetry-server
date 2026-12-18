#include "FileStore.hpp"
#include "Log.hpp"
#include "TelemetryCodec.hpp"

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <span>
#include <string>
#include <string_view>

using telemetry::logging::logInfo;

namespace
{
using Clock = std::chrono::steady_clock;

std::uint64_t elapsedMicroseconds(Clock::time_point start)
{
    return static_cast<std::uint64_t>(
        std::chrono::ceil<std::chrono::microseconds>(Clock::now() - start).count());
}
} // namespace

FileStore::FileStore(FileStoreConfig config) : m_config(config) {}

FileStore::~FileStore()
{
    if (m_fd != -1) {
        close(m_fd);
    }
    if (m_directoryFd != -1) {
        close(m_directoryFd);
    }
}

bool FileStore::openFile(std::string_view path)
{
    if (m_fd != -1 || m_directoryFd != -1) {

        std::cerr << "[storage] file already open\n";

        return false;
    }

    if (!validateConfig()) {
        return false;
    }

    if (!openDirectory(path)) {
        return false;
    }

    if (!openActiveFile()) {
        return false;
    }

    logInfo() << "[storage] opened " << m_directoryPath << '/' << m_fileName << '\n';

    return true;
}

bool FileStore::appendFrame(std::span<const std::byte> frame)
{
    return appendFrames(frame);
}

bool FileStore::appendFrames(std::span<const std::byte> frames)
{
    using telemetry::protocol::kFrameSize;

    if (m_fd == -1) {
        return false;
    }

    if (frames.empty() || frames.size() % kFrameSize != 0) {
        std::cerr << "[storage] invalid frame batch size=" << frames.size() << '\n';
        return false;
    }

    std::size_t offset = 0;
    while (offset < frames.size()) {
        // A full segment remains active until another frame is appended.
        // Rotate before writing the first frame that exceeds the limit.
        if (m_currentSize >= m_config.maxSegmentBytes) {
            if (!rotate()) {
                return false;
            }
        }

        const std::size_t remainingSegmentBytes = m_config.maxSegmentBytes - m_currentSize;
        std::size_t chunkBytes = std::min(frames.size() - offset, remainingSegmentBytes);

        // Preserve the original frame-level fdatasync cadence. The threshold
        // may be unaligned, so round up to the next complete frame.
        if (m_config.syncEveryBytes != 0) {
            if (m_unsyncedBytes >= m_config.syncEveryBytes) {
                if (!sync()) {
                    return false;
                }
            }
            const std::size_t untilSync = m_config.syncEveryBytes - m_unsyncedBytes;
            if (untilSync < chunkBytes) {
                const std::size_t framesUntilSync = 1 + (untilSync - 1) / kFrameSize;
                chunkBytes = framesUntilSync * kFrameSize;
            }
        }

        std::size_t writtenBytes = 0;
        while (writtenBytes < chunkBytes) {
            const auto start = m_config.measureLatency ? Clock::now() : Clock::time_point{};
            const ssize_t written =
                write(m_fd, frames.data() + offset + writtenBytes, chunkBytes - writtenBytes);

            if (written > 0) {
                if (m_config.measureLatency) {
                    m_writeLatency.record(elapsedMicroseconds(start));
                }
                writtenBytes += static_cast<std::size_t>(written);
                m_metrics.writtenBytes += static_cast<std::uint64_t>(written);
                continue;
            }
            if (written == -1 && errno == EINTR) {
                continue;
            }

            perror("write telemetry file");
            return false;
        }

        offset += chunkBytes;
        m_currentSize += chunkBytes;
        m_unsyncedBytes += chunkBytes;

        if (m_config.syncEveryBytes != 0 && m_unsyncedBytes >= m_config.syncEveryBytes) {
            if (!sync()) {
                return false;
            }
        }
    }

    return true;
}

bool FileStore::sync()
{
    if (m_fd == -1) {
        return false;
    }

    while (true) {
        const auto start = m_config.measureLatency ? Clock::now() : Clock::time_point{};
        if (fdatasync(m_fd) == 0) {
            if (m_config.measureLatency) {
                m_syncLatency.record(elapsedMicroseconds(start));
            }
            m_unsyncedBytes = 0;
            // Rotation syncs the old segment before opening the next one.
            m_metrics.syncedBytes = m_metrics.writtenBytes;
            ++m_metrics.successfulSyncs;
            return true;
        }

        if (errno == EINTR) {
            continue;
        }

        perror("fdatasync telemetry file");
        return false;
    }
}

bool FileStore::validateConfig() const
{
    using telemetry::protocol::kFrameSize;

    if (m_config.maxSegmentBytes < kFrameSize) {
        std::cerr << "[storage] segment size smaller than frame\n";

        return false;
    }

    if (m_config.maxSegmentBytes % kFrameSize != 0) {

        std::cerr << "[storage] segment size must be " << "a multiple of frame size\n";

        return false;
    }

    if (m_config.syncEveryBytes != 0 && m_config.syncEveryBytes > m_config.maxSegmentBytes) {

        std::cerr << "[storage] sync interval exceeds " << "segment size\n";

        return false;
    }

    return true;
}

bool FileStore::openDirectory(std::string_view path)
{
    if (path.find('\0') != std::string_view::npos) {
        std::cerr << "[storage] invalid data file path\n";
        return false;
    }
    const std::filesystem::path fullPath{std::string{path}};

    const auto fileName = fullPath.filename();

    if (fileName.empty()) {
        std::cerr << "[storage] invalid data file path\n";

        return false;
    }

    auto parent = fullPath.parent_path();

    if (parent.empty()) {
        parent = ".";
    }

    m_directoryPath = parent.string();

    m_fileName = fileName.string();

    m_directoryFd = open(m_directoryPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (m_directoryFd == -1) {
        perror("open storage directory");
        return false;
    }

    return true;
}

bool FileStore::openActiveFile()
{
    bool created = false;

    // Never follow the final symlink. Nonblocking open avoids waiting on a
    // FIFO before fstat can reject it; it has no effect on regular file I/O.
    constexpr int flags = O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY;
    m_fd = openat(m_directoryFd, m_fileName.c_str(), flags | O_CREAT | O_EXCL, 0640);

    if (m_fd >= 0) {
        created = true;
    } else if (errno == EEXIST) {
        m_fd = openat(m_directoryFd, m_fileName.c_str(), flags);

        if (m_fd == -1) {
            perror("open existing telemetry file");
            return false;
        }
    } else {
        perror("create telemetry file");
        return false;
    }

    if (created) {
        if (!syncDirectory()) {
            (void)closeActiveFile();
            return false;
        }
    }

    if (!recoverPartialFrame()) {
        (void)closeActiveFile();
        return false;
    }

    return true;
}

bool FileStore::recoverPartialFrame()
{
    using telemetry::protocol::kFrameSize;

    struct stat status {
    };

    if (fstat(m_fd, &status) == -1) {
        perror("fstat telemetry file");
        return false;
    }

    if (!S_ISREG(status.st_mode)) {
        std::cerr << "[storage] data path is not " << "a regular file\n";

        return false;
    }

    // Check the opened inode before recovery can truncate it.
    if (status.st_uid != geteuid() || status.st_nlink != 1 ||
        (status.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        std::cerr << "[storage] unsafe file ownership, link count or write permissions\n";
        return false;
    }

    if (status.st_size < 0) {
        return false;
    }

    const auto frameSize = static_cast<off_t>(kFrameSize);

    const off_t remainder = status.st_size % frameSize;

    off_t validSize = status.st_size;

    if (remainder != 0) {
        validSize -= remainder;

        std::cerr << "[storage] truncating partial tail: " << remainder << " bytes\n";

        if (ftruncate(m_fd, validSize) == -1) {
            perror("ftruncate telemetry file");
            return false;
        }

        if (!sync()) {
            return false;
        }
    }

    m_currentSize = static_cast<std::size_t>(validSize);

    return true;
}

bool FileStore::rotate()
{
    if (m_fd == -1) {
        return false;
    }

    if (!sync()) {
        return false;
    }

    if (!closeActiveFile()) {
        return false;
    }

    const std::string archiveName = makeArchiveName();

    if (archiveName.empty()) {
        return false;
    }

    if (renameat(m_directoryFd, m_fileName.c_str(), m_directoryFd, archiveName.c_str()) == -1) {

        perror("rename telemetry segment");
        return false;
    }

    if (!syncDirectory()) {
        return false;
    }

    m_currentSize = 0;
    m_unsyncedBytes = 0;

    if (!openActiveFile()) {
        return false;
    }

    logInfo() << "[storage] rotated " << m_fileName << " -> " << archiveName << '\n';

    return true;
}

bool FileStore::syncDirectory() const
{
    if (m_directoryFd == -1) {
        return false;
    }

    while (true) {
        if (fsync(m_directoryFd) == 0) {
            return true;
        }

        if (errno == EINTR) {
            continue;
        }

        perror("fsync storage directory");
        return false;
    }
}

std::string FileStore::makeArchiveName()
{
    timespec time{};

    if (clock_gettime(CLOCK_REALTIME, &time) == -1) {
        perror("clock_gettime");
        return {};
    }

    return m_fileName + "." + std::to_string(time.tv_sec) + "." + std::to_string(time.tv_nsec) +
           "." + std::to_string(m_rotationSequence++) + ".segment";
}

bool FileStore::closeActiveFile()
{
    if (m_fd == -1) {
        return true;
    }

    const int fd = m_fd;
    m_fd = -1;

    if (close(fd) == -1) {
        perror("close telemetry file");
        return false;
    }

    return true;
}
