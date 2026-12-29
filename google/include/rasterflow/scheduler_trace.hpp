#ifndef RASTERFLOW_SCHEDULER_TRACE_HPP
#define RASTERFLOW_SCHEDULER_TRACE_HPP

#include "rasterflow/detail/obligations.hpp"

#include <iosfwd>
#include <memory>

namespace rasterflow::diagnostics {

enum class trace_operation {
    create_consumer,
    prepare_source,
    forget_source,
    replace_desired,
    replace_inspections,
    retire_consumer,
    dispatch,
    complete,
    take_evictions,
    set_limits,
    constraint,
    replace_obligations
};

/// Current native diagnostic values, not a persisted product format. Records
/// hold policy identities and geometry, not source bytes, pixels or application
/// objects.
struct trace_input {
    trace_operation operation {};
    consumer_handle consumer {};
    std::string source_id {};
    std::vector<image_demand> images {};
    std::vector<inspection_demand> inspections {};
    scheduler_limits limits {};
    resource_id resource {};
    job_operation work { job_operation::rasterize };
    render_job_id job {};
    std::int64_t now_us {};
    std::int64_t elapsed_us {};
    std::uint64_t bytes {};
    bool success {};
    bool retry_failed { true };
    preparation_intent intent { preparation_intent::required };
    std::vector<detail::scheduler_access::intent> obligations {};
};

struct trace_output {
    consumer_handle consumer {};
    bool accepted {};
    std::vector<render_job> jobs;
    std::vector<resource_id> evictions;
    admission_constraint constraint { admission_constraint::none };
    std::string error;
    scheduler_observations state;
    std::vector<render_job_id> canceled;
    std::vector<detail::scheduler_access::obligation> obligations;
    bool operator==(const trace_output&) const = default;
};

struct trace_event {
    std::uint64_t sequence {};
    trace_input input;
    trace_output output;
};

struct trace_limits {
    std::size_t maximum_events { 1024 };
    std::size_t maximum_payload_bytes { 4 * 1024 * 1024 };
};

struct scheduler_trace {
    scheduler_limits initial_limits;
    std::vector<trace_event> events;
    std::uint64_t dropped_events {};
    std::size_t payload_bytes {};
};

struct replay_result {
    bool matched {};
    std::size_t checked_events {};
    std::uint64_t mismatch_sequence {};
    std::string reason;
};

/// Replays policy, including supplied completion durations and ordering,
/// without a renderer, timer or worker. Incomplete captures are explicitly
/// rejected.
[[nodiscard]] replay_result replay(const scheduler_trace& trace);

/// The client arrival timeline of a capture as tab-separated text, one row per
/// recorded operation: demand shape, needed-time hints, dispatched jobs and
/// measured completions. Source ids appear as recorded; no pixels or source
/// bytes. A diagnostic export for comparing policies on real client demand,
/// not a persisted product format or a replay input.
void write_arrivals(const scheduler_trace& trace, std::ostream& output);

/// A diagnostic decorator. The production policy and its decisions are shared;
/// no second scheduling implementation lives here. Capture is off by default,
/// starts only before the first operation, and is unavailable in NDEBUG builds.
class recording_scheduler final : private scheduler {
public:
    explicit recording_scheduler(scheduler_limits limits = {});
    ~recording_scheduler();
    void start_recording(trace_limits limits = {});
    [[nodiscard]] scheduler_trace finish_recording();

    [[nodiscard]] consumer_handle create_consumer();
    void prepare_source(
        std::string source_id, std::uint64_t working_bytes, std::int64_t now_us,
        preparation_intent intent = preparation_intent::required
    );
    void forget_source(const std::string& source_id);
    void replace_desired(
        consumer_handle consumer, std::vector<image_demand> desired,
        std::int64_t now_us, bool retry_failed = true
    );
    void replace_inspections(
        consumer_handle consumer, std::vector<inspection_demand> desired,
        std::int64_t now_us, bool retry_failed = true
    );
    void retire_consumer(consumer_handle consumer, std::int64_t now_us);
    [[nodiscard]] std::vector<render_job> dispatch(std::int64_t now_us);
    bool complete(
        render_job_id job, bool success, std::uint64_t actual_bytes,
        std::int64_t now_us, std::int64_t render_us
    );
    [[nodiscard]] std::vector<resource_id> take_evictions();
    void set_limits(scheduler_limits limits, std::int64_t now_us);
    [[nodiscard]] admission_constraint constraint_for(
        const resource_id& id,
        job_operation operation = job_operation::rasterize
    ) const;
    using scheduler::canceled_jobs;
    using scheduler::observations;
    /// Unrecorded: a read-only snapshot has no policy input to replay.
    using scheduler::progress;
    using scheduler::ready_size;

private:
    friend struct detail::scheduler_access;
    void replace_obligations(
        consumer_handle consumer,
        std::vector<detail::scheduler_access::intent> desired
    );
    class recording;
    scheduler_limits initial_limits_;
    mutable bool used_ {};
    std::unique_ptr<recording> recording_;

    template <class Factory, class Action>
    auto record(std::size_t bytes, Factory factory, Action action) const;
};
}
#endif
