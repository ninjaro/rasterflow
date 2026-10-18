#ifndef RASTERFLOW_QT_IMAGE_SERVICE_HPP
#define RASTERFLOW_QT_IMAGE_SERVICE_HPP

#include "rasterflow/scheduler.hpp"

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

class source_handle {
public:
    source_handle() = default;
    [[nodiscard]] bool is_valid() const;
    [[nodiscard]] bool is_ready() const;
    [[nodiscard]] QString error() const;
    [[nodiscard]] std::string content_id() const;
    [[nodiscard]] QStringList list_element_ids() const;
    [[nodiscard]] QRectF bounds(const QString& element_id = {}) const;
    [[nodiscard]] bool contains(const QString& element_id) const;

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

    [[nodiscard]] resource_id resource() const;
};

class image_service;

// QObject ownership controls the subscription, independently of source
// identity. Every method, including destruction, belongs to the service's owner
// thread.
class image_consumer final : public QObject {
    Q_OBJECT
public:
    ~image_consumer() override;
    void replace_desired(std::vector<image_request> desired);
    [[nodiscard]] QImage image_for(const image_request& request) const;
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
};

class image_service final : public QObject {
    Q_OBJECT
public:
    explicit image_service(
        QObject* parent = nullptr, scheduler_limits limits = {}
    );
    ~image_service() override;
    // Explicit client identity describes a snapshot, not a path to be loaded.
    // Reusing that identity for different bytes is rejected. Equal bytes share
    // a source even when independently registered with different client labels.
    [[nodiscard]] source_handle
    register_source(const QByteArray& bytes, const QString& identity);
    [[nodiscard]] image_consumer* create_consumer(QObject* owner);
    [[nodiscard]] service_observations observations() const;
    // Deadlines use this service-local monotonic microsecond clock.
    [[nodiscard]] std::int64_t now_us() const;
    void set_limits(scheduler_limits limits);

signals:
    void source_ready(const QString& content_id);
    void source_failed(const QString& content_id, const QString& reason);

private:
    class implementation;
    std::unique_ptr<implementation> implementation_;
    void
    replace_desired(consumer_handle handle, std::vector<image_request> desired);
    void retire_consumer(consumer_handle handle);
    [[nodiscard]] QImage image_for(const image_request& request) const;
    [[nodiscard]] bool
    is_pending(consumer_handle handle, bool required_only) const;
    void schedule_pump();
    void pump();
    void update_consumer(consumer_handle handle);
    friend class image_consumer;
};
}
#endif
