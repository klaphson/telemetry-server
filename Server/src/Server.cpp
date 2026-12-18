#include "Server.hpp"
#include "EventFd.hpp"
#include "Log.hpp"
#include "SharedRingBuffer.hpp"
#include "TelemetryCodec.hpp"
#include "TelemetryRecord.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>

using telemetry::logging::logInfo;

namespace
{

constexpr int kMaxEvents = 64;
constexpr unsigned kMaxAcceptAttempts = 64;
constexpr rlim_t kReservedDescriptors = 32;
constexpr std::size_t kReadBufferSize = 4096;
constexpr std::size_t kMaxClientBuffer = 64 * 1024;
constexpr std::size_t kPauseIngressBytes = 3 * 1024 * 1024;
constexpr std::size_t kResumeIngressBytes = 1 * 1024 * 1024;

bool notifyReady(std::string_view endpoint)
{
    if (endpoint.empty()) {
        return true;
    }

    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const bool abstract = endpoint.front() == '@';
    const auto bytes = endpoint.size() + (abstract ? 0U : 1U);
    if ((!abstract && endpoint.front() != '/') || endpoint.size() < 2 ||
        bytes > sizeof(address.sun_path)) {
        std::cerr << "[server] invalid NOTIFY_SOCKET\n";
        return false;
    }
    std::memcpy(address.sun_path, endpoint.data(), endpoint.size());
    if (abstract) {
        address.sun_path[0] = '\0';
    }
    const auto length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + bytes);
    const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd == -1) {
        perror("socket NOTIFY_SOCKET");
        return false;
    }
    constexpr std::string_view message = "READY=1";
    ssize_t sent;
    do {
        sent = sendto(fd, message.data(), message.size(), MSG_NOSIGNAL,
                      reinterpret_cast<const sockaddr*>(&address), length);
    } while (sent == -1 && errno == EINTR);
    if (sent == -1) {
        perror("sendto NOTIFY_SOCKET");
    }
    close(fd);
    return sent == static_cast<ssize_t>(message.size());
}

} // namespace

Server::Server(ServerConfig config) : m_config(config), m_clients() {}

Server::~Server()
{
    for (const auto &[fd, client] : m_clients) {
        close(fd);
    }
}

