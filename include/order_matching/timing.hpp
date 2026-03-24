#pragma once

#include <chrono>
#include <cstdint>

namespace order_matching {

using TimestampNs = std::uint64_t;
using TimestampClock = std::chrono::high_resolution_clock;

[[nodiscard]] inline TimestampNs current_time_ns() noexcept {
    return static_cast<TimestampNs>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            TimestampClock::now().time_since_epoch()
        ).count()
    );
}

}  // namespace order_matching
