#include "rasterflow/qt/image_service.hpp"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QHash>
#include <QPainter>
#include <QSvgRenderer>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QXmlStreamReader>
#include <QtConcurrent>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <utility>

namespace rasterflow::qt {
struct source_metadata {
    QRectF document_bounds;
    QHash<QString, QRectF> elements;
    QString error;
};

// libc++ (Apple clang) has no std::atomic<std::shared_ptr>; a guarded slot
// keeps the same load/store contract on every standard library.
class metadata_slot {
public:
    [[nodiscard]] std::shared_ptr<const source_metadata> load() const {
        const std::lock_guard lock(mutex_);
        return value_;
    }

    void store(std::shared_ptr<const source_metadata> value) {
        const std::lock_guard lock(mutex_);
        value_ = std::move(value);
    }

private:
    mutable std::mutex mutex_;
    std::shared_ptr<const source_metadata> value_;
};

struct source_snapshot {
    QByteArray bytes;
    std::string content_id;
    mutable metadata_slot metadata;
};

namespace {
    void require_owner(const QObject* owner) {
        if (QThread::currentThread() != owner->thread()) {
            throw std::logic_error(
                "Rasterflow service accessed outside its owner thread"
            );
        }
    }

    struct rendered_image {
        QImage image;
        std::shared_ptr<const source_metadata> metadata;
        QString error;
        std::int64_t parse_us {};
        std::int64_t render_us {};
    };

    rendered_image render(
        const std::shared_ptr<const source_snapshot>& source,
        const render_job& job, const std::shared_ptr<std::atomic_bool>& canceled
    ) {
        rendered_image result;
        if (canceled->load()) {
            return result;
        }
        if (job.operation == job_operation::prepare_source
            && source->bytes.startsWith(QByteArray("\x1f\x8b", 2))) {
            auto metadata = std::make_shared<source_metadata>();
            metadata->error
                = QStringLiteral("compressed SVG metadata is unsupported; "
                                 "provide decoded SVG XML");
            result.error = metadata->error;
            result.metadata = std::move(metadata);
            return result;
        }

        // A worker retains at most one parsed SVG. It retains no raster outputs
        // and no QObject crosses threads. Sequential element jobs reuse that
        // parse.
        struct worker_context {
            std::string content_id;
            std::unique_ptr<QSvgRenderer> renderer;
        };

        thread_local worker_context context;
        QElapsedTimer timer;
        timer.start();
        if (context.content_id != source->content_id) {
            context.renderer = std::make_unique<QSvgRenderer>(source->bytes);
            if (context.renderer->isValid()) {
                context.renderer->setFramesPerSecond(0);
                context.renderer->setCurrentFrame(0);
            }
            context.content_id = source->content_id;
        }
        result.parse_us = timer.nsecsElapsed() / 1000;
        if (job.operation == job_operation::prepare_source) {
            auto metadata = std::make_shared<source_metadata>();
            if (!context.renderer || !context.renderer->isValid()) {
                metadata->error = QStringLiteral("invalid SVG snapshot");
            } else {
                metadata->document_bounds = context.renderer->viewBoxF();
                QXmlStreamReader xml(source->bytes);
                while (!xml.atEnd()) {
                    if (canceled->load())
                        return result;
                    xml.readNext();
                    if (!xml.isStartElement())
                        continue;
                    const auto id = xml.attributes()
                                        .value(QStringLiteral("id"))
                                        .toString();
                    if (!id.isEmpty() && context.renderer->elementExists(id)) {
                        const auto bounds
                            = context.renderer->boundsOnElement(id);
                        if (!bounds.isEmpty())
                            metadata->elements.insert(id, bounds);
                    }
                }
                if (xml.hasError() || metadata->document_bounds.isEmpty()) {
                    metadata->error = QStringLiteral(
                        "SVG snapshot has no valid intrinsic geometry"
                    );
                }
            }
            result.parse_us = timer.nsecsElapsed() / 1000;
            result.error = metadata->error;
            result.metadata = std::move(metadata);
            return result;
        }
        if (!context.renderer || !context.renderer->isValid()) {
            result.error = QStringLiteral("invalid SVG source");
            return result;
        }
        if (canceled->load()) {
            return result;
        }
        context.renderer->setCurrentFrame(0);
        timer.restart();
        QImage image(
            job.size.width, job.size.height, QImage::Format_ARGB32_Premultiplied
        );
        if (image.isNull()) {
            result.error = QStringLiteral("raster allocation failed");
            return result;
        }
        image.fill(Qt::transparent);
        {
            QPainter painter(&image);
            painter.setRenderHint(QPainter::Antialiasing);
            const QString element
                = QString::fromStdString(job.resource.element_id);
            const auto bounds = element.isEmpty()
                ? source->metadata.load()->document_bounds
                : source->metadata.load()->elements.value(element);
            auto viewport = bounds;
            if (!job.resource.render_options.empty()) {
                const auto values
                    = QString::fromStdString(job.resource.render_options)
                          .split(',');
                viewport = QRectF(
                    values.at(0).toDouble(), values.at(1).toDouble(),
                    values.at(2).toDouble(), values.at(3).toDouble()
                );
            }
            const double scale = std::min(
                job.size.width / viewport.width(),
                job.size.height / viewport.height()
            );
            const QPointF padding(
                (job.size.width - viewport.width() * scale) / 2,
                (job.size.height - viewport.height() * scale) / 2
            );
            const QRectF target(
                padding + (bounds.topLeft() - viewport.topLeft()) * scale,
                bounds.size() * scale
            );
            if (element.isEmpty()) {
                context.renderer->render(&painter, target);
            } else {
                context.renderer->render(&painter, element, target);
            }
        }
        result.render_us = timer.nsecsElapsed() / 1000;
        if (!canceled->load()) {
            result.image = std::move(image);
        }
        return result;
    }
}

source_handle::source_handle(std::shared_ptr<const source_snapshot> snapshot)
    : snapshot_(std::move(snapshot)) { }

bool source_handle::is_valid() const { return static_cast<bool>(snapshot_); }

bool source_handle::is_ready() const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata && metadata->error.isEmpty();
}

