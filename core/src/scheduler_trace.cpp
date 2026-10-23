#include "rasterflow/scheduler_trace.hpp"

#include <algorithm>
#include <deque>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace rasterflow::diagnostics {
namespace {
    std::size_t add_bytes(std::size_t left, std::size_t right) {
        return left
            + std::min(right, std::numeric_limits<std::size_t>::max() - left);
    }

    std::size_t resource_bytes(const resource_id& id) {
        return add_bytes(
            add_bytes(id.source_id.size(), id.element_id.size()),
            id.render_options.size()
        );
    }

    template <class Item>
    std::size_t vector_bytes(const std::vector<Item>& items) {
        std::size_t bytes {};
        for (const auto& item : items) {
            bytes = add_bytes(bytes, sizeof(Item));
            if constexpr (std::is_same_v<Item, resource_id>)
                bytes = add_bytes(bytes, resource_bytes(item));
            else if constexpr (
                std::is_same_v<Item, detail::scheduler_access::intent>
            )
                bytes = add_bytes(bytes, resource_bytes(item.target.resource));
            else if constexpr (!std::is_integral_v<Item>)
                bytes = add_bytes(bytes, resource_bytes(item.resource));
        }
        return bytes;
    }

#ifndef NDEBUG
    std::size_t result_bytes(std::nullptr_t) { return 0; }

    std::size_t result_bytes(bool) { return 0; }

    std::size_t result_bytes(consumer_handle) { return 0; }

    std::size_t result_bytes(admission_constraint) { return 0; }

    std::size_t result_bytes(std::string_view error) { return error.size(); }

    template <class Item>
    std::size_t result_bytes(const std::vector<Item>& items) {
        return vector_bytes(items);
    }

    void store_result(trace_output&, std::nullptr_t) { }

    void store_result(trace_output& output, bool accepted) {
        output.accepted = accepted;
    }

    void store_result(trace_output& output, consumer_handle consumer) {
        output.consumer = consumer;
    }

    void store_result(trace_output& output, admission_constraint constraint) {
        output.constraint = constraint;
    }

    void store_result(trace_output& output, std::string_view error) {
        output.error = error;
    }

    void
    store_result(trace_output& output, const std::vector<render_job>& jobs) {
        output.jobs = jobs;
    }

    void store_result(
        trace_output& output, const std::vector<resource_id>& evictions
    ) {
        output.evictions = evictions;
    }
#endif

    trace_output apply(scheduler& policy, const trace_input& input) {
        trace_output result;
        try {
            switch (input.operation) {
            case trace_operation::create_consumer:
                result.consumer = policy.create_consumer();
                break;
            case trace_operation::prepare_source:
                policy.prepare_source(
                    input.source_id, input.bytes, input.now_us, input.intent
                );
                break;
            case trace_operation::forget_source:
                policy.forget_source(input.source_id);
                break;
            case trace_operation::replace_desired:
                policy.replace_desired(
                    input.consumer, input.images, input.now_us,
                    input.retry_failed
                );
                break;
            case trace_operation::replace_inspections:
                policy.replace_inspections(
                    input.consumer, input.inspections, input.now_us,
                    input.retry_failed
                );
                break;
            case trace_operation::replace_obligations:
                detail::scheduler_access::replace_obligations(
                    policy, input.consumer, input.obligations
                );
                break;
            case trace_operation::retire_consumer:
                policy.retire_consumer(input.consumer, input.now_us);
                break;
            case trace_operation::dispatch:
                result.jobs = policy.dispatch(input.now_us);
                break;
            case trace_operation::complete:
                result.accepted = policy.complete(
                    input.job, input.success, input.bytes, input.now_us,
                    input.elapsed_us
                );
                break;
            case trace_operation::take_evictions:
                result.evictions = policy.take_evictions();
                break;
            case trace_operation::set_limits:
                policy.set_limits(input.limits, input.now_us);
                break;
            case trace_operation::constraint:
                result.constraint
                    = policy.constraint_for(input.resource, input.work);
                break;
            }
        } catch (const std::exception& error) {
            result.error = error.what();
        }
        result.state = policy.observations();
        result.canceled = policy.canceled_jobs();
        result.obligations = detail::scheduler_access::obligations(policy);
        return result;
    }
}

replay_result replay(const scheduler_trace& trace) {
    if (trace.dropped_events != 0)
        return { false, 0, 0, "incomplete capture: events were dropped" };
    try {
        scheduler policy(trace.initial_limits);
        std::size_t checked {};
        for (const auto& event : trace.events) {
            if (event.sequence != checked + 1)
                return { false, checked, event.sequence,
                         "incomplete capture: sequence gap" };
            if (apply(policy, event.input) != event.output)
                return { false, checked, event.sequence,
                         "scheduler output or state differs" };
            ++checked;
        }
        return { true, checked, 0, {} };
    } catch (const std::exception& error) {
        return { false, 0, 0, error.what() };
    }
}

