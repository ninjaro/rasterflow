#pragma once

#include "image_service_render.hpp"
#include "image_source_internal.hpp"
#include "rasterflow/qt/image_service.hpp"

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QHash>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <map>
#include <set>

namespace rasterflow::qt {
namespace service_detail {
    bool inspected(const metadata_request& request);
    bool pending(const image_status& status);
    /// Enforce the QObject's owning-thread contract before accessing service
    /// state.
    void require_owner(const QObject* owner);
} // namespace service_detail

using namespace service_detail;

class image_service::implementation {
public:
    using inspection_key = std::pair<job_operation, resource_id>;

    struct running_job {
        render_job job;
        std::shared_ptr<std::atomic_bool> canceled;
        QFutureWatcher<rendered_image>* watcher {};

        struct profile_owner {
            consumer_handle handle {};
            std::size_t point {};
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

    explicit implementation(scheduler_limits limits);

    [[nodiscard]] std::int64_t now_us() const {
        return clock.nsecsElapsed() / 1000;
    }

    /// Retire expired snapshots and the aliases that would resolve to them.
    void reclaim_sources();
    /// Keep a failure only while a consumer still requests that resource.
    void reclaim_failures();
    /// Retain metadata needed by live requests and cached images.
    void reclaim_metadata();
    /// Drop cost observations once the resource and its work have retired.
    void reclaim_costs();

    void report_failure(
        consumer_handle handle, const resource_id& id, const QString& element,
        const QString& reason
    );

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

} // namespace rasterflow::qt
