#pragma once

#include "rasterflow/detail/obligations.hpp"
#include "scheduler_checks.hpp"

#include <cstdint>
#include <vector>

namespace scheduler_test::bypass {
using access = rasterflow::detail::scheduler_access;
using rasterflow::consumer_handle;
using rasterflow::job_operation;
using rasterflow::scheduler;

access::obligation entry(const scheduler& policy, consumer_handle owner);
void finish(
    scheduler& policy, const rasterflow::render_job& job, std::int64_t now
);

std::vector<std::uint64_t> coadmission_and_polls();
std::vector<std::uint64_t> alternating_memory_admissions(bool speculative);
std::vector<std::uint64_t> dependencies_inherit_counts();
void bound_serves_waiting_jobs();
void protection_drains_speculation();
void protection_follows_dependencies();
void protection_order_and_feasibility();
void promotion_drains_same_dispatch();
void only_unbounded_arrivals_starve();
#ifndef NDEBUG
void protection_replays();
#endif
}
