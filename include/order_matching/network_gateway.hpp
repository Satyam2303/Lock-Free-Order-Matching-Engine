#pragma once

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>

#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "order_matching/cpu_affinity.hpp"
#include "order_matching/engine_loop.hpp"
#include "order_matching/network_protocol.hpp"
#include "order_matching/timing.hpp"

namespace order_matching {

struct EpollTcpGatewayConfig {
    std::string_view bind_address{"127.0.0.1"};
    std::uint16_t port{0};
    int backlog{128};
    int max_events{64};
    unsigned network_cpu_id{1};
};

template <std::size_t Capacity>
class EpollTcpGateway {
public:
    explicit EpollTcpGateway(
        SpscQueue<EngineCommand, Capacity>& command_queue,
        EpollTcpGatewayConfig config = {}
    )
        : command_queue_(command_queue),
          config_(config) {}

    ~EpollTcpGateway() {
        stop();
        cleanup_fds();
    }

    EpollTcpGateway(const EpollTcpGateway&) = delete;
    EpollTcpGateway& operator=(const EpollTcpGateway&) = delete;

    [[nodiscard]] bool start() {
        if (worker_.joinable()) {
            return false;
        }

        if (!setup_listener()) {
            cleanup_fds();
            return false;
        }

        running_.store(true, std::memory_order_release);
        worker_ = std::thread([this]() {
            run();
        });
        return true;
    }

    void stop() {
        request_stop();

        if (worker_.joinable()) {
            worker_.join();
        }
    }

    [[nodiscard]] std::uint16_t listening_port() const noexcept {
        return listening_port_;
    }

    [[nodiscard]] bool is_running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    [[nodiscard]] ThreadAffinityResult affinity_result() const noexcept {
        return {
            .success = affinity_success_.load(std::memory_order_acquire),
            .error_code = affinity_error_code_.load(std::memory_order_acquire),
        };
    }

    [[nodiscard]] std::optional<unsigned> observed_cpu_id() const noexcept {
        const int cpu_id = observed_cpu_id_.load(std::memory_order_acquire);
        if (cpu_id < 0) {
            return std::nullopt;
        }

        return static_cast<unsigned>(cpu_id);
    }

private:
    struct ConnectionState {
        std::array<std::uint8_t, sizeof(BinaryOrderMessage)> buffer{};
        std::size_t buffered_bytes{0};
    };

    [[nodiscard]] static bool set_non_blocking(int fd) noexcept {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0) {
            return false;
        }

        return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
    }

