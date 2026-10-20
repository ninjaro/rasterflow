#include "rasterflow/qt/image_service.hpp"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QHash>
#include <QPainter>
#include <QSet>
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
struct source_content_data {
    QByteArray bytes;
    std::string content_id;
};

source_content::source_content(QByteArray bytes) {
    if (bytes.isEmpty())
        throw std::invalid_argument("source requires nonempty immutable bytes");
    // detach also copies fromRawData buffers. A uniquely owned moved buffer
    // needs no further full-size copy and has no mutable external alias.
    bytes.detach();
    auto data = std::make_shared<source_content_data>();
    data->bytes = std::move(bytes);
    data->content_id
        = QCryptographicHash::hash(data->bytes, QCryptographicHash::Sha256)
              .toHex()
              .toStdString();
    data_ = std::move(data);
}

bool source_content::is_valid() const { return static_cast<bool>(data_); }

std::string source_content::content_id() const {
    return data_ ? data_->content_id : std::string {};
}

std::uint64_t source_content::byte_size() const {
    return data_ ? static_cast<std::uint64_t>(data_->bytes.size()) : 0;
}

struct source_metadata {
    QRectF document_bounds;
    QHash<QString, QRectF> elements;
    QStringList catalog;
    bool catalog_ready {};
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
    bool inspected(const metadata_request& request) {
        return request.operation == job_operation::enumerate_elements
            ? request.source.is_catalog_ready()
            : request.source.is_inspected(request.element_id);
    }

    bool pending(const image_status& status) {
        return status.state == image_state::preparing_source
            || status.state == image_state::inspecting_metadata
            || status.state == image_state::pending
            || status.state == image_state::resource_constrained;
    }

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
        std::uint64_t element_inspections {};
        std::uint64_t catalog_id_visits {};
        std::int64_t inspection_us {};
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
        if (job.operation != job_operation::rasterize) {
            auto metadata = std::make_shared<source_metadata>();
            timer.restart();
            if (!context.renderer || !context.renderer->isValid()) {
                result.error = QStringLiteral("invalid SVG snapshot");
            } else if (job.operation == job_operation::prepare_source) {
                metadata->document_bounds = context.renderer->viewBoxF();
                // Retain whole-document XML validation, without extracting IDs
                // or asking the renderer for unrelated element geometry.
                QXmlStreamReader xml(source->bytes);
                while (!xml.atEnd()) {
                    if (canceled->load())
                        return result;
                    xml.readNext();
                }
                if (xml.hasError() || metadata->document_bounds.isEmpty())
                    result.error = QStringLiteral(
                        "SVG snapshot has no valid intrinsic geometry"
                    );
            } else if (job.operation == job_operation::inspect_element) {
                const auto id = QString::fromStdString(job.resource.element_id);
                ++result.element_inspections;
                metadata->elements.insert(
                    id,
                    context.renderer->elementExists(id)
                        ? context.renderer->boundsOnElement(id)
                        : QRectF {}
                );
            } else {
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
                    if (id.isEmpty())
                        continue;
                    ++result.catalog_id_visits;
                    if (metadata->elements.contains(id))
                        continue;
                    ++result.element_inspections;
                    const auto bounds = context.renderer->elementExists(id)
                        ? context.renderer->boundsOnElement(id)
                        : QRectF {};
                    metadata->elements.insert(id, bounds);
                    if (!bounds.isEmpty())
                        metadata->catalog.push_back(id);
                }
                if (xml.hasError())
                    result.error
                        = QStringLiteral("invalid SVG element catalog");
                metadata->catalog.sort();
                metadata->catalog_ready = result.error.isEmpty();
            }
            result.inspection_us = timer.nsecsElapsed() / 1000;
            if (job.operation == job_operation::prepare_source) {
                metadata->error = result.error;
                result.parse_us += result.inspection_us;
            }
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

bool source_handle::is_inspected(const QString& element_id) const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata && metadata->error.isEmpty()
        && (element_id.isEmpty() || metadata->catalog_ready
            || metadata->elements.contains(element_id));
}

