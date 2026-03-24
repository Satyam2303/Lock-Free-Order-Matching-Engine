#pragma once

#include <cstddef>
#include <cstdint>

namespace order_matching {

enum class Side : std::uint8_t {
    buy = 0,
    sell = 1,
};

enum class OrderType : std::uint8_t {
    limit = 0,
    market = 1,
};

// Keep each order on a single cache line to avoid cross-thread false sharing.
struct alignas(64) Order {
    std::uint64_t order_id{0};
    std::uint64_t instrument_id{0};
    std::uint64_t price_ticks{0};
    std::uint64_t quantity{0};
    std::uint64_t timestamp_ns{0};
    Order* prev{nullptr};
    Order* next{nullptr};
    Side side{Side::buy};
    OrderType type{OrderType::limit};
    std::uint16_t flags{0};
    std::uint8_t reserved[4]{};
};

static_assert(alignof(Order) == 64, "Order must be cache-line aligned.");
static_assert(sizeof(Order) == 64, "Order must occupy exactly one cache line.");

}  // namespace order_matching
