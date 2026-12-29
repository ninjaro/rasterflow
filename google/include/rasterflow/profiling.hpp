#ifndef RASTERFLOW_PROFILING_HPP
#define RASTERFLOW_PROFILING_HPP

#include "rasterflow/operation_cost.hpp"

namespace rasterflow {
/// Explicit bounds, in monotonic elapsed microseconds. At least one is
/// required; zero permits cache reuse but no new profiling admissions. No
/// default budget.
struct profiling_limits {
    std::optional<std::int64_t> admission_window_us;
    std::optional<std::int64_t> worker_time_us;
};

enum class profiling_stop {
    none,
    admission_window,
    worker_budget,
    unknown_worker_cost
};

/// Clock-injected accounting, independent of scheduling order. Charge each
/// newly owned job once, including its shared full worker wall duration, not
/// CPU time. Concurrent profiles must not sum these overlapping/shared ledgers
/// as CPU work.
class profiling_budget {
public:
    profiling_budget(profiling_limits limits, std::int64_t started_us);
    void observe(const operation_cost& cost, bool shared);
    [[nodiscard]] profiling_stop stop_at(std::int64_t now_us) const;
    [[nodiscard]] std::optional<std::int64_t> deadline_us() const;
    [[nodiscard]] std::uint64_t worker_us() const;
    [[nodiscard]] std::uint64_t shared_worker_us() const;
    [[nodiscard]] std::uint64_t unknown_operations() const;

private:
    profiling_limits limits_;
    std::optional<std::int64_t> deadline_;
    std::uint64_t worker_us_ {};
    std::uint64_t shared_worker_us_ {};
    std::uint64_t unknown_operations_ {};
};
}
#endif