bool source_handle::is_catalog_ready() const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata && metadata->error.isEmpty() && metadata->catalog_ready;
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
    return metadata && metadata->catalog_ready ? metadata->catalog
                                               : QStringList {};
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
        && (element_id.isEmpty()
            || !metadata->elements.value(element_id).isEmpty());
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

resource_id metadata_request::resource() const {
    return { source.content_id(), element_id.toStdString(), {} };
}

class image_service::implementation {
public:
    using inspection_key = std::pair<job_operation, resource_id>;

    struct running_job {
        render_job job;
        std::shared_ptr<std::atomic_bool> canceled;
        QFutureWatcher<rendered_image>* watcher {};
    };

    struct pending_failure {
        std::uint64_t revision {};
        QString element;
        QString reason;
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

    void reclaim_sources() {
        for (auto source = sources.begin(); source != sources.end();) {
            if (source->second.expired()) {
                policy.forget_source(source->first);
                source = sources.erase(source);
            } else {
                ++source;
            }
        }
        for (auto alias = identities.begin(); alias != identities.end();) {
            if (!sources.contains(alias.value()))
                alias = identities.erase(alias);
            else
                ++alias;
        }
    }

    void reclaim_failures() {
        std::erase_if(failed_resources, [this](const auto& entry) {
            return std::ranges::none_of(
                desired,
                [&entry](const auto& consumer) {
                    return std::ranges::any_of(
                        consumer.second,
                        [&entry](const auto& request) {
                            return request.resource() == entry.first;
                        }
                    );
                }
            );
        });
        std::erase_if(failed_inspections, [this](const auto& entry) {
            const auto& [operation, id] = entry.first;
            return std::ranges::none_of(
                       inspections,
                       [&](const auto& consumer) {
                           return std::ranges::any_of(
                               consumer.second,
                               [&](const auto& request) {
                                   return request.operation == operation
                                       && request.resource() == id;
                               }
                           );
                       }
                   )
                && std::ranges::none_of(desired, [&](const auto& consumer) {
                       return operation == job_operation::inspect_element
                           && std::ranges::any_of(
                                  consumer.second,
                                  [&](const auto& request) {
                                      return request.source.content_id()
                                          == id.source_id
                                          && request.element_id.toStdString()
                                          == id.element_id;
                                  }
                           );
                   });
        });
    }

    void reclaim_metadata() {
        std::map<std::string, QSet<QString>> wanted;
        std::set<std::string> catalogs;
        for (const auto& [handle, requests] : desired) {
            static_cast<void>(handle);
            for (const auto& request : requests)
                wanted[request.source.content_id()].insert(request.element_id);
        }
        for (const auto& [handle, requests] : inspections) {
            static_cast<void>(handle);
            for (const auto& request : requests)
                if (request.operation == job_operation::enumerate_elements)
                    catalogs.insert(request.source.content_id());
                else
                    wanted[request.source.content_id()].insert(
                        request.element_id
                    );
        }
        for (const auto& [id, image] : images) {
            static_cast<void>(image);
            wanted[id.source_id].insert(QString::fromStdString(id.element_id));
        }
        for (const auto& [id, weak] : sources) {
            const auto source = weak.lock();
            const auto metadata = source ? source->metadata.load() : nullptr;
            if (!metadata || catalogs.contains(id))
                continue;
            const auto keep = wanted.find(id);
            const auto retained = [&](const QString& key) {
                return keep != wanted.end() && keep->second.contains(key);
            };
            bool reduce = metadata->catalog_ready;
            for (auto entry = metadata->elements.cbegin();
                 !reduce && entry != metadata->elements.cend(); ++entry)
                reduce = !retained(entry.key());
            if (!reduce)
                continue;
            auto reduced = std::make_shared<source_metadata>(*metadata);
            if (metadata->catalog_ready && keep != wanted.end())
                for (const auto& key : keep->second)
                    if (!key.isEmpty() && !reduced->elements.contains(key))
                        reduced->elements.insert(key, {});
            reduced->catalog_ready = false;
            reduced->catalog.clear();
            for (auto entry = reduced->elements.begin();
                 entry != reduced->elements.end();)
                if (!retained(entry.key()))
                    entry = reduced->elements.erase(entry);
                else
                    ++entry;
            source->metadata.store(std::move(reduced));
        }
    }