    [[nodiscard]] bool setup_listener() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) {
            return false;
        }

        int reuse_address = 1;
        if (::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse_address, sizeof(reuse_address)) != 0) {
            return false;
        }

        if (!set_non_blocking(listen_fd_)) {
            return false;
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(config_.port);

        if (::inet_pton(AF_INET, config_.bind_address.data(), &address.sin_addr) != 1) {
            return false;
        }

        if (::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            return false;
        }

        if (::listen(listen_fd_, config_.backlog) != 0) {
            return false;
        }

        sockaddr_in bound_address{};
        socklen_t bound_address_length = sizeof(bound_address);
        if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound_address), &bound_address_length) != 0) {
            return false;
        }
        listening_port_ = ntohs(bound_address.sin_port);

        epoll_fd_ = ::epoll_create1(0);
        if (epoll_fd_ < 0) {
            return false;
        }

        stop_event_fd_ = ::eventfd(0, EFD_NONBLOCK);
        if (stop_event_fd_ < 0) {
            return false;
        }

        if (!register_epoll_fd(listen_fd_, EPOLLIN)) {
            return false;
        }

        if (!register_epoll_fd(stop_event_fd_, EPOLLIN)) {
            return false;
        }

        return true;
    }

    [[nodiscard]] bool register_epoll_fd(int fd, std::uint32_t events) noexcept {
        epoll_event event{};
        event.events = events;
        event.data.fd = fd;
        return ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) == 0;
    }

    void request_stop() noexcept {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }

        const std::uint64_t wake_value = 1U;
        if (stop_event_fd_ >= 0) {
            const auto* bytes = reinterpret_cast<const void*>(&wake_value);
            [[maybe_unused]] const ssize_t ignored = ::write(stop_event_fd_, bytes, sizeof(wake_value));
        }
    }

    void run() {
        const ThreadAffinityResult affinity = pin_current_thread_to_cpu(config_.network_cpu_id);
        affinity_success_.store(affinity.success, std::memory_order_release);
        affinity_error_code_.store(affinity.error_code, std::memory_order_release);

        if (const auto cpu_id = current_cpu_id(); cpu_id.has_value()) {
            observed_cpu_id_.store(static_cast<int>(*cpu_id), std::memory_order_release);
        }

        std::vector<epoll_event> events(static_cast<std::size_t>(config_.max_events));

        while (running_.load(std::memory_order_acquire)) {
            const int ready_count = ::epoll_wait(epoll_fd_, events.data(), config_.max_events, -1);
            if (ready_count < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }

            for (int index = 0; index < ready_count; ++index) {
                const epoll_event& event = events[static_cast<std::size_t>(index)];

                if (event.data.fd == stop_event_fd_) {
                    drain_stop_event();
                    running_.store(false, std::memory_order_release);
                    break;
                }

                if (event.data.fd == listen_fd_) {
                    accept_connections();
                    continue;
                }

                process_connection_event(event.data.fd, event.events);
            }
        }

        close_all_connections();
    }

    void drain_stop_event() noexcept {
        std::uint64_t ignored = 0;
        [[maybe_unused]] const ssize_t bytes_read = ::read(stop_event_fd_, &ignored, sizeof(ignored));
    }

    void accept_connections() {
        while (true) {
            sockaddr_in client_address{};
            socklen_t client_length = sizeof(client_address);
            const int client_fd = ::accept4(
                listen_fd_,
                reinterpret_cast<sockaddr*>(&client_address),
                &client_length,
                SOCK_NONBLOCK
            );

            if (client_fd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                return;
            }

            if (!register_epoll_fd(client_fd, EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) {
                ::close(client_fd);
                continue;
            }

            connections_.emplace(client_fd, ConnectionState{});
        }
    }

    void process_connection_event(int client_fd, std::uint32_t events) {
        auto connection_it = connections_.find(client_fd);
        if (connection_it == connections_.end()) {
            close_connection(client_fd);
            return;
        }

        ConnectionState& connection = connection_it->second;

        if ((events & EPOLLIN) != 0U) {
            while (true) {
                const std::size_t remaining_bytes = connection.buffer.size() - connection.buffered_bytes;
                const ssize_t bytes_read = ::read(
                    client_fd,
                    connection.buffer.data() + connection.buffered_bytes,
                    remaining_bytes
                );

                if (bytes_read == 0) {
                    close_connection(client_fd);
                    return;
                }

                if (bytes_read < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }

                    close_connection(client_fd);
                    return;
                }

                connection.buffered_bytes += static_cast<std::size_t>(bytes_read);

                if (connection.buffered_bytes == connection.buffer.size()) {
                    BinaryOrderMessage message{};
                    std::memcpy(&message, connection.buffer.data(), sizeof(message));
                    connection.buffered_bytes = 0U;

                    handle_binary_message(message);
                    if (!running_.load(std::memory_order_acquire)) {
                        return;
                    }
                }
            }
        }

        if ((events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) != 0U) {
            if (connections_.contains(client_fd)) {
                close_connection(client_fd);
            }
        }
    }

    void handle_binary_message(const BinaryOrderMessage& message) {
        EngineCommand command{};
        if (!decode_binary_order_message(message, command)) {
            return;
        }

        command.ingress_timestamp_ns = current_time_ns();

        while (running_.load(std::memory_order_acquire) && !command_queue_.try_enqueue(command)) {
        }

        if (command.type == EngineCommandType::shutdown) {
            running_.store(false, std::memory_order_release);
        }
    }

    void close_connection(int client_fd) noexcept {
        if (epoll_fd_ >= 0) {
            [[maybe_unused]] const int ignored = ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, client_fd, nullptr);
        }

        connections_.erase(client_fd);
        [[maybe_unused]] const int close_result = ::close(client_fd);
    }

    void close_all_connections() noexcept {
        for (auto& [client_fd, _] : connections_) {
            if (epoll_fd_ >= 0) {
                [[maybe_unused]] const int ignored = ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, client_fd, nullptr);
            }
            [[maybe_unused]] const int close_result = ::close(client_fd);
        }
        connections_.clear();
    }

    void cleanup_fds() noexcept {
        if (listen_fd_ >= 0) {
            [[maybe_unused]] const int close_result = ::close(listen_fd_);
            listen_fd_ = -1;
        }

        if (stop_event_fd_ >= 0) {
            [[maybe_unused]] const int close_result = ::close(stop_event_fd_);
            stop_event_fd_ = -1;
        }

        if (epoll_fd_ >= 0) {
            [[maybe_unused]] const int close_result = ::close(epoll_fd_);
            epoll_fd_ = -1;
        }
    }

    SpscQueue<EngineCommand, Capacity>& command_queue_;
    EpollTcpGatewayConfig config_{};
    std::atomic<bool> running_{false};
    std::atomic<bool> affinity_success_{false};
    std::atomic<int> affinity_error_code_{0};
    std::atomic<int> observed_cpu_id_{-1};
    std::thread worker_{};
    int listen_fd_{-1};
    int epoll_fd_{-1};
    int stop_event_fd_{-1};
    std::uint16_t listening_port_{0};
    std::unordered_map<int, ConnectionState> connections_{};
};

}  // namespace order_matching
