#include "image_service_internal.hpp"
#include "rasterflow/qt/image_service.hpp"

#include <QThread>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace rasterflow::qt {
using namespace service_detail;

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

} // namespace rasterflow::qt
