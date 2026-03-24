#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <type_traits>
#include <unordered_map>

#include "order_matching/fixed_object_pool.hpp"
#include "order_matching/order.hpp"

namespace order_matching {

using Price = std::uint64_t;
using Quantity = std::uint64_t;
using OrderId = std::uint64_t;

struct alignas(64) PriceLevel {
    Price price_ticks{0};
    Quantity total_quantity{0};
    std::size_t order_count{0};
    Order* head{nullptr};
    Order* tail{nullptr};
    std::uint8_t reserved[24]{};
};

static_assert(alignof(PriceLevel) == 64, "PriceLevel must be cache-line aligned.");
static_assert(sizeof(PriceLevel) == 64, "PriceLevel must occupy exactly one cache line.");

enum class SubmitStatus : std::uint8_t {
    accepted = 0,
    filled = 1,
    rejected_duplicate_order_id = 2,
    rejected_invalid_quantity = 3,
    rejected_unsupported_order_type = 4,
    rejected_pool_exhausted = 5,
};

struct SubmitOrderRequest {
    OrderId order_id{0};
    std::uint64_t instrument_id{0};
    Price price_ticks{0};
    Quantity quantity{0};
    std::uint64_t timestamp_ns{0};
    Side side{Side::buy};
    OrderType type{OrderType::limit};
};

static_assert(
    std::is_trivially_copyable_v<SubmitOrderRequest>,
    "SubmitOrderRequest should remain trivially copyable for queue transport."
);

struct MatchEvent {
    OrderId buy_order_id{0};
    OrderId sell_order_id{0};
    Price price_ticks{0};
    Quantity quantity{0};
};

static_assert(std::is_trivially_copyable_v<MatchEvent>, "MatchEvent should stay lightweight.");

struct SubmitOrderResult {
    SubmitStatus status{SubmitStatus::accepted};
    Quantity executed_quantity{0};
    Quantity resting_quantity{0};
    std::size_t trade_count{0};

    [[nodiscard]] bool was_rejected() const noexcept {
        return status == SubmitStatus::rejected_duplicate_order_id ||
               status == SubmitStatus::rejected_invalid_quantity ||
               status == SubmitStatus::rejected_unsupported_order_type ||
               status == SubmitStatus::rejected_pool_exhausted;
    }

    [[nodiscard]] bool was_fully_filled() const noexcept {
        return status == SubmitStatus::filled;
    }

    [[nodiscard]] bool was_booked() const noexcept {
        return status == SubmitStatus::accepted;
    }
};

struct CancelOrderResult {
    bool cancelled{false};
    Quantity cancelled_quantity{0};
};

static_assert(std::is_trivially_copyable_v<CancelOrderResult>, "CancelOrderResult should stay lightweight.");

class MatchingEngine {
public:
    explicit MatchingEngine(std::size_t max_active_orders)
        : max_active_orders_(max_active_orders),
          order_pool_(max_active_orders + 1U) {
        live_orders_.reserve(max_active_orders);
    }

    template <typename TradeSink>
    [[nodiscard]] SubmitOrderResult submit_order(
        const SubmitOrderRequest& request,
        TradeSink&& trade_sink
    ) {
        return submit_order_impl(request, trade_sink);
    }

    [[nodiscard]] SubmitOrderResult submit_order(const SubmitOrderRequest& request) {
        auto noop_sink = [](const MatchEvent&) {};
        return submit_order_impl(request, noop_sink);
    }

