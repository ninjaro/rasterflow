#include "rasterflow/scheduler.hpp"
#include "rasterflow/detail/obligations.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace rasterflow {
pixel_size normalized_size(
    double width, double height, double height_width_ratio, double headroom
) {
    if (!std::isfinite(width) || !std::isfinite(height)
        || !std::isfinite(height_width_ratio) || !std::isfinite(headroom)
        || width <= 0 || height <= 0 || height_width_ratio <= 0
        || headroom <= 1) {
        throw std::invalid_argument("invalid physical raster geometry");
    }
    const double normalized_width
        = std::max(width, height / height_width_ratio);
    const double normalized_height = normalized_width * height_width_ratio;
    const double target_width = std::ceil(headroom * normalized_width);
    const double target_height = std::ceil(headroom * normalized_height);
    constexpr double maximum = std::numeric_limits<int>::max();
    if (target_width > maximum || target_height > maximum
        || target_width <= width || target_height <= height) {
        throw std::overflow_error(
            "physical raster geometry exceeds integer pixels"
        );
    }
    return { static_cast<int>(target_width), static_cast<int>(target_height) };
}

bool satisfies(pixel_size raster, pixel_size requested) {
    return requested.width > 0 && requested.height > 0
        && raster.width > requested.width && raster.height > requested.height;
}

std::uint64_t pixel_bytes(pixel_size size) {
    if (size.width <= 0 || size.height <= 0) {
        return 0;
    }
    // int dimensions cannot overflow uint64_t at four bytes per pixel.
    return static_cast<std::uint64_t>(size.width)
        * static_cast<std::uint64_t>(size.height) * 4;
}

namespace {
    void validate(const scheduler_limits& limits) {
        if (limits.maximum_jobs == 0)
            throw std::invalid_argument("maximum_jobs must be positive");
        if (limits.required_bypass_bound == 0U)
            throw std::invalid_argument(
                "required_bypass_bound must be positive"
            );
    }
}

scheduler::scheduler(scheduler_limits limits)
    : limits_(limits) {
    validate(limits_);
}

consumer_handle scheduler::create_consumer() {
    const auto handle = next_consumer_++;
    consumers_.emplace(handle, std::vector<image_demand> {});
    inspections_.emplace(handle, std::vector<inspection_demand> {});
    return handle;
}

void scheduler::prepare_source(
    std::string source_id, std::uint64_t working_bytes, std::int64_t now_us,
    preparation_intent intent
) {
    if (source_id.empty()) {
        throw std::invalid_argument("missing source identity");
    }
    const auto [entry, inserted] = sources_.try_emplace(std::move(source_id));
    auto& source = entry->second;
    if (!inserted && source.working_bytes != working_bytes)
        throw std::invalid_argument(
            "source identity reused for different storage"
        );
    source.working_bytes = working_bytes;
    source.registration_required = source.registration_required
        || intent == preparation_intent::required;
    clear_constraints();
    reconcile(now_us);
}

void scheduler::forget_source(const std::string& source_id) {
    const auto source = sources_.find(source_id);
    if (source != sources_.end() && !source->second.running) {
        sources_.erase(source);
        reconcile_obligations();
    }
}

void scheduler::replace_desired(
    consumer_handle consumer, std::vector<image_demand> desired,
    std::int64_t now_us, bool retry_failed
) {
    if (!consumers_.contains(consumer)) {
        throw std::invalid_argument("unknown consumer");
    }
    // Validate the whole replacement before changing live demand.
    std::map<resource_id, double> ratios;
    for (const auto& item : desired) {
        if (item.resource.source_id.empty()) {
            throw std::invalid_argument("missing immutable source identity");
        }
        static_cast<void>(normalized_size(
            item.physical_size.width, item.physical_size.height,
            item.height_width_ratio
        ));
        const auto [ratio, inserted]
            = ratios.emplace(item.resource, item.height_width_ratio);
        if (!inserted && ratio->second != item.height_width_ratio) {
            throw std::invalid_argument("inconsistent resource aspect ratio");
        }
        for (const auto& old : demand_for(item.resource)) {
            if (old.height_width_ratio != item.height_width_ratio) {
                throw std::invalid_argument(
                    "inconsistent resource aspect ratio"
                );
            }
        }
    }
    clear_constraints();
    for (const auto& item : desired) {
        auto& state = resources_[item.resource];
        if (retry_failed)
            state.failed = false;
        state.touched_us = now_us;
    }
    consumers_.at(consumer) = std::move(desired);
    reconcile(now_us);
}