int Server::run(SharedRingBuffer &ring, int dataReadyFd, int spaceReadyFd, int signalFd,
                pid_t readerPid, const ReaderCompletion* readerCompletion)
{
    // Leave headroom for the listener, epoll, IPC, logs and storage.
    // Inherited descriptors or system-wide exhaustion can still cause EMFILE/ENFILE.
    rlimit limits{};
    if (getrlimit(RLIMIT_NOFILE, &limits) == -1) {
        perror("getrlimit(RLIMIT_NOFILE)");
        return EXIT_FAILURE;
    }
    if (m_config.maxClients == 0 || m_config.maxClients > 4096 ||
        limits.rlim_cur <= kReservedDescriptors) {
        std::cerr << "[server] invalid client limit or insufficient descriptor headroom\n";
        return EXIT_FAILURE;
    }
    m_clientLimit = m_config.maxClients;
    if (limits.rlim_cur != RLIM_INFINITY) {
        m_clientLimit = static_cast<std::uint32_t>(
            std::min<rlim_t>(m_config.maxClients, limits.rlim_cur - kReservedDescriptors));
    }

    int listen_fd = createSocket();

    if (listen_fd == -1) {
        perror("createSocket");
        return EXIT_FAILURE;
    }

    if (!setSocketOptions(listen_fd)) {
        perror("setsockopt");
        close(listen_fd);
        return EXIT_FAILURE;
    }

    if (!bindSocket(listen_fd)) {
        perror("bindSocket");
        close(listen_fd);
        return EXIT_FAILURE;
    }

    const int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd == -1) {
        perror("epoll_create1");
        close(listen_fd);
        return EXIT_FAILURE;
    }

    if (!addEpollFd(epoll_fd, spaceReadyFd, EPOLLIN | EPOLLERR | EPOLLHUP)) {

        perror("epoll_ctl ADD spaceReady");
        close(epoll_fd);
        close(listen_fd);
        return EXIT_FAILURE;
    }

    if (!addEpollFd(epoll_fd, signalFd, EPOLLIN | EPOLLERR | EPOLLHUP)) {
        perror("epoll_ctl ADD signal");
        close(epoll_fd);
        close(listen_fd);
        return EXIT_FAILURE;
    }

    if (readerCompletion != nullptr && !addEpollFd(epoll_fd, readerCompletion->fd, EPOLLIN)) {
        perror("epoll_ctl ADD readerDone");
        close(epoll_fd);
        close(listen_fd);
        return EXIT_FAILURE;
    }

    std::array<epoll_event, kMaxEvents> events{};

    logInfo() << "[server] pid=" << getpid() << '\n'
              << "[server] client limit=" << m_clientLimit << " configured=" << m_config.maxClients
              << '\n';

    bool listening = false;
    State state = State::Running;
    int result = EXIT_FAILURE;
    bool running = true;
    bool ingressPaused = false;

    // Opt-in periodic reporting. Counters describe accepted ingress into IPC,
    // NOT records durably stored by the Reader.
    using Clock = std::chrono::steady_clock;
    const auto interval = std::chrono::milliseconds(m_config.statsIntervalMs);
    auto previousSample = Clock::now();
    auto nextSample = previousSample + interval;
    std::uint64_t previousAccepted = 0;
    std::uint64_t lastHeartbeat = 0;
    auto lastHeartbeatObservation = previousSample;
    const auto stallThreshold = std::max(std::chrono::milliseconds{3000}, interval * 3);
    const auto reportMetrics = [&](Clock::time_point now, bool force) {
        if (m_config.statsIntervalMs == 0 || (!force && now < nextSample)) {
            return;
        }
        const auto elapsedMs = std::max<std::int64_t>(
            1, std::chrono::duration_cast<std::chrono::milliseconds>(now - previousSample).count());
        const double rate = static_cast<double>(m_acceptedFrames - previousAccepted) * 1000.0 /
                            static_cast<double>(elapsedMs);
        const std::size_t pending = ring.pendingBytes();
        const auto heartbeat = ring.readerHeartbeat();
        if (heartbeat != lastHeartbeat) {
            lastHeartbeat = heartbeat;
            lastHeartbeatObservation = now;
        }
        const auto heartbeatAge = now - lastHeartbeatObservation;
        const char* readerHealth = heartbeatAge >= stallThreshold
                                       ? "suspected_stall"
                                       : (heartbeat == 0 ? "starting" : "responsive");
        const auto heartbeatAgeMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(heartbeatAge).count();
        std::ostringstream report;
        report << "[metrics] accepted_total=" << m_acceptedFrames
               << " accepted_per_sec=" << std::fixed << std::setprecision(1) << rate
               << " clients_active=" << m_clients.size() << " ring_pending_bytes=" << pending
               << " clients_limit=" << m_clientLimit
               << " clients_rejected_total=" << m_rejectedClients << " ring_fill_percent="
               << (100.0 * static_cast<double>(pending) /
                   static_cast<double>(SharedRingBuffer::capacityBytes))
               << " backpressure_pauses=" << m_backpressurePauses
               << " backpressure_resumes=" << m_backpressureResumes
               << " protocol_errors=" << m_protocolErrors << " reader_heartbeat_seq=" << heartbeat
               << " reader_heartbeat_age_ms=" << heartbeatAgeMs
               << " reader_stall_threshold_ms=" << stallThreshold.count()
               << " reader_health=" << readerHealth;
        logInfo() << report.str() << '\n';
        previousSample = now;
        previousAccepted = m_acceptedFrames;
        nextSample = now + interval;
    };

    // Preserve completion polling for the threaded Reader. Otherwise epoll
    // sleeps until the next metrics deadline or an actual event arrives.
    const int readerPollTimeoutMs = readerCompletion != nullptr ? 250 : -1;

    while (running) {
        if (readerCompletion != nullptr) {
            const int status = readerCompletion->result.load(std::memory_order_acquire);
            if (status != ReaderCompletion::pending) {
                std::cerr << "[server] reader thread stopped code=" << status << '\n';
                break;
            }
        }

        if (state == State::Draining && ring.empty()) {

            result = EXIT_SUCCESS;
            break;
        }

        int waitTimeoutMs = readerPollTimeoutMs;
        if (m_config.statsIntervalMs != 0) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(nextSample - Clock::now())
                    .count();
            const int metricsTimeoutMs = static_cast<int>(std::clamp<std::int64_t>(
                remaining, 0, static_cast<std::int64_t>(m_config.statsIntervalMs)));
            if (waitTimeoutMs < 0 || metricsTimeoutMs < waitTimeoutMs) {
                waitTimeoutMs = metricsTimeoutMs;
            }
        }
        const int ready =
            epoll_wait(epoll_fd, events.data(), static_cast<int>(events.size()), waitTimeoutMs);

        if (ready == -1) {
            if (errno == EINTR) {
                continue;
            }

            perror("epoll_wait");
            break;
        }

        bool spaceAvailable = false;
        for (int i = 0; i < ready; ++i) {
            const auto &event = events[static_cast<std::size_t>(i)];

            if (readerCompletion != nullptr && event.data.fd == readerCompletion->fd) {
                if ((event.events & EPOLLIN) != 0U &&
                    (event.events & (EPOLLERR | EPOLLHUP)) == 0U &&
                    telemetry::ipc::consumeEvent(readerCompletion->fd)) {
                    std::cerr << "[server] reader thread stopped code="
                              << readerCompletion->result.load(std::memory_order_acquire) << '\n';
                } else {
                    std::cerr << "[server] reader completion eventfd error\n";
                }

                result = EXIT_FAILURE;
                running = false;
                break;
            }

            if (event.data.fd == signalFd) {
                if (!handleSignalEvent(event, epoll_fd, listen_fd, state, readerPid)) {
                    result = EXIT_FAILURE;
                    running = false;
                    break;
                }

                continue;
            }

            if (!handleEvent(event, epoll_fd, listen_fd, ring, dataReadyFd, spaceReadyFd,
                             ingressPaused, state)) {
                running = false;
                break;
            }
            if (event.data.fd == spaceReadyFd && (event.events & EPOLLIN) != 0U) {
                spaceAvailable = true;
            }
        }
        // Process shutdown and Reader failures from this batch before reporting readiness.
        if (running && state == State::Running && !listening && spaceAvailable) {
            if (!startListening(epoll_fd, listen_fd)) {
                break;
            }
            listening = true;
        }
        reportMetrics(Clock::now(), false);
    }

    reportMetrics(Clock::now(), true);
    removeAllClients(epoll_fd);

    if (listen_fd != -1) {
        close(listen_fd);
    }
    close(epoll_fd);

    return result;
}

