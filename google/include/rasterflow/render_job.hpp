#ifndef RASTERFLOW_RENDER_JOB_HPP
#define RASTERFLOW_RENDER_JOB_HPP

#include <compare>
#include <cstdint>
#include <optional>
#include <string>

namespace rasterflow {
/// Physical raster dimensions, independent of the display scale factor.
struct pixel_size {
    int width {};
    int height {};
    auto operator<=>(const pixel_size&) const = default;
};

/// Physical pixels, after the client has applied its device pixel ratio.
[[nodiscard]] pixel_size normalized_size(
    double width, double height, double height_width_ratio,
    double headroom = 1.25
);
[[nodiscard]] bool satisfies(pixel_size raster, pixel_size requested);
[[nodiscard]] std::uint64_t pixel_bytes(pixel_size size);

/// Logical resource shared by requests at different resolutions.
struct resource_id {
    std::string source_id;
    std::string element_id;
    std::string render_options;
    auto operator<=>(const resource_id&) const = default;
};

using consumer_handle = std::uint64_t;
using render_job_id = std::uint64_t;

/// Source preparation and element discovery use the same worker capacity as
/// rasterization.
enum class job_operation {
    prepare_source,
    inspect_element,
    enumerate_elements,
    rasterize
};
/// Required registration is an explicit readiness request until completion or
/// forget_source. Deferred registration only declares immutable source storage;
/// live image/inspection/readiness demands determine whether preparation runs.
enum class preparation_intent { required, deferred };
/// Identifies which byte budget prevented admission at the last dispatch.
enum class admission_constraint { none, in_flight_budget, resident_budget };

/// Requested physical pixels and scheduling hints for a resource. Time
/// values use the scheduler’s monotonic microsecond clock.
struct image_demand {
    resource_id resource;
    pixel_size physical_size;
    double height_width_ratio { 1.0 };
    bool required { true };
    int priority {};
    std::optional<std::int64_t> deadline_us;
    /// Monotonic expected use is a scheduling hint, not a delivery deadline.
    std::optional<std::int64_t> expected_use_us {};
};

/// Source readiness (prepare_source, empty element), geometry and catalog work
/// have no pixel demand or residency. Equivalent queries
/// share work across consumers; render_options must be empty.
struct inspection_demand {
    resource_id resource;
    job_operation operation { job_operation::inspect_element };
    bool required { true };
    int priority {};
    std::optional<std::int64_t> deadline_us {};
    std::optional<std::int64_t> expected_use_us {};
};

/// Executor work identified by a job ID. Report completion against that ID
/// even when another request now targets the same resource.
struct render_job {
    render_job_id id {};
    resource_id resource;
    pixel_size size;
    std::int64_t queued_at_us {};
    std::uint64_t reserved_bytes {};
    job_operation operation { job_operation::rasterize };
    /// Observation only: never used for scheduling rank or admission.
    std::optional<std::int64_t> dependency_ready_us {};
    std::int64_t admitted_at_us {};
    bool operator==(const render_job&) const = default;
};
}

#endif
