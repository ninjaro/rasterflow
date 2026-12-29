#ifndef RASTERFLOW_QT_IMAGE_SERVICE_HPP
#define RASTERFLOW_QT_IMAGE_SERVICE_HPP

#include "rasterflow/operation_cost.hpp"
#include "rasterflow/profiling.hpp"
#include "rasterflow/qt/image_source.hpp"
#include "rasterflow/scheduler.hpp"
#include "rasterflow/scheduler_trace.hpp"

#include <QByteArray>
#include <QImage>
#include <QObject>
#include <QPointer>
#include <QRectF>
#include <QSize>
#include <QString>
#include <QStringList>

#include <memory>
#include <vector>

namespace rasterflow::detail {
struct image_service_access;
}

namespace rasterflow::qt {
/// A request for one source element at a target raster size. Consumers
/// share work by resource identity, independently of subscription lifetime.
struct image_request {
    source_handle source;
    QString element_id;
    QSize physical_size;
    bool required { true };
    int priority {};
    std::optional<std::int64_t> deadline_us;
    /// Optional source-coordinate viewport. Cropping/framing is chosen by the
    /// client; the backend maps it uniformly, without stretching stored pixels.
    QRectF viewport;
    /// Same service-local monotonic clock as deadlines, with no completion
    /// promise. Omit this hint for demand-now-only consumers.
    std::optional<std::int64_t> expected_use_us {};

    [[nodiscard]] resource_id resource() const;
    bool operator==(const image_request&) const = default;
};

/// Request source readiness, bounds for one element, or the full element
/// catalog without requesting pixels.
struct metadata_request {
    source_handle source;
    QString element_id;
    job_operation operation { job_operation::inspect_element };
    bool required { true };
    int priority {};
    std::optional<std::int64_t> deadline_us {};
    std::optional<std::int64_t> expected_use_us {};