bool Server::startListening(int epollFd, int listenFd) const
{
    if (listen(listenFd, SOMAXCONN) == -1) {
        perror("listen");
        return false;
    }
    if (!addEpollFd(epollFd, listenFd, EPOLLIN | EPOLLERR | EPOLLHUP)) {
        perror("epoll_ctl ADD listen");
        return false;
    }
    if (!notifyReady(m_config.notifySocket)) {
        return false;
    }
    logInfo() << "[server] listening on " << m_config.bindAddress << ':' << m_config.port << '\n';
    return true;
}

int Server::createSocket() const
{
    return socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
}

bool Server::setSocketOptions(int fd) const
{
    int reuse = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != -1;
}

bool Server::bindSocket(int fd) const
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(m_config.port);
    if (m_config.bindAddress.find('\0') != std::string::npos ||
        inet_pton(AF_INET, m_config.bindAddress.c_str(), &address.sin_addr) != 1) {
        errno = EINVAL;
        return false;
    }

    return bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != -1;
}

bool Server::addEpollFd(int epollFd, int fd, std::uint32_t events) const
{
    epoll_event event{};
    event.events = events;
    event.data.fd = fd;

    return epoll_ctl(epollFd, EPOLL_CTL_ADD, fd, &event) != -1;
}

bool Server::modifyEpollFd(int epoll_fd, int fd, std::uint32_t events) const
{
    epoll_event event{};
    event.events = events;
    event.data.fd = fd;

    return epoll_ctl(epoll_fd, EPOLL_CTL_MOD, fd, &event) != -1;
}

bool Server::removeEpollFd(int epollFd, int fd) const
{
    return epoll_ctl(epollFd, EPOLL_CTL_DEL, fd, nullptr) != -1;
}

