#include "rasterflow/scheduler.hpp"

#include <algorithm>
#include <limits>
#include <tuple>
#include <utility>

namespace rasterflow {
struct scheduler::candidate {
    static constexpr auto unprotected
        = std::numeric_limits<std::uint64_t>::max();
    resource_id id;
    bool background {};
    int priority {};
    std::int64_t latest_start {};
    std::size_t fan_out {};
    std::int64_t queued_us {};
    job_operation operation { job_operation::rasterize };
    pixel_size target {};
    std::int64_t expected_start { std::numeric_limits<std::int64_t>::max() };
    // Oldest protected owner of this frontier, inherited through the
    // preparation/inspection/raster chain. Unprotected sorts last.
    std::uint64_t protection { unprotected };

    void consider(const auto& item, std::int64_t estimate) {
        const auto start = [estimate](std::int64_t time) {
            const auto minimum = std::numeric_limits<std::int64_t>::min();
            return time < minimum + estimate ? minimum : time - estimate;
        };
        priority = std::max(priority, item.priority);
        if (item.deadline_us)
            latest_start = std::min(latest_start, start(*item.deadline_us));
        if (item.expected_use_us)
            expected_start
                = std::min(expected_start, start(*item.expected_use_us));
    }
};

std::vector<scheduler::candidate>
scheduler::ranked_jobs(std::int64_t now_us) const {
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
        for (const auto& item : work) {
            next.consider(item, state.estimated_us);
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
        for (const auto& item : wanted)
            next.consider(item, 0);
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
        for (const auto& item : wanted) {
            next.background = next.background && !item.required;
            next.consider(item, state.estimated_us);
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
    return candidates;
}

std::vector<render_job> scheduler::dispatch(std::int64_t now_us) {
    reconcile(now_us);
    clear_constraints();
    // A limit change can make existing counts reach the bound.
    static_cast<void>(protect_obligations());

    const auto candidates = ranked_jobs(now_us);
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
        return next.protection != candidate::unprotected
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
}