QString source_handle::error() const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata ? metadata->error : QString {};
}

std::string source_handle::content_id() const {
    return snapshot_ ? snapshot_->content_id : std::string {};
}

QStringList source_handle::list_element_ids() const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    auto result = metadata ? metadata->elements.keys() : QStringList {};
    result.sort();
    return result;
}

QRectF source_handle::bounds(const QString& element_id) const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    if (!metadata)
        return {};
    return element_id.isEmpty() ? metadata->document_bounds
                                : metadata->elements.value(element_id);
}

bool source_handle::contains(const QString& element_id) const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata && metadata->error.isEmpty()
        && (element_id.isEmpty() || metadata->elements.contains(element_id));
}

resource_id image_request::resource() const {
    QStringList options;
    if (!viewport.isNull()) {
        for (const auto value : { viewport.x(), viewport.y(), viewport.width(),
                                  viewport.height() }) {
            options.push_back(QString::number(value, 'g', 17));
        }
    }
    return { source.content_id(), element_id.toStdString(),
             options.join(',').toStdString() };
}

class image_service::implementation {
public:
    struct running_job {
        render_job job;
        std::shared_ptr<std::atomic_bool> canceled;
        QFutureWatcher<rendered_image>* watcher {};
    };

    explicit implementation(scheduler_limits limits)
        : policy(limits) {
        if (limits.maximum_jobs
            > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            throw std::invalid_argument(
                "worker limit exceeds Qt thread pool capacity"
            );
        }
        clock.start();
        pool.setMaxThreadCount(static_cast<int>(limits.maximum_jobs));
        pool.setExpiryTimeout(30000);
    }