void scheduler::replace_inspections(
    consumer_handle consumer, std::vector<inspection_demand> desired,
    std::int64_t now_us, bool retry_failed
) {
    if (!consumers_.contains(consumer))
        throw std::invalid_argument("unknown consumer");
    for (const auto& item : desired) {
        if (item.resource.source_id.empty()
            || !item.resource.render_options.empty()
            || (item.operation != job_operation::inspect_element
                && item.operation != job_operation::enumerate_elements
                && item.operation != job_operation::prepare_source)
            || (item.operation != job_operation::inspect_element
                && !item.resource.element_id.empty()))
            throw std::invalid_argument("invalid metadata inspection");
        if (item.operation == job_operation::prepare_source
            && !sources_.contains(item.resource.source_id))
            throw std::invalid_argument(
                "readiness requires a registered source"
            );
    }
    clear_constraints();
    for (const auto& item : desired) {
        if (item.operation == job_operation::prepare_source)
            continue;
        auto& state = inspection_states_[{ item.operation, item.resource }];
        if (retry_failed)
            state.failed = false;
    }
    inspections_.at(consumer) = std::move(desired);
    reconcile(now_us);
}

void scheduler::retire_consumer(consumer_handle consumer, std::int64_t now_us) {
    consumers_.erase(consumer);
    inspections_.erase(consumer);
    obligation_intents_.erase(consumer);
    clear_constraints();
    reconcile(now_us);
}

std::vector<image_demand> scheduler::demand_for(const resource_id& id) const {
    std::vector<image_demand> result;
    for (const auto& [consumer, desired] : consumers_) {
        static_cast<void>(consumer);
        for (const auto& item : desired) {
            if (item.resource == id) {
                result.push_back(item);
            }
        }
    }
    return result;
}

std::vector<inspection_demand>
scheduler::inspections_for(const inspection_key& key) const {
    std::vector<inspection_demand> result;
    for (const auto& [consumer, desired] : inspections_) {
        static_cast<void>(consumer);
        for (const auto& item : desired)
            if (item.operation == key.first && item.resource == key.second)
                result.push_back(item);
    }
    return result;
}

std::vector<inspection_demand>
scheduler::preparation_for(const std::string& source_id) const {
    std::vector<inspection_demand> result;
    if (sources_.at(source_id).registration_required)
        result.push_back(
            { { source_id, {}, {} }, job_operation::prepare_source }
        );
    for (const auto& [consumer, desired] : consumers_) {
        static_cast<void>(consumer);
        for (const auto& item : desired)
            if (item.resource.source_id == source_id)
                result.push_back(
                    { { source_id, {}, {} },
                      job_operation::prepare_source,
                      item.required,
                      item.priority,
                      item.deadline_us,
                      item.expected_use_us }
                );
    }
    for (const auto& [consumer, desired] : inspections_) {
        static_cast<void>(consumer);
        for (const auto& item : desired)
            if (item.resource.source_id == source_id)
                result.push_back(item);
    }
    return result;
}

pixel_size scheduler::target_for(const std::vector<image_demand>& demand) {
    pixel_size result;
    for (const auto& item : demand) {
        const auto target = normalized_size(
            item.physical_size.width, item.physical_size.height,
            item.height_width_ratio
        );
        result.width = std::max(result.width, target.width);
        result.height = std::max(result.height, target.height);
    }
    return result;
}