    [[nodiscard]] CancelOrderResult cancel_order(OrderId order_id) {
        const auto live_order_it = live_orders_.find(order_id);
        if (live_order_it == live_orders_.end()) {
            return {};
        }

        Order* order = live_order_it->second;
        const Quantity cancelled_quantity = order->quantity;

        if (order->side == Side::buy) {
            auto level_it = bids_.find(order->price_ticks);
            assert(level_it != bids_.end());

            remove_from_level(level_it->second, order);
            level_it->second.total_quantity -= cancelled_quantity;

            if (level_it->second.order_count == 0U) {
                bids_.erase(level_it);
            }
        } else {
            auto level_it = asks_.find(order->price_ticks);
            assert(level_it != asks_.end());

            remove_from_level(level_it->second, order);
            level_it->second.total_quantity -= cancelled_quantity;

            if (level_it->second.order_count == 0U) {
                asks_.erase(level_it);
            }
        }

        live_orders_.erase(live_order_it);
        order_pool_.release(order);
        return {.cancelled = true, .cancelled_quantity = cancelled_quantity};
    }

    [[nodiscard]] const Order* find_order(OrderId order_id) const noexcept {
        const auto live_order_it = live_orders_.find(order_id);
        if (live_order_it == live_orders_.end()) {
            return nullptr;
        }

        return live_order_it->second;
    }

    [[nodiscard]] bool has_order(OrderId order_id) const noexcept {
        return live_orders_.contains(order_id);
    }

    [[nodiscard]] std::size_t live_order_count() const noexcept {
        return live_orders_.size();
    }

    [[nodiscard]] std::size_t max_active_orders() const noexcept {
        return max_active_orders_;
    }

    [[nodiscard]] std::optional<Price> best_bid_price() const noexcept {
        if (bids_.empty()) {
            return std::nullopt;
        }

        return bids_.begin()->first;
    }

    [[nodiscard]] std::optional<Price> best_ask_price() const noexcept {
        if (asks_.empty()) {
            return std::nullopt;
        }

        return asks_.begin()->first;
    }

    [[nodiscard]] Quantity quantity_at_level(Side side, Price price_ticks) const noexcept {
        if (side == Side::buy) {
            const auto level_it = bids_.find(price_ticks);
            return level_it == bids_.end() ? 0U : level_it->second.total_quantity;
        }

        const auto level_it = asks_.find(price_ticks);
        return level_it == asks_.end() ? 0U : level_it->second.total_quantity;
    }

    [[nodiscard]] std::size_t order_count_at_level(Side side, Price price_ticks) const noexcept {
        if (side == Side::buy) {
            const auto level_it = bids_.find(price_ticks);
            return level_it == bids_.end() ? 0U : level_it->second.order_count;
        }

        const auto level_it = asks_.find(price_ticks);
        return level_it == asks_.end() ? 0U : level_it->second.order_count;
    }

private:
    using BidBook = std::map<Price, PriceLevel, std::greater<Price>>;
    using AskBook = std::map<Price, PriceLevel, std::less<Price>>;

    template <typename TradeSink>
    [[nodiscard]] SubmitOrderResult submit_order_impl(
        const SubmitOrderRequest& request,
        TradeSink& trade_sink
    ) {
        SubmitOrderResult result{};

        if (request.type != OrderType::limit) {
            result.status = SubmitStatus::rejected_unsupported_order_type;
            return result;
        }

        if (request.quantity == 0U) {
            result.status = SubmitStatus::rejected_invalid_quantity;
            return result;
        }

        if (live_orders_.contains(request.order_id)) {
            result.status = SubmitStatus::rejected_duplicate_order_id;
            return result;
        }

        Order* incoming = order_pool_.acquire();
        if (incoming == nullptr) {
            result.status = SubmitStatus::rejected_pool_exhausted;
            return result;
        }

        incoming->order_id = request.order_id;
        incoming->instrument_id = request.instrument_id;
        incoming->price_ticks = request.price_ticks;
        incoming->quantity = request.quantity;
        incoming->timestamp_ns = request.timestamp_ns;
        incoming->prev = nullptr;
        incoming->next = nullptr;
        incoming->side = request.side;
        incoming->type = request.type;
        incoming->flags = 0U;

        if (incoming->side == Side::buy) {
            match_order(
                *incoming,
                asks_,
                [](Price incoming_price, Price resting_price) {
                    return incoming_price >= resting_price;
                },
                result,
                trade_sink
            );
        } else {
            match_order(
                *incoming,
                bids_,
                [](Price incoming_price, Price resting_price) {
                    return incoming_price <= resting_price;
                },
                result,
                trade_sink
            );
        }

        result.resting_quantity = incoming->quantity;

        if (incoming->quantity == 0U) {
            result.status = SubmitStatus::filled;
            order_pool_.release(incoming);
            return result;
        }

        add_to_book(incoming);
        live_orders_.emplace(incoming->order_id, incoming);
        result.status = SubmitStatus::accepted;
        return result;
    }

