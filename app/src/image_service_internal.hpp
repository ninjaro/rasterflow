#pragma once

#include "image_service_render.hpp"
#include "image_source_internal.hpp"
#include "rasterflow/qt/image_service.hpp"

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QHash>
#include <QSet>
#include <QThreadPool>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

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

} // namespace rasterflow::qt
