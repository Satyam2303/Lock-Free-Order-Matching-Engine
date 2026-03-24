#include <cstdlib>
#include <iostream>
#include <optional>
#include <string_view>
#include <vector>

#include "order_matching/matching_engine.hpp"

namespace {

using order_matching::CancelOrderResult;
using order_matching::MatchEvent;
using order_matching::MatchingEngine;
using order_matching::Order;
using order_matching::OrderId;
using order_matching::OrderType;
using order_matching::Price;
using order_matching::Quantity;
using order_matching::Side;
using order_matching::SubmitOrderRequest;
using order_matching::SubmitStatus;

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

void test_full_fill_removes_both_orders() {
    MatchingEngine engine(16);
    std::vector<MatchEvent> trades;

    const auto resting_sell = engine.submit_order(make_limit_order(1U, Side::sell, 101U, 10U, 1U));
    expect(resting_sell.status == SubmitStatus::accepted, "resting sell should book");
    expect(engine.best_ask_price() == std::optional<Price>{101U}, "best ask should be 101");

    const auto aggressive_buy = engine.submit_order(
        make_limit_order(2U, Side::buy, 105U, 10U, 2U),
        [&](const MatchEvent& trade) {
            trades.push_back(trade);
        }
    );

    expect(aggressive_buy.status == SubmitStatus::filled, "aggressive buy should fully fill");
    expect(aggressive_buy.executed_quantity == 10U, "full fill should execute all 10 units");
    expect(aggressive_buy.resting_quantity == 0U, "filled buy should not rest");
    expect(aggressive_buy.trade_count == 1U, "full fill should create one trade");
    expect(trades.size() == 1U, "trade callback should receive one event");
    expect(trades.front().buy_order_id == 2U, "trade should attribute the buy side correctly");
    expect(trades.front().sell_order_id == 1U, "trade should attribute the sell side correctly");
    expect(trades.front().price_ticks == 101U, "trade should execute at resting ask price");
    expect(trades.front().quantity == 10U, "trade quantity should match the fill");
    expect(engine.live_order_count() == 0U, "fully matched orders should leave no live orders");
    expect(!engine.best_bid_price().has_value(), "book should have no best bid after full fill");
    expect(!engine.best_ask_price().has_value(), "book should have no best ask after full fill");
}

void test_partial_fill_leaves_resting_quantity() {
    MatchingEngine engine(16);
    std::vector<MatchEvent> trades;

    const auto resting_sell = engine.submit_order(make_limit_order(10U, Side::sell, 101U, 10U, 1U));
    expect(resting_sell.status == SubmitStatus::accepted, "setup sell order should book");

    const auto buy = engine.submit_order(
        make_limit_order(11U, Side::buy, 101U, 4U, 2U),
        [&](const MatchEvent& trade) {
            trades.push_back(trade);
        }
    );

    expect(buy.status == SubmitStatus::filled, "smaller incoming buy should fully fill");
    expect(buy.executed_quantity == 4U, "partial fill should execute four units");
    expect(engine.best_ask_price() == std::optional<Price>{101U}, "remaining ask should stay at 101");
    expect(engine.quantity_at_level(Side::sell, 101U) == 6U, "six units should remain on the ask");
    expect(engine.order_count_at_level(Side::sell, 101U) == 1U, "ask level should keep one resting order");

    const Order* resting = engine.find_order(10U);
    expect(resting != nullptr, "partially filled resting order should stay live");
    expect(resting->quantity == 6U, "resting order quantity should be reduced to six");
    expect(trades.size() == 1U, "partial fill should still create one trade event");
    expect(trades.front().quantity == 4U, "trade event should report the executed quantity");
}

void test_partial_fill_books_incoming_remainder() {
    MatchingEngine engine(16);
    std::vector<MatchEvent> trades;

    const auto resting_sell = engine.submit_order(make_limit_order(20U, Side::sell, 100U, 5U, 1U));
    expect(resting_sell.status == SubmitStatus::accepted, "setup sell order should book");

    const auto buy = engine.submit_order(
        make_limit_order(21U, Side::buy, 101U, 8U, 2U),
        [&](const MatchEvent& trade) {
            trades.push_back(trade);
        }
    );

    expect(buy.status == SubmitStatus::accepted, "incoming buy remainder should book");
    expect(buy.executed_quantity == 5U, "incoming buy should execute available liquidity");
    expect(buy.resting_quantity == 3U, "three units should remain on the bid");
    expect(engine.best_bid_price() == std::optional<Price>{101U}, "remainder should become best bid");
    expect(engine.quantity_at_level(Side::buy, 101U) == 3U, "bid level should store the remainder");
    expect(engine.order_count_at_level(Side::buy, 101U) == 1U, "booked remainder should be one order");
    expect(engine.best_ask_price() == std::nullopt, "ask side should be empty after full depletion");

    const Order* resting = engine.find_order(21U);
    expect(resting != nullptr, "incoming remainder should be tracked as a live order");
    expect(resting->quantity == 3U, "booked remainder should keep three units");
    expect(trades.size() == 1U, "one resting order should produce one trade");
    expect(trades.front().price_ticks == 100U, "trade should use resting order price");
}

void test_cancellation_updates_doubly_linked_fifo() {
    MatchingEngine engine(16);
    std::vector<MatchEvent> trades;

    const auto first_bid = engine.submit_order(make_limit_order(30U, Side::buy, 99U, 3U, 1U));
    const auto second_bid = engine.submit_order(make_limit_order(31U, Side::buy, 99U, 4U, 2U));
    const auto third_bid = engine.submit_order(make_limit_order(32U, Side::buy, 99U, 5U, 3U));
    expect(first_bid.status == SubmitStatus::accepted, "first setup bid should book");
    expect(second_bid.status == SubmitStatus::accepted, "second setup bid should book");
    expect(third_bid.status == SubmitStatus::accepted, "third setup bid should book");

    const CancelOrderResult cancel_middle = engine.cancel_order(31U);
    expect(cancel_middle.cancelled, "cancelling the middle order should succeed");
    expect(cancel_middle.cancelled_quantity == 4U, "cancel should report removed quantity");
    expect(!engine.has_order(31U), "cancelled order should disappear from the live map");
    expect(engine.order_count_at_level(Side::buy, 99U) == 2U, "only two orders should remain at the bid");
    expect(engine.quantity_at_level(Side::buy, 99U) == 8U, "remaining bid quantity should exclude the cancelled order");

    const auto aggressive_sell = engine.submit_order(
        make_limit_order(33U, Side::sell, 99U, 8U, 4U),
        [&](const MatchEvent& trade) {
            trades.push_back(trade);
        }
    );

    expect(aggressive_sell.status == SubmitStatus::filled, "sell should fully consume the remaining bid level");
    expect(trades.size() == 2U, "two remaining resting orders should generate two fills");
    expect(trades[0].buy_order_id == 30U, "FIFO should keep the earliest order first");
    expect(trades[0].quantity == 3U, "first trade should consume the head order");
    expect(trades[1].buy_order_id == 32U, "tail order should match after the head");
    expect(trades[1].quantity == 5U, "second trade should consume the last remaining order");
    expect(!engine.best_bid_price().has_value(), "bid level should be empty after both fills");

    const CancelOrderResult cancel_missing = engine.cancel_order(999U);
    expect(!cancel_missing.cancelled, "cancelling an unknown order should fail cleanly");
}

void test_duplicate_and_invalid_orders_are_rejected() {
    MatchingEngine engine(4);

    const auto accepted = engine.submit_order(make_limit_order(40U, Side::buy, 98U, 2U, 1U));
    expect(accepted.status == SubmitStatus::accepted, "first order should be accepted");

    const auto duplicate = engine.submit_order(make_limit_order(40U, Side::sell, 98U, 2U, 2U));
    expect(
        duplicate.status == SubmitStatus::rejected_duplicate_order_id,
        "duplicate order ids should be rejected"
    );

    const auto invalid_quantity = engine.submit_order(make_limit_order(41U, Side::sell, 98U, 0U, 3U));
    expect(
        invalid_quantity.status == SubmitStatus::rejected_invalid_quantity,
        "zero-quantity orders should be rejected"
    );
}

}  // namespace

int main() {
    test_full_fill_removes_both_orders();
    test_partial_fill_leaves_resting_quantity();
    test_partial_fill_books_incoming_remainder();
    test_cancellation_updates_doubly_linked_fifo();
    test_duplicate_and_invalid_orders_are_rejected();
    return 0;
}
