#ifndef RASTERFLOW_OPERATION_COST_HPP
#define RASTERFLOW_OPERATION_COST_HPP

#include "rasterflow/scheduler.hpp"

namespace rasterflow {

enum class renderer_context { not_observed, hit, miss };
enum class operation_outcome { accepted, failed, canceled };

/// All timestamps and durations are monotonic elapsed wall microseconds, NOT
/// thread CPU time. Missing means unobserved; zero is a valid measurement.
struct operation_timing {
    std::optional<std::int64_t> submitted_us {};
    std::optional<std::int64_t> worker_started_us {};
    std::optional<std::int64_t> worker_finished_us {};
    std::optional<std::int64_t> owner_received_us {};
    std::optional<std::int64_t> owner_completed_us {};
    std::optional<std::int64_t> renderer_load_us {};
    std::optional<std::int64_t> source_validation_us {};
    std::optional<std::int64_t> inspection_us {};
    std::optional<std::int64_t> raster_us {};
};

struct operation_cost {
    render_job job;
    std::string renderer_configuration;
    renderer_context context { renderer_context::not_observed };
    operation_outcome outcome { operation_outcome::failed };
    operation_timing timing;
    /// Opaque backend flags, absent if the renderer was never accessed.
    std::optional<std::uint64_t> renderer_options {};
};

/// Disjoint intervals of this operation, not the original application's entire
/// request. Dependency readiness is first observed by the owner-thread policy.
/// Worker elapsed contains the measured load/validation/inspection/raster
/// parts; never add those parts to worker elapsed again. Owner completion
/// excludes later notification delivery, client painting and screen
/// presentation.
struct operation_latency {
    std::optional<std::int64_t> dependency_wait_us {};
    std::optional<std::int64_t> admission_wait_us {};
    std::optional<std::int64_t> submission_us {};
    std::optional<std::int64_t> worker_wait_us {};
    std::optional<std::int64_t> worker_elapsed_us {};
    std::optional<std::int64_t> delivery_wait_us {};
    std::optional<std::int64_t> owner_processing_us {};
    std::optional<std::int64_t> total_elapsed_us {};
};

[[nodiscard]] operation_latency elapsed_for(const operation_cost& cost);

/// An advisory last successful observation at THIS size/context/configuration,
/// not a confidence bound, CPU estimate, learned model or dispatch input.
struct observed_cost_estimate {
    pixel_size size;
    renderer_context context { renderer_context::not_observed };
    std::string renderer_configuration;
    std::int64_t elapsed_us {};
    std::uint64_t comparable_samples {};
    std::optional<std::uint64_t> renderer_options {};
};

/// One latest completion per live operation/resource, never a per-size history.
/// Caller owns retention; Rasterflow's Qt service ties it to existing live
/// state.
struct operation_cost_record {
    operation_cost latest;
    std::optional<observed_cost_estimate> estimate;
    std::uint64_t completions {};
};

void observe_cost(operation_cost_record& record, operation_cost cost);
}
#endif
