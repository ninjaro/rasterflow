#include "rasterflow/operation_cost.hpp"

#include <limits>

namespace rasterflow {
namespace {
    std::optional<std::int64_t> elapsed(
        std::optional<std::int64_t> begin, std::optional<std::int64_t> end
    ) {
        if (!begin || !end || *begin < 0 || *end < *begin)
            return std::nullopt;
        return *end - *begin;
    }

    std::uint64_t increment(std::uint64_t value) {
        return value == std::numeric_limits<std::uint64_t>::max() ? value
                                                                  : value + 1;
    }
}

operation_latency elapsed_for(const operation_cost& cost) {
    const auto& job = cost.job;
    const auto& time = cost.timing;
    return { elapsed(job.queued_at_us, job.dependency_ready_us),
             elapsed(job.dependency_ready_us, job.admitted_at_us),
             elapsed(job.admitted_at_us, time.submitted_us),
             elapsed(time.submitted_us, time.worker_started_us),
             elapsed(time.worker_started_us, time.worker_finished_us),
             elapsed(time.worker_finished_us, time.owner_received_us),
             elapsed(time.owner_received_us, time.owner_completed_us),
             elapsed(job.queued_at_us, time.owner_completed_us) };
}

void observe_cost(operation_cost_record& record, operation_cost cost) {
    if (record.latest.job.resource != cost.job.resource
        || record.latest.job.operation != cost.job.operation)
        record = {};
    const auto duration = elapsed_for(cost).worker_elapsed_us;
    if (cost.outcome == operation_outcome::accepted && duration) {
        const bool comparable = record.estimate
            && record.latest.job.resource == cost.job.resource
            && record.latest.job.operation == cost.job.operation
            && record.estimate->size == cost.job.size
            && record.estimate->context == cost.context
            && record.estimate->renderer_configuration
                == cost.renderer_configuration
            && record.estimate->renderer_options == cost.renderer_options;
        const auto samples
            = comparable ? increment(record.estimate->comparable_samples) : 1;
        record.estimate = observed_cost_estimate {
            cost.job.size, cost.context, cost.renderer_configuration,
            *duration,     samples,      cost.renderer_options
        };
    }
    record.latest = std::move(cost);
    record.completions = increment(record.completions);
}
}