void scheduler::reconcile(std::int64_t now_us) {
    for (auto& [id, source] : sources_) {
        if (source.finished)
            continue;
        if (preparation_for(id).empty()) {
            if (source.running)
                source.cancel_requested = true;
            source.queued_us = 0;
        } else if (
            !source.running && !source.finished && source.queued_us == 0
        ) {
            source.queued_us = now_us;
        }
    }
    for (auto& [id, state] : resources_) {
        const auto demand = demand_for(id);
        if (demand.empty()) {
            if (state.running) {
                state.cancel_requested = true;
            }
            state.queued_us = 0;
        } else if (!state.running && !state.failed) {
            const bool usable
                = state.ready
                && std::ranges::all_of(demand, [&state](const auto& item) {
                       return satisfies(*state.ready, item.physical_size);
                   });
            // Request replacement before crossing the strict quality floor.
            const auto target = target_for(demand);
            const bool near_floor = state.ready
                && (static_cast<double>(target.width)
                        > state.ready->width * 1.12
                    || static_cast<double>(target.height)
                        > state.ready->height * 1.12);
            const bool oversized = state.ready
                && state.ready->width > target.width * 1.5
                && state.ready->height > target.height * 1.5;
            if ((!usable || near_floor || oversized) && state.queued_us == 0) {
                state.queued_us = now_us;
            } else if (usable && !near_floor && !oversized) {
                state.queued_us = 0;
            }
        }
        const auto source = sources_.find(id.source_id);
        if (state.queued_us == 0
            || (source != sources_.end()
                && (!source->second.finished || source->second.failed)))
            state.dependency_ready_us.reset();
        else if (!state.dependency_ready_us)
            state.dependency_ready_us = now_us;
    }
    for (auto& [key, state] : inspection_states_) {
        if (inspections_for(key).empty()) {
            state.cancel_requested = state.running.has_value();
            state.queued_us = 0;
        } else if (
            !state.running && !state.finished && !state.failed
            && state.queued_us == 0
        ) {
            state.queued_us = now_us;
        }
        const auto source = sources_.find(key.second.source_id);
        if (state.queued_us == 0
            || (source != sources_.end()
                && (!source->second.finished || source->second.failed)))
            state.dependency_ready_us.reset();
        else if (!state.dependency_ready_us)
            state.dependency_ready_us = now_us;
    }
    trim();
    reclaim_unused_resources();
    reconcile_obligations();
}

