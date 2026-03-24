#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>

#include "order_matching/fixed_object_pool.hpp"
#include "order_matching/order.hpp"

namespace order_matching {
namespace {

constexpr std::size_t kPoolCapacity = 1U << 20;

void populate_order(Order& order, std::uint64_t seed) {
    order.order_id = seed;
    order.instrument_id = seed % 512U;
    order.price_ticks = 100'000U + seed;
    order.quantity = 10U + (seed % 100U);
    order.timestamp_ns = seed * 100U;
    order.side = (seed & 1U) == 0U ? Side::buy : Side::sell;
    order.type = OrderType::limit;
    order.flags = static_cast<std::uint16_t>(seed & 0xFFFFU);
}

static void BM_NewOrder(benchmark::State& state) {
    std::uint64_t seed = 0;

    for (auto _ : state) {
        auto* order = new Order();
        populate_order(*order, seed++);
        benchmark::DoNotOptimize(order);
        benchmark::ClobberMemory();
        delete order;
    }
}

static void BM_PoolAcquire(benchmark::State& state) {
    FixedObjectPool<Order> pool(kPoolCapacity);
    std::uint64_t seed = 0;

    for (auto _ : state) {
        auto* order = pool.acquire();
        if (order == nullptr) {
            state.SkipWithError("Pool exhausted during benchmark.");
            break;
        }

        populate_order(*order, seed++);
        benchmark::DoNotOptimize(order);
        benchmark::ClobberMemory();
        pool.release(order);
    }
}

BENCHMARK(BM_NewOrder);
BENCHMARK(BM_PoolAcquire);

}  // namespace
}  // namespace order_matching

BENCHMARK_MAIN();
