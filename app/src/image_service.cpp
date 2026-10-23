#include "rasterflow/qt/image_service.hpp"
#include "image_service_access.hpp"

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
#include <type_traits>
#include <utility>

#if QT_VERSION < QT_VERSION_CHECK(6, 9, 0)
#error "Rasterflow static SVG rendering requires Qt 6.9 or newer."
#endif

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
    mutable bool
        explicit_preparation {}; // Owner-thread registration intent only.
};

namespace {
    constexpr auto renderer_configuration
        = "QtSvg/" QT_VERSION_STR
          ";DisableAnimations;ARGB32_Premultiplied;Antialiasing";

    bool inspected(const metadata_request& request) {
        if (request.operation == job_operation::prepare_source)
            return request.source.is_ready();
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
        renderer_context context { renderer_context::not_observed };
        operation_timing timing;
        std::optional<std::uint64_t> renderer_options {};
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
            metadata->error = QStringLiteral(
                "compressed SVG metadata is unsupported; "
                "provide decoded SVG XML"
            );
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
            result.context = renderer_context::miss;
            context.renderer = std::make_unique<QSvgRenderer>();
            // Static interpretation must precede parsing, including source
            // geometry and catalogue work. Preserve other instance options;
            // never alter Qt's process-wide defaults or the environment.
            context.renderer->setOptions(
                context.renderer->options() | QtSvg::DisableAnimations
            );
            context.renderer->load(source->bytes);
            context.content_id = source->content_id;
            result.timing.renderer_load_us = timer.nsecsElapsed() / 1000;
        } else {
            result.context = renderer_context::hit;
            result.timing.renderer_load_us = 0;
        }
        result.parse_us = timer.nsecsElapsed() / 1000;
        result.renderer_options
            = static_cast<std::uint64_t>(context.renderer->options().toInt());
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
                result.timing.source_validation_us = result.inspection_us;
                metadata->error = result.error;
                result.parse_us += result.inspection_us;
            } else
                result.timing.inspection_us = result.inspection_us;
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
        result.timing.raster_us = result.render_us;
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

        struct profile_owner {
            consumer_handle handle;
            std::size_t point;
            bool charge {};
            bool shared {};
        };

        std::vector<profile_owner> profiles {};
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
                desired, [&entry](const auto& consumer) {
                    return std::ranges::any_of(
                        consumer.second, [&entry](const auto& request) {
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
                               consumer.second, [&](const auto& request) {
                                   return request.operation == operation
                                       && request.resource() == id;
                               }
                           );
                       }
                   )
                && std::ranges::none_of(desired, [&](const auto& consumer) {
                       return operation == job_operation::inspect_element
                           && std::ranges::any_of(
                                  consumer.second, [&](const auto& request) {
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

    void reclaim_costs() {
        std::erase_if(costs, [this](const auto& entry) {
            const auto& [operation, id] = entry.first;
            const auto found = sources.find(id.source_id);
            const auto source
                = found == sources.end() ? nullptr : found->second.lock();
            if (operation == job_operation::prepare_source)
                return !source;
            if (operation == job_operation::rasterize && images.contains(id))
                return false;
            if (source && operation != job_operation::rasterize) {
                const auto metadata = source->metadata.load();
                if (metadata
                    && (operation == job_operation::enumerate_elements
                            ? metadata->catalog_ready
                            : metadata->elements.contains(
                                  QString::fromStdString(id.element_id)
                              )))
                    return false;
            }
            if (std::ranges::any_of(running, [&](const auto& item) {
                    return item.second.job.operation == operation
                        && item.second.job.resource == id;
                }))
                return false;
            if (std::ranges::any_of(desired, [&](const auto& consumer) {
                    return std::ranges::any_of(
                        consumer.second, [&](const auto& request) {
                            return operation == job_operation::rasterize
                                ? request.resource() == id
                                : operation == job_operation::inspect_element
                                    && request.source.content_id()
                                        == id.source_id
                                    && request.element_id.toStdString()
                                        == id.element_id;
                        }
                    );
                }))
                return false;
            return std::ranges::none_of(inspections, [&](const auto& consumer) {
                return std::ranges::any_of(
                    consumer.second, [&](const auto& request) {
                        return request.operation == operation
                            && request.resource() == id;
                    }
                );
            });
        });
    }

    void report_failure(
        consumer_handle handle, const resource_id& id, const QString& element,
        const QString& reason
    ) {
        if (reported_failures[handle].insert(id).second)
            failures[handle].push_back(
                { revisions.at(handle), element, reason }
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
    std::map<inspection_key, operation_cost_record> costs;
    std::map<consumer_handle, QPointer<source_profile>> profiles;
    std::size_t active_profiles {};
};

class source_profile::implementation {
public:
    implementation(source_handle input, profile_plan plan, std::int64_t now)
        : budget(plan.limits, now)
        , source(std::move(input))
        , started_us(now) {
        result.source_id = source.content_id();
        for (auto& target : plan.targets)
            result.points.push_back({ std::move(target) });
    }

    profiling_budget budget;
    source_handle source;
    QPointer<image_consumer> consumer;
    profile_result result;
    std::size_t point {};
    std::int64_t started_us {};
    std::optional<std::int64_t> settled_us;
    QTimer deadline_timer;
    bool notification_queued {};
    bool finished_notified {};
};

source_profile::source_profile(
    image_service* service, source_handle source, profile_plan plan,
    QObject* owner
)
    : QObject(owner)
    , implementation_(
          std::make_unique<implementation>(
              std::move(source), std::move(plan), service->now_us()
          )
      )
    , service_(service) {
    implementation_->deadline_timer.setParent(this);
    implementation_->deadline_timer.setSingleShot(true);
    implementation_->deadline_timer.setTimerType(Qt::PreciseTimer);
    connect(
        &implementation_->deadline_timer, &QTimer::timeout, service,
        [service] { service->schedule_pump(); }
    );
}

source_profile::~source_profile() {
    if (service_)
        service_->retire_profile(handle_);
}

void source_profile::cancel() {
    require_owner(this);
    if (service_) {
        require_owner(service_);
        service_->stop_profile(this, profile_state::canceled);
    }
}

profile_result source_profile::result() const {
    require_owner(this);
    auto result = implementation_->result;
    const auto& state = *implementation_;
    result.charged_worker_us = state.budget.worker_us();
    result.shared_worker_us = state.budget.shared_worker_us();
    result.unknown_worker_operations = state.budget.unknown_operations();
    result.settled = result.state != profile_state::running
        && result.in_flight_operations == 0;
    const auto end = state.settled_us.value_or(
        service_ ? service_->now_us() : state.started_us
    );
    result.elapsed_us = end - state.started_us;
    if (result.state == profile_state::running && state.consumer
        && state.point < result.points.size()) {
        auto& point = result.points[state.point];
        if (point.state == profile_point_state::pending)
            point.waiting = state.consumer->status_for(
                image_request { state.source,
                                point.target.element_id,
                                point.target.physical_size,
                                false,
                                0,
                                {},
                                point.target.viewport }
            );
    }
    return result;
}

void source_profile::schedule_notification() {
    if (implementation_->notification_queued
        || implementation_->finished_notified)
        return;
    implementation_->notification_queued = true;
    QTimer::singleShot(0, this, &source_profile::notify);
}

void source_profile::notify() {
    implementation_->notification_queued = false;
    if (implementation_->finished_notified)
        return;
    QPointer<source_profile> alive(this);
    Q_EMIT progress_changed();
    if (!alive)
        return;
    const auto& result = implementation_->result;
    if (result.state != profile_state::running
        && result.in_flight_operations == 0
        && !implementation_->finished_notified) {
        implementation_->finished_notified = true;
        Q_EMIT finished();
    }
}

image_service::image_service(QObject* parent, scheduler_limits limits)
    : QObject(parent)
    , implementation_(std::make_unique<implementation>(limits)) { }

image_service::~image_service() {
    for (const auto& [handle, profile] : implementation_->profiles) {
        static_cast<void>(handle);
        if (profile)
            stop_profile(profile, profile_state::service_retired);
    }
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
    for (const auto& [handle, profile] : implementation_->profiles) {
        static_cast<void>(handle);
        if (!profile)
            continue;
        auto& state = *profile->implementation_;
        if (state.result.in_flight_operations == 0)
            continue;
        for (std::size_t index = 0; index < state.result.in_flight_operations;
             ++index)
            state.budget.observe({}, true);
        state.result.in_flight_operations = 0;
        state.settled_us = implementation_->now_us();
        profile->schedule_notification();
    }
}

source_handle image_service::register_source(
    const QByteArray& bytes, const QString& identity, preparation_intent intent
) {
    require_owner(this);
    return register_source(source_content(bytes), identity, intent);
}

source_handle image_service::register_source(
    const source_content& prepared, const QString& identity,
    preparation_intent intent
) {
    require_owner(this);
    if (!prepared.is_valid())
        throw std::invalid_argument(
            "source requires prepared immutable content"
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
            snapshot->explicit_preparation = snapshot->explicit_preparation
                || intent == preparation_intent::required;
            data.policy.prepare_source(
                content, prepared.byte_size(), data.now_us(), intent
            );
            track_profile_owners();
            schedule_pump();
            return source_handle(snapshot);
        }
    }
    auto snapshot = std::make_shared<source_snapshot>();
    snapshot->bytes = prepared.data_->bytes;
    snapshot->content_id = content;
    snapshot->explicit_preparation = intent == preparation_intent::required;
    data.sources[content] = snapshot;
    if (!identity.isEmpty())
        data.identities.insert(identity, content);
    data.policy.prepare_source(
        content, static_cast<std::uint64_t>(snapshot->bytes.size()),
        data.now_us(), intent
    );
    schedule_pump();
    return source_handle(std::move(snapshot));
}

source_profile* image_service::start_profile(
    source_handle source, profile_plan plan, QObject* owner
) {
    require_owner(this);
    const auto found = implementation_->sources.find(source.content_id());
    if (!owner || owner->thread() != thread() || !source.is_valid()
        || found == implementation_->sources.end()
        || found->second.lock() != source.snapshot_)
        throw std::invalid_argument(
            "profiling requires a local source and same-thread owner"
        );
    if (plan.targets.empty())
        throw std::invalid_argument(
            "profiling requires explicit representative targets"
        );
    for (auto target = plan.targets.begin(); target != plan.targets.end();
         ++target) {
        static_cast<void>(normalized_size(
            target->physical_size.width(), target->physical_size.height(), 1
        ));
        const auto& viewport = target->viewport;
        if (!viewport.isNull()
            && (viewport.isEmpty() || !std::isfinite(viewport.x())
                || !std::isfinite(viewport.y())
                || !std::isfinite(viewport.width())
                || !std::isfinite(viewport.height())))
            throw std::invalid_argument("invalid profiling viewport");
        if (std::find(plan.targets.begin(), target, *target) != target)
            throw std::invalid_argument("duplicate profiling target");
    }
    // Validate all limits before creating any scheduler consumer.
    static_cast<void>(profiling_budget(plan.limits, implementation_->now_us()));
    auto profile = std::unique_ptr<source_profile>(
        new source_profile(this, std::move(source), std::move(plan), owner)
    );
    auto* consumer = create_consumer(profile.get());
    profile->handle_ = consumer->handle_;
    profile->implementation_->consumer = consumer;
    connect(
        consumer, &image_consumer::images_changed, profile.get(),
        [this, value = profile.get()] {
            value->schedule_notification();
            schedule_pump();
        }
    );
    implementation_->profiles.emplace(profile->handle_, profile.get());
    ++implementation_->active_profiles;
    profile->schedule_notification();
    schedule_pump();
    return profile.release();
}

void image_service::stop_profile(
    source_profile* profile, profile_state reason
) {
    auto& state = *profile->implementation_;
    if (state.result.state != profile_state::running)
        return;
    state.result.state = reason;
    --implementation_->active_profiles;
    state.result.admission_closed_after_us
        = implementation_->now_us() - state.started_us;
    if (state.point < state.result.points.size()
        && state.result.points[state.point].state
            == profile_point_state::pending) {
        auto& point = state.result.points[state.point];
        if (state.consumer)
            point.waiting = state.consumer->status_for(
                image_request { state.source,
                                point.target.element_id,
                                point.target.physical_size,
                                false,
                                0,
                                {},
                                point.target.viewport }
            );
        point.state = profile_point_state::incomplete;
    }
    state.deadline_timer.stop();
    delete state.consumer.data();
    state.source = {};
    if (state.result.in_flight_operations == 0)
        state.settled_us = implementation_->now_us();
    profile->schedule_notification();
    schedule_pump();
}

void image_service::retire_profile(consumer_handle handle) {
    require_owner(this);
    const auto entry = implementation_->profiles.find(handle);
    if (entry == implementation_->profiles.end())
        return;
    if (entry->second)
        stop_profile(entry->second, profile_state::canceled);
    implementation_->profiles.erase(entry);
}

void image_service::update_profiles() {
    auto& data = *implementation_;
    if (data.active_profiles == 0)
        return;
    for (const auto& [handle, profile] : data.profiles) {
        static_cast<void>(handle);
        if (!profile
            || profile->implementation_->result.state != profile_state::running)
            continue;
        auto& state = *profile->implementation_;
        const auto capture_preparation = [&] {
            if (!state.result.preparation)
                if (const auto cost = operation_cost_for(
                        job_operation::prepare_source,
                        { state.result.source_id, {}, {} }
                    )) {
                    state.result.preparation = cost;
                    state.result.preparation_reused = true;
                }
        };
        capture_preparation();
        while (state.point < state.result.points.size()) {
            auto& point = state.result.points[state.point];
            const image_request requested { state.source,
                                            point.target.element_id,
                                            point.target.physical_size,
                                            false,
                                            0,
                                            {},
                                            point.target.viewport };
            if (!point.inspection)
                if (const auto cost = operation_cost_for(
                        job_operation::inspect_element,
                        { state.result.source_id,
                          point.target.element_id.toStdString(),
                          {} }
                    )) {
                    point.inspection = cost;
                    point.inspection_reused = true;
                }
            if (point.state == profile_point_state::unattempted
                || point.state == profile_point_state::pending) {
                if (const auto image = image_for(requested); !image.isNull()) {
                    point.actual_size = image.size();
                    point.state = profile_point_state::reused;
                    point.raster_reused = true;
                    if (const auto cost = operation_cost_for(
                            job_operation::rasterize, requested.resource()
                        );
                        cost
                        && cost->latest.outcome == operation_outcome::accepted
                        && cost->latest.job.size
                            == pixel_size { image.width(), image.height() })
                        point.raster = cost;
                } else if (!state.source.error().isEmpty()) {
                    point.state = profile_point_state::failed;
                    point.error = state.source.error();
                } else if (
                    state.source.is_inspected(point.target.element_id)
                    && !state.source.contains(point.target.element_id)
                ) {
                    point.state = profile_point_state::missing;
                    point.error = QStringLiteral("unknown SVG element");
                } else if (point.state == profile_point_state::pending) {
                    point.waiting = state.consumer->status_for(requested);
                    if (point.waiting.state == image_state::failed
                        || point.waiting.state == image_state::missing) {
                        point.state
                            = point.waiting.state == image_state::missing
                            ? profile_point_state::missing
                            : profile_point_state::failed;
                        point.error = point.waiting.reason;
                    }
                }
            }
            if (point.state != profile_point_state::unattempted
                && point.state != profile_point_state::pending) {
                ++state.point;
                profile->schedule_notification();
                continue;
            }
            // A completed observation is accounted before a later operation
            // can be admitted. Existing in-flight dependencies are not
            // preempted.
            if (state.budget.stop_at(data.now_us()) != profiling_stop::none
                || state.result.in_flight_operations != 0)
                break;
            if (point.state == profile_point_state::unattempted) {
                try {
                    state.consumer->replace_desired({ requested }, {}, false);
                    point.state = profile_point_state::pending;
                    track_profile_owners();
                    profile->schedule_notification();
                } catch (const std::invalid_argument& error) {
                    point.state = profile_point_state::failed;
                    point.error = QString::fromUtf8(error.what());
                    continue;
                }
            }
            break;
        }
        if (state.point == state.result.points.size())
            stop_profile(profile, profile_state::complete);
    }
}

void image_service::expire_profiles(std::int64_t now_us) {
    if (implementation_->active_profiles == 0)
        return;
    for (const auto& [handle, profile] : implementation_->profiles) {
        static_cast<void>(handle);
        if (!profile
            || profile->implementation_->result.state != profile_state::running)
            continue;
        const auto& state = *profile->implementation_;
        switch (state.budget.stop_at(now_us)) {
        case profiling_stop::admission_window:
            stop_profile(profile, profile_state::admission_window_exhausted);
            break;
        case profiling_stop::worker_budget:
            stop_profile(profile, profile_state::worker_budget_exhausted);
            break;
        case profiling_stop::unknown_worker_cost:
            stop_profile(profile, profile_state::unknown_worker_cost);
            break;
        case profiling_stop::none:
            if (const auto deadline = state.budget.deadline_us()) {
                // Round up to Qt's millisecond timer, and recheck the actual
                // monotonic timestamp before every policy dispatch.
                const auto remaining = *deadline - now_us;
                const auto milliseconds
                    = remaining / 1000 + (remaining % 1000 != 0 ? 1 : 0);
                const auto delay = static_cast<int>(std::min<std::int64_t>(
                    milliseconds, std::numeric_limits<int>::max()
                ));
                profile->implementation_->deadline_timer.start(delay);
            }
            break;
        }
    }
}

void image_service::track_profile_owners(
    std::optional<render_job_id> admitted
) {
    auto& data = *implementation_;
    if (data.active_profiles == 0)
        return;
    for (auto& [id, running] : data.running) {
        const auto& job = running.job;
        const auto matches = [&job](const auto& request) {
            if (request.source.content_id() != job.resource.source_id)
                return false;
            if (job.operation == job_operation::prepare_source)
                return true;
            if (job.operation == job_operation::inspect_element)
                return request.element_id.toStdString()
                    == job.resource.element_id;
            if constexpr (
                std::is_same_v<std::decay_t<decltype(request)>, image_request>
            )
                return job.operation == job_operation::rasterize
                    && request.resource() == job.resource
                    && satisfies(
                           job.size,
                           { request.physical_size.width(),
                             request.physical_size.height() }
                    );
            return false;
        };
        bool ordinary = false;
        if (job.operation == job_operation::prepare_source)
            if (const auto source
                = data.sources.at(job.resource.source_id).lock())
                ordinary = source->explicit_preparation;
        for (const auto& [handle, desired] : data.desired)
            if (!data.profiles.contains(handle)
                && (std::ranges::any_of(desired, matches)
                    || std::ranges::any_of(
                        data.inspections.at(handle), matches
                    )))
                ordinary = true;
        for (const auto& [handle, profile] : data.profiles) {
            if (!profile)
                continue;
            auto& state = *profile->implementation_;
            if (state.result.state != profile_state::running || !state.consumer
                || state.point == state.result.points.size()
                || state.result.points[state.point].state
                    != profile_point_state::pending)
                continue;
            const auto& desired = data.desired.at(handle);
            if (!std::ranges::any_of(desired, matches))
                continue;
            const auto existing = std::ranges::find_if(
                running.profiles,
                [handle](const auto& owner) { return owner.handle == handle; }
            );
            if (existing == running.profiles.end()) {
                running.profiles.push_back(
                    { handle, state.point, admitted && *admitted == id, false }
                );
                ++state.result.in_flight_operations;
                profile->schedule_notification();
            }
        }
        if (ordinary || running.profiles.size() > 1)
            for (auto& owner : running.profiles)
                owner.shared = true;
    }
}

void image_service::observe_profile_job(
    render_job_id job, const operation_cost_record& cost, bool accepted
) {
    auto& data = *implementation_;
    for (const auto& owner : data.running.at(job).profiles) {
        const auto found = data.profiles.find(owner.handle);
        if (found == data.profiles.end() || !found->second)
            continue;
        auto* profile = found->second.data();
        auto& state = *profile->implementation_;
        --state.result.in_flight_operations;
        if (owner.charge)
            state.budget.observe(cost.latest, owner.shared);
        if (cost.latest.job.operation == job_operation::prepare_source) {
            state.result.preparation = cost;
            state.result.preparation_reused = !owner.charge;
        } else {
            auto& point = state.result.points.at(owner.point);
            if (cost.latest.job.operation == job_operation::inspect_element) {
                point.inspection = cost;
                point.inspection_reused = !owner.charge;
            } else if (cost.latest.job.operation == job_operation::rasterize) {
                point.raster = cost;
                point.raster_reused = !owner.charge;
                if (accepted && state.result.state == profile_state::running) {
                    point.state = owner.charge ? profile_point_state::rendered
                                               : profile_point_state::reused;
                    point.actual_size = { cost.latest.job.size.width,
                                          cost.latest.job.size.height };
                }
            }
        }
        if (state.result.state != profile_state::running
            && state.result.in_flight_operations == 0)
            state.settled_us = data.now_us();
        profile->schedule_notification();
    }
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
             && request.operation != job_operation::enumerate_elements
             && request.operation != job_operation::prepare_source)
            || (request.operation != job_operation::inspect_element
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
            implementation_->failed_inspections.erase(
                { request.operation, request.resource() }
            );
        implementation_->reported_failures.erase(handle);
    }
    ++implementation_->revisions.at(handle);
    implementation_->failures.erase(handle);
    implementation_->desired.at(handle) = std::move(desired);
    implementation_->inspections.at(handle) = std::move(inspections);
    update_consumer(handle, retry_failed);
    implementation_->reclaim_failures();
    track_profile_owners();
    schedule_pump();
}

void image_service::update_consumer(consumer_handle handle, bool retry_failed) {
    auto& state = *implementation_;
    std::vector<image_demand> normalized;
    std::vector<inspection_demand> inspections;
    using obligation_access = rasterflow::detail::scheduler_access;
    std::vector<obligation_access::intent> obligations;
    const auto inspect
        = [&inspections,
           &obligations](const metadata_request& request, bool root = true) {
              if (request.source.error().isEmpty() && !inspected(request)) {
                  if (root && request.required)
                      obligations.push_back(
                          { { request.resource(), request.operation, {} },
                            request.operation }
                      );
                  inspections.push_back(
                      { request.resource(), request.operation, request.required,
                        request.priority, request.deadline_us,
                        request.expected_use_us }
                  );
              }
          };
    const auto image_obligation =
        [&obligations](const image_request& request, job_operation dependency) {
            if (request.required)
                obligations.push_back(
                    { { request.resource(),
                        job_operation::rasterize,
                        { request.physical_size.width(),
                          request.physical_size.height() } },
                      dependency }
                );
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
            inspect(geometry, false);
            if (const auto failed = state.failed_inspections.find(
                    { geometry.operation, geometry.resource() }
                );
                failed != state.failed_inspections.end())
                fail(request, failed->second);
            else
                image_obligation(request, job_operation::inspect_element);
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
        image_obligation(request, job_operation::rasterize);
        normalized.push_back(
            { request.resource(),
              { request.physical_size.width(), request.physical_size.height() },
              bounds.height() / bounds.width(),
              request.required,
              request.priority,
              request.deadline_us,
              request.expected_use_us }
        );
    }
    obligation_access::replace_obligations(
        state.policy, handle, std::move(obligations)
    );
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
        found->second, [&request, &resource](const auto& item) {
            return item.resource() == resource
                && item.physical_size == request.physical_size;
        }
    );
    return accepted == found->second.end() ? nullptr : &*accepted;
}

cached_image_result image_service::cached_image_for(
    consumer_handle handle, const image_request& request,
    std::optional<QSize> minimum_size
) const {
    cached_image_result result;
    result.resource = request.resource();
    result.requested_size
        = { request.physical_size.width(), request.physical_size.height() };
    if (minimum_size) {
        if (minimum_size->width() <= 0 || minimum_size->height() <= 0)
            throw std::invalid_argument(
                "minimum physical size must be positive"
            );
        result.minimum_size
            = pixel_size { minimum_size->width(), minimum_size->height() };
    }
    if (!current_request(handle, request))
        return result;
    const auto& data = *implementation_;
    result.revision = data.revisions.at(handle);
    const auto found = data.images.find(result.resource);
    if (found == data.images.end() || !data.policy.ready_size(result.resource))
        return result;
    result.actual_size
        = pixel_size { found->second.width(), found->second.height() };
    if (result.minimum_size
        && !satisfies(*result.actual_size, *result.minimum_size))
        return result;
    if (satisfies(*result.actual_size, result.requested_size))
        result.state = cached_image_state::target_ready;
    else if (result.minimum_size)
        result.state = cached_image_state::usable_fallback;
    else
        return result;
    result.image = found->second;
    return result;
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
                : QStringLiteral(
                      "speculative rasterization is waiting for "
                      "resident memory capacity"
                  )
        };
    return { image_state::pending, admission_constraint::none, {} };
}

request_work image_service::remaining_for(
    consumer_handle handle, const image_request& requested
) const {
    const auto* current = current_request(handle, requested);
    request_work result { requested.resource(),
                          { requested.physical_size.width(),
                            requested.physical_size.height() } };
    result.status = status_for(handle, requested);
    if (!current)
        return result;
    const auto& data = *implementation_;
    result.revision = data.revisions.at(handle);
    const resource_id source { current->source.content_id(), {}, {} };
    const resource_id element { source.source_id,
                                current->element_id.toStdString(),
                                {} };
    const auto canceled = data.policy.canceled_jobs();
    const bool no_worker_capacity = data.policy.observations().running_jobs
        >= static_cast<std::size_t>(data.pool.maxThreadCount());
    const auto blocked = [](work_wait reason) {
        return operation_work { work_state::blocked, reason,
                                admission_constraint::none,
                                work_state::unknown };
    };
    const auto work = [&](job_operation operation, const resource_id& id) {
        auto stage = operation_work { work_state::pending, work_wait::unknown,
                                      admission_constraint::none,
                                      work_state::unknown };
        for (const auto& [job_id, running] : data.running) {
            const auto& job = running.job;
            if (job.operation != operation || job.resource != id)
                continue;
            if (running.canceled->load()
                || std::ranges::find(canceled, job_id) != canceled.end())
                return blocked(work_wait::cancellation_acknowledgement);
            if (operation == job_operation::rasterize
                && !satisfies(job.size, result.requested_size))
                return blocked(work_wait::preceding_raster);
            stage.state = work_state::in_flight;
            stage.in_flight = job;
            if (operation == job_operation::rasterize)
                stage.actual_size = job.size;
            // Admission is observable; Qt worker start/load/delivery phase is
            // not. A QFuture's "started" flag is not a worker-start clock.
            return stage;
        }
        stage.constraint = data.policy.constraint_for(id, operation);
        if (stage.constraint != admission_constraint::none) {
            stage.state = work_state::blocked;
            stage.wait = work_wait::resource_capacity;
        } else if (no_worker_capacity)
            stage = blocked(work_wait::worker_capacity);
        return stage;
    };
    const auto& input = current->source;
    if (!input.error().isEmpty()) {
        result.preparation.state = work_state::failed;
        result.inspection.state = work_state::unavailable;
        result.raster.state = work_state::unavailable;
        return result;
    }
    const bool prepared = input.is_ready();
    const bool inspected_element = input.is_inspected(current->element_id);
    result.preparation = prepared ? operation_work { work_state::complete }
                                  : work(job_operation::prepare_source, source);
    if (!prepared)
        result.inspection = blocked(work_wait::source_preparation);
    else if (inspected_element)
        result.inspection.state = work_state::complete;
    else if (
        metadata_status({ input, current->element_id }).state
        == image_state::failed
    )
        result.inspection.state = work_state::failed;
    else
        result.inspection = work(job_operation::inspect_element, element);
    if (const auto image = image_for(*current); !image.isNull()) {
        result.raster.state = work_state::satisfied_from_cache;
        result.raster.actual_size
            = pixel_size { image.width(), image.height() };
    } else if (
        result.status.state == image_state::missing
        || result.inspection.state == work_state::failed
    )
        result.raster.state = work_state::unavailable;
    else if (result.status.state == image_state::failed)
        result.raster.state = work_state::failed;
    else if (!prepared)
        result.raster = blocked(work_wait::source_preparation);
    else if (!inspected_element)
        result.raster = blocked(work_wait::element_inspection);
    else
        result.raster = work(job_operation::rasterize, current->resource());
    const auto attach = [&](operation_work& stage, job_operation operation,
                            const resource_id& id) {
        if (stage.state == work_state::not_needed
            || stage.state == work_state::failed
            || stage.state == work_state::unavailable
            || (operation == job_operation::rasterize && !stage.actual_size))
            return;
        const auto found = data.costs.find({ operation, id });
        if (found == data.costs.end())
            return;
        const auto& cost = found->second.latest;
        if (cost.outcome != operation_outcome::accepted
            || cost.job.operation != operation || cost.job.resource != id
            || cost.job.size != stage.actual_size.value_or(pixel_size {})
            || cost.renderer_configuration != renderer_configuration
            || cost.context == renderer_context::not_observed
            || !cost.renderer_options
            || ((*cost.renderer_options
                 & static_cast<std::uint64_t>(QtSvg::DisableAnimations))
                == 0)
            || !elapsed_for(cost).worker_elapsed_us)
            return;
        stage.observation = conditional_cost_observation { cost };
    };
    attach(result.preparation, job_operation::prepare_source, source);
    attach(result.inspection, job_operation::inspect_element, element);
    attach(result.raster, job_operation::rasterize, current->resource());
    return result;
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
    return {
        image_state::withdrawn, admission_constraint::none,
        QStringLiteral("metadata request is not current for this consumer")
    };
}

image_status
image_service::metadata_status(const metadata_request& request) const {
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
    if (const auto failed = implementation_->failed_inspections.find(
            { request.operation, request.resource() }
        );
        failed != implementation_->failed_inspections.end())
        return { image_state::failed, admission_constraint::none,
                 failed->second };
    const auto constraint = implementation_->policy.constraint_for(
        request.resource(), request.operation
    );
    if (constraint != admission_constraint::none)
        return { image_state::resource_constrained, constraint,
                 request.source.is_ready()
                     ? QStringLiteral(
                           "metadata inspection is waiting for "
                           "in-flight memory capacity"
                       )
                     : QStringLiteral(
                           "source preparation is waiting for "
                           "in-flight memory capacity"
                       ) };
    return { request.source.is_ready() ? image_state::inspecting_metadata
                                       : image_state::preparing_source,
             admission_constraint::none,
             {} };
}

bool image_service::is_pending(
    consumer_handle handle, bool required_only
) const {
    require_owner(this);
    const auto found = implementation_->desired.find(handle);
    if (found == implementation_->desired.end()) {
        return false;
    }
    const bool images_pending = std::ranges::any_of(
        found->second, [this, handle, required_only](const auto& request) {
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
    update_profiles();
    data.reclaim_sources();
    data.reclaim_failures();
    const auto admission_now = data.now_us();
    expire_profiles(admission_now);
    for (const auto id : data.policy.canceled_jobs()) {
        if (const auto job = data.running.find(id); job != data.running.end()) {
            job->second.canceled->store(true);
        }
    }
    for (const auto& job : data.policy.dispatch(admission_now)) {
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
        track_profile_owners(job.id);
        data.metrics.queue_wait_us += static_cast<std::uint64_t>(
            std::max<std::int64_t>(0, data.now_us() - job.queued_at_us)
        );
        connect(
            watcher, &QFutureWatcher<rendered_image>::finished, this,
            [this, watcher, job, source] {
                const auto received_us = implementation_->now_us();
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
                watcher->disconnect(this);
                watcher->deleteLater();
                if (job.operation == job_operation::prepare_source) {
                    if (!was_canceled) {
                        source->metadata.store(result.metadata);
                        state.source_notifications[source->content_id]
                            = result.error;
                    }
                    state.metrics.metadata_parse_us
                        += static_cast<std::uint64_t>(result.parse_us);
                } else if (
                    job.operation != job_operation::rasterize && accepted
                    && result.metadata
                ) {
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
                result.timing.owner_received_us = received_us;
                result.timing.owner_completed_us = state.now_us();
                observe_cost(
                    state.costs[{ job.operation, job.resource }],
                    { job, renderer_configuration, result.context,
                      was_canceled   ? operation_outcome::canceled
                          : accepted ? operation_outcome::accepted
                                     : operation_outcome::failed,
                      result.timing, result.renderer_options }
                );
                observe_profile_job(
                    job.id, state.costs.at({ job.operation, job.resource }),
                    accepted
                );
                state.running.erase(job.id);
                ++state.metrics.observed_operations;
                if (was_canceled)
                    ++state.metrics.canceled_operations;
                if (result.context == renderer_context::hit)
                    ++state.metrics.renderer_context_hits;
                else if (result.context == renderer_context::miss)
                    ++state.metrics.renderer_context_misses;
                schedule_pump();
            }
        );
        const auto submitted_us = data.now_us();
        watcher->setFuture(
            QtConcurrent::run(
                &data.pool,
                [source, job, canceled, clock = data.clock, submitted_us] {
                    const auto started_us = clock.nsecsElapsed() / 1000;
                    rendered_image result;
                    try {
                        result = render(source, job, canceled);
                    } catch (const std::exception& error) {
                        result.error = QString::fromUtf8(error.what());
                    }
                    result.timing.submitted_us = submitted_us;
                    result.timing.worker_started_us = started_us;
                    result.timing.worker_finished_us
                        = clock.nsecsElapsed() / 1000;
                    return result;
                }
            )
        );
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
    data.reclaim_costs();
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
    result.operation_cost_records = implementation_->costs.size();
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

std::optional<operation_cost_record> image_service::operation_cost_for(
    job_operation operation, const resource_id& resource
) const {
    require_owner(this);
    const auto& costs = implementation_->costs;
    const auto found = costs.find({ operation, resource });
    return found == costs.end() ? std::nullopt : std::optional(found->second);
}

std::vector<operation_cost_record> image_service::operation_costs() const {
    require_owner(this);
    std::vector<operation_cost_record> result;
    result.reserve(implementation_->costs.size());
    for (const auto& [id, cost] : implementation_->costs) {
        static_cast<void>(id);
        result.push_back(cost);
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
    implementation_->pool.setMaxThreadCount(
        static_cast<int>(limits.maximum_jobs)
    );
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

cached_image_result image_consumer::cached_image_for(
    const image_request& request, std::optional<QSize> minimum_size
) const {
    require_owner(this);
    if (service_)
        return service_->cached_image_for(handle_, request, minimum_size);
    // The retired-service result retains selection inputs, never shared pixels
    // or an authority to use a request from a previous service lifetime.
    if (minimum_size
        && (minimum_size->width() <= 0 || minimum_size->height() <= 0))
        throw std::invalid_argument("minimum physical size must be positive");
    cached_image_result result;
    result.resource = request.resource();
    result.requested_size
        = { request.physical_size.width(), request.physical_size.height() };
    if (minimum_size)
        result.minimum_size
            = pixel_size { minimum_size->width(), minimum_size->height() };
    return result;
}

image_status image_consumer::status_for(const image_request& request) const {
    return service_
        ? service_->status_for(handle_, request)
        : image_status { image_state::withdrawn, admission_constraint::none,
                         QStringLiteral("image service has retired") };
}

request_work image_consumer::remaining_for(const image_request& request) const {
    require_owner(this);
    if (service_)
        return service_->remaining_for(handle_, request);
    request_work result { request.resource(),
                          { request.physical_size.width(),
                            request.physical_size.height() } };
    result.status.reason = QStringLiteral("image service has retired");
    return result;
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

namespace rasterflow::detail {
std::vector<scheduler_access::obligation>
image_service_access::obligations(const qt::image_service& service) {
    qt::require_owner(&service);
    return scheduler_access::obligations(service.implementation_->policy);
}
}
