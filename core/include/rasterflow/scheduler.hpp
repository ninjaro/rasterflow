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

// Geometry/catalog work has no pixel demand or residency. Equivalent queries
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
    bool operator==(const render_job&) const = default;
};

struct scheduler_limits {
    std::size_t maximum_jobs { 2 };
    std::uint64_t resident_bytes { 128ULL * 1024 * 1024 };
    std::uint64_t in_flight_bytes { 128ULL * 1024 * 1024 };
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

// Single-owner, clock-injected policy. The executor owns images, threads and
// cooperative cancellation tokens; this class owns no platform objects.
class scheduler {
public:
    explicit scheduler(scheduler_limits limits = {});
    [[nodiscard]] consumer_handle create_consumer();
    void prepare_source(
        std::string source_id, std::uint64_t working_bytes, std::int64_t now_us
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
    void set_limits(scheduler_limits limits, std::int64_t now_us);

private:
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

    struct preparation_state {
        std::uint64_t working_bytes {};
        std::int64_t queued_us {};
        std::optional<render_job> running;
        bool finished {};
        bool failed {};
        admission_constraint blocked { admission_constraint::none };
        bool cancel_requested {};
        std::int64_t estimated_us { 1000 };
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
    [[nodiscard]] static pixel_size
    target_for(const std::vector<image_demand>&);
    void reconcile(std::int64_t now_us);
    void trim();
    void clear_constraints();
    void reclaim_unused_resources();
};
}
#endif