bool Server::handleEvent(const epoll_event &event, int epollFd, int listenFd,
                         SharedRingBuffer &ring, int dataReadyFd, int spaceReadyFd,
                         bool &ingressPaused, State &state)
{
    const int fd = event.data.fd;
    const std::uint32_t eventMask = event.events;

    if (fd == listenFd) {
        if (!ingressPaused && ((eventMask & EPOLLIN) != 0U)) {
            if (!acceptClients(epollFd, listenFd)) {
                return false;
            }
        }

        if ((eventMask & (EPOLLERR | EPOLLHUP)) != 0U) {
            std::cerr << "[server] listening socket error\n";
            return false;
        }

        return true;
    }

    if (fd == spaceReadyFd) {
        if ((eventMask & EPOLLIN) != 0U) {
            if (!telemetry::ipc::consumeEvent(spaceReadyFd)) {
                return false;
            }

            if (state == State::Running && ingressPaused &&
                ring.pendingBytes() <= kResumeIngressBytes) {

                if (!updateIngressInterest(epollFd, listenFd, true)) {
                    perror("epoll_ctl ingress resume");
                    return false;
                }

                ingressPaused = false;
                ++m_backpressureResumes;

                logInfo() << "[server] ingress resumed, IPC pending=" << ring.pendingBytes()
                          << '\n';
            }
        }

        if ((eventMask & (EPOLLERR | EPOLLHUP)) != 0U) {
            std::cerr << "[server] space eventfd error\n";
            return false;
        }

        return true;
    }

    if (!ingressPaused && (eventMask & EPOLLIN) != 0U) {

        bool pauseRequested = false;

        if (!readClient(epollFd, fd, ring, dataReadyFd, pauseRequested)) {
            return false;
        }

        if (pauseRequested) {
            if (!updateIngressInterest(epollFd, listenFd, false)) {
                perror("epoll_ctl MOD ingress pause");
                return false;
            }

            ingressPaused = true;
            ++m_backpressurePauses;

            logInfo() << "[server] ingress paused, ring buffer pending=" << ring.pendingBytes()
                      << '\n';

            return true;
        }
    }

    // During backpressure the client is intentionally absent from epoll.
    // A previously returned event may still contain RDHUP/HUP: do not
    // close the socket, since its receive buffer may contain unread frames.
    if (ingressPaused) {
        return true;
    }

    // Without a pause, readClient() drains the socket until EAGAIN or EOF.
    // An isolated hangup/error (without readable data) can be closed here.
    if ((eventMask & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) != 0U) {
        if (m_clients.find(fd) != m_clients.end()) {
            removeClient(epollFd, fd);
        }
    }

    return true;
}

bool Server::acceptClients(int epoll_fd, int listen_fd)
{
    // Level-triggered epoll reports a remaining backlog on the next dispatch.
    // Bound attempts even when connections arrive faster than we reject them.
    for (unsigned attempt = 0; attempt < kMaxAcceptAttempts; ++attempt) {
        sockaddr_in client_address{};
        socklen_t client_length = sizeof(client_address);

        const int client_fd = accept4(listen_fd, reinterpret_cast<sockaddr*>(&client_address),
                                      &client_length, SOCK_NONBLOCK | SOCK_CLOEXEC);

        if (client_fd >= 0) {
            if (m_clients.size() >= m_clientLimit) {
                ++m_rejectedClients;
                close(client_fd);
                continue;
            }

            if (!addEpollFd(epoll_fd, client_fd, EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP)) {
                perror("epoll_ctl ADD client");
                close(client_fd);
                continue;
            }

            m_clients.emplace(client_fd, ClientState{});

            char ip[INET_ADDRSTRLEN]{};
            const char* address = inet_ntop(AF_INET, &client_address.sin_addr, ip, sizeof(ip));
            const char* peer = address != nullptr ? address : "unknown";

            logInfo() << "[server] client connected fd=" << client_fd << " from " << peer << ':'
                      << ntohs(client_address.sin_port) << '\n';
            continue;
        }

        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return true;
        }

        if (errno == EINTR) {
            continue;
        }

        // Fail closed on actual descriptor exhaustion instead of spinning
        // on a permanently readable listener. Main performs normal cleanup.
        if (errno == EMFILE || errno == ENFILE) {
            std::cerr << "[server] descriptor exhaustion during accept\n";
        }
        perror("accept4");
        return false;
    }
    return true;
}

