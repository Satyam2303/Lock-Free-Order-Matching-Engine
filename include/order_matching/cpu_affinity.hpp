#pragma once

#include <cerrno>
#include <cstdint>
#include <optional>
#include <pthread.h>
#include <sched.h>
#include <thread>
#include <vector>

namespace order_matching {

struct ThreadAffinityResult {
    bool success{false};
    int error_code{0};
};

[[nodiscard]] inline ThreadAffinityResult pin_thread_to_cpu(
    pthread_t thread,
    unsigned cpu_id
) noexcept {
    cpu_set_t cpu_set{};
    CPU_ZERO(&cpu_set);
    CPU_SET(cpu_id, &cpu_set);

    const int result = pthread_setaffinity_np(thread, sizeof(cpu_set), &cpu_set);
    return {
        .success = result == 0,
        .error_code = result,
    };
}

[[nodiscard]] inline ThreadAffinityResult pin_current_thread_to_cpu(unsigned cpu_id) noexcept {
    return pin_thread_to_cpu(pthread_self(), cpu_id);
}

[[nodiscard]] inline std::optional<unsigned> current_cpu_id() noexcept {
    const int cpu_id = sched_getcpu();
    if (cpu_id < 0) {
        return std::nullopt;
    }

    return static_cast<unsigned>(cpu_id);
}

[[nodiscard]] inline std::vector<unsigned> available_cpu_ids() {
    cpu_set_t cpu_set{};
    CPU_ZERO(&cpu_set);

    if (sched_getaffinity(0, sizeof(cpu_set), &cpu_set) != 0) {
        return {};
    }

    std::vector<unsigned> cpu_ids;
    cpu_ids.reserve(std::thread::hardware_concurrency());
    for (int cpu_id = 0; cpu_id < CPU_SETSIZE; ++cpu_id) {
        if (CPU_ISSET(cpu_id, &cpu_set)) {
            cpu_ids.push_back(static_cast<unsigned>(cpu_id));
        }
    }

    return cpu_ids;
}

}  // namespace order_matching
