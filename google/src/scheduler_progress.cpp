#include "rasterflow/scheduler.hpp"

namespace rasterflow {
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
}
