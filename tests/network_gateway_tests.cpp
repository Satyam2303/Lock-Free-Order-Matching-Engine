#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <optional>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <thread>
#include <vector>

#include "order_matching/cpu_affinity.hpp"
#include "order_matching/engine_loop.hpp"
#include "order_matching/network_gateway.hpp"
#include "order_matching/network_protocol.hpp"

namespace {

using order_matching::available_cpu_ids;
using order_matching::BinaryOrderMessage;
using order_matching::current_cpu_id;
using order_matching::EngineCommandResult;
using order_matching::EngineCommandType;
using order_matching::EpollTcpGateway;
using order_matching::EpollTcpGatewayConfig;
using order_matching::MatchEvent;
using order_matching::MatchingEngine;
using order_matching::MatchingEngineLoop;
using order_matching::OrderType;
using order_matching::Quantity;
using order_matching::Side;
using order_matching::SpscQueue;
using order_matching::SubmitStatus;
using order_matching::WireMessageType;

constexpr std::size_t kCommandQueueSlots = 64U;

void expect(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "Test failure: " << message << '\n';
        std::exit(1);
    }
}

std::pair<unsigned, unsigned> select_distinct_cpu_ids() {
    const std::vector<unsigned> cpu_ids = available_cpu_ids();
    expect(cpu_ids.size() >= 2U, "at least two CPUs are required for the affinity test");

    const auto has_cpu = [&](unsigned target) {
        return std::find(cpu_ids.begin(), cpu_ids.end(), target) != cpu_ids.end();
    };

    const unsigned network_cpu = has_cpu(1U) ? 1U : cpu_ids[0];
    const unsigned engine_cpu = has_cpu(2U) ? 2U : (cpu_ids[0] == network_cpu ? cpu_ids[1] : cpu_ids[0]);
    expect(network_cpu != engine_cpu, "network and engine threads must use different CPUs");
    return {network_cpu, engine_cpu};
}

int connect_to_loopback(std::uint16_t port) {
    const int client_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    expect(client_fd >= 0, "client socket creation should succeed");

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    const int pton_result = ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    expect(pton_result == 1, "loopback address should parse");

    const int connect_result = ::connect(client_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    expect(connect_result == 0, "client should connect to the epoll gateway");
    return client_fd;
}

void send_all(int fd, const BinaryOrderMessage& message) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&message);
    std::size_t sent = 0;

    while (sent < sizeof(message)) {
        const ssize_t bytes_sent = ::send(fd, bytes + sent, sizeof(message) - sent, 0);
        if (bytes_sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            expect(false, "socket send should succeed");
        }

        sent += static_cast<std::size_t>(bytes_sent);
    }
}

