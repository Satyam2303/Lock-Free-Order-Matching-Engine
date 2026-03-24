#include <cstdlib>
#include <iostream>
#include <string_view>
#include <vector>

#include "order_matching/engine_loop.hpp"
#include "order_matching/latency_histogram.hpp"

namespace {

using order_matching::EngineCommandResult;
using order_matching::Gateway;
using order_matching::LatencyHistogram;
using order_matching::MatchEvent;
using order_matching::MatchingEngine;
using order_matching::MatchingEngineLoop;
using order_matching::OrderType;
using order_matching::Side;
using order_matching::SpscQueue;
using order_matching::SubmitOrderRequest;
using order_matching::SubmitStatus;

void expect(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "Test failure: " << message << '\n';
        std::exit(1);
    }
}

SubmitOrderRequest make_limit_order(
    std::uint64_t order_id,
    Side side,
    std::uint64_t price_ticks,
    std::uint64_t quantity
) {
    return SubmitOrderRequest{
        .order_id = order_id,
        .instrument_id = 1U,
        .price_ticks = price_ticks,
        .quantity = quantity,
        .timestamp_ns = 0U,
        .side = side,
        .type = OrderType::limit,
    };
}

void test_latency_histogram_tracks_percentiles_and_overflow() {
    LatencyHistogram<8U, 100U> histogram;

    histogram.record(10U);
    histogram.record(90U);
    histogram.record(110U);
    histogram.record(220U);
    histogram.record(770U);
    histogram.record(950U);

    expect(histogram.sample_count() == 6U, "histogram should count all samples");
    expect(histogram.overflow_count() == 1U, "values beyond the tracked range should overflow");
    expect(histogram.min_latency_ns() == 10U, "minimum latency should match the smallest sample");
    expect(histogram.max_latency_ns() == 950U, "maximum latency should match the largest sample");
    expect(histogram.percentile(50.0) == 200U, "p50 should land in the second bucket");
    expect(histogram.percentile(99.0) == 950U, "overflow percentiles should return the max sample");
}

void test_engine_results_carry_timestamps_for_matched_orders() {
    SpscQueue<order_matching::EngineCommand, 16U> queue;
    Gateway<16U> gateway(queue);
    MatchingEngine engine(16);
    MatchingEngineLoop<16U> loop(engine, queue);
    std::vector<EngineCommandResult> results;

    expect(gateway.try_submit(make_limit_order(1U, Side::sell, 101U, 5U)), "resting sell should enqueue");
    expect(gateway.try_submit(make_limit_order(2U, Side::buy, 101U, 5U)), "aggressive buy should enqueue");
    expect(gateway.try_shutdown(), "shutdown should enqueue");

    loop.run(
        [&](const MatchEvent&) {},
        [&](const EngineCommandResult& result) {
            results.push_back(result);
        }
    );

    expect(results.size() == 2U, "two submit commands should produce two results");
    expect(results[1].submit_result.status == SubmitStatus::filled, "aggressive buy should fill");
    expect(results[1].submit_result.trade_count == 1U, "aggressive buy should generate one trade");
    expect(results[1].ingress_timestamp_ns > 0U, "enqueue path should stamp ingress time");
    expect(
        results[1].engine_start_timestamp_ns >= results[1].ingress_timestamp_ns,
        "engine start should not precede ingress"
    );
    expect(
        results[1].completion_timestamp_ns >= results[1].engine_start_timestamp_ns,
        "completion should not precede engine start"
    );
    expect(results[1].internal_latency_ns() > 0U, "internal latency should be measurable");
    expect(results[1].end_to_end_latency_ns() >= results[1].internal_latency_ns(), "end-to-end latency should dominate internal latency");
}

}  // namespace

int main() {
    test_latency_histogram_tracks_percentiles_and_overflow();
    test_engine_results_carry_timestamps_for_matched_orders();
    return 0;
}