bool Server::readClient(int epollFd, int clientFd, SharedRingBuffer &ring, int dataReadyFd,
                        bool &pauseIngressRequested)
{
    using namespace telemetry::protocol;

    auto it = m_clients.find(clientFd);

    if (it == m_clients.end()) {
        return true;
    }

    ClientState &client = it->second;

    std::array<std::byte, kReadBufferSize> buffer{};

    while (true) {
        const ssize_t bytesRead = recv(clientFd, buffer.data(), buffer.size(), 0);

        if (bytesRead > 0) {
            const auto count = static_cast<std::size_t>(bytesRead);

            // Publish once per recv() batch rather than once per frame.
            bool publishedAny = false;
            const auto notifyPublished = [&]() {
                if (!publishedAny) {
                    return true;
                }
                publishedAny = false;
                return telemetry::ipc::notifyEvent(dataReadyFd);
            };

            client.inputBuffer.data.insert(client.inputBuffer.data.end(), buffer.begin(),
                                           buffer.begin() + static_cast<std::ptrdiff_t>(count));

            if (client.inputBuffer.pendingBytes() > kMaxClientBuffer) {

                std::cerr << "[server] client fd=" << clientFd << " exceeded input buffer limit\n";

                removeClient(epollFd, clientFd);

                return true;
            }

            // Validate every complete frame before publishing its contiguous
            // prefix. Never put the malformed frame into shared memory.
            const std::size_t availableFrames = client.inputBuffer.pendingBytes() / kFrameSize;
            std::size_t validFrames = 0;
            DecodeError invalidError = DecodeError::None;

            for (std::size_t index = 0; index < availableFrames; ++index) {
                const std::span<const std::byte> frame{
                    client.inputBuffer.data.data() + client.inputBuffer.offset + index * kFrameSize,
                    kFrameSize};
                const DecodeResult decoded = decode(frame);

                if (!decoded) {
                    invalidError = decoded.error;
                    break;
                }

                const TelemetryRecord &record = decoded.record;
                if (!m_config.quiet) {
                    logInfo() << "[server] fd=" << clientFd << " sensor=" << record.sensorId
                              << " metric=" << record.metricId
                              << " timestamp_ns=" << record.timestampNs << " value=" << record.value
                              << '\n';
                }
                ++validFrames;
            }

            if (validFrames != 0) {
                const std::span<const std::byte> validBytes{client.inputBuffer.data.data() +
                                                                client.inputBuffer.offset,
                                                            validFrames * kFrameSize};
                const std::size_t pushed = ring.tryPushBatch(validBytes);
                client.inputBuffer.offset += pushed * kFrameSize;
                m_acceptedFrames += static_cast<std::uint64_t>(pushed);
                publishedAny = pushed != 0;

                if (pushed != validFrames) {
                    // Existing ingress thresholds leave 1 MiB of headroom.
                    // An unexpectedly full ring is still a fatal error, not
                    // silent data loss. Wake the reader for any accepted prefix.
                    if (!notifyPublished()) {
                        return false;
                    }
                    std::cerr << "[server] shared ring full or unavailable\n";
                    return false;
                }

                if (ring.pendingBytes() >= kPauseIngressBytes) {
                    pauseIngressRequested = true;
                }
            }

            if (invalidError != DecodeError::None) {
                ++m_protocolErrors;
                // Publish the preceding valid frames before rejecting this
                // client, preserving already accepted frames.
                if (!notifyPublished()) {
                    return false;
                }
                std::cerr << "[server] client fd=" << clientFd
                          << " protocol error: " << toString(invalidError) << '\n';
                removeClient(epollFd, clientFd);
                return true;
            }

            // Wake the reader after publishing all frames from this recv().
            if (!notifyPublished()) {
                return false;
            }

            client.inputBuffer.compact();

            if (pauseIngressRequested) {
                return true;
            }

            continue;
        }

        if (bytesRead == 0) {
            if (client.inputBuffer.pendingBytes() != 0) {
                std::cerr << "[server] client fd=" << clientFd
                          << " disconnected with partial frame: "
                          << client.inputBuffer.pendingBytes() << " bytes\n";
            }

            removeClient(epollFd, clientFd);

            return true;
        }

        if (errno == EINTR) {
            continue;
        }

        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return true;
        }

        perror("recv");

        removeClient(epollFd, clientFd);

        return true;
    }
}

void Server::removeClient(int epoll_fd, int client_fd)
{
    removeEpollFd(epoll_fd, client_fd);
    close(client_fd);
    m_clients.erase(client_fd);

    logInfo() << "[server] client disconnected fd=" << client_fd << '\n';
}

void Server::removeAllClients(int epollFd)
{
    while (!m_clients.empty()) {
        const int clientFd = m_clients.begin()->first;

        removeClient(epollFd, clientFd);
    }
}