class recording_scheduler::recording {
public:
#ifndef NDEBUG
    struct entry {
        trace_event event;
        std::size_t bytes {};
    };

    explicit recording(trace_limits capacity)
        : limits(capacity) { }

    template <class Factory>
    std::optional<entry> prepare(std::size_t bytes, Factory factory) noexcept {
        ++sequence;
        if (bytes <= limits.maximum_payload_bytes) {
            try {
                return entry { { sequence, factory(), {} }, bytes };
            } catch (...) {
                // Diagnostics must not replace an application operation.
            }
        }
        ++dropped;
        return std::nullopt;
    }

    template <class Result>
    void finish(
        std::optional<entry>& pending, const Result& result,
        const scheduler& policy
    ) noexcept {
        if (!pending)
            return;
        try {
            auto& next = *pending;
            next.event.output.state = policy.observations();
            const auto bound = next.event.output.state.running_jobs;
            auto bytes = add_bytes(next.bytes, result_bytes(result));
            bytes = add_bytes(
                bytes, detail::scheduler_access::payload_bytes(policy)
            );
            if (bytes > limits.maximum_payload_bytes) {
                ++dropped;
                return;
            }
            // Bound diagnostic copying before constructing a cancellation list.
            if (bound > limits.maximum_payload_bytes / sizeof(render_job_id)
                || add_bytes(bytes, bound * sizeof(render_job_id))
                    > limits.maximum_payload_bytes) {
                ++dropped;
                return;
            }
            store_result(next.event.output, result);
            next.event.output.canceled = policy.canceled_jobs();
            next.event.output.obligations
                = detail::scheduler_access::obligations(policy);
            bytes = add_bytes(bytes, vector_bytes(next.event.output.canceled));
            next.bytes = bytes;
            while (
                !entries.empty()
                && (entries.size() >= limits.maximum_events
                    || payload_bytes > limits.maximum_payload_bytes - bytes)) {
                payload_bytes -= entries.front().bytes;
                entries.pop_front();
                ++dropped;
            }
            entries.push_back(std::move(next));
            payload_bytes += bytes;
        } catch (...) {
            ++dropped;
        }
    }

    trace_limits limits;
    std::deque<entry> entries;
    std::size_t payload_bytes {};
    std::uint64_t sequence {};
    std::uint64_t dropped {};
#endif
};

recording_scheduler::recording_scheduler(scheduler_limits limits)
    : scheduler(limits)
    , initial_limits_(limits) { }

recording_scheduler::~recording_scheduler() = default;

void recording_scheduler::start_recording(trace_limits limits) {
    if (used_ || recording_)
        throw std::logic_error("recording requires a fresh scheduler");
    if (limits.maximum_events == 0 || limits.maximum_payload_bytes == 0)
        throw std::invalid_argument("recording limits must be positive");
#ifndef NDEBUG
    recording_ = std::make_unique<recording>(limits);
#else
    throw std::logic_error("scheduler recording requires a Debug build");
#endif
}

scheduler_trace recording_scheduler::finish_recording() {
    if (!recording_)
        throw std::logic_error(
            "no active scheduler recording; capture requires a Debug build"
        );
#ifndef NDEBUG
    scheduler_trace result {
        initial_limits_, {}, recording_->dropped, recording_->payload_bytes
    };
    result.events.reserve(recording_->entries.size());
    for (const auto& entry : recording_->entries)
        result.events.push_back(entry.event);
    recording_.reset();
    // Finishing even an empty capture cannot open an undocumented mid-session
    // restart with missing initialization.
    used_ = true;
    return result;
#else
    throw std::logic_error("scheduler recording requires a Debug build");
#endif
}

template <class Factory, class Action>
auto recording_scheduler::record(
    std::size_t bytes, Factory factory, Action action
) const {
    used_ = true;
#ifndef NDEBUG
    if (recording_) {
        auto pending = recording_->prepare(
            add_bytes(sizeof(trace_event), bytes), factory
        );
        try {
            if constexpr (std::is_void_v<decltype(action())>) {
                action();
                recording_->finish(pending, nullptr, *this);
                return;
            } else {
                auto result = action();
                recording_->finish(pending, result, *this);
                return result;
            }
        } catch (const std::exception& error) {
            recording_->finish(pending, std::string_view(error.what()), *this);
            throw;
        }
    }
#else
    static_cast<void>(bytes);
    static_cast<void>(factory);
#endif
    return action();
}

consumer_handle recording_scheduler::create_consumer() {
    return record(
        0, [] { return trace_input { trace_operation::create_consumer }; },
        [this] { return scheduler::create_consumer(); }
    );
}