std::vector<render_job> scheduler::dispatch(std::int64_t now_us) {
    reconcile(now_us);
    clear_constraints();
    // A limit change can make existing counts reach the bound.
    static_cast<void>(protect_obligations());

    constexpr auto unprotected = std::numeric_limits<std::uint64_t>::max();

    struct candidate {
        resource_id id;
        bool background {};
        int priority {};
        std::int64_t latest_start {};
        std::size_t fan_out {};
        std::int64_t queued_us {};
        job_operation operation { job_operation::rasterize };
        pixel_size target {};
        std::int64_t expected_start {
            std::numeric_limits<std::int64_t>::max()
        };
        // Oldest protected owner of this frontier, inherited through the
        // preparation/inspection/raster chain. Unprotected sorts last.
        std::uint64_t protection { unprotected };
    };

    std::vector<candidate> candidates;
    const bool resident_pressure
        = observations().resident_bytes > limits_.resident_bytes;
    for (const auto& [id, state] : resources_) {
        if (state.running || state.failed) {
            continue;
        }
        const auto source = sources_.find(id.source_id);
        if (source != sources_.end()
            && (!source->second.finished || source->second.failed))
            continue;
        const auto demand = demand_for(id);
        if (demand.empty()) {
            continue;
        }
        const auto needs_work = [&state](
                                    const std::vector<image_demand>& items,
                                    bool include_downsize
                                ) {
            const auto target = target_for(items);
            return !state.ready
                || !std::ranges::all_of(
                    items,
                    [&state](const auto& item) {
                        return satisfies(*state.ready, item.physical_size);
                    }
                )
                || target.width > state.ready->width * 1.12
                || target.height > state.ready->height * 1.12
                || (include_downsize && state.ready->width > target.width * 1.5
                    && state.ready->height > target.height * 1.5);
        };
        std::vector<image_demand> required;
        for (const auto& item : demand)
            if (item.required)
                required.push_back(item);
        const bool reduce_speculative_size = resident_pressure && state.ready
            && !required.empty()
            && pixel_bytes(target_for(required)) < state.bytes;
        if (!needs_work(demand, true) && !reduce_speculative_size)
            continue;
        const bool required_first
            = !required.empty() && needs_work(required, false);
        // A large speculative size must not delay first useful pixels. Once
        // required sizes are satisfied, speculative growth and downsizing are
        // background work. Neither borrows the priority of a satisfied required
        // consumer. Under residency pressure, keep the required size rather
        // than allowing speculative growth to pin a larger shared master.
        const auto& work
            = required_first || reduce_speculative_size ? required : demand;
        candidate next { id,
                         !required_first,
                         std::numeric_limits<int>::min(),
                         std::numeric_limits<std::int64_t>::max(),
                         work.size(),
                         state.queued_us == 0 ? now_us : state.queued_us,
                         job_operation::rasterize,
                         target_for(work) };
        const auto adjusted_start = [&state](std::int64_t time) {
            const auto minimum = std::numeric_limits<std::int64_t>::min();
            return time < minimum + state.estimated_us
                ? minimum
                : time - state.estimated_us;
        };
        for (const auto& item : work) {
            next.priority = std::max(next.priority, item.priority);
            if (item.deadline_us)
                next.latest_start = std::min(
                    next.latest_start, adjusted_start(*item.deadline_us)
                );
            if (item.expected_use_us)
                next.expected_start = std::min(
                    next.expected_start, adjusted_start(*item.expected_use_us)
                );
        }
        candidates.push_back(std::move(next));
    }
    // Preparation inherits only the live owners in its effective work class.
    // Speculation cannot lend urgency to a shared required dependency.
    for (const auto& [id, source] : sources_) {
        if (source.finished || source.running)
            continue;
        auto wanted = preparation_for(id);
        if (wanted.empty())
            continue;
        const bool required = std::ranges::any_of(wanted, [](const auto& item) {
            return item.required;
        });
        std::erase_if(wanted, [required](const auto& item) {
            return required && !item.required;
        });
        candidate next { { id, {}, {} },
                         !required,
                         std::numeric_limits<int>::min(),
                         std::numeric_limits<std::int64_t>::max(),
                         wanted.size(),
                         source.queued_us,
                         job_operation::prepare_source };
        // Preparation has no calibrated completion predictor yet. Propagate
        // absolute hints without subtracting an invented duration.
        for (const auto& item : wanted) {
            next.priority = std::max(next.priority, item.priority);
            if (item.deadline_us)
                next.latest_start
                    = std::min(next.latest_start, *item.deadline_us);
            if (item.expected_use_us)
                next.expected_start
                    = std::min(next.expected_start, *item.expected_use_us);
        }
        candidates.push_back(std::move(next));
    }
    for (const auto& [key, state] : inspection_states_) {
        if (state.running || state.finished || state.failed)
            continue;
        const auto& [operation, id] = key;
        const auto source = sources_.find(id.source_id);
        if (source == sources_.end() || !source->second.finished
            || source->second.failed)
            continue;
        const auto wanted = inspections_for(key);
        if (wanted.empty())
            continue;
        candidate next { id,
                         true,
                         std::numeric_limits<int>::min(),
                         std::numeric_limits<std::int64_t>::max(),
                         wanted.size(),
                         state.queued_us,
                         operation };
        const auto adjusted_start = [&state](std::int64_t time) {
            const auto minimum = std::numeric_limits<std::int64_t>::min();
            return time < minimum + state.estimated_us
                ? minimum
                : time - state.estimated_us;
        };
        for (const auto& item : wanted) {
            next.background = next.background && !item.required;
            next.priority = std::max(next.priority, item.priority);
            if (item.deadline_us)
                next.latest_start = std::min(
                    next.latest_start, adjusted_start(*item.deadline_us)
                );
            if (item.expected_use_us)
                next.expected_start = std::min(
                    next.expected_start, adjusted_start(*item.expected_use_us)
                );
        }
        candidates.push_back(std::move(next));
    }
    if (limits_.required_bypass_bound) {
        std::map<std::pair<job_operation, resource_id>, std::uint64_t>
            protected_frontiers;
        for (const auto& [key, obligation] : obligations_) {
            static_cast<void>(key);
            if (!obligation.protection || !obligation.frontier)
                continue;
            const auto [entry, inserted] = protected_frontiers.try_emplace(
                { *obligation.frontier, obligation.dependency },
                *obligation.protection
            );
            if (!inserted)
                entry->second = std::min(entry->second, *obligation.protection);
        }
        if (!protected_frontiers.empty())
            for (auto& next : candidates)
                if (const auto found
                    = protected_frontiers.find({ next.operation, next.id });
                    found != protected_frontiers.end())
                    next.protection = found->second;
    }
    std::ranges::sort(candidates, [](const auto& left, const auto& right) {
        return std::tuple(
                   left.protection, left.background,
                   -static_cast<std::int64_t>(left.priority), left.latest_start,
                   left.expected_start, left.queued_us,
                   std::numeric_limits<std::size_t>::max() - left.fan_out,
                   left.id, left.operation
               )
            < std::tuple(
                   right.protection, right.background,
                   -static_cast<std::int64_t>(right.priority),
                   right.latest_start, right.expected_start, right.queued_us,
                   std::numeric_limits<std::size_t>::max() - right.fan_out,
                   right.id, right.operation
            );
    });
    auto observed = observations();
    // Only current required candidates are accounting frontiers. Keep ones
    // blocked by occupied capacity; exclude operations that cannot fit alone.
    // Required pixels have a soft resident budget, not another hard limit.
    // Candidates stay immutable below. Borrow their IDs so accounting lookups
    // do not allocate/copy source strings for each live obligation.
    using accounting_key = std::pair<job_operation, const resource_id*>;
    const auto compare
        = [](const accounting_key& left, const accounting_key& right) {
              return std::tie(left.first, *left.second)
                  < std::tie(right.first, *right.second);
          };
    std::map<accounting_key, std::uint64_t, decltype(compare)> waiting(compare);
    if (!obligations_.empty() && observed.running_jobs < limits_.maximum_jobs) {
        for (const auto& next : candidates) {
            if (next.background)
                continue;
            if (next.operation == job_operation::inspect_element) {
                const auto catalog = inspection_states_.find(
                    { job_operation::enumerate_elements,
                      { next.id.source_id, {}, {} } }
                );
                // Catalogue discovery supplies the source's element geometry.
                // A running shared catalogue is already serving this frontier.
                if (catalog != inspection_states_.end()
                    && catalog->second.running
                    && !catalog->second.cancel_requested)
                    continue;
            }
            const auto bytes = next.operation == job_operation::rasterize
                ? pixel_bytes(next.target)
                : sources_.at(next.id.source_id).working_bytes;
            if (bytes <= limits_.in_flight_bytes)
                waiting.emplace(
                    accounting_key { next.operation, &next.id }, bytes
                );
        }
    }
    // A promotion during admission takes effect immediately. The newly
    // protected work could not co-admit, so it drains capacity at once.
    bool promoted = false;
    const auto account = [&](const render_job& admitted, bool required) {
        // One shared admission advances all owners of this frontier. Remove
        // it before counting so already admitted work never accrues bypasses.
        waiting.erase({ admitted.operation, &admitted.resource });
        if (admitted.operation == job_operation::enumerate_elements)
            std::erase_if(waiting, [&](const auto& item) {
                return item.first.first == job_operation::inspect_element
                    && item.first.second->source_id
                    == admitted.resource.source_id;
            });
        if (waiting.empty())
            return;
        for (auto& [key, obligation] : obligations_) {
            static_cast<void>(key);
            if (!obligation.frontier)
                continue;
            const auto other = waiting.find(
                { *obligation.frontier, &obligation.dependency }
            );
            if (other != waiting.end()
                && (observed.running_jobs >= limits_.maximum_jobs
                    || observed.in_flight_bytes
                        > limits_.in_flight_bytes - other->second))
                obligation.record_interference(required);
        }
        promoted = protect_obligations() || promoted;
    };
    // A protected candidate that fits alone but not beside running work drains
    // capacity: every later candidate would postpone it, so admit nothing more.
    // An operation that cannot fit alone gains no reservation.
    const auto drains = [this](const candidate& next, std::uint64_t bytes) {
        return next.protection != unprotected
            && bytes <= limits_.in_flight_bytes;
    };
    std::vector<render_job> result;
    for (const auto& next : candidates) {
        if (observed.running_jobs >= limits_.maximum_jobs || promoted) {
            break;
        }
        if (next.operation == job_operation::prepare_source) {
            auto& source = sources_.at(next.id.source_id);
            if (source.working_bytes > limits_.in_flight_bytes
                || observed.in_flight_bytes
                    > limits_.in_flight_bytes - source.working_bytes) {
                source.blocked = admission_constraint::in_flight_budget;
                if (drains(next, source.working_bytes))
                    break;
                continue;
            }
            render_job job { next_job_++,
                             next.id,
                             {},
                             source.queued_us,
                             source.working_bytes,
                             job_operation::prepare_source };
            job.dependency_ready_us = source.queued_us;
            job.admitted_at_us = now_us;
            source.running = job;
            ++observed.running_jobs;
            observed.in_flight_bytes += source.working_bytes;
            account(job, !next.background);
            result.push_back(std::move(job));
            continue;
        }
        if (next.operation != job_operation::rasterize) {
            auto& state = inspection_states_.at({ next.operation, next.id });
            const auto source = sources_.find(next.id.source_id);
            const auto bytes
                = source == sources_.end() ? 0 : source->second.working_bytes;
            if (bytes > limits_.in_flight_bytes
                || observed.in_flight_bytes > limits_.in_flight_bytes - bytes) {
                state.blocked = admission_constraint::in_flight_budget;
                if (drains(next, bytes))
                    break;
                continue;
            }
            render_job job { next_job_++,    next.id, {},
                             next.queued_us, bytes,   next.operation };
            job.dependency_ready_us = state.dependency_ready_us;
            job.admitted_at_us = now_us;
            state.running = job;
            state.cancel_requested = false;
            observed.in_flight_bytes += bytes;
            ++observed.running_jobs;
            account(job, !next.background);
            result.push_back(std::move(job));
            continue;
        }
        auto& state = resources_.at(next.id);
        const auto target = next.target;
        const auto bytes = pixel_bytes(target);
        // Budgets are admission limits, not claims about RSS or external
        // holders.
        if (bytes > limits_.in_flight_bytes
            || observed.in_flight_bytes > limits_.in_flight_bytes - bytes) {
            state.blocked = admission_constraint::in_flight_budget;
            if (drains(next, bytes))
                break;
            continue;
        }
        if (next.background && bytes > state.bytes) {
            // Reserve eventual backend residency across concurrent jobs. A
            // speculative upgrade cannot borrow the protection of a smaller
            // required master, and never evicts other current speculation to
            // repeatedly render and evict the same over-budget working set.
            auto projected = observed.resident_bytes;
            for (const auto& [id, resource] : resources_) {
                static_cast<void>(id);
                if (!resource.running
                    || resource.running->reserved_bytes <= resource.bytes)
                    continue;
                const auto growth
                    = resource.running->reserved_bytes - resource.bytes;
                projected += std::min(
                    growth,
                    std::numeric_limits<std::uint64_t>::max() - projected
                );
            }
            const auto growth = bytes - state.bytes;
            if (growth > limits_.resident_bytes) {
                state.blocked = admission_constraint::resident_budget;
                continue;
            }
            const auto fits
                = [&] { return projected <= limits_.resident_bytes - growth; };
            // Unused cache is reusable, not pinned. Reclaim it only when a new
            // request needs that room; retain current speculative pixels until
            // pressure or required work actually displaces them.
            while (!fits()) {
                auto victim = resources_.end();
                for (auto entry = resources_.begin(); entry != resources_.end();
                     ++entry) {
                    if (!entry->second.ready || entry->second.running
                        || !demand_for(entry->first).empty())
                        continue;
                    if (victim == resources_.end()
                        || entry->second.touched_us < victim->second.touched_us)
                        victim = entry;
                }
                if (victim == resources_.end())
                    break;
                projected -= victim->second.bytes;
                observed.resident_bytes -= victim->second.bytes;
                victim->second.bytes = 0;
                victim->second.ready.reset();
                evictions_.push_back(victim->first);
            }
            if (!fits()) {
                state.blocked = admission_constraint::resident_budget;
                continue;
            }
        }
        render_job job { next_job_++, next.id, target, next.queued_us, bytes };
        job.dependency_ready_us = state.dependency_ready_us;
        job.admitted_at_us = now_us;
        state.running = job;
        state.cancel_requested = false;
        observed.in_flight_bytes += bytes;
        ++observed.running_jobs;
        account(job, !next.background);
        result.push_back(std::move(job));
    }
    reclaim_unused_resources();
    return result;
}

