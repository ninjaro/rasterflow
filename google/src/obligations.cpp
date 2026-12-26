#include "rasterflow/detail/obligations.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace rasterflow {
void scheduler::required_obligation::record_interference(bool required) {
    auto& count = required ? required_bypasses : speculative_interference;
    if (count != std::numeric_limits<std::uint64_t>::max())
        ++count;
}

void scheduler::replace_obligations(
    consumer_handle consumer, std::vector<obligation_intent> desired
) {
    if (!consumers_.contains(consumer))
        throw std::invalid_argument("unknown obligation owner");
    for (const auto& item : desired) {
        const auto& target = item.target;
        if (target.resource.source_id.empty())
            throw std::invalid_argument("missing obligation source");
        if (target.operation == job_operation::rasterize) {
            static_cast<void>(normalized_size(
                target.physical_size.width, target.physical_size.height, 1.0
            ));
            if (item.dependency != job_operation::rasterize
                && item.dependency != job_operation::inspect_element)
                throw std::invalid_argument("invalid image dependency");
        } else if (
            target.physical_size != pixel_size {}
            || !target.resource.render_options.empty()
            || item.dependency != target.operation
            || (target.operation != job_operation::inspect_element
                && target.operation != job_operation::enumerate_elements
                && target.operation != job_operation::prepare_source)
            || (target.operation != job_operation::inspect_element
                && !target.resource.element_id.empty())
        ) {
            throw std::invalid_argument("invalid metadata obligation");
        }
    }
    obligation_intents_.insert_or_assign(consumer, std::move(desired));
    reconcile_obligations();
}

void scheduler::reconcile_obligations() {
    std::map<obligation_key, required_obligation> live;
    const auto include = [this, &live](
                             consumer_handle owner,
                             const obligation_intent& intent
                         ) {
        const auto& target = intent.target;
        const auto& id = target.resource;
        resource_id dependency = id;
        auto frontier = std::optional { intent.dependency };
        const auto source = sources_.find(id.source_id);
        if (source != sources_.end() && source->second.failed)
            return;
        if (target.operation == job_operation::rasterize) {
            const auto image = resources_.find(id);
            if (image != resources_.end()
                && ((image->second.ready
                     && satisfies(*image->second.ready, target.physical_size))
                    || image->second.failed))
                return;
        }
        if (intent.dependency != job_operation::rasterize) {
            dependency.render_options.clear();
            if (intent.dependency == job_operation::prepare_source) {
                if (source == sources_.end() || source->second.finished)
                    return;
            } else if (
                const auto metadata
                = inspection_states_.find({ intent.dependency, dependency });
                metadata != inspection_states_.end()
            ) {
                if (metadata->second.failed)
                    return;
                if (metadata->second.finished) {
                    if (target.operation != job_operation::rasterize)
                        return;
                    // Geometry is complete; the adapter has not supplied the
                    // normalized image demand yet. Do not revive inspection.
                    frontier.reset();
                }
            }
        }
        if (source != sources_.end() && !source->second.finished) {
            dependency = { id.source_id, {}, {} };
            frontier = job_operation::prepare_source;
        }
        const obligation_key key { owner, target };
        live.try_emplace(
            key, required_obligation { 0, owner, target, dependency, frontier }
        );
    };
    for (const auto& [source, state] : sources_)
        if (state.registration_required)
            include(
                0,
                { { { source, {}, {} }, job_operation::prepare_source, {} },
                  job_operation::prepare_source }
            );
    for (const auto& [owner, desired] : consumers_) {
        if (const auto explicit_intent = obligation_intents_.find(owner);
            explicit_intent != obligation_intents_.end()) {
            for (const auto& intent : explicit_intent->second)
                include(owner, intent);
            continue;
        }
        for (const auto& item : desired)
            if (item.required)
                include(
                    owner,
                    { { item.resource, job_operation::rasterize,
                        item.physical_size },
                      job_operation::rasterize }
                );
        for (const auto& item : inspections_.at(owner))
            if (item.required)
                include(
                    owner,
                    { { item.resource, item.operation, {} }, item.operation }
                );
    }
    // Stable owner/target keys survive stage/hint/size-coalescing changes.
    // New keys in one replacement receive tickets in canonical key order.
    for (auto& [key, value] : live) {
        if (const auto old = obligations_.find(key);
            old != obligations_.end()) {
            value.ticket = old->second.ticket;
            value.required_bypasses = old->second.required_bypasses;
            value.speculative_interference
                = old->second.speculative_interference;
            value.protection = old->second.protection;
        } else {
            if (next_ticket_ == std::numeric_limits<std::uint64_t>::max())
                throw std::overflow_error(
                    "required obligation ticket exhausted"
                );
            value.ticket = next_ticket_++;
        }
    }
    obligations_ = std::move(live);
}

bool scheduler::protect_obligations() {
    if (!limits_.required_bypass_bound)
        return false;
    const auto bound = *limits_.required_bypass_bound;
    std::vector<required_obligation*> promoted;
    for (auto& [key, value] : obligations_) {
        static_cast<void>(key);
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        const auto postponed = value.required_bypasses
            + std::min(value.speculative_interference,
                       maximum - value.required_bypasses);
        if (!value.protection && postponed >= bound)
            promoted.push_back(&value);
    }
    // Simultaneous promotions keep arrival order.
    std::ranges::sort(promoted, {}, &required_obligation::ticket);
    for (auto* value : promoted) {
        if (next_protection_ == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("required protection order exhausted");
        value->protection = next_protection_++;
    }
    return !promoted.empty();
}

void detail::scheduler_access::replace_obligations(
    scheduler& policy, consumer_handle owner, std::vector<intent> desired
) {
    policy.replace_obligations(owner, std::move(desired));
}

std::vector<detail::scheduler_access::obligation>
detail::scheduler_access::obligations(const scheduler& policy) {
    std::vector<obligation> result;
    result.reserve(policy.obligations_.size());
    for (const auto& [key, value] : policy.obligations_) {
        static_cast<void>(key);
        result.push_back(value);
    }
    return result;
}

std::size_t detail::scheduler_access::payload_bytes(const scheduler& policy) {
    std::size_t bytes {};
    const auto add = [&bytes](std::size_t size) {
        bytes
            += std::min(size, std::numeric_limits<std::size_t>::max() - bytes);
    };
    for (const auto& [key, value] : policy.obligations_) {
        static_cast<void>(key);
        add(sizeof(obligation));
        for (const auto* id : { &value.target.resource, &value.dependency }) {
            add(id->source_id.size());
            add(id->element_id.size());
            add(id->render_options.size());
        }
    }
    return bytes;
}
}
