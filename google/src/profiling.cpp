#include "rasterflow/profiling.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace rasterflow {
namespace {
    std::uint64_t add(std::uint64_t left, std::uint64_t right) {
        return left
            + std::min(right, std::numeric_limits<std::uint64_t>::max() - left);
    }
}

profiling_budget::profiling_budget(
    profiling_limits limits, std::int64_t started_us
)
    : limits_(limits) {
    if ((!limits.admission_window_us && !limits.worker_time_us)
        || started_us < 0
        || (limits.admission_window_us && *limits.admission_window_us < 0)
        || (limits.worker_time_us && *limits.worker_time_us < 0))
        throw std::invalid_argument(
            "profiling requires explicit nonnegative budgets"
        );
    if (limits.admission_window_us) {
        if (*limits.admission_window_us
            > std::numeric_limits<std::int64_t>::max() - started_us)
            throw std::invalid_argument(
                "profiling admission deadline overflows the clock"
            );
        deadline_ = started_us + *limits.admission_window_us;
    }
}

void profiling_budget::observe(const operation_cost& cost, bool shared) {
    const auto elapsed = elapsed_for(cost).worker_elapsed_us;
    if (!elapsed) {
        unknown_operations_ = add(unknown_operations_, 1);
        return;
    }
    const auto duration = static_cast<std::uint64_t>(*elapsed);
    worker_us_ = add(worker_us_, duration);
    if (shared)
        shared_worker_us_ = add(shared_worker_us_, duration);
}

profiling_stop profiling_budget::stop_at(std::int64_t now_us) const {
    if (deadline_ && now_us >= *deadline_)
        return profiling_stop::admission_window;
    if (limits_.worker_time_us && unknown_operations_ != 0)
        return profiling_stop::unknown_worker_cost;
    if (limits_.worker_time_us
        && worker_us_ >= static_cast<std::uint64_t>(*limits_.worker_time_us))
        return profiling_stop::worker_budget;
    return profiling_stop::none;
}

std::optional<std::int64_t> profiling_budget::deadline_us() const {
    return deadline_;
}

std::uint64_t profiling_budget::worker_us() const { return worker_us_; }

std::uint64_t profiling_budget::shared_worker_us() const {
    return shared_worker_us_;
}

std::uint64_t profiling_budget::unknown_operations() const {
    return unknown_operations_;
}
}