std::vector<render_job_id> scheduler::canceled_jobs() const {
    std::vector<render_job_id> result;
    for (const auto& [id, state] : resources_) {
        static_cast<void>(id);
        if (state.running && state.cancel_requested) {
            result.push_back(state.running->id);
        }
    }
    for (const auto& [id, state] : sources_) {
        static_cast<void>(id);
        if (state.running && state.cancel_requested)
            result.push_back(state.running->id);
    }
    for (const auto& [key, state] : inspection_states_) {
        static_cast<void>(key);
        if (state.running && state.cancel_requested)
            result.push_back(state.running->id);
    }
    return result;
}

bool scheduler::complete(
    render_job_id job, bool success, std::uint64_t actual_bytes,
    std::int64_t now_us, std::int64_t render_us
) {
    for (auto& [id, source] : sources_) {
        static_cast<void>(id);
        if (source.running && source.running->id == job) {
            ++acknowledged_;
            const bool canceled = source.cancel_requested;
            const bool accepted = success && !canceled;
            source.running.reset();
            source.finished = !canceled;
            source.failed = !success && !canceled;
            source.cancel_requested = false;
            source.queued_us = 0;
            if (accepted) {
                for (auto& [resource, state] : resources_)
                    if (resource.source_id == id && state.queued_us != 0
                        && !state.dependency_ready_us)
                        state.dependency_ready_us = now_us;
                for (auto& [key, state] : inspection_states_)
                    if (key.second.source_id == id && state.queued_us != 0
                        && !state.dependency_ready_us)
                        state.dependency_ready_us = now_us;
                ++completed_sources_;
            } else if (!canceled) {
                ++failed_;
            }
            clear_constraints();
            reconcile(now_us);
            return accepted;
        }
    }
    for (auto& [key, state] : inspection_states_) {
        static_cast<void>(key);
        if (!state.running || state.running->id != job)
            continue;
        ++acknowledged_;
        const bool accepted = success && !state.cancel_requested;
        state.finished = accepted;
        state.failed = !success && !state.cancel_requested;
        state.estimated_us = std::max<std::int64_t>(1, render_us);
        if (accepted)
            ++completed_inspections_;
        else if (state.failed)
            ++failed_;
        state.running.reset();
        state.cancel_requested = false;
        state.queued_us = 0;
        state.dependency_ready_us.reset();
        clear_constraints();
        reconcile(now_us);
        return accepted;
    }
    for (auto& [id, state] : resources_) {
        static_cast<void>(id);
        if (!state.running || state.running->id != job) {
            continue;
        }
        ++acknowledged_;
        const bool accepted = success && !state.cancel_requested;
        if (accepted) {
            state.ready = state.running->size;
            state.bytes = actual_bytes;
            state.touched_us = now_us;
            state.estimated_us = std::max<std::int64_t>(1, render_us);
            ++completed_;
        } else if (!state.cancel_requested) {
            state.failed = true;
            ++failed_;
        }
        state.running.reset();
        state.cancel_requested = false;
        state.queued_us = 0;
        state.dependency_ready_us.reset();
        clear_constraints();
        reconcile(now_us);
        return accepted;
    }
    return false;
}

