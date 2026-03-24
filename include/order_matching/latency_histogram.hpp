#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>

namespace order_matching {

template <std::size_t BucketCount = 16384U, std::uint64_t BucketWidthNs = 64U>
class LatencyHistogram {
public:
    static_assert(BucketCount > 0U, "LatencyHistogram requires at least one bucket.");
    static_assert(BucketWidthNs > 0U, "LatencyHistogram requires a non-zero bucket width.");

    void record(std::uint64_t latency_ns) noexcept {
        ++sample_count_;
        total_latency_ns_ += latency_ns;
        min_latency_ns_ = std::min(min_latency_ns_, latency_ns);
        max_latency_ns_ = std::max(max_latency_ns_, latency_ns);

        const std::size_t bucket_index = static_cast<std::size_t>(latency_ns / BucketWidthNs);
        if (bucket_index >= BucketCount) {
            ++overflow_count_;
            return;
        }

        ++buckets_[bucket_index];
        first_bucket_index_ = std::min(first_bucket_index_, bucket_index);
        last_bucket_index_ = std::max(last_bucket_index_, bucket_index);
    }

    [[nodiscard]] bool empty() const noexcept {
        return sample_count_ == 0U;
    }

    [[nodiscard]] std::uint64_t sample_count() const noexcept {
        return sample_count_;
    }

    [[nodiscard]] std::uint64_t overflow_count() const noexcept {
        return overflow_count_;
    }

    [[nodiscard]] std::uint64_t min_latency_ns() const noexcept {
        return empty() ? 0U : min_latency_ns_;
    }

    [[nodiscard]] std::uint64_t max_latency_ns() const noexcept {
        return max_latency_ns_;
    }

    [[nodiscard]] double average_latency_ns() const noexcept {
        if (empty()) {
            return 0.0;
        }

        return static_cast<double>(total_latency_ns_) / static_cast<double>(sample_count_);
    }

    [[nodiscard]] std::uint64_t percentile(double percentile) const noexcept {
        if (empty()) {
            return 0U;
        }

        if (percentile <= 0.0) {
            return min_latency_ns();
        }

        if (percentile >= 100.0) {
            return max_latency_ns();
        }

        const auto target_rank = static_cast<std::uint64_t>(
            std::ceil((percentile / 100.0) * static_cast<double>(sample_count_))
        );

        std::uint64_t cumulative = 0U;
        for (std::size_t bucket_index = first_bucket_index_; bucket_index <= last_bucket_index_; ++bucket_index) {
            cumulative += buckets_[bucket_index];
            if (cumulative >= target_rank) {
                return ((static_cast<std::uint64_t>(bucket_index) + 1U) * BucketWidthNs);
            }
        }

        return max_latency_ns();
    }

    [[nodiscard]] std::string report(std::string_view title) const {
        std::ostringstream report;
        report << title << '\n';
        report << "  samples: " << sample_count_ << '\n';
        report << "  avg_ns: " << std::fixed << std::setprecision(2) << average_latency_ns() << '\n';
        report << "  min_ns: " << min_latency_ns() << '\n';
        report << "  p50_ns: " << percentile(50.0) << '\n';
        report << "  p90_ns: " << percentile(90.0) << '\n';
        report << "  p99_ns: " << percentile(99.0) << '\n';
        report << "  max_ns: " << max_latency_ns() << '\n';

        if (empty()) {
            return report.str();
        }

        report << "  histogram:\n";
        for (std::size_t bucket_index = first_bucket_index_; bucket_index <= last_bucket_index_; ++bucket_index) {
            const std::uint64_t bucket_count = buckets_[bucket_index];
            if (bucket_count == 0U) {
                continue;
            }

            const auto range_start_ns = static_cast<std::uint64_t>(bucket_index) * BucketWidthNs;
            const auto range_end_ns = ((static_cast<std::uint64_t>(bucket_index) + 1U) * BucketWidthNs) - 1U;
            const auto bucket_pct = (100.0 * static_cast<double>(bucket_count)) / static_cast<double>(sample_count_);

            report << "    [" << range_start_ns << ", " << range_end_ns << "] ns"
                   << " => " << bucket_count << " (" << std::fixed << std::setprecision(2) << bucket_pct << "%)\n";
        }

        if (overflow_count_ > 0U) {
            const auto overflow_from_ns = static_cast<std::uint64_t>(BucketCount) * BucketWidthNs;
            const auto overflow_pct = (100.0 * static_cast<double>(overflow_count_)) / static_cast<double>(sample_count_);
            report << "    [" << overflow_from_ns << "+] ns"
                   << " => " << overflow_count_ << " (" << std::fixed << std::setprecision(2) << overflow_pct << "%)\n";
        }

        return report.str();
    }

private:
    std::array<std::uint64_t, BucketCount> buckets_{};
    std::uint64_t sample_count_{0U};
    std::uint64_t overflow_count_{0U};
    std::uint64_t total_latency_ns_{0U};
    std::uint64_t min_latency_ns_{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t max_latency_ns_{0U};
    std::size_t first_bucket_index_{BucketCount - 1U};
    std::size_t last_bucket_index_{0U};
};

}  // namespace order_matching