    void report_failure(
        consumer_handle handle, const resource_id& id, const QString& element,
        const QString& reason
    ) {
        if (reported_failures[handle].insert(id).second)
            failures[handle].push_back({ revisions.at(handle), element, reason }
            );
    }

#ifndef NDEBUG
    diagnostics::recording_scheduler policy;
#else
    scheduler policy;
#endif
    QElapsedTimer clock;
    QThreadPool pool;
    bool pump_queued {};
    std::map<std::string, std::weak_ptr<const source_snapshot>> sources;
    QHash<QString, std::string> identities;
    std::map<consumer_handle, QPointer<image_consumer>> consumers;
    std::map<consumer_handle, std::vector<image_request>> desired;
    std::map<consumer_handle, std::vector<metadata_request>> inspections;
    std::map<consumer_handle, std::uint64_t> revisions;
    std::map<consumer_handle, std::map<inspection_key, admission_constraint>>
        reported_constraints;
    std::map<consumer_handle, std::set<resource_id>> reported_failures;
    std::map<resource_id, QImage> images;
    std::map<render_job_id, running_job> running;
    service_observations metrics;
    std::set<consumer_handle> notifications;
    std::map<consumer_handle, std::vector<pending_failure>> failures;
    std::map<std::string, QString> source_notifications;
    std::map<resource_id, QString> failed_resources;
    std::map<inspection_key, QString> failed_inspections;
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
    return register_source(source_content(bytes), identity);
}

source_handle image_service::register_source(
    const source_content& prepared, const QString& identity
) {
    require_owner(this);
    if (!prepared.is_valid())
        throw std::invalid_argument("source requires prepared immutable content"
        );
    const auto& content = prepared.data_->content_id;
    auto& data = *implementation_;
    data.reclaim_sources();
    const auto previous = data.identities.constFind(identity);
    if (!identity.isEmpty() && previous != data.identities.cend()
        && *previous != content) {
        throw std::invalid_argument(
            "source identity reused for different content"
        );
    }
    if (const auto found = data.sources.find(content);
        found != data.sources.end()) {
        if (const auto snapshot = found->second.lock()) {
            if (!identity.isEmpty())
                data.identities.insert(identity, content);
            return source_handle(snapshot);
        }
    }
    auto snapshot = std::make_shared<source_snapshot>();
    snapshot->bytes = prepared.data_->bytes;
    snapshot->content_id = content;
    data.sources[content] = snapshot;
    if (!identity.isEmpty())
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
    implementation_->inspections.emplace(
        handle, std::vector<metadata_request> {}
    );
    implementation_->revisions.emplace(handle, 0);
    return consumer;
}

void image_service::replace_desired(
    consumer_handle handle, std::vector<image_request> desired,
    std::vector<metadata_request> inspections, bool retry_failed
) {
    require_owner(this);
    const auto validate_source = [this](const source_handle& source) {
        const auto found = implementation_->sources.find(source.content_id());
        if (!source.is_valid() || found == implementation_->sources.end()
            || found->second.lock() != source.snapshot_)
            throw std::invalid_argument(
                "source belongs to another image service"
            );
    };
    // Validate known geometry before replacing the complete set. Pending source
    // geometry is validated on its asynchronous preparation completion.
    for (const auto& request : desired) {
        validate_source(request.source);
        static_cast<void>(normalized_size(
            request.physical_size.width(), request.physical_size.height(), 1
        ));
        if (request.source.is_inspected(request.element_id)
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
        if (request.source.is_inspected(request.element_id)) {
            const auto bounds = request.viewport.isNull()
                ? request.source.bounds(request.element_id)
                : request.viewport;
            static_cast<void>(normalized_size(
                request.physical_size.width(), request.physical_size.height(),
                bounds.height() / bounds.width()
            ));
        }
    }
    for (const auto& request : inspections) {
        validate_source(request.source);
        if ((request.operation != job_operation::inspect_element
             && request.operation != job_operation::enumerate_elements)
            || (request.operation == job_operation::enumerate_elements
                && !request.element_id.isEmpty()))
            throw std::invalid_argument("invalid metadata inspection");
    }
    if (retry_failed) {
        for (const auto& request : desired)
            implementation_->failed_resources.erase(request.resource());
        for (const auto& request : desired)
            implementation_->failed_inspections.erase(
                { job_operation::inspect_element,
                  { request.source.content_id(),
                    request.element_id.toStdString(),
                    {} } }
            );
        for (const auto& request : inspections)
            implementation_->failed_inspections.erase({ request.operation,
                                                        request.resource() });
        implementation_->reported_failures.erase(handle);
    }
    ++implementation_->revisions.at(handle);
    implementation_->failures.erase(handle);
    implementation_->desired.at(handle) = std::move(desired);
    implementation_->inspections.at(handle) = std::move(inspections);
    update_consumer(handle, retry_failed);
    implementation_->reclaim_failures();
    schedule_pump();
}

void image_service::update_consumer(consumer_handle handle, bool retry_failed) {
    auto& state = *implementation_;
    std::vector<image_demand> normalized;
    std::vector<inspection_demand> inspections;
    const auto inspect = [&inspections](const metadata_request& request) {
        if (request.source.error().isEmpty() && !inspected(request))
            inspections.push_back({ request.resource(), request.operation,
                                    request.required, request.priority,
                                    request.deadline_us,
                                    request.expected_use_us });
    };
    for (const auto& request : state.inspections.at(handle))
        inspect(request);
    const auto fail =
        [&state, handle](const image_request& request, const QString& reason) {
            state.failed_resources[request.resource()] = reason;
            state.report_failure(
                handle, request.resource(), request.element_id, reason
            );
        };
    for (const auto& request : state.desired.at(handle)) {
        if (!request.source.error().isEmpty()) {
            fail(request, request.source.error());
            continue;
        }
        if (!request.source.is_inspected(request.element_id)) {
            const metadata_request geometry { request.source,
                                              request.element_id,
                                              job_operation::inspect_element,
                                              request.required,
                                              request.priority,
                                              request.deadline_us,
                                              request.expected_use_us };
            inspect(geometry);
            if (const auto failed
                = state.failed_inspections.find({ geometry.operation,
                                                  geometry.resource() });
                failed != state.failed_inspections.end())
                fail(request, failed->second);
            continue;
        }
        const auto bounds = request.viewport.isNull()
            ? request.source.bounds(request.element_id)
            : request.viewport;
        if (!request.source.contains(request.element_id) || bounds.isEmpty()) {
            fail(request, QStringLiteral("unknown SVG element"));
            continue;
        }
        try {
            static_cast<void>(normalized_size(
                request.physical_size.width(), request.physical_size.height(),
                bounds.height() / bounds.width()
            ));
        } catch (const std::exception& error) {
            fail(request, QString::fromUtf8(error.what()));
            continue;
        }
        normalized.push_back({ request.resource(),
                               { request.physical_size.width(),
                                 request.physical_size.height() },
                               bounds.height() / bounds.width(),
                               request.required,
                               request.priority,
                               request.deadline_us,
                               request.expected_use_us });
    }
    state.policy.replace_desired(
        handle, std::move(normalized), state.now_us(), retry_failed
    );
    state.policy.replace_inspections(
        handle, std::move(inspections), state.now_us(), retry_failed
    );
    state.notifications.insert(handle);
}

void image_service::retire_consumer(consumer_handle handle) {
    require_owner(this);
    implementation_->consumers.erase(handle);
    implementation_->desired.erase(handle);
    implementation_->inspections.erase(handle);
    implementation_->revisions.erase(handle);
    implementation_->reported_constraints.erase(handle);
    implementation_->reported_failures.erase(handle);
    implementation_->notifications.erase(handle);
    implementation_->failures.erase(handle);
    implementation_->reclaim_failures();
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

const image_request* image_service::current_request(
    consumer_handle handle, const image_request& request
) const {
    require_owner(this);
    const auto found = implementation_->desired.find(handle);
    if (found == implementation_->desired.end())
        return nullptr;
    const auto resource = request.resource();
    const auto accepted = std::ranges::find_if(
        found->second,
        [&request, &resource](const auto& item) {
            return item.resource() == resource
                && item.physical_size == request.physical_size;
        }
    );
    return accepted == found->second.end() ? nullptr : &*accepted;
}

image_status image_service::status_for(
    consumer_handle handle, const image_request& requested
) const {
    const auto* accepted = current_request(handle, requested);
    if (!accepted)
        return { image_state::withdrawn, admission_constraint::none,
                 QStringLiteral("request is not current for this consumer") };
    const auto& request = *accepted;
    if (!image_for(request).isNull())
        return { image_state::ready, admission_constraint::none, {} };
    if (!request.source.error().isEmpty())
        return { image_state::failed, admission_constraint::none,
                 request.source.error() };
    if (!request.source.is_inspected(request.element_id))
        return metadata_status({ request.source, request.element_id });
    const auto constraint
        = implementation_->policy.constraint_for(request.resource());
    if (!request.source.contains(request.element_id))
        return { image_state::missing, admission_constraint::none,
                 QStringLiteral("unknown SVG element") };
    if (const auto failed
        = implementation_->failed_resources.find(request.resource());
        failed != implementation_->failed_resources.end())
        return { image_state::failed, admission_constraint::none,
                 failed->second };
    if (constraint != admission_constraint::none)
        return {
            image_state::resource_constrained, constraint,
            constraint == admission_constraint::in_flight_budget
                ? QStringLiteral(
                      "rasterization is waiting for in-flight memory capacity"
                  )
                : QStringLiteral("speculative rasterization is waiting for "
                                 "resident memory capacity")
        };
    return { image_state::pending, admission_constraint::none, {} };
}

image_status image_service::status_for(
    consumer_handle handle, const metadata_request& requested
) const {
    require_owner(this);
    const auto found = implementation_->inspections.find(handle);
    if (found != implementation_->inspections.end())
        for (const auto& accepted : found->second)
            if (accepted.operation == requested.operation
                && accepted.resource() == requested.resource())
                return metadata_status(accepted);
    return { image_state::withdrawn, admission_constraint::none,
             QStringLiteral("metadata request is not current for this consumer"
             ) };
}

image_status image_service::metadata_status(const metadata_request& request
) const {
    if (!request.source.error().isEmpty())
        return { image_state::failed, admission_constraint::none,
                 request.source.error() };
    if (inspected(request)) {
        if (request.operation == job_operation::inspect_element
            && !request.source.contains(request.element_id))
            return { image_state::missing, admission_constraint::none,
                     QStringLiteral("unknown SVG element") };
        return { image_state::ready, admission_constraint::none, {} };
    }
    if (const auto failed
        = implementation_->failed_inspections.find({ request.operation,
                                                     request.resource() });
        failed != implementation_->failed_inspections.end())
        return { image_state::failed, admission_constraint::none,
                 failed->second };
    const auto constraint = implementation_->policy.constraint_for(
        request.resource(), request.operation
    );
    if (constraint != admission_constraint::none)
        return { image_state::resource_constrained, constraint,
                 request.source.is_ready()
                     ? QStringLiteral("metadata inspection is waiting for "
                                      "in-flight memory capacity")
                     : QStringLiteral("source preparation is waiting for "
                                      "in-flight memory capacity") };
    return { request.source.is_ready() ? image_state::inspecting_metadata
                                       : image_state::preparing_source,
             admission_constraint::none,
             {} };
}

bool image_service::is_pending(consumer_handle handle, bool required_only)
    const {
    require_owner(this);
    const auto found = implementation_->desired.find(handle);
    if (found == implementation_->desired.end()) {
        return false;
    }
    const bool images_pending = std::ranges::any_of(
        found->second,
        [this, handle, required_only](const auto& request) {
            return (!required_only || request.required)
                && pending(status_for(handle, request));
        }
    );
    return images_pending
        || std::ranges::any_of(
               implementation_->inspections.at(handle),
               [this, handle, required_only](const auto& request) {
                   return (!required_only || request.required)
                       && pending(status_for(handle, request));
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
    data.reclaim_sources();
    data.reclaim_failures();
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
                const auto canceled_jobs = state.policy.canceled_jobs();
                const bool was_canceled
                    = state.running.at(job.id).canceled->load()
                    || std::ranges::find(canceled_jobs, job.id)
                        != canceled_jobs.end();
                state.metrics.element_inspections += result.element_inspections;
                state.metrics.catalog_id_visits += result.catalog_id_visits;
                if (job.operation != job_operation::prepare_source)
                    state.metrics.worker_parse_us
                        += static_cast<std::uint64_t>(result.parse_us);
                state.metrics.worker_render_us
                    += static_cast<std::uint64_t>(result.render_us);
                if (job.operation == job_operation::inspect_element)
                    state.metrics.element_inspection_us
                        += static_cast<std::uint64_t>(result.inspection_us);
                else if (job.operation == job_operation::enumerate_elements)
                    state.metrics.catalog_inspection_us
                        += static_cast<std::uint64_t>(result.inspection_us);
                const bool accepted = state.policy.complete(
                    job.id,
                    result.metadata ? result.error.isEmpty()
                                    : !result.image.isNull(),
                    static_cast<std::uint64_t>(result.image.sizeInBytes()),
                    state.now_us(),
                    job.operation == job_operation::rasterize
                        ? result.render_us
                        : result.inspection_us
                );
                state.running.erase(job.id);
                watcher->disconnect(this);
                watcher->deleteLater();
                if (job.operation == job_operation::prepare_source) {
                    source->metadata.store(result.metadata);
                    state.metrics.metadata_parse_us
                        += static_cast<std::uint64_t>(result.parse_us);
                    state.source_notifications[source->content_id]
                        = result.error;
                } else if (job.operation != job_operation::rasterize && accepted
                           && result.metadata) {
                    auto merged = std::make_shared<source_metadata>(
                        *source->metadata.load()
                    );
                    for (auto element = result.metadata->elements.cbegin();
                         element != result.metadata->elements.cend(); ++element)
                        merged->elements.insert(element.key(), element.value());
                    if (result.metadata->catalog_ready) {
                        merged->catalog_ready = true;
                        merged->catalog = result.metadata->catalog;
                    }
                    source->metadata.store(std::move(merged));
                } else if (!was_canceled && !result.error.isEmpty()) {
                    if (job.operation == job_operation::rasterize)
                        state.failed_resources[job.resource] = result.error;
                    else
                        state
                            .failed_inspections[{ job.operation, job.resource }]
                            = result.error;
                }
                if (job.operation != job_operation::rasterize) {
                    for (const auto& [handle, wanted] : state.desired) {
                        const auto matches = [&source](const auto& request) {
                            return request.source.content_id()
                                == source->content_id;
                        };
                        if (std::ranges::any_of(wanted, matches)
                            || std::ranges::any_of(
                                state.inspections.at(handle), matches
                            ))
                            update_consumer(handle);
                    }
                } else {
                    if (accepted && state.policy.ready_size(job.resource))
                        state.images[job.resource] = std::move(result.image);
                    for (const auto& [handle, wanted] : state.desired) {
                        for (const auto& request : wanted) {
                            if (request.resource() != job.resource)
                                continue;
                            state.notifications.insert(handle);
                            if (!was_canceled && !result.error.isEmpty())
                                state.report_failure(
                                    handle, request.resource(),
                                    request.element_id, result.error
                                );
                            break;
                        }
                    }
                }
                schedule_pump();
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
    data.reclaim_metadata();
    // Compare with the last published constraints, not just this pump's input:
    // another subscriber may have changed shared intent since that publication.
    for (const auto& [handle, desired] : data.desired) {
        std::map<implementation::inspection_key, admission_constraint> current;
        for (const auto& request : desired) {
            const bool known = request.source.is_inspected(request.element_id);
            const auto operation = known ? job_operation::rasterize
                                         : job_operation::inspect_element;
            const auto id = known
                ? request.resource()
                : resource_id { request.source.content_id(),
                                request.element_id.toStdString(),
                                {} };
            current.emplace(
                implementation::inspection_key { operation, id },
                data.policy.constraint_for(id, operation)
            );
        }
        for (const auto& request : data.inspections.at(handle))
            current.emplace(
                implementation::inspection_key { request.operation,
                                                 request.resource() },
                data.policy.constraint_for(
                    request.resource(), request.operation
                )
            );
        auto& previous = data.reported_constraints[handle];
        if (previous != current) {
            data.notifications.insert(handle);
            previous = std::move(current);
        }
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
            for (const auto& error : errors->second) {
                // A preceding observer may atomically replace the desired set,
                // even with identical requests. Old errors belong to its old
                // revision and must not cross that reentrancy boundary.
                const auto revision = implementation_->revisions.find(handle);
                if (consumer && revision != implementation_->revisions.end()
                    && revision->second == error.revision) {
                    Q_EMIT consumer->image_failed(error.element, error.reason);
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
    result.source_records = implementation_->sources.size();
    result.source_aliases
        = static_cast<std::size_t>(implementation_->identities.size());
    result.failed_resources = implementation_->failed_resources.size();
    result.failed_inspections = implementation_->failed_inspections.size();
    for (const auto& [id, weak] : implementation_->sources) {
        static_cast<void>(id);
        if (const auto source = weak.lock()) {
            result.source_bytes
                += static_cast<std::uint64_t>(source->bytes.size());
            if (const auto metadata = source->metadata.load())
                result.element_records
                    += static_cast<std::size_t>(metadata->elements.size());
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

void image_service::start_debug_recording(diagnostics::trace_limits limits) {
    require_owner(this);
#ifndef NDEBUG
    implementation_->policy.start_recording(limits);
#else
    static_cast<void>(limits);
    throw std::logic_error("scheduler recording requires a Debug build");
#endif
}

diagnostics::scheduler_trace image_service::finish_debug_recording() {
    require_owner(this);
#ifndef NDEBUG
    return implementation_->policy.finish_recording();
#else
    throw std::logic_error("scheduler recording requires a Debug build");
#endif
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

void image_consumer::replace_desired(
    std::vector<image_request> desired,
    std::vector<metadata_request> inspections, bool retry_failed
) {
    if (!service_) {
        throw std::logic_error("image service has retired");
    }
    service_->replace_desired(
        handle_, std::move(desired), std::move(inspections), retry_failed
    );
}

QImage image_consumer::image_for(const image_request& request) const {
    if (!service_)
        return {};
    // Shared cache residency cannot authorize a retired consumer request.
    return service_->current_request(handle_, request)
        ? service_->image_for(request)
        : QImage {};
}

image_status image_consumer::status_for(const image_request& request) const {
    return service_
        ? service_->status_for(handle_, request)
        : image_status { image_state::withdrawn, admission_constraint::none,
                         QStringLiteral("image service has retired") };
}

image_status image_consumer::status_for(const metadata_request& request) const {
    return service_
        ? service_->status_for(handle_, request)
        : image_status { image_state::withdrawn, admission_constraint::none,
                         QStringLiteral("image service has retired") };
}

bool image_consumer::is_pending() const {
    return service_ && service_->is_pending(handle_, false);
}

bool image_consumer::is_pending_required() const {
    return service_ && service_->is_pending(handle_, true);
}
}
