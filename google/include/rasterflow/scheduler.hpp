#ifndef RASTERFLOW_SCHEDULER_HPP
#define RASTERFLOW_SCHEDULER_HPP

#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace rasterflow {
namespace detail {
    struct scheduler_access;
}

struct pixel_size {
    int width {};
    int height {};
    auto operator<=>(const pixel_size&) const = default;
};

// Physical pixels, after the client has applied its device pixel ratio.
[[nodiscard]] pixel_size normalized_size(
    double width, double height, double height_width_ratio,
    double headroom = 1.25
);
[[nodiscard]] bool satisfies(pixel_size raster, pixel_size requested);
[[nodiscard]] std::uint64_t pixel_bytes(pixel_size size);

struct resource_id {
    std::string source_id;
    std::string element_id;
    std::string render_options;
    auto operator<=>(const resource_id&) const = default;
};

using consumer_handle = std::uint64_t;
using render_job_id = std::uint64_t;

enum class job_operation {
    prepare_source,
    inspect_element,
    enumerate_elements,
    rasterize
};
// Required registration is an explicit readiness request until completion or
// forget_source. Deferred registration only declares immutable source storage;
// live image/inspection/readiness demands determine whether preparation runs.
enum class preparation_intent { required, deferred };
enum class admission_constraint { none, in_flight_budget, resident_budget };

struct image_demand {
    resource_id resource;
    pixel_size physical_size;
    double height_width_ratio { 1.0 };
    bool required { true };
    int priority {};
    std::optional<std::int64_t> deadline_us;
    // Monotonic expected use is a scheduling hint, not a delivery deadline.
    std::optional<std::int64_t> expected_use_us {};
};

// Source readiness (prepare_source, empty element), geometry and catalog work
// have no pixel demand or residency. Equivalent queries
// share work across consumers; render_options must be empty.
struct inspection_demand {
    resource_id resource;
    job_operation operation { job_operation::inspect_element };
    bool required { true };
    int priority {};
    std::optional<std::int64_t> deadline_us {};
    std::optional<std::int64_t> expected_use_us {};
};

struct render_job {
    render_job_id id {};
    resource_id resource;
    pixel_size size;
    std::int64_t queued_at_us {};
    std::uint64_t reserved_bytes {};
    job_operation operation { job_operation::rasterize };
    // Observation only: never used for scheduling rank or admission.
    std::optional<std::int64_t> dependency_ready_us {};
    std::int64_t admitted_at_us {};
    bool operator==(const render_job&) const = default;
};

struct scheduler_limits {
    std::size_t maximum_jobs { 2 };
    std::uint64_t resident_bytes { 128ULL * 1024 * 1024 };
    std::uint64_t in_flight_bytes { 128ULL * 1024 * 1024 };
    // Opt-in RF-SCHED-01 protection, positive when set. Unset keeps strict
    // rank order; no default bound is chosen. A required obligation postponed
    // this many times by other admissions (required bypasses plus speculative
    // interference) becomes protected. Protected work precedes all unprotected
    // work in protection order, and its dependency chain inherits that order.
    // While the first protected candidate waits only for occupied capacity, no
    // new work is admitted, so running jobs drain without preemption. This
    // bounds overtaking, not elapsed latency or CPU share.
    std::optional<std::uint64_t> required_bypass_bound {};
};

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

// What the process should observe next, derived from current policy state.
// Monitor-independent: a host adapter decides whether and how to publish it.
// Only the expectation is interpreted; the counts are explanatory evidence.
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
    // Oldest unacknowledged admission. Job identities increase with admission,
    // so a change means that job, not merely some job, was acknowledged.
    std::optional<render_job_id> oldest_running_job {};
    std::optional<std::int64_t> oldest_admitted_us {};
    // Monotonic within one scheduler. Acknowledgements include failure and
    // canceled completion; neither counter implies a successful raster.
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

// Host-side interpretation of successive evidence from one scheduler. Progress
// is acknowledgement of the oldest admitted job, or admission while nothing was
// running. A younger job completing cannot conceal an older unacknowledged one,
// and idle or admission-blocked states never count as expected progress.
class progress_tracker {
public:
    progress_step observe(const progress_evidence& current) noexcept;
    // Forget the previous observation, e.g. before the scheduler retires.
    void reset() noexcept;

private:
    std::optional<progress_evidence> previous_;
};

