#include <algorithm>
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
#include "order_matching/latency_histogram.hpp"
#include "order_matching/network_gateway.hpp"
#include "order_matching/network_protocol.hpp"

namespace {

using order_matching::available_cpu_ids;
using order_matching::BinaryOrderMessage;
using order_matching::current_cpu_id;
using order_matching::EngineCommandResult;
using order_matching::EpollTcpGateway;
using order_matching::EpollTcpGatewayConfig;
using order_matching::LatencyHistogram;
using order_matching::MatchEvent;
using order_matching::MatchingEngine;
using order_matching::MatchingEngineLoop;
using order_matching::OrderType;
using order_matching::Side;
using order_matching::SpscQueue;
using order_matching::SubmitStatus;
using order_matching::WireMessageType;

constexpr std::size_t kCommandQueueSlots = 1U << 16;

struct ProfileConfig {
    std::size_t pairs = 20'000U;
};

struct ProfileStats {
    LatencyHistogram<> end_to_end_histogram;
    LatencyHistogram<> internal_histogram;
    std::size_t matched_orders{0U};
    std::size_t accepted_orders{0U};
    std::size_t rejected_orders{0U};
    std::size_t trade_events{0U};
};

void print_usage(const char* program_name) {
    std::cout << "Usage: " << program_name << " [--pairs N]\n";
}

[[nodiscard]] ProfileConfig parse_args(int argc, char** argv) {
    ProfileConfig config{};

    for (int index = 1; index < argc; ++index) {
        const std::string_view argument = argv[index];
        if (argument == "--pairs") {
            if (index + 1 >= argc) {
                print_usage(argv[0]);
                std::exit(1);
            }

            config.pairs = static_cast<std::size_t>(std::strtoull(argv[++index], nullptr, 10));
            continue;
        }

        print_usage(argv[0]);
        std::exit(1);
    }

    return config;
}

[[nodiscard]] std::pair<unsigned, unsigned> select_distinct_cpu_ids() {
    const std::vector<unsigned> cpu_ids = available_cpu_ids();
    if (cpu_ids.size() < 2U) {
        std::cerr << "Need at least two available CPUs for the profile run.\n";
        std::exit(1);
    }

    const auto has_cpu = [&](unsigned target) {
        return std::find(cpu_ids.begin(), cpu_ids.end(), target) != cpu_ids.end();
    };

    const unsigned network_cpu = has_cpu(1U) ? 1U : cpu_ids[0];
    const unsigned engine_cpu = has_cpu(2U) ? 2U : (cpu_ids[0] == network_cpu ? cpu_ids[1] : cpu_ids[0]);

    if (network_cpu == engine_cpu) {
        std::cerr << "Unable to select distinct CPUs for network and engine threads.\n";
        std::exit(1);
    }

    return {network_cpu, engine_cpu};
}

int connect_to_loopback(std::uint16_t port) {
    const int client_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (client_fd < 0) {
        std::perror("socket");
        std::exit(1);
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1) {
        std::cerr << "Failed to parse loopback address.\n";
        std::exit(1);
    }

    if (::connect(client_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        std::perror("connect");
        std::exit(1);
    }

    return client_fd;
}

void send_all(int fd, const BinaryOrderMessage& message) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&message);
    std::size_t sent = 0U;

    while (sent < sizeof(message)) {
        const ssize_t bytes_sent = ::send(fd, bytes + sent, sizeof(message) - sent, 0);
        if (bytes_sent < 0) {
            if (errno == EINTR) {
                continue;
            }

            std::perror("send");
            std::exit(1);
        }

        sent += static_cast<std::size_t>(bytes_sent);
    }
}

void emit_profile_traffic(int client_fd, std::size_t pairs) {
    for (std::size_t index = 0; index < pairs; ++index) {
        const std::uint64_t sell_order_id = (2U * index) + 1U;
        const std::uint64_t buy_order_id = sell_order_id + 1U;

        send_all(client_fd, BinaryOrderMessage{
            .type = WireMessageType::submit,
            .side = Side::sell,
            .order_type = OrderType::limit,
            .flags = 0U,
            .instrument_id = 1U,
            .order_id = sell_order_id,
            .price_ticks = 100U,
            .quantity = 1U,
            .reserved = 0U,
        });

        send_all(client_fd, BinaryOrderMessage{
            .type = WireMessageType::submit,
            .side = Side::buy,
            .order_type = OrderType::limit,
            .flags = 0U,
            .instrument_id = 1U,
            .order_id = buy_order_id,
            .price_ticks = 100U,
            .quantity = 1U,
            .reserved = 0U,
        });
    }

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
}

}  // namespace

