#include "rasterflow/scheduler.hpp"

#include <algorithm>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace rasterflow {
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

void scheduler::set_limits(scheduler_limits limits, std::int64_t now_us) {
    validate(limits);
    limits_ = limits;
    clear_constraints();
    reconcile(now_us);
}
}
