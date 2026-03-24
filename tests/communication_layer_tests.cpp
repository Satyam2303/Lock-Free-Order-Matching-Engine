#include <cstdlib>
#include <iostream>
#include <string_view>
#include <thread>
#include <vector>

#include "order_matching/engine_loop.hpp"

namespace {

using order_matching::EngineCommandResult;
using order_matching::EngineCommandType;
using order_matching::Gateway;
using order_matching::MatchEvent;
using order_matching::MatchingEngine;
using order_matching::MatchingEngineLoop;
using order_matching::OrderId;
using order_matching::OrderType;
using order_matching::Price;
using order_matching::Quantity;
using order_matching::Side;
using order_matching::SpscQueue;
using order_matching::SubmitOrderRequest;
using order_matching::SubmitStatus;

constexpr std::size_t kQueueSlots = 16U;

void expect(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "Test failure: " << message << '\n';
        std::exit(1);
    }
}

SubmitOrderRequest make_limit_order(
    OrderId order_id,
    Side side,
    Price price_ticks,
    Quantity quantity,
    std::uint64_t timestamp_ns = 0U
) {
    return SubmitOrderRequest{
        .order_id = order_id,
        .instrument_id = 1U,
        .price_ticks = price_ticks,
        .quantity = quantity,
        .timestamp_ns = timestamp_ns,
        .side = side,
        .type = OrderType::limit,
    };
}

template <typename Action>
void spin_until(Action&& action) {
    while (!action()) {
    }
}

void test_spsc_queue_preserves_order_across_threads() {
    constexpr std::size_t item_count = 10'000U;
    SpscQueue<std::uint64_t, 1024U> queue;
    std::vector<std::uint64_t> received;
    received.reserve(item_count);

    std::thread producer([&]() {
        for (std::uint64_t value = 0; value < item_count; ++value) {
            spin_until([&]() {
                return queue.try_enqueue(value);
            });
        }
    });

    for (std::uint64_t expected = 0; expected < item_count; ++expected) {
        std::uint64_t value = 0;
        spin_until([&]() {
            return queue.try_dequeue(value);
        });
        received.push_back(value);
    }

    producer.join();

    expect(received.size() == item_count, "consumer should receive every queued item");
    for (std::uint64_t index = 0; index < item_count; ++index) {
        expect(received[index] == index, "queue should preserve FIFO order across threads");
    }
    expect(queue.empty(), "queue should be empty after all items are drained");
}

void test_engine_loop_processes_gateway_commands_without_mutexes() {
    SpscQueue<order_matching::EngineCommand, kQueueSlots> queue;
    Gateway<kQueueSlots> gateway(queue);
    MatchingEngine engine(16);
    MatchingEngineLoop<kQueueSlots> loop(engine, queue);

    std::vector<EngineCommandResult> results;
    std::vector<MatchEvent> trades;

    std::thread consumer([&]() {
        loop.run(
            [&](const MatchEvent& trade) {
                trades.push_back(trade);
            },
            [&](const EngineCommandResult& result) {
                results.push_back(result);
            }
        );
    });

    spin_until([&]() {
        return gateway.try_submit(make_limit_order(100U, Side::sell, 101U, 10U, 1U));
    });
    spin_until([&]() {
        return gateway.try_submit(make_limit_order(101U, Side::buy, 101U, 4U, 2U));
    });
    spin_until([&]() {
        return gateway.try_cancel(100U);
    });
    spin_until([&]() {
        return gateway.try_shutdown();
    });

    consumer.join();

    expect(results.size() == 3U, "submit, submit, and cancel should each produce a result");
    expect(results[0].type == EngineCommandType::submit, "first result should correspond to the resting sell");
    expect(results[0].order_id == 100U, "first result should identify the resting sell order");
    expect(results[0].submit_result.status == SubmitStatus::accepted, "resting sell should be accepted");

    expect(results[1].type == EngineCommandType::submit, "second result should correspond to the aggressive buy");
    expect(results[1].order_id == 101U, "second result should identify the buy order");
    expect(results[1].submit_result.status == SubmitStatus::filled, "aggressive buy should fully fill");
    expect(results[1].submit_result.executed_quantity == 4U, "aggressive buy should execute four units");

    expect(results[2].type == EngineCommandType::cancel, "third result should correspond to cancellation");
    expect(results[2].order_id == 100U, "cancel result should identify the resting sell order");
    expect(results[2].cancel_result.cancelled, "remaining resting sell should be cancellable");
    expect(results[2].cancel_result.cancelled_quantity == 6U, "cancel should remove the unfilled remainder");

    expect(trades.size() == 1U, "the matched buy should generate one trade event");
    expect(trades[0].buy_order_id == 101U, "trade should report the aggressive buy as the buyer");
    expect(trades[0].sell_order_id == 100U, "trade should report the resting sell as the seller");
    expect(trades[0].quantity == 4U, "trade event should capture the executed quantity");
    expect(trades[0].price_ticks == 101U, "trade should execute at the resting sell price");
    expect(engine.live_order_count() == 0U, "book should be empty after cancellation of the remainder");
}

}  // namespace

int main() {
    test_spsc_queue_preserves_order_across_threads();
    test_engine_loop_processes_gateway_commands_without_mutexes();
    return 0;
}