    [[nodiscard]] std::int64_t now_us() const {
        return clock.nsecsElapsed() / 1000;
    }

    scheduler policy;
    QElapsedTimer clock;
    QThreadPool pool;
    bool pump_queued {};
    std::map<std::string, std::weak_ptr<const source_snapshot>> sources;
    QHash<QString, std::string> identities;
    std::map<consumer_handle, QPointer<image_consumer>> consumers;
    std::map<consumer_handle, std::vector<image_request>> desired;
    std::map<resource_id, QImage> images;
    std::map<render_job_id, running_job> running;
    service_observations metrics;
    std::set<consumer_handle> notifications;
    std::map<consumer_handle, std::vector<std::pair<QString, QString>>>
        failures;
    std::map<std::string, QString> source_notifications;
    std::map<resource_id, QString> failed_resources;
};

image_service::image_service(QObject* parent, scheduler_limits limits)
    : QObject(parent)
    , implementation_(std::make_unique<implementation>(limits)) { }

image_service::~image_service() {
    // Disconnect observers before cancellation. Tasks hold immutable snapshots
    // and tokens, never this service or client QObjects. Destruction
    // acknowledges worker completion before the executor and its thread-local
    // parsers retire.
    for (const auto& [id, job] : implementation_->running) {
        static_cast<void>(id);
        job.canceled->store(true);
        job.watcher->disconnect(this);
    }
    implementation_->pool.waitForDone();
}

source_handle image_service::register_source(
    const QByteArray& bytes, const QString& identity
) {
    require_owner(this);
    if (identity.isEmpty() || bytes.isEmpty()) {
        throw std::invalid_argument(
            "source requires immutable bytes and explicit identity"
        );
    }
    const auto content
        = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256)
              .toHex()
              .toStdString();
    auto& data = *implementation_;
    const auto previous = data.identities.constFind(identity);
    if (previous != data.identities.cend() && *previous != content) {
        throw std::invalid_argument(
            "source identity reused for different content"
        );
    }
    if (const auto found = data.sources.find(content);
        found != data.sources.end()) {
        if (const auto snapshot = found->second.lock()) {
            data.identities.insert(identity, content);
            return source_handle(snapshot);
        }
    }
    auto snapshot = std::make_shared<source_snapshot>();
    snapshot->bytes = QByteArray(bytes.constData(), bytes.size());
    snapshot->content_id = content;
    data.sources[content] = snapshot;
    data.identities.insert(identity, content);
    data.policy.prepare_source(
        content, static_cast<std::uint64_t>(snapshot->bytes.size()),
        data.now_us()
    );
    schedule_pump();
    return source_handle(std::move(snapshot));
}

image_consumer* image_service::create_consumer(QObject* owner) {
    require_owner(this);
    if (!owner || owner->thread() != thread()) {
        throw std::invalid_argument(
            "consumer requires a same-thread lifetime owner"
        );
    }
    const auto handle = implementation_->policy.create_consumer();
    auto* consumer = new image_consumer(this, handle, owner);
    implementation_->consumers.emplace(handle, consumer);
    implementation_->desired.emplace(handle, std::vector<image_request> {});
    return consumer;
}

