#ifndef SERVER_HPP
#define SERVER_HPP

#include "Buffer.hpp"

#include <sys/types.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>

struct epoll_event;

struct ServerConfig {
    std::uint16_t port = 9000;
    bool quiet = false;
    std::uint32_t statsIntervalMs = 0;
    std::uint32_t maxClients = 256;
    std::string bindAddress = "127.0.0.1";
    std::string notifySocket{};
};

class SharedRingBuffer;

struct ReaderCompletion {
    static constexpr int pending = -1;
    int fd;
    const std::atomic<int> &result;
};

class Server
{
  public:
    explicit Server(ServerConfig config = {});
    ~Server();

    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;
    Server(Server &&) = delete;
    Server &operator=(Server &&) = delete;

    // Borrows the ring and descriptors; the caller owns their lifetimes.
    int run(SharedRingBuffer &ring, int dataReadyFd, int spaceReadyFd, int signalFd,
            pid_t readerPid, const ReaderCompletion* readerCompletion = nullptr);

  private:
    friend struct ServerTestAccess;

    enum class State { Running, Draining };

    struct ClientState {
        Buffer inputBuffer;
    };

    struct SignalState {
        bool shutdownRequested = false;
        bool readerTerminated = false;
    };

    ServerConfig m_config;
    std::unordered_map<int, ClientState> m_clients;
    std::uint32_t m_clientLimit = 0;
    std::uint64_t m_rejectedClients = 0;
    std::uint64_t m_acceptedFrames = 0;
    std::uint64_t m_protocolErrors = 0;
    std::uint64_t m_backpressurePauses = 0;
    std::uint64_t m_backpressureResumes = 0;

    // Socket setup
    int createSocket() const;
    bool setSocketOptions(int fd) const;
    bool bindSocket(int fd) const;
    bool startListening(int epollFd, int listenFd) const;

    // Event handling
    bool addEpollFd(int epollFd, int fd, std::uint32_t events) const;
    bool modifyEpollFd(int epoll_fd, int fd, std::uint32_t events) const;
    bool removeEpollFd(int epollFd, int fd) const;

    // Returns false only when the event requires stopping the server.
    bool handleEvent(const epoll_event &event, int epollFd, int listenFd, SharedRingBuffer &ring,
                     int dataReadyFd, int spaceReadyFd, bool &ingressPaused, State &state);

    // Client connections
    bool acceptClients(int epoll_fd, int listen_fd);
    bool readClient(int epollFd, int clientFd, SharedRingBuffer &ring, int dataReadyFd,
                    bool &pauseIngressRequested);
    void removeClient(int epoll_fd, int client_fd);
    void removeAllClients(int epollFd);

    bool handleSignalEvent(const epoll_event &event, int epollFd, int &listenFd, State &state,
                           pid_t readerPid);
    bool handleSignalFd(int signalFd, pid_t readerPid, SignalState &signalState) const;
    void beginDraining(int epollFd, int &listenFd);

    bool updateIngressInterest(int epollFd, int listenFd, bool enabled) const;
};

#endif // SERVER_HPP
