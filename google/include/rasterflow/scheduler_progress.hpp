#ifndef RASTERFLOW_SCHEDULER_PROGRESS_HPP
#define RASTERFLOW_SCHEDULER_PROGRESS_HPP

#include "rasterflow/render_job.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace rasterflow {
struct scheduler_observations {
    std::size_t consumers {};
    std::size_t running_jobs {};
    std::size_t resident_images {};
    std::uint64_t resident_bytes {};
    std::uint64_t in_flight_bytes {};
    std::uint64_t completed_jobs {};
    std::uint64_t failed_jobs {};
    std::uint64_t completed_source_jobs {};
    std::size_t resource_records {};
    std::size_t source_records {};
    std::size_t inspection_records {};
    std::uint64_t completed_inspection_jobs {};
    bool operator==(const scheduler_observations&) const = default;
};

/// What the process should observe next, derived from current policy state.
/// Monitor-independent: a host adapter decides whether and how to publish it.
/// Only the expectation is interpreted; the counts are explanatory evidence.
enum class progress_expectation {
    // No admitted job and no unsatisfied required obligation. Speculative
    // demand, satisfied targets and terminal failures expect nothing.
    idle,
    // At least one admitted job (required, speculative or awaiting its
    // cancellation acknowledgement) must be acknowledged by the executor.
    executor,
    // Unsatisfied required work is admissible now, or waits for the owner's
    // metadata-to-image handoff: the owner thread must dispatch or update.
    owner,
    // Nothing is running and every unsatisfied required frontier was refused
    // by an admission budget: nothing advances until demand or limits change.
    // This is resource admission delay, not a stalled worker.
    admission
};

struct progress_evidence {
    progress_expectation expectation { progress_expectation::idle };
    std::size_t required_obligations {};
    std::size_t admission_blocked {};
    std::size_t running_jobs {};
    std::size_t cancellation_pending {};
    /// Oldest unacknowledged admission. Job identities increase with admission,
    /// so a change means that job, not merely some job, was acknowledged.
    std::optional<render_job_id> oldest_running_job {};
    std::optional<std::int64_t> oldest_admitted_us {};
    /// Monotonic within one scheduler. Acknowledgements include failure and
    /// canceled completion; neither counter implies a successful raster.
    std::uint64_t admitted_jobs {};
    std::uint64_t acknowledged_jobs {};
    bool operator==(const progress_evidence&) const = default;
};

struct progress_step {
    bool expected {};
    bool began {};
    bool advanced {};
    bool ended {};
    bool operator==(const progress_step&) const = default;
};

/// Host-side interpretation of successive evidence from one scheduler. Progress
/// is acknowledgement of the oldest admitted job, or admission while nothing was
/// running. A younger job completing cannot conceal an older unacknowledged one,
/// and idle or admission-blocked states never count as expected progress.
class progress_tracker {
public:
    progress_step observe(const progress_evidence& current) noexcept;
    /// Forget the previous observation, e.g. before the scheduler retires.
    void reset() noexcept;

private:
    std::optional<progress_evidence> previous_;
};
}

#endif