// Single-owner, clock-injected policy. The executor owns images, threads and
// cooperative cancellation tokens; this class owns no platform objects.
class scheduler {
public:
    explicit scheduler(scheduler_limits limits = {});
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
    [[nodiscard]] std::vector<render_job_id> canceled_jobs() const;
    // A canceled job can never publish, even if demand returned while it ran.
    // A new job is admitted only after the old executor acknowledges
    // completion.
    bool complete(
        render_job_id job, bool success, std::uint64_t actual_bytes,
        std::int64_t now_us, std::int64_t render_us
    );
    [[nodiscard]] std::optional<pixel_size>
    ready_size(const resource_id&) const;
    // Most recent admission decision. Intent/limit changes clear this until
    // dispatch evaluates the current demand again; worker queueing is pending.
    [[nodiscard]] admission_constraint constraint_for(
        const resource_id&, job_operation operation = job_operation::rasterize
    ) const;
    [[nodiscard]] std::vector<resource_id> take_evictions();
    [[nodiscard]] scheduler_observations observations() const;
    // Owner-thread snapshot; reading never schedules or reconciles work.
    [[nodiscard]] progress_evidence progress() const;
    void set_limits(scheduler_limits limits, std::int64_t now_us);

private:
    // Internal intent identity is independent of temporary dependency jobs.
    struct obligation_target {
        resource_id resource;
        job_operation operation { job_operation::rasterize };
        pixel_size physical_size {};
        auto operator<=>(const obligation_target&) const = default;
    };

    struct obligation_intent {
        obligation_target target;
        // An image may need geometry before its normalized raster demand
        // exists.
        job_operation dependency { job_operation::rasterize };
        bool operator==(const obligation_intent&) const = default;
    };

    struct required_obligation {
        std::uint64_t ticket {};
        consumer_handle
            owner {}; // zero denotes explicit registration readiness
        obligation_target target;
        resource_id dependency;
        // Empty only during the metadata-to-image handoff, not runnable work.
        std::optional<job_operation> frontier {};
        // Admission-order observations only; never inputs to rank/admission.
        std::uint64_t required_bypasses {};
        std::uint64_t speculative_interference {};
        // Set once the opt-in bound is reached; persists with the ticket and
        // orders protected work. Ignored while no bound is configured.
        std::optional<std::uint64_t> protection {};
        void record_interference(bool required);
        bool operator==(const required_obligation&) const = default;
    };

    using obligation_key = std::pair<consumer_handle, obligation_target>;
    std::uint64_t next_ticket_ { 1 };
    std::uint64_t next_protection_ { 1 };
    // Promote obligations at the opt-in bound; true when any was promoted.
    bool protect_obligations();
    std::map<obligation_key, required_obligation> obligations_;
    // Only adapters with logical intent spanning multiple policy requests use
    // this override. Direct Core callers derive intent from ordinary demands.
    std::map<consumer_handle, std::vector<obligation_intent>>
        obligation_intents_;
    void replace_obligations(
        consumer_handle consumer, std::vector<obligation_intent> desired
    );
    void reconcile_obligations();
    friend struct detail::scheduler_access;

    struct resource_state {
        std::optional<pixel_size> ready;
        std::optional<render_job> running;
        std::uint64_t bytes {};
        std::int64_t touched_us {};
        std::int64_t queued_us {};
        std::int64_t estimated_us { 1000 };
        bool cancel_requested {};
        bool failed {};
        admission_constraint blocked { admission_constraint::none };
        std::optional<std::int64_t> dependency_ready_us {};
    };

    scheduler_limits limits_;
    consumer_handle next_consumer_ { 1 };
    render_job_id next_job_ { 1 };
    std::map<consumer_handle, std::vector<image_demand>> consumers_;
    std::map<consumer_handle, std::vector<inspection_demand>> inspections_;
    std::map<resource_id, resource_state> resources_;
    std::vector<resource_id> evictions_;
    std::uint64_t completed_ {};
    std::uint64_t failed_ {};
    std::uint64_t acknowledged_ {};

    struct preparation_state {
        std::uint64_t working_bytes {};
        std::int64_t queued_us {};
        std::optional<render_job> running;
        bool finished {};
        bool failed {};
        admission_constraint blocked { admission_constraint::none };
        bool cancel_requested {};
        std::int64_t estimated_us { 1000 };
        std::optional<std::int64_t> dependency_ready_us {};
        bool registration_required {};
    };

    using inspection_key = std::pair<job_operation, resource_id>;
    std::map<std::string, preparation_state> sources_;
    std::map<inspection_key, preparation_state> inspection_states_;
    std::uint64_t completed_sources_ {};
    std::uint64_t completed_inspections_ {};

    [[nodiscard]] std::vector<image_demand>
    demand_for(const resource_id&) const;
    [[nodiscard]] std::vector<inspection_demand>
    inspections_for(const inspection_key&) const;
    [[nodiscard]] std::vector<inspection_demand>
    preparation_for(const std::string& source_id) const;
    [[nodiscard]] static pixel_size
    target_for(const std::vector<image_demand>&);
    void reconcile(std::int64_t now_us);
    void trim();
    void clear_constraints();
    void reclaim_unused_resources();
};
}
#endif
