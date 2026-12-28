#pragma once

#include "rasterflow/scheduler.hpp"
#include <stdexcept>
#include <string>
#include <utility>

namespace scheduler_test {
inline void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

inline rasterflow::image_demand
image(std::string source, int side = 100, int priority = 0) {
    return { { std::move(source), "face", "" },
             { side, side },
             1.0,
             true,
             priority,
             std::nullopt };
}

void preparation_inherits_live_demand();
void preparation_tracks_shared_owners();
void preparation_uses_live_hints();
void required_registration_is_explicit_and_idempotent();
void geometry();
void shared_demand();
void cancellation_and_returning_demand();
void generations_and_growth();
void admission_and_priority();
void priority_arrivals_expose_fairness_limit();
void equal_rank_arrivals_preserve_queue_age();
void deadlines_and_hints_precede_age();
void priority_order_preserves_admission_constraints();
void failure_and_atomic_validation();
void source_preparation_uses_global_admission();
void resolution_window_drops_historical_maximum();
void speculation_cannot_starve_required_content();
void source_work_competes_with_independent_rasters();
void raster_work_waits_for_its_source();
void required_size_precedes_speculative_upgrade();
void maintenance_yields_to_required_work();
/// Required pixels do not pin a larger speculative resolution.
void required_pixels_do_not_pin_upgrades();
void speculative_residency_is_bounded();
void speculative_admission_reclaims_unused_cache();
void expected_use_is_distinct_from_deadlines();
void inspection_jobs_share_capacity_and_lifetime();
void inspection_order_and_failure();
void unused_resource_records_are_reclaimed();
void constraints_follow_live_decisions();
} // namespace scheduler_test
