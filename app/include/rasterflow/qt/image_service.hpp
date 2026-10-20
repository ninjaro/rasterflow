#ifndef RASTERFLOW_QT_IMAGE_SERVICE_HPP
#define RASTERFLOW_QT_IMAGE_SERVICE_HPP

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

namespace rasterflow::qt {
struct source_snapshot;
struct source_content_data;

// A thread-neutral immutable value. Construction isolates caller-owned buffers
// and hashes once on the calling thread; registration does neither operation.
class source_content {
public:
    source_content() = default;
    explicit source_content(QByteArray bytes);
    [[nodiscard]] bool is_valid() const;
    [[nodiscard]] std::string content_id() const;
    [[nodiscard]] std::uint64_t byte_size() const;

private:
    std::shared_ptr<const source_content_data> data_;
    friend class image_service;
};

class source_handle {
public:
    source_handle() = default;
    [[nodiscard]] bool is_valid() const;
    [[nodiscard]] bool is_ready() const;
    // Reading metadata never schedules work. Unknown geometry must be requested
    // through a consumer; catalogue availability is scoped to current demand.
    [[nodiscard]] bool is_inspected(const QString& element_id) const;
    [[nodiscard]] bool is_catalog_ready() const;
    [[nodiscard]] QString error() const;
    [[nodiscard]] std::string content_id() const;
    [[nodiscard]] QStringList list_element_ids() const;
    [[nodiscard]] QRectF bounds(const QString& element_id = {}) const;
    [[nodiscard]] bool contains(const QString& element_id) const;
    bool operator==(const source_handle&) const = default;

private:
    std::shared_ptr<const source_snapshot> snapshot_;
    explicit source_handle(std::shared_ptr<const source_snapshot> snapshot);
    friend class image_service;
};

struct image_request {
    source_handle source;
    QString element_id;
    QSize physical_size;
    bool required { true };
    int priority {};
    std::optional<std::int64_t> deadline_us;
    // Optional source-coordinate viewport. Cropping/framing is chosen by the
    // client; the backend maps it uniformly, without stretching stored pixels.
    QRectF viewport;
    // Same service-local monotonic clock as deadlines, with no completion
    // promise. Omit this hint for demand-now-only consumers.
    std::optional<std::int64_t> expected_use_us {};

    [[nodiscard]] resource_id resource() const;
    bool operator==(const image_request&) const = default;
};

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

struct image_status {
    image_state state { image_state::withdrawn };
    admission_constraint constraint { admission_constraint::none };
    QString reason;
};

class image_service;

// QObject ownership controls the subscription, independently of source
// identity. Every method, including destruction, belongs to the service's owner
// thread.
class image_consumer final : public QObject {
    Q_OBJECT
public:
    ~image_consumer() override;
    // Images implicitly inspect their own geometry. Explicit metadata demands
    // support alias/framing queries and optional complete catalogs. Dependency
    // refreshes can retain failures instead of retrying unrelated failed work.
    void replace_desired(
        std::vector<image_request> desired,
        std::vector<metadata_request> inspections = {}, bool retry_failed = true
    );
    [[nodiscard]] QImage image_for(const image_request& request) const;
    [[nodiscard]] image_status status_for(const image_request& request) const;
    [[nodiscard]] image_status status_for(const metadata_request& request
    ) const;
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
};

class image_service final : public QObject {
    Q_OBJECT
public:
    explicit image_service(
        QObject* parent = nullptr, scheduler_limits limits = {}
    );
    ~image_service() override;
    // Content identity is derived from the immutable bytes once per call.
    // An optional client label describes a snapshot, not a path to be loaded.
    // Reusing a live label for different bytes is rejected. Retired labels may
    // be reused; content-only registration retains no alias history.
    // Equal bytes share a source with or without client labels.
    [[nodiscard]] source_handle
    register_source(const QByteArray& bytes, const QString& identity = {});
    // Prepared content can cross threads and services. Metadata and consumer
    // acceptance remain local to each service; no caller-supplied hash is
    // trusted.
    [[nodiscard]] source_handle register_source(
        const source_content& prepared, const QString& identity = {}
    );
    [[nodiscard]] image_consumer* create_consumer(QObject* owner);
    [[nodiscard]] service_observations observations() const;
    // Deadlines use this service-local monotonic microsecond clock.
    [[nodiscard]] std::int64_t now_us() const;
    void set_limits(scheduler_limits limits);
    // Explicit, owner-thread Debug diagnostics. Start before source/consumer
    // operations; finish returns a bounded native capture and releases history.
    // NDEBUG builds reject these operations, and never construct a recorder.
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
    [[nodiscard]] const image_request*
    current_request(consumer_handle handle, const image_request&) const;
    [[nodiscard]] image_status
    status_for(consumer_handle handle, const image_request&) const;
    [[nodiscard]] image_status
    status_for(consumer_handle handle, const metadata_request&) const;
    [[nodiscard]] image_status metadata_status(const metadata_request&) const;
    [[nodiscard]] bool
    is_pending(consumer_handle handle, bool required_only) const;
    void schedule_pump();
    void pump();
    void update_consumer(consumer_handle handle, bool retry_failed = false);
    friend class image_consumer;
};
}
#endif
