#include "rasterflow/qt/image_service.hpp"
#include "image_service_access.hpp"
#include "image_service_internal.hpp"

#include <QThread>
#include <QtConcurrent>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace rasterflow::qt {
namespace service_detail {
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

} // namespace service_detail

using namespace service_detail;

image_service::implementation::implementation(scheduler_limits limits)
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

void image_service::implementation::report_failure(
    consumer_handle handle, const resource_id& id, const QString& element,
    const QString& reason
) {
    if (reported_failures[handle].insert(id).second)
        failures[handle].push_back(
            { revisions.at(handle), element, reason }
        );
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

progress_evidence image_service::progress() const {
    require_owner(this);
    return implementation_->policy.progress();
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

} // namespace rasterflow::qt

namespace rasterflow::detail {
std::vector<scheduler_access::obligation>
image_service_access::obligations(const qt::image_service& service) {
    qt::service_detail::require_owner(&service);
    return scheduler_access::obligations(service.implementation_->policy);
}
}