void recording_scheduler::prepare_source(
    std::string source_id, std::uint64_t working_bytes, std::int64_t now_us,
    preparation_intent intent
) {
    record(
        source_id.size(),
        [&] {
            trace_input input { trace_operation::prepare_source };
            input.source_id = source_id;
            input.bytes = working_bytes;
            input.intent = intent;
            input.now_us = now_us;
            return input;
        },
        [&] {
            scheduler::prepare_source(
                std::move(source_id), working_bytes, now_us, intent
            );
        }
    );
}

void recording_scheduler::forget_source(const std::string& source_id) {
    record(
        source_id.size(),
        [&] {
            trace_input input { trace_operation::forget_source };
            input.source_id = source_id;
            return input;
        },
        [&] { scheduler::forget_source(source_id); }
    );
}

void recording_scheduler::replace_desired(
    consumer_handle consumer, std::vector<image_demand> desired,
    std::int64_t now_us, bool retry_failed
) {
    record(
        recording_ ? vector_bytes(desired) : 0,
        [&] {
            trace_input input { trace_operation::replace_desired };
            input.consumer = consumer;
            input.images = desired;
            input.now_us = now_us;
            input.retry_failed = retry_failed;
            return input;
        },
        [&] {
            scheduler::replace_desired(
                consumer, std::move(desired), now_us, retry_failed
            );
        }
    );
}

void recording_scheduler::replace_inspections(
    consumer_handle consumer, std::vector<inspection_demand> desired,
    std::int64_t now_us, bool retry_failed
) {
    record(
        recording_ ? vector_bytes(desired) : 0,
        [&] {
            trace_input input { trace_operation::replace_inspections };
            input.consumer = consumer;
            input.inspections = desired;
            input.now_us = now_us;
            input.retry_failed = retry_failed;
            return input;
        },
        [&] {
            scheduler::replace_inspections(
                consumer, std::move(desired), now_us, retry_failed
            );
        }
    );
}

void recording_scheduler::replace_obligations(
    consumer_handle consumer,
    std::vector<detail::scheduler_access::intent> desired
) {
    record(
        recording_ ? vector_bytes(desired) : 0,
        [&] {
            trace_input input { trace_operation::replace_obligations };
            input.consumer = consumer;
            input.obligations = desired;
            return input;
        },
        [&] {
            detail::scheduler_access::replace_obligations(
                static_cast<scheduler&>(*this), consumer, std::move(desired)
            );
        }
    );
}

void recording_scheduler::retire_consumer(
    consumer_handle consumer, std::int64_t now_us
) {
    record(
        0,
        [&] {
            trace_input input { trace_operation::retire_consumer };
            input.consumer = consumer;
            input.now_us = now_us;
            return input;
        },
        [&] { scheduler::retire_consumer(consumer, now_us); }
    );
}

std::vector<render_job> recording_scheduler::dispatch(std::int64_t now_us) {
    return record(
        0,
        [&] {
            trace_input input { trace_operation::dispatch };
            input.now_us = now_us;
            return input;
        },
        [&] { return scheduler::dispatch(now_us); }
    );
}

bool recording_scheduler::complete(
    render_job_id job, bool success, std::uint64_t actual_bytes,
    std::int64_t now_us, std::int64_t render_us
) {
    return record(
        0,
        [&] {
            trace_input input { trace_operation::complete };
            input.job = job;
            input.success = success;
            input.bytes = actual_bytes;
            input.now_us = now_us;
            input.elapsed_us = render_us;
            return input;
        },
        [&] {
            return scheduler::complete(
                job, success, actual_bytes, now_us, render_us
            );
        }
    );
}

std::vector<resource_id> recording_scheduler::take_evictions() {
    return record(
        0, [] { return trace_input { trace_operation::take_evictions }; },
        [this] { return scheduler::take_evictions(); }
    );
}

void recording_scheduler::set_limits(
    scheduler_limits limits, std::int64_t now_us
) {
    record(
        0,
        [&] {
            trace_input input { trace_operation::set_limits };
            input.limits = limits;
            input.now_us = now_us;
            return input;
        },
        [&] { scheduler::set_limits(limits, now_us); }
    );
}

admission_constraint recording_scheduler::constraint_for(
    const resource_id& id, job_operation operation
) const {
    return record(
        recording_ ? resource_bytes(id) : 0,
        [&] {
            trace_input input { trace_operation::constraint };
            input.resource = id;
            input.work = operation;
            return input;
        },
        [&] { return scheduler::constraint_for(id, operation); }
    );
}
}

namespace rasterflow {
void detail::scheduler_access::replace_obligations(
    diagnostics::recording_scheduler& policy, consumer_handle owner,
    std::vector<intent> desired
) {
    policy.replace_obligations(owner, std::move(desired));
}

std::vector<detail::scheduler_access::obligation>
detail::scheduler_access::obligations(
    const diagnostics::recording_scheduler& policy
) {
    return obligations(static_cast<const scheduler&>(policy));
}

}
