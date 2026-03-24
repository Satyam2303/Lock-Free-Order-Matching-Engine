#include <cassert>

#include "order_matching/fixed_object_pool.hpp"
#include "order_matching/order.hpp"

namespace order_matching {
namespace {

struct TrackedValue {
    static inline int live_count = 0;

    int value{0};

    explicit TrackedValue(int initial) : value(initial) {
        ++live_count;
    }

    ~TrackedValue() {
        --live_count;
    }
};

}  // namespace
}  // namespace order_matching

int main() {
    using order_matching::FixedObjectPool;
    using order_matching::Order;
    using order_matching::TrackedValue;

    FixedObjectPool<Order> order_pool(2);

    auto* first = order_pool.acquire();
    auto* second = order_pool.acquire();
    auto* exhausted = order_pool.acquire();

    assert(first != nullptr);
    assert(second != nullptr);
    assert(exhausted == nullptr);
    if (exhausted != nullptr) {
        return 1;
    }
    assert(order_pool.capacity() == 2);
    assert(order_pool.available() == 0);
    assert(order_pool.in_use() == 2);

    order_pool.release(second);

    auto* recycled = order_pool.acquire();
    assert(recycled == second);
    order_pool.release(recycled);
    order_pool.release(first);

    {
        FixedObjectPool<TrackedValue> tracked_pool(2);
        auto* tracked = tracked_pool.acquire(42);
        assert(tracked != nullptr);
        assert(tracked->value == 42);
        assert(TrackedValue::live_count == 1);
        tracked_pool.release(tracked);
        assert(TrackedValue::live_count == 0);
    }

    assert(TrackedValue::live_count == 0);
    return 0;
}