void image_service::replace_desired(
    consumer_handle handle, std::vector<image_request> desired
) {
    require_owner(this);
    // Validate known geometry before replacing the complete set. Pending source
    // geometry is validated on its asynchronous preparation completion.
    for (const auto& request : desired) {
        const auto found
            = implementation_->sources.find(request.source.content_id());
        if (!request.source.is_valid()
            || found == implementation_->sources.end()
            || found->second.lock() != request.source.snapshot_) {
            throw std::invalid_argument(
                "source belongs to another image service"
            );
        }
        static_cast<void>(normalized_size(
            request.physical_size.width(), request.physical_size.height(), 1
        ));
        if (request.source.is_ready()
            && !request.source.contains(request.element_id)) {
            throw std::invalid_argument("unknown SVG element");
        }
        if (!request.viewport.isNull()
            && (request.viewport.isEmpty()
                || !std::isfinite(request.viewport.x())
                || !std::isfinite(request.viewport.y())
                || !std::isfinite(request.viewport.width())
                || !std::isfinite(request.viewport.height()))) {
            throw std::invalid_argument("invalid source viewport");
        }
        if (request.source.is_ready()) {
            const auto bounds = request.viewport.isNull()
                ? request.source.bounds(request.element_id)
                : request.viewport;
            static_cast<void>(normalized_size(
                request.physical_size.width(), request.physical_size.height(),
                bounds.height() / bounds.width()
            ));
        }
    }
    for (const auto& request : desired)
        implementation_->failed_resources.erase(request.resource());
    implementation_->desired.at(handle) = std::move(desired);
    update_consumer(handle);
    schedule_pump();
}

void image_service::update_consumer(consumer_handle handle) {
    auto& state = *implementation_;
    std::vector<image_demand> normalized;
    for (const auto& request : state.desired.at(handle)) {
        if (!request.source.error().isEmpty()) {
            state.failures[handle].emplace_back(
                request.element_id, request.source.error()
            );
            continue;
        }
        if (!request.source.is_ready())
            continue;
        const auto bounds = request.viewport.isNull()
            ? request.source.bounds(request.element_id)
            : request.viewport;
        if (!request.source.contains(request.element_id) || bounds.isEmpty()) {
            state.failed_resources[request.resource()]
                = QStringLiteral("unknown SVG element");
            state.failures[handle].emplace_back(
                request.element_id, QStringLiteral("unknown SVG element")
            );
            continue;
        }
        try {
            static_cast<void>(normalized_size(
                request.physical_size.width(), request.physical_size.height(),
                bounds.height() / bounds.width()
            ));
        } catch (const std::exception& error) {
            const auto reason = QString::fromUtf8(error.what());
            state.failed_resources[request.resource()] = reason;
            state.failures[handle].emplace_back(request.element_id, reason);
            continue;
        }
        normalized.push_back({ request.resource(),
                               { request.physical_size.width(),
                                 request.physical_size.height() },
                               bounds.height() / bounds.width(),
                               request.required,
                               request.priority,
                               request.deadline_us });
    }
    state.policy.replace_desired(handle, std::move(normalized), state.now_us());
    state.notifications.insert(handle);
}

void image_service::retire_consumer(consumer_handle handle) {
    require_owner(this);
    implementation_->consumers.erase(handle);
    implementation_->desired.erase(handle);
    implementation_->notifications.erase(handle);
    implementation_->failures.erase(handle);
    implementation_->policy.retire_consumer(handle, implementation_->now_us());
    schedule_pump();
}

QImage image_service::image_for(const image_request& request) const {
    require_owner(this);
    const auto found = implementation_->images.find(request.resource());
    if (found == implementation_->images.end()
        || !implementation_->policy.ready_size(request.resource())
        || !satisfies(
            { found->second.width(), found->second.height() },
            { request.physical_size.width(), request.physical_size.height() }
        )) {
        return {};
    }
    return found->second;
}

bool image_service::is_pending(consumer_handle handle, bool required_only)
    const {
    require_owner(this);
    const auto found = implementation_->desired.find(handle);
    if (found == implementation_->desired.end()) {
        return false;
    }
    return std::ranges::any_of(
        found->second,
        [this, required_only](const auto& request) {
            return (!required_only || request.required)
                && request.source.error().isEmpty()
                && !implementation_->failed_resources.contains(request.resource(
                ))
                && image_for(request).isNull();
        }
    );
}

void image_service::schedule_pump() {
    if (implementation_->pump_queued) {
        return;
    }
    implementation_->pump_queued = true;
    QTimer::singleShot(0, this, &image_service::pump);
}