void test_epoll_gateway_transports_binary_orders_into_the_engine_queue() {
    const auto [network_cpu, engine_cpu] = select_distinct_cpu_ids();

    SpscQueue<order_matching::EngineCommand, kCommandQueueSlots> command_queue;
    MatchingEngine engine(16);
    MatchingEngineLoop<kCommandQueueSlots> engine_loop(engine, command_queue);
    EpollTcpGateway<kCommandQueueSlots> gateway(
        command_queue,
        EpollTcpGatewayConfig{
            .bind_address = "127.0.0.1",
            .port = 0,
            .backlog = 16,
            .max_events = 16,
            .network_cpu_id = network_cpu,
        }
    );

    expect(gateway.start(), "epoll gateway should start");

    std::vector<EngineCommandResult> results;
    std::vector<MatchEvent> trades;
    std::atomic<int> observed_engine_cpu{-1};
    std::atomic<int> engine_affinity_error{0};
    std::atomic<bool> engine_affinity_success{false};

    std::thread engine_thread([&]() {
        const auto affinity = order_matching::pin_current_thread_to_cpu(engine_cpu);
        engine_affinity_success.store(affinity.success, std::memory_order_release);
        engine_affinity_error.store(affinity.error_code, std::memory_order_release);

        if (const auto cpu_id = current_cpu_id(); cpu_id.has_value()) {
            observed_engine_cpu.store(static_cast<int>(*cpu_id), std::memory_order_release);
        }

        engine_loop.run(
            [&](const MatchEvent& trade) {
                trades.push_back(trade);
            },
            [&](const EngineCommandResult& result) {
                results.push_back(result);
            }
        );
    });

    const int client_fd = connect_to_loopback(gateway.listening_port());

    send_all(client_fd, BinaryOrderMessage{
        .type = WireMessageType::submit,
        .side = Side::sell,
        .order_type = OrderType::limit,
        .flags = 0U,
        .instrument_id = 1U,
        .order_id = 500U,
        .price_ticks = 101U,
        .quantity = 10U,
        .reserved = 0U,
    });

    send_all(client_fd, BinaryOrderMessage{
        .type = WireMessageType::submit,
        .side = Side::buy,
        .order_type = OrderType::limit,
        .flags = 0U,
        .instrument_id = 1U,
        .order_id = 501U,
        .price_ticks = 101U,
        .quantity = 4U,
        .reserved = 0U,
    });

    send_all(client_fd, BinaryOrderMessage{
        .type = WireMessageType::cancel,
        .side = Side::buy,
        .order_type = OrderType::limit,
        .flags = 0U,
        .instrument_id = 0U,
        .order_id = 500U,
        .price_ticks = 0U,
        .quantity = 0U,
        .reserved = 0U,
    });

    send_all(client_fd, BinaryOrderMessage{
        .type = WireMessageType::shutdown,
        .side = Side::buy,
        .order_type = OrderType::limit,
        .flags = 0U,
        .instrument_id = 0U,
        .order_id = 0U,
        .price_ticks = 0U,
        .quantity = 0U,
        .reserved = 0U,
    });

    [[maybe_unused]] const int close_result = ::close(client_fd);

    engine_thread.join();
    gateway.stop();

    const auto network_affinity = gateway.affinity_result();
    expect(network_affinity.success, "network thread affinity pinning should succeed");
    expect(engine_affinity_success.load(std::memory_order_acquire), "engine thread affinity pinning should succeed");
    expect(gateway.observed_cpu_id() == std::optional<unsigned>{network_cpu}, "network thread should stay on its pinned CPU");
    expect(
        observed_engine_cpu.load(std::memory_order_acquire) == static_cast<int>(engine_cpu),
        "engine thread should stay on its pinned CPU"
    );

    expect(results.size() == 3U, "two submits and one cancel should produce three engine results");
    expect(results[0].type == EngineCommandType::submit, "first result should correspond to the resting sell");
    expect(results[0].order_id == 500U, "first result should identify the resting sell order");
    expect(results[0].submit_result.status == SubmitStatus::accepted, "resting sell should book");
    expect(results[1].type == EngineCommandType::submit, "second result should correspond to the aggressive buy");
    expect(results[1].submit_result.status == SubmitStatus::filled, "aggressive buy should fully fill");
    expect(results[1].submit_result.executed_quantity == 4U, "aggressive buy should execute four units");
    expect(results[2].type == EngineCommandType::cancel, "third result should correspond to cancellation");
    expect(results[2].cancel_result.cancelled, "remaining quantity should be cancellable");
    expect(results[2].cancel_result.cancelled_quantity == 6U, "cancel should remove the unfilled remainder");

    expect(trades.size() == 1U, "buy order should create one trade");
    expect(trades[0].buy_order_id == 501U, "trade should identify the buy order correctly");
    expect(trades[0].sell_order_id == 500U, "trade should identify the sell order correctly");
    expect(trades[0].quantity == 4U, "trade quantity should match the fill");
    expect(trades[0].price_ticks == 101U, "trade price should match the resting order price");
    expect(engine.live_order_count() == 0U, "book should be empty after canceling the remainder");
}

}  // namespace

int main() {
    test_epoll_gateway_transports_binary_orders_into_the_engine_queue();
    return 0;
}