std::optional<pixel_size> scheduler::ready_size(const resource_id& id) const {
    const auto entry = resources_.find(id);
    return entry == resources_.end() ? std::nullopt : entry->second.ready;
}

admission_constraint scheduler::constraint_for(
    const resource_id& id, job_operation operation
) const {
    if (const auto source = sources_.find(id.source_id);
        source != sources_.end() && !source->second.finished)
        return source->second.blocked;
    if (operation != job_operation::rasterize) {
        const auto found = inspection_states_.find({ operation, id });
        return found == inspection_states_.end() ? admission_constraint::none
                                                 : found->second.blocked;
    }
    const auto resource = resources_.find(id);
    return resource == resources_.end() ? admission_constraint::none
                                        : resource->second.blocked;
}

void scheduler::clear_constraints() {
    for (auto& [id, resource] : resources_) {
        static_cast<void>(id);
        resource.blocked = admission_constraint::none;
    }
    for (auto& [id, source] : sources_) {
        static_cast<void>(id);
        source.blocked = admission_constraint::none;
    }
    for (auto& [key, state] : inspection_states_) {
        static_cast<void>(key);
        state.blocked = admission_constraint::none;
    }
}

void scheduler::reclaim_unused_resources() {
    std::erase_if(resources_, [this](const auto& entry) {
        return !entry.second.ready && !entry.second.running
            && demand_for(entry.first).empty();
    });
    std::erase_if(inspection_states_, [this](const auto& entry) {
        return !entry.second.running && inspections_for(entry.first).empty();
    });
}