int main(int argc, char** argv) {
    const ProfileConfig config = parse_args(argc, argv);
    const auto [network_cpu, engine_cpu] = select_distinct_cpu_ids();

    SpscQueue<order_matching::EngineCommand, kCommandQueueSlots> command_queue;
    MatchingEngine engine((config.pairs * 2U) + 16U);
    MatchingEngineLoop<kCommandQueueSlots> engine_loop(engine, command_queue);

    EpollTcpGateway<kCommandQueueSlots> gateway(
        command_queue,
        EpollTcpGatewayConfig{
            .bind_address = "127.0.0.1",
            .port = 0,
            .backlog = 128,
            .max_events = 128,
            .network_cpu_id = network_cpu,
        }
    );

    if (!gateway.start()) {
        std::cerr << "Failed to start epoll gateway.\n";
        return 1;
    }

    ProfileStats stats{};
    order_matching::ThreadAffinityResult engine_affinity{};
    std::optional<unsigned> observed_engine_cpu;

    std::thread engine_thread([&]() {
        engine_affinity = order_matching::pin_current_thread_to_cpu(engine_cpu);
        observed_engine_cpu = current_cpu_id();

        engine_loop.run(
            [&](const MatchEvent&) {
                ++stats.trade_events;
            },
            [&](const EngineCommandResult& result) {
                if (result.type != order_matching::EngineCommandType::submit) {
                    return;
                }

                if (result.submit_result.was_rejected()) {
                    ++stats.rejected_orders;
                    return;
                }

                ++stats.accepted_orders;
                if (result.submit_result.trade_count == 0U) {
                    return;
                }

                ++stats.matched_orders;
                stats.end_to_end_histogram.record(result.end_to_end_latency_ns());
                stats.internal_histogram.record(result.internal_latency_ns());
            }
        );
    });

    const int client_fd = connect_to_loopback(gateway.listening_port());
    emit_profile_traffic(client_fd, config.pairs);
    [[maybe_unused]] const int client_close_result = ::close(client_fd);

    engine_thread.join();
    gateway.stop();

    const auto network_affinity = gateway.affinity_result();

    std::cout << "Latency Profile\n";
    std::cout << "  matched_orders: " << stats.matched_orders << '\n';
    std::cout << "  accepted_orders: " << stats.accepted_orders << '\n';
    std::cout << "  rejected_orders: " << stats.rejected_orders << '\n';
    std::cout << "  trade_events: " << stats.trade_events << '\n';
    std::cout << "  network_cpu: " << network_cpu << '\n';
    std::cout << "  engine_cpu: " << engine_cpu << '\n';
    std::cout << "  network_affinity: " << (network_affinity.success ? "pinned" : "failed") << '\n';
    std::cout << "  engine_affinity: " << (engine_affinity.success ? "pinned" : "failed") << '\n';
    if (gateway.observed_cpu_id().has_value()) {
        std::cout << "  observed_network_cpu: " << *gateway.observed_cpu_id() << '\n';
    }
    if (observed_engine_cpu.has_value()) {
        std::cout << "  observed_engine_cpu: " << *observed_engine_cpu << '\n';
    }

    std::cout << stats.end_to_end_histogram.report("End-to-End Latency (network ingress -> engine completion)");
    std::cout << stats.internal_histogram.report("Internal Matching Latency (engine dequeue -> completion)");

    const auto p99_internal_ns = stats.internal_histogram.percentile(99.0);
    std::cout << "  p99_internal_under_1us: " << (p99_internal_ns < 1000U ? "yes" : "no") << '\n';

    return (network_affinity.success && engine_affinity.success && stats.matched_orders == config.pairs) ? 0 : 1;
}
