#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>

namespace order_matching {

// Single-threaded fixed pool intended to be sharded per worker thread later.
template <typename T>
class alignas(64) FixedObjectPool {
public:
    explicit FixedObjectPool(std::size_t capacity)
        : free_list_(capacity == 0 ? nullptr : std::make_unique<T*[]>(capacity)),
          occupied_(capacity == 0 ? nullptr : std::make_unique<std::uint8_t[]>(capacity)),
          capacity_(capacity),
          free_top_(capacity) {
        if (capacity_ == 0) {
            return;
        }

        storage_ = std::allocator_traits<Allocator>::allocate(allocator_, capacity_);
        std::fill_n(occupied_.get(), capacity_, std::uint8_t{0});

        for (std::size_t index = 0; index < capacity_; ++index) {
            free_list_[index] = storage_ + index;
        }
    }

    ~FixedObjectPool() {
        reset();

        if (storage_ != nullptr) {
            std::allocator_traits<Allocator>::deallocate(allocator_, storage_, capacity_);
        }
    }

    FixedObjectPool(const FixedObjectPool&) = delete;
    FixedObjectPool& operator=(const FixedObjectPool&) = delete;
    FixedObjectPool(FixedObjectPool&&) = delete;
    FixedObjectPool& operator=(FixedObjectPool&&) = delete;

    template <typename... Args>
    [[nodiscard]] T* acquire(Args&&... args) {
        if (free_top_ == 0) {
            return nullptr;
        }

        const std::size_t stack_index = free_top_ - 1;
        T* slot = free_list_[stack_index];
        free_top_ = stack_index;

        try {
            std::construct_at(slot, std::forward<Args>(args)...);
            occupied_[index_of(slot)] = std::uint8_t{1};
            return slot;
        } catch (...) {
            free_list_[free_top_] = slot;
            ++free_top_;
            throw;
        }
    }

    void release(T* object) noexcept {
        if (object == nullptr) {
            return;
        }

        const std::size_t index = index_of(object);
        assert(index < capacity_);
        assert(occupied_[index] == std::uint8_t{1});

        std::destroy_at(object);
        occupied_[index] = std::uint8_t{0};
        free_list_[free_top_] = object;
        ++free_top_;
    }

    void reset() noexcept {
        for (std::size_t index = 0; index < capacity_; ++index) {
            if (occupied_[index] == std::uint8_t{1}) {
                std::destroy_at(storage_ + index);
                occupied_[index] = std::uint8_t{0};
            }
        }

        free_top_ = capacity_;
        for (std::size_t index = 0; index < capacity_; ++index) {
            free_list_[index] = storage_ + index;
        }
    }

    [[nodiscard]] std::size_t capacity() const noexcept {
        return capacity_;
    }

    [[nodiscard]] std::size_t available() const noexcept {
        return free_top_;
    }

    [[nodiscard]] std::size_t in_use() const noexcept {
        return capacity_ - free_top_;
    }

private:
    using Allocator = std::allocator<T>;

    [[nodiscard]] std::size_t index_of(const T* object) const noexcept {
        assert(storage_ != nullptr || capacity_ == 0);
        assert(object >= storage_);
        assert(object < storage_ + capacity_);
        return static_cast<std::size_t>(object - storage_);
    }

    alignas(64) Allocator allocator_{};
    T* storage_{nullptr};
    std::unique_ptr<T*[]> free_list_{};
    std::unique_ptr<std::uint8_t[]> occupied_{};
    std::size_t capacity_{0};
    std::size_t free_top_{0};
};

}  // namespace order_matching