    template <typename Book, typename PriceCrossed, typename TradeSink>
    void match_order(
        Order& incoming,
        Book& opposite_book,
        PriceCrossed&& price_crossed,
        SubmitOrderResult& result,
        TradeSink& trade_sink
    ) {
        while (incoming.quantity > 0U && !opposite_book.empty()) {
            auto level_it = opposite_book.begin();
            if (!price_crossed(incoming.price_ticks, level_it->first)) {
                break;
            }

            PriceLevel& level = level_it->second;

            while (incoming.quantity > 0U && level.head != nullptr) {
                Order* resting = level.head;
                const Quantity executed_quantity = std::min(incoming.quantity, resting->quantity);

                incoming.quantity -= executed_quantity;
                resting->quantity -= executed_quantity;
                level.total_quantity -= executed_quantity;
                result.executed_quantity += executed_quantity;
                ++result.trade_count;

                MatchEvent match_event{};
                if (incoming.side == Side::buy) {
                    match_event.buy_order_id = incoming.order_id;
                    match_event.sell_order_id = resting->order_id;
                } else {
                    match_event.buy_order_id = resting->order_id;
                    match_event.sell_order_id = incoming.order_id;
                }
                match_event.price_ticks = resting->price_ticks;
                match_event.quantity = executed_quantity;
                trade_sink(match_event);

                if (resting->quantity == 0U) {
                    remove_from_level(level, resting);
                    live_orders_.erase(resting->order_id);
                    order_pool_.release(resting);
                }
            }

            if (level.order_count == 0U) {
                opposite_book.erase(level_it);
            }
        }
    }

    void add_to_book(Order* order) {
        if (order->side == Side::buy) {
            auto [level_it, inserted] = bids_.try_emplace(order->price_ticks);
            if (inserted) {
                level_it->second.price_ticks = order->price_ticks;
            }

            add_to_level(level_it->second, order);
            level_it->second.total_quantity += order->quantity;
            return;
        }

        auto [level_it, inserted] = asks_.try_emplace(order->price_ticks);
        if (inserted) {
            level_it->second.price_ticks = order->price_ticks;
        }

        add_to_level(level_it->second, order);
        level_it->second.total_quantity += order->quantity;
    }

    static void add_to_level(PriceLevel& level, Order* order) noexcept {
        order->prev = level.tail;
        order->next = nullptr;

        if (level.tail != nullptr) {
            level.tail->next = order;
        } else {
            level.head = order;
        }

        level.tail = order;
        ++level.order_count;
    }

    static void remove_from_level(PriceLevel& level, Order* order) noexcept {
        if (order->prev != nullptr) {
            order->prev->next = order->next;
        } else {
            level.head = order->next;
        }

        if (order->next != nullptr) {
            order->next->prev = order->prev;
        } else {
            level.tail = order->prev;
        }

        order->prev = nullptr;
        order->next = nullptr;

        assert(level.order_count > 0U);
        --level.order_count;
    }

    std::size_t max_active_orders_{0};
    FixedObjectPool<Order> order_pool_;
    std::unordered_map<OrderId, Order*> live_orders_{};
    BidBook bids_{};
    AskBook asks_{};
};

}  // namespace order_matching
