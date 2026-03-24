#pragma once

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace order_matching {

namespace detail {

struct alignas(64) CacheAlignedIndex {
    std::atomic<std::size_t> value{0};
    std::uint8_t padding[64 - sizeof(std::atomic<std::size_t>)]{};
};

static_assert(sizeof(CacheAlignedIndex) == 64, "Queue cursors should occupy one cache line.");

}  // namespace detail

template <typename T, std::size_t Capacity>
class SpscQueue {
public:
    static_assert(Capacity >= 2U, "SPSC queue capacity must be at least two slots.");
    static_assert(std::is_trivially_copyable_v<T>, "SPSC queue messages must be trivially copyable.");

    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
        return Capacity - 1U;
    }

    [[nodiscard]] bool try_enqueue(const T& value) noexcept {
        const std::size_t tail = tail_.value.load(std::memory_order_relaxed);
        const std::size_t next_tail = increment(tail);

        if (next_tail == head_.value.load(std::memory_order_acquire)) {
            return false;
        }

        buffer_[tail] = value;
        tail_.value.store(next_tail, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool try_dequeue(T& value) noexcept {
        const std::size_t head = head_.value.load(std::memory_order_relaxed);

        if (head == tail_.value.load(std::memory_order_acquire)) {
            return false;
        }

        value = buffer_[head];
        head_.value.store(increment(head), std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool empty() const noexcept {
        const std::size_t head = head_.value.load(std::memory_order_acquire);
        const std::size_t tail = tail_.value.load(std::memory_order_acquire);
        return head == tail;
    }

private:
    [[nodiscard]] static constexpr std::size_t increment(std::size_t index) noexcept {
        return (index + 1U) % Capacity;
    }

    std::array<T, Capacity> buffer_{};
    detail::CacheAlignedIndex head_{};
    detail::CacheAlignedIndex tail_{};
};

}  // namespace order_matching