void image_service::pump() {
    auto& data = *implementation_;
    data.pump_queued = false;
    for (auto source = data.sources.begin(); source != data.sources.end();) {
        if (source->second.expired()) {
            data.policy.forget_source(source->first);
            source = data.sources.erase(source);
        } else {
            ++source;
        }
    }
    for (const auto id : data.policy.canceled_jobs()) {
        if (const auto job = data.running.find(id); job != data.running.end()) {
            job->second.canceled->store(true);
        }
    }
    for (const auto& job : data.policy.dispatch(data.now_us())) {
        const auto source = data.sources.at(job.resource.source_id).lock();
        if (!source) {
            static_cast<void>(
                data.policy.complete(job.id, false, 0, data.now_us(), 0)
            );
            continue;
        }
        const auto canceled = std::make_shared<std::atomic_bool>(false);
        auto* watcher = new QFutureWatcher<rendered_image>(this);
        data.running.emplace(
            job.id, implementation::running_job { job, canceled, watcher }
        );
        data.metrics.queue_wait_us += static_cast<std::uint64_t>(
            std::max<std::int64_t>(0, data.now_us() - job.queued_at_us)
        );
        connect(
            watcher, &QFutureWatcher<rendered_image>::finished, this,
            [this, watcher, job, source] {
                if (!implementation_->running.contains(job.id)) {
                    return;
                }
                rendered_image result;
                try {
                    result = watcher->result();
                } catch (const std::exception& error) {
                    result.error = QString::fromUtf8(error.what());
                }
                if (job.operation == job_operation::prepare_source
                    && !result.metadata) {
                    auto metadata = std::make_shared<source_metadata>();
                    metadata->error = result.error.isEmpty()
                        ? QStringLiteral("source preparation failed")
                        : result.error;
                    result.error = metadata->error;
                    result.metadata = std::move(metadata);
                }
                auto& state = *implementation_;
                if (job.operation == job_operation::rasterize) {
                    state.metrics.worker_parse_us
                        += static_cast<std::uint64_t>(result.parse_us);
                }
                state.metrics.worker_render_us
                    += static_cast<std::uint64_t>(result.render_us);
                const bool accepted = state.policy.complete(
                    job.id,
                    result.metadata ? result.error.isEmpty()
                                    : !result.image.isNull(),
                    static_cast<std::uint64_t>(result.image.sizeInBytes()),
                    state.now_us(), result.render_us
                );
                state.running.erase(job.id);
                watcher->disconnect(this);
                watcher->deleteLater();
                if (result.metadata) {
                    source->metadata.store(result.metadata);
                    state.metrics.metadata_parse_us
                        += static_cast<std::uint64_t>(result.parse_us);
                    state.source_notifications[source->content_id]
                        = result.error;
                    for (const auto& [handle, wanted] : state.desired) {
                        if (std::ranges::any_of(
                                wanted,
                                [&source](const auto& request) {
                                    return request.source.content_id()
                                        == source->content_id;
                                }
                            ))
                            update_consumer(handle);
                    }
                } else if (!result.error.isEmpty()) {
                    state.failed_resources[job.resource] = result.error;
                }
                if (job.operation == job_operation::rasterize && accepted
                    && state.policy.ready_size(job.resource)) {
                    state.images[job.resource] = std::move(result.image);
                }
                schedule_pump();
                for (const auto& [handle, wanted] : state.desired) {
                    for (const auto& request : wanted) {
                        if (request.resource() != job.resource) {
                            continue;
                        }
                        state.notifications.insert(handle);
                        if (!result.error.isEmpty()) {
                            state.failures[handle].emplace_back(
                                request.element_id, result.error
                            );
                        }
                        break;
                    }
                }
            }
        );
        watcher->setFuture(QtConcurrent::run(
            &data.pool,
            [source, job, canceled] { return render(source, job, canceled); }
        ));
    }
    // Admission may reclaim unused cache, and budget/required-work pressure
    // may evict current speculation. Apply both before notifying clients.
    for (const auto& id : data.policy.take_evictions()) {
        data.images.erase(id);
        for (const auto& [handle, desired] : data.desired)
            if (std::ranges::any_of(desired, [&id](const auto& request) {
                    return request.resource() == id;
                }))
                data.notifications.insert(handle);
    }
    const auto source_notifications
        = std::exchange(data.source_notifications, {});
    QPointer<image_service> source_alive(this);
    for (const auto& [id, error] : source_notifications) {
        if (error.isEmpty())
            Q_EMIT source_ready(QString::fromStdString(id));
        else
            Q_EMIT source_failed(QString::fromStdString(id), error);
        if (!source_alive)
            return;
    }
    // Notification is a reentrancy boundary. Snapshot handles, never iterators
    // into client state, and do not touch members after service destruction.
    const auto notifications = std::exchange(data.notifications, {});
    const auto failures = std::exchange(data.failures, {});
    QPointer<image_service> alive(this);
    for (const auto handle : notifications) {
        const auto found = implementation_->consumers.find(handle);
        if (found == implementation_->consumers.end()) {
            continue;
        }
        const QPointer<image_consumer> consumer = found->second;
        if (const auto errors = failures.find(handle);
            errors != failures.end()) {
            for (const auto& [element, reason] : errors->second) {
                if (consumer) {
                    Q_EMIT consumer->image_failed(element, reason);
                    if (!alive) {
                        return;
                    }
                }
            }
        }
        if (consumer) {
            Q_EMIT consumer->images_changed();
            if (!alive) {
                return;
            }
        }
    }
}