void scheduler::trim() {
    auto bytes = observations().resident_bytes;
    while (bytes > limits_.resident_bytes) {
        auto victim = resources_.end();
        bool victim_speculative = false;
        for (auto entry = resources_.begin(); entry != resources_.end();
             ++entry) {
            const auto demand = demand_for(entry->first);
            if (!entry->second.ready
                || std::ranges::any_of(demand, [](const auto& item) {
                       return item.required;
                   })) {
                continue;
            }
            const bool speculative = !demand.empty();
            if (victim == resources_.end()
                || std::tuple(speculative, entry->second.touched_us)
                    < std::tuple(
                        victim_speculative, victim->second.touched_us
                    )) {
                victim = entry;
                victim_speculative = speculative;
            }
        }
        if (victim == resources_.end()) {
            break; // Active displays are protected; residency is a soft budget.
        }
        bytes -= victim->second.bytes;
        victim->second.bytes = 0;
        victim->second.ready.reset();
        evictions_.push_back(victim->first);
    }
}

std::vector<resource_id> scheduler::take_evictions() {
    return std::exchange(evictions_, {});
}

scheduler_observations scheduler::observations() const {
    scheduler_observations result;
    result.consumers = consumers_.size();
    result.completed_jobs = completed_;
    result.failed_jobs = failed_;
    result.completed_source_jobs = completed_sources_;
    result.resource_records = resources_.size();
    result.source_records = sources_.size();
    result.inspection_records = inspection_states_.size();
    result.completed_inspection_jobs = completed_inspections_;
    for (const auto& [key, state] : inspection_states_) {
        static_cast<void>(key);
        if (state.running) {
            ++result.running_jobs;
            result.in_flight_bytes += state.running->reserved_bytes;
        }
    }
    for (const auto& [id, source] : sources_) {
        static_cast<void>(id);
        if (source.running) {
            ++result.running_jobs;
            result.in_flight_bytes += source.running->reserved_bytes;
        }
    }
    for (const auto& [id, state] : resources_) {
        static_cast<void>(id);
        if (state.ready) {
            ++result.resident_images;
            result.resident_bytes += state.bytes;
        }
        if (state.running) {
            ++result.running_jobs;
            result.in_flight_bytes += state.running->reserved_bytes;
        }
    }
    return result;
}