bool Server::handleSignalEvent(const epoll_event &event, int epollFd, int &listenFd, State &state,
                               pid_t readerPid)
{
    if ((event.events & EPOLLIN) != 0U) {
        SignalState signalState{};

        if (!handleSignalFd(event.data.fd, readerPid, signalState)) {
            return false;
        }

        if (signalState.readerTerminated) {
            std::cerr << "[server] storage process unavailable\n";

            return false;
        }

        if (signalState.shutdownRequested && state == State::Running) {
            logInfo() << "[server] entering draining state\n";

            state = State::Draining;
            beginDraining(epollFd, listenFd);
        }
    }

    if ((event.events & (EPOLLERR | EPOLLHUP)) != 0U) {
        std::cerr << "[server] signalfd error\n";
        return false;
    }

    return true;
}

bool Server::handleSignalFd(int signalFd, pid_t readerPid, SignalState &signalState) const
{
    while (true) {
        signalfd_siginfo info{};

        const ssize_t bytesRead = read(signalFd, &info, sizeof(info));

        if (bytesRead == static_cast<ssize_t>(sizeof(info))) {

            if (info.ssi_signo == static_cast<std::uint32_t>(SIGINT) ||
                info.ssi_signo == static_cast<std::uint32_t>(SIGTERM)) {

                logInfo() << "[server] shutdown requested signal=" << info.ssi_signo << '\n';

                signalState.shutdownRequested = true;

                continue;
            }

            if (info.ssi_signo == static_cast<std::uint32_t>(SIGCHLD)) {

                // SIGCHLD notifications can coalesce. Inspect the reader's actual
                // exit state without reaping it; main owns the final waitpid.
                if (readerPid > 0) {
                    siginfo_t childInfo{};
                    int result;
                    do {
                        result = waitid(P_PID, static_cast<id_t>(readerPid), &childInfo,
                                        WEXITED | WNOHANG | WNOWAIT);
                    } while (result == -1 && errno == EINTR);
                    if (result == 0 && childInfo.si_pid == readerPid) {
                        signalState.readerTerminated = true;
                    } else if (result == -1 && errno != ECHILD) {
                        perror("waitid(reader)");
                        return false;
                    }
                }
                if (info.ssi_pid != static_cast<std::uint32_t>(readerPid)) {

                    continue;
                }

                switch (info.ssi_code) {
                case CLD_EXITED:
                    std::cerr << "[server] reader exited code=" << info.ssi_status << '\n';

                    signalState.readerTerminated = true;

                    break;

                case CLD_KILLED:
                    std::cerr << "[server] reader killed by signal=" << info.ssi_status << '\n';

                    signalState.readerTerminated = true;

                    break;

                case CLD_DUMPED:
                    std::cerr << "[server] reader dumped core signal=" << info.ssi_status << '\n';

                    signalState.readerTerminated = true;

                    break;

                case CLD_STOPPED:
                    logInfo() << "[server] reader stopped signal=" << info.ssi_status << '\n';

                    break;

                case CLD_CONTINUED:
                    logInfo() << "[server] reader continued\n";

                    break;

                default:
                    break;
                }

                continue;
            }

            continue;
        }

        if (bytesRead == -1 && errno == EINTR) {
            continue;
        }

        if (bytesRead == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return true;
        }

        if (bytesRead == 0) {
            std::cerr << "[server] unexpected signalfd EOF\n";
            return false;
        }

        perror("read(signalfd)");
        return false;
    }
}

void Server::beginDraining(int epollFd, int &listenFd)
{
    if (listenFd != -1) {
        removeEpollFd(epollFd, listenFd);

        close(listenFd);
        listenFd = -1;

        logInfo() << "[server] stopped accepting clients\n";
    }

    removeAllClients(epollFd);
}

bool Server::updateIngressInterest(int epollFd, int listenFd, bool enabled) const
{
    std::uint32_t listenEvents = static_cast<std::uint32_t>(EPOLLERR | EPOLLHUP);

    if (enabled) {
        listenEvents |= static_cast<std::uint32_t>(EPOLLIN);
    }

    if (!modifyEpollFd(epollFd, listenFd, listenEvents)) {
        return false;
    }

    for (const auto &[clientFd, client] : m_clients) {
        static_cast<void>(client);

        if (enabled) {
            // An open peer may have sent FIN while paused. EPOLL_CTL_ADD
            // immediately reports unread data (and EOF when reached).
            if (!addEpollFd(epollFd, clientFd, EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP)) {
                return false;
            }
        } else {
            // EPOLLHUP/EPOLLERR are reported even without EPOLLIN.
            // Leaving the fd registered can spin epoll_wait() on a
            // half-closed socket. DEL pauses reads without closing it.
            if (!removeEpollFd(epollFd, clientFd)) {
                return false;
            }
        }
    }

    return true;
}