service_observations image_service::observations() const {
    require_owner(this);
    auto result = implementation_->metrics;
    result.scheduling = implementation_->policy.observations();
    for (const auto& [id, weak] : implementation_->sources) {
        static_cast<void>(id);
        if (const auto source = weak.lock()) {
            result.source_bytes
                += static_cast<std::uint64_t>(source->bytes.size());
        }
    }
    return result;
}

std::int64_t image_service::now_us() const {
    require_owner(this);
    return implementation_->now_us();
}

void image_service::set_limits(scheduler_limits limits) {
    require_owner(this);
    if (limits.maximum_jobs
        > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::invalid_argument(
            "worker limit exceeds Qt thread pool capacity"
        );
    }
    implementation_->policy.set_limits(limits, implementation_->now_us());
    implementation_->pool.setMaxThreadCount(static_cast<int>(limits.maximum_jobs
    ));
    schedule_pump();
}

image_consumer::image_consumer(
    image_service* service, consumer_handle handle, QObject* parent
)
    : QObject(parent)
    , service_(service)
    , handle_(handle) { }

image_consumer::~image_consumer() {
    if (service_) {
        service_->retire_consumer(handle_);
    }
}

void image_consumer::replace_desired(std::vector<image_request> desired) {
    if (!service_) {
        throw std::logic_error("image service has retired");
    }
    service_->replace_desired(handle_, std::move(desired));
}

QImage image_consumer::image_for(const image_request& request) const {
    if (!service_)
        return {};
    require_owner(service_);
    const auto& desired = service_->implementation_->desired;
    const auto found = desired.find(handle_);
    if (found == desired.end())
        return {};
    const auto resource = request.resource();
    // Shared residency outlives individual subscriptions. A cache hit cannot
    // authorize a request retired by this consumer's atomic replacement.
    const bool current = std::ranges::any_of(
        found->second,
        [&request, &resource](const auto& accepted) {
            return accepted.resource() == resource
                && accepted.physical_size == request.physical_size;
        }
    );
    return current ? service_->image_for(request) : QImage {};
}

bool image_consumer::is_pending() const {
    return service_ && service_->is_pending(handle_, false);
}

bool image_consumer::is_pending_required() const {
    return service_ && service_->is_pending(handle_, true);
}
}