    [[nodiscard]] resource_id resource() const;
    bool operator==(const metadata_request&) const = default;
};

/// Current state of one subscription. A resource constraint can prevent
/// admission even when the source and element are valid.
enum class image_state {
    withdrawn,
    preparing_source,
    inspecting_metadata,
    pending,
    ready,
    missing,
    failed,
    resource_constrained
};

/// A constraint explains an admission limit. A reason can describe a failed
/// source or render independently of resource availability.
struct image_status {
    image_state state { image_state::withdrawn };
    admission_constraint constraint { admission_constraint::none };
    QString reason;
};

enum class cached_image_state { unavailable, target_ready, usable_fallback };

/// Distinguish a target-sized image from a smaller cached image that met
/// the caller’s explicit minimum size.
struct cached_image_result {
    cached_image_state state { cached_image_state::unavailable };
    QImage image;
    resource_id resource;
    pixel_size requested_size;
    std::optional<pixel_size> minimum_size {};
    /// Resident master geometry, even if it fails the supplied minimum.
    std::optional<pixel_size> actual_size {};
    /// Current intent in this consumer/service lifetime, not a freshness epoch.
    std::optional<std::uint64_t> revision {};
};

enum class work_state {
    unknown,
    not_needed,
    complete,
    pending,
    in_flight,
    blocked,
    satisfied_from_cache,
    failed,
    unavailable
};

enum class work_wait {
    unknown,
    not_needed,
    source_preparation,
    element_inspection,
    resource_capacity,
    worker_capacity,
    cancellation_acknowledgement,
    preceding_raster
};

/// Historical accepted work only, conditional on the recorded context and Qt
/// options recurring. Always observed, conditional and UNCALIBRATED; never a
/// duration remaining, an execution-context guarantee or a finish estimate.
struct conditional_cost_observation {
    operation_cost observed;
};

struct operation_work {
    work_state state { work_state::not_needed };
    work_wait wait { work_wait::not_needed };
    admission_constraint constraint { admission_constraint::none };
    /// Unknown until an executor acknowledgement; metadata readiness is not
    /// worker affinity. Complete/cache/terminal stages need no further load.
    work_state context_loading { work_state::not_needed };
    /// A serving job has been admitted, not necessarily started on a worker.
    /// Obsolete/insufficient-size blocking jobs are not exposed as serving
    /// jobs.
    std::optional<render_job> in_flight {};
    /// Only cache coverage or a serving admission establishes actual geometry.
    std::optional<pixel_size> actual_size {};
    std::optional<conditional_cost_observation> observation {};
};

/// Describes outstanding operations for one request, including dependencies
/// that may be shared with other consumers.
struct request_work {
    resource_id resource;
    pixel_size requested_size;
    /// A value snapshot of this consumer's current intent. No retained source,
    /// QImage, callback, history or authority over later revisions.
    std::optional<std::uint64_t> revision {};
    image_status status {};
    operation_work preparation {};
    operation_work inspection {};
    operation_work raster {};
};

class image_service;

/// Explicit representative points; physical sizes include DPR. Ordinary master
/// headroom/cache coverage still applies: actual size is reported separately.
struct profile_target {
    QString element_id;
    QSize physical_size;
    QRectF viewport {};
    bool operator==(const profile_target&) const = default;
};

struct profile_plan {
    std::vector<profile_target> targets;
    profiling_limits limits;
};
enum class profile_state {
    running,
    complete,
    admission_window_exhausted,
    worker_budget_exhausted,
    unknown_worker_cost,
    canceled,
    service_retired
};
enum class profile_point_state {
    unattempted,
    pending,
    rendered,
    reused,
    missing,
    failed,
    incomplete
};

struct profile_point {
    profile_target target;
    profile_point_state state { profile_point_state::unattempted };
    QSize actual_size {};
    image_status waiting {};
    std::optional<operation_cost_record> inspection {};
    std::optional<operation_cost_record> raster {};
    bool inspection_reused {};
    bool raster_reused {};
    QString error {};
};

struct profile_result {
    std::string source_id;
    profile_state state { profile_state::running };
    bool settled {};
    std::int64_t elapsed_us {};
    std::optional<std::int64_t> admission_closed_after_us {};
    std::uint64_t charged_worker_us {};
    std::uint64_t shared_worker_us {};
    std::uint64_t unknown_worker_operations {};
    std::size_t in_flight_operations {};
    std::optional<operation_cost_record> preparation {};
    bool preparation_reused {};
    std::vector<profile_point> points;
};

/// In-memory, owner-thread observations only. One active point per profile;
/// jobs/dependencies use ordinary speculative consumers and caches.
/// Cancellation closes admission immediately, but finished waits for owned
/// in-flight work to acknowledge completion. Results retain no source bytes or
/// images after stop.
class source_profile final : public QObject {
    Q_OBJECT
public:
    ~source_profile() override;
    void cancel();
    [[nodiscard]] profile_result result() const;
signals:
    void progress_changed();
    void finished();

private:
    class implementation;
    std::unique_ptr<implementation> implementation_;
    QPointer<image_service> service_;
    consumer_handle handle_ {};
    source_profile(
        image_service* service, source_handle source, profile_plan plan,
        QObject* owner
    );
    void schedule_notification();
    void notify();
    friend class image_service;
};

/// QObject ownership controls the subscription, independently of source
/// identity. Every method, including destruction, belongs to the service's
/// owner thread.
class image_consumer final : public QObject {
    Q_OBJECT
public:
    ~image_consumer() override;
    /// Images implicitly inspect their own geometry. Explicit metadata demands
    /// support alias/framing queries and optional complete catalogs. Dependency
    /// refreshes can retain failures instead of retrying unrelated failed work.
    void replace_desired(
        std::vector<image_request> desired,
        std::vector<metadata_request> inspections = {}, bool retry_failed = true
    );
    [[nodiscard]] QImage image_for(const image_request& request) const;
    /// Read existing pixels only. No minimum means strict target coverage;
    /// an explicit positive physical-pixel floor permits a smaller master.
    /// Both dimensions must strictly exceed the floor, as with image_for.
    [[nodiscard]] cached_image_result cached_image_for(
        const image_request& request, std::optional<QSize> minimum_size = {}
    ) const;
    [[nodiscard]] image_status status_for(const image_request& request) const;
    [[nodiscard]] request_work
    remaining_for(const image_request& request) const;
    [[nodiscard]] image_status
    status_for(const metadata_request& request) const;
    [[nodiscard]] bool is_pending() const;
    [[nodiscard]] bool is_pending_required() const;

signals:
    void images_changed();
    void image_failed(const QString& element_id, const QString& reason);

private:
    image_consumer(
        image_service* service, consumer_handle handle, QObject* parent
    );
    QPointer<image_service> service_;
    consumer_handle handle_;
    friend class image_service;
};

/// Snapshot of service activity. Observing the service does not initiate
/// rendering.
struct service_observations {
    scheduler_observations scheduling;
    std::uint64_t source_bytes {};
    std::uint64_t metadata_parse_us {};
    std::uint64_t worker_parse_us {};
    std::uint64_t worker_render_us {};
    std::uint64_t queue_wait_us {};
    std::size_t source_records {};
    std::size_t source_aliases {};
    std::size_t failed_resources {};
    std::uint64_t element_inspections {};
    std::uint64_t catalog_id_visits {};
    std::size_t element_records {};
    std::size_t failed_inspections {};
    std::uint64_t element_inspection_us {};
    std::uint64_t catalog_inspection_us {};
    std::size_t operation_cost_records {};
    std::uint64_t observed_operations {};
    std::uint64_t canceled_operations {};
    std::uint64_t renderer_context_hits {};
    std::uint64_t renderer_context_misses {};
};

/// Owns asynchronous preparation, raster jobs and the shared image cache.
/// Access the service from its QObject thread. Consumers express demand
/// while workers render independently of widget lifetimes.
class image_service final : public QObject {
    Q_OBJECT
public:
    explicit image_service(
        QObject* parent = nullptr, scheduler_limits limits = {}
    );
    ~image_service() override;
    /// Content identity is derived from the immutable bytes once per call.
    /// An optional client label describes a snapshot, not a path to be loaded.
    /// Reusing a live label for different bytes is rejected. Retired labels may
    /// be reused; content-only registration retains no alias history.
    /// Equal bytes share a source with or without client labels.
    /// Default registration explicitly requires readiness until completion or
    /// source retirement. Deferred registration schedules nothing by itself;
    /// consumer image/metadata requests own its preparation. A metadata request
    /// with prepare_source and an empty element requests readiness only.
    /// Registering equal bytes as required promotes a deferred source; deferred
    /// registration never withdraws another registration's readiness request.
    [[nodiscard]] source_handle register_source(
        const QByteArray& bytes, const QString& identity = {},
        preparation_intent intent = preparation_intent::required
    );
    /// Prepared content can cross threads and services. Metadata and consumer
    /// acceptance remain local to each service; no caller-supplied hash is
    /// trusted.
    [[nodiscard]] source_handle register_source(
        const source_content& prepared, const QString& identity = {},
        preparation_intent intent = preparation_intent::required
    );
    /// Create a subscription parented to owner on the service thread.
    /// @throws std::invalid_argument if owner is null or belongs to another
    /// thread.
    /// @throws std::logic_error if called outside the service thread.
    [[nodiscard]] image_consumer* create_consumer(QObject* owner);
    /// Never implicit. Use deferred registration for profile-only cold work;
    /// existing required registration/consumers retain their independent
    /// intent.
    [[nodiscard]] source_profile*
    start_profile(source_handle source, profile_plan plan, QObject* owner);
    [[nodiscard]] service_observations observations() const;
    /// Owner-thread expected-progress evidence for an optional host adapter.
    /// Admitted jobs stay outstanding until the owner thread receives their
    /// worker result, so a blocked owner thread also withholds acknowledgement.
    /// Rasterflow publishes nothing itself; destruction ends every expectation.
    [[nodiscard]] progress_evidence progress() const;
    /// Latest per-live-operation evidence; no retained event/size history.
    /// Reading never schedules work. Estimates are advisory and uncalibrated.
    [[nodiscard]] std::optional<operation_cost_record> operation_cost_for(
        job_operation operation, const resource_id& resource
    ) const;
    [[nodiscard]] std::vector<operation_cost_record> operation_costs() const;
    /// Deadlines use this service-local monotonic microsecond clock.
    [[nodiscard]] std::int64_t now_us() const;
    void set_limits(scheduler_limits limits);
    /// Explicit, owner-thread Debug diagnostics. Start before source/consumer
    /// operations; finish returns a bounded native capture and releases
    /// history. NDEBUG builds reject these operations, and never construct a
    /// recorder.
    void start_debug_recording(diagnostics::trace_limits limits = {});
    [[nodiscard]] diagnostics::scheduler_trace finish_debug_recording();

signals:
    void source_ready(const QString& content_id);
    void source_failed(const QString& content_id, const QString& reason);

private:
    class implementation;
    std::unique_ptr<implementation> implementation_;
    void replace_desired(
        consumer_handle handle, std::vector<image_request> desired,
        std::vector<metadata_request> inspections, bool retry_failed
    );
    void retire_consumer(consumer_handle handle);
    [[nodiscard]] QImage image_for(const image_request& request) const;
    [[nodiscard]] cached_image_result cached_image_for(
        consumer_handle handle, const image_request& request,
        std::optional<QSize> minimum_size
    ) const;
    [[nodiscard]] const image_request*
    current_request(consumer_handle handle, const image_request&) const;
    [[nodiscard]] image_status
    status_for(consumer_handle handle, const image_request&) const;
    [[nodiscard]] request_work
    remaining_for(consumer_handle handle, const image_request&) const;
    [[nodiscard]] image_status
    status_for(consumer_handle handle, const metadata_request&) const;
    [[nodiscard]] image_status metadata_status(const metadata_request&) const;
    [[nodiscard]] bool
    is_pending(consumer_handle handle, bool required_only) const;
    void schedule_pump();
    void pump();
    void update_consumer(consumer_handle handle, bool retry_failed = false);
    void update_profiles();
    void expire_profiles(std::int64_t now_us);
    void stop_profile(source_profile* profile, profile_state reason);
    void retire_profile(consumer_handle handle);
    void track_profile_owners(std::optional<render_job_id> admitted = {});
    void observe_profile_job(
        render_job_id job, const operation_cost_record& cost, bool accepted
    );
    friend struct rasterflow::detail::image_service_access;
    friend class image_consumer;
    friend class source_profile;
};
}
#endif