progress_evidence scheduler::progress() const {
    progress_evidence result;
    result.admitted_jobs = next_job_ - 1;
    result.acknowledged_jobs = acknowledged_;
    const auto observe = [&result](const auto& state) {
        if (!state.running)
            return;
        ++result.running_jobs;
        if (state.cancel_requested)
            ++result.cancellation_pending;
        if (!result.oldest_running_job
            || state.running->id < *result.oldest_running_job) {
            result.oldest_running_job = state.running->id;
            result.oldest_admitted_us = state.running->admitted_at_us;
        }
    };
    for (const auto& [id, state] : sources_) {
        static_cast<void>(id);
        observe(state);
    }
    for (const auto& [key, state] : inspection_states_) {
        static_cast<void>(key);
        observe(state);
    }
    for (const auto& [id, state] : resources_) {
        static_cast<void>(id);
        observe(state);
    }
    bool admissible = false;
    for (const auto& [key, obligation] : obligations_) {
        static_cast<void>(key);
        ++result.required_obligations;
        // An empty frontier is the adapter's metadata-to-image handoff.
        if (obligation.frontier
            && constraint_for(obligation.dependency, *obligation.frontier)
                != admission_constraint::none)
            ++result.admission_blocked;
        else
            admissible = true;
    }
    if (result.running_jobs != 0)
        result.expectation = progress_expectation::executor;
    else if (admissible)
        result.expectation = progress_expectation::owner;
    else if (result.required_obligations != 0)
        result.expectation = progress_expectation::admission;
    return result;
}

progress_step
progress_tracker::observe(const progress_evidence& current) noexcept {
    const auto expects = [](const progress_evidence& evidence) {
        return evidence.expectation == progress_expectation::executor
            || evidence.expectation == progress_expectation::owner;
    };
    progress_step step { expects(current) };
    if (!previous_) {
        step.began = step.expected;
    } else {
        const auto& before = *previous_;
        const bool was_expected = expects(before);
        step.began = step.expected && !was_expected;
        step.ended = !step.expected && was_expected;
        // Admission while nothing ran is owner progress. Otherwise only the
        // oldest outstanding job's acknowledgement changes its identity.
        step.advanced = was_expected
            && (before.oldest_running_job != current.oldest_running_job
                || (!before.oldest_running_job
                    && current.admitted_jobs != before.admitted_jobs));
    }
    previous_ = current;
    return step;
}

void progress_tracker::reset() noexcept { previous_.reset(); }

void scheduler::set_limits(scheduler_limits limits, std::int64_t now_us) {
    validate(limits);
    limits_ = limits;
    clear_constraints();
    reconcile(now_us);
}
}
