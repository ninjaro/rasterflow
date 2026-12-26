#include "rasterflow/operation_cost.hpp"
#include "rasterflow/profiling.hpp"

#include <stdexcept>

namespace {
void require(bool condition, const char* reason) {
    if (!condition)
        throw std::runtime_error(reason);
}

rasterflow::operation_cost sample() {
    return { { 1,
               { "source", "face", "viewport" },
               { 125, 250 },
               10,
               125000,
               rasterflow::job_operation::rasterize,
               30,
               50 },
             "test-static-renderer",
             rasterflow::renderer_context::miss,
             rasterflow::operation_outcome::accepted,
             { 55, 60, 100, 115, 120, 10, std::nullopt, std::nullopt, 20 } };
}

void disjoint_intervals_and_partial_stage_measurements() {
    const auto cost = sample();
    const auto time = rasterflow::elapsed_for(cost);
    require(time.dependency_wait_us == 20, "dependency wait");
    require(time.admission_wait_us == 20, "admission wait");
    require(time.submission_us == 5, "submission overhead");
    require(time.worker_wait_us == 5, "worker queue wait");
    require(time.worker_elapsed_us == 40, "worker elapsed, not CPU");
    require(time.delivery_wait_us == 15, "owner delivery wait");
    require(time.owner_processing_us == 5, "owner processing");
    require(time.total_elapsed_us == 110, "total excludes no interval");
    require(
        *time.dependency_wait_us + *time.admission_wait_us + *time.submission_us
                + *time.worker_wait_us + *time.worker_elapsed_us
                + *time.delivery_wait_us + *time.owner_processing_us
            == time.total_elapsed_us,
        "disjoint intervals sum once, not with their sub-stages"
    );
    require(
        cost.timing.renderer_load_us == 10 && cost.timing.raster_us == 20
            && !cost.timing.inspection_us && !cost.timing.source_validation_us,
        "stage absence differs from observed zero"
    );
    auto unknown = cost;
    unknown.timing.worker_started_us.reset();
    unknown.job.dependency_ready_us.reset();
    const auto incomplete = rasterflow::elapsed_for(unknown);
    require(
        !incomplete.worker_wait_us && !incomplete.worker_elapsed_us
            && !incomplete.dependency_wait_us && !incomplete.admission_wait_us,
        "missing evidence stays unknown"
    );
    unknown.timing.worker_started_us = 101;
    require(
        !rasterflow::elapsed_for(unknown).worker_elapsed_us,
        "reversed evidence never produces a negative duration"
    );
}

void estimates_require_success_and_comparable_context() {
    rasterflow::operation_cost_record record;
    auto cost = sample();
    cost.job.operation = rasterflow::job_operation::prepare_source;
    cost.job.size = {};
    cost.job.resource.element_id.clear();
    cost.job.resource.render_options.clear();
    cost.timing.source_validation_us = 20;
    cost.timing.raster_us.reset();
    cost.outcome = rasterflow::operation_outcome::failed;
    rasterflow::observe_cost(record, cost);
    require(!record.estimate, "failed preparation is not a cost estimate");
    cost.outcome = rasterflow::operation_outcome::accepted;
    rasterflow::observe_cost(record, cost);
    require(
        record.estimate && record.estimate->elapsed_us == 40
            && record.estimate->comparable_samples == 1,
        "preparation estimate includes load and validation, not validation only"
    );
    rasterflow::observe_cost(record, cost);
    require(
        record.estimate->comparable_samples == 2, "comparable observations"
    );
    cost.context = rasterflow::renderer_context::hit;
    cost.timing.renderer_load_us = 0;
    rasterflow::observe_cost(record, cost);
    require(
        record.estimate->comparable_samples == 1
            && record.latest.timing.renderer_load_us == 0,
        "warm hit is not pooled with a cold miss"
    );
    cost.outcome = rasterflow::operation_outcome::canceled;
    cost.timing.worker_finished_us = 200;
    rasterflow::observe_cost(record, cost);
    require(
        record.estimate->elapsed_us == 40
            && record.latest.outcome == rasterflow::operation_outcome::canceled,
        "canceled work is observed but cannot replace a successful estimate"
    );
    cost.job.resource.source_id = "replacement";
    rasterflow::observe_cost(record, cost);
    require(
        !record.estimate && record.completions == 1,
        "another source cannot inherit an estimate"
    );
}

void size_and_configuration_changes_do_not_accumulate_models() {
    rasterflow::operation_cost_record record;
    auto cost = sample();
    for (int side = 1; side <= 128; ++side) {
        cost.job.size = { side, side * 2 };
        rasterflow::observe_cost(record, cost);
        require(
            record.latest.job.size == cost.job.size
                && record.estimate->size == cost.job.size
                && record.estimate->comparable_samples == 1,
            "turnover replaces one sample, not a per-size history"
        );
    }
    require(record.completions == 128, "bounded scalar count");
    cost.renderer_configuration = "another-renderer";
    rasterflow::observe_cost(record, cost);
    require(
        record.estimate->comparable_samples == 1,
        "renderer configuration invalidates comparability"
    );
    cost.renderer_options = 1;
    rasterflow::observe_cost(record, cost);
    rasterflow::observe_cost(record, cost);
    require(record.estimate->comparable_samples == 2, "matching backend flags");
    cost.renderer_options = 2;
    rasterflow::observe_cost(record, cost);
    require(
        record.estimate->comparable_samples == 1,
        "changed backend flags are not pooled"
    );
    cost.timing.worker_started_us = cost.timing.worker_finished_us;
    rasterflow::observe_cost(record, cost);
    require(
        record.estimate->elapsed_us == 0, "zero microseconds is observable"
    );
}

void dependency_and_admission_timestamps_are_observational() {
    rasterflow::scheduler queue({ 1, 1000000, 1000000 });
    const auto client = queue.create_consumer();
    queue.prepare_source("source", 100, 10);
    queue.replace_inspections(client, { { { "source", "face", {} } } }, 12);
    const auto prepare = queue.dispatch(20).at(0);
    require(
        prepare.operation == rasterflow::job_operation::prepare_source
            && prepare.dependency_ready_us == 10
            && prepare.admitted_at_us == 20,
        "preparation has no dependency wait"
    );
    require(queue.complete(prepare.id, true, 0, 30, 1), "source ready");
    // Source completion observes readiness even if the next pump is delayed.
    const auto inspect = queue.dispatch(40).at(0);
    require(
        inspect.operation == rasterflow::job_operation::inspect_element
            && inspect.queued_at_us == 12 && inspect.dependency_ready_us == 30
            && inspect.admitted_at_us == 40,
        "dependency completion and subsequent admission wait remain distinct"
    );
    require(queue.complete(inspect.id, true, 0, 50, 1), "inspection ready");
    queue.replace_desired(
        client,
        { { { "source", "face", {} },
            { 100, 100 },
            1,
            true,
            0,
            std::nullopt } },
        60
    );
    queue.set_limits({ 1, 1000000, 0 }, 61);
    require(queue.dispatch(70).empty(), "admission constraint unchanged");
    queue.set_limits({ 1, 1000000, 1000000 }, 80);
    const auto raster = queue.dispatch(90).at(0);
    require(
        raster.dependency_ready_us == 60 && raster.queued_at_us == 60
            && raster.admitted_at_us == 90,
        "budget waiting remains admission wait; rank age unchanged"
    );
}

void profiling_limits_are_explicit() {
    for (const rasterflow::profiling_limits limits :
         { rasterflow::profiling_limits {}, { -1, {} }, { {}, -1 } }) {
        bool rejected = false;
        try {
            static_cast<void>(rasterflow::profiling_budget(limits, 1));
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        require(rejected, "profiling requires nonnegative explicit bounds");
    }
    rasterflow::profiling_budget window({ 10, {} }, 100);
    require(
        window.stop_at(109) == rasterflow::profiling_stop::none,
        "admit before window closes"
    );
    require(
        window.stop_at(110) == rasterflow::profiling_stop::admission_window,
        "stop at exact boundary"
    );
    rasterflow::profiling_budget worker({ {}, 0 }, 100);
    require(
        worker.stop_at(100) == rasterflow::profiling_stop::worker_budget,
        "zero worker budget admits no work"
    );
}

void profiling_charges_worker_elapsed_without_double_counting() {
    rasterflow::profiling_budget budget({ {}, 100 }, 0);
    rasterflow::operation_cost cost;
    cost.job.queued_at_us = 0;
    cost.timing.worker_started_us = 100;
    cost.timing.worker_finished_us = 125;
    cost.timing.renderer_load_us = 15;
    cost.timing.inspection_us = 10;
    cost.timing.owner_completed_us = 200;
    budget.observe(cost, false);
    require(
        budget.worker_us() == 25 && budget.shared_worker_us() == 0,
        "nested stages and queue/delivery are not worker CPU or additive "
        "charges"
    );
    budget.observe(cost, true);
    require(
        budget.worker_us() == 50 && budget.shared_worker_us() == 25,
        "shared operation has one full conservative charge per owner"
    );
}

void profiling_overrun_does_not_invent_preemption() {
    rasterflow::profiling_budget budget({ {}, 10 }, 0);
    require(
        budget.stop_at(1) == rasterflow::profiling_stop::none,
        "unknown first operation can be admitted"
    );
    rasterflow::operation_cost cost;
    cost.timing.worker_started_us = 1;
    cost.timing.worker_finished_us = 16;
    budget.observe(cost, false);
    require(
        budget.worker_us() == 15
            && budget.stop_at(17) == rasterflow::profiling_stop::worker_budget,
        "running operation overruns, later admission stops"
    );
}

void profiling_unknown_cost_is_not_free_work() {
    rasterflow::profiling_budget budget({ 100, 100 }, 0);
    budget.observe({}, true);
    require(
        budget.worker_us() == 0 && budget.unknown_operations() == 1
            && budget.stop_at(1)
                == rasterflow::profiling_stop::unknown_worker_cost,
        "missing measurements stop worker-budget admission explicitly"
    );
    rasterflow::profiling_budget window_only({ 100, {} }, 0);
    window_only.observe({}, false);
    require(
        window_only.stop_at(1) == rasterflow::profiling_stop::none
            && window_only.stop_at(100)
                == rasterflow::profiling_stop::admission_window,
        "known wall window can bound work with unknown worker accounting"
    );
}

}

int operation_cost_test_groups() {
    disjoint_intervals_and_partial_stage_measurements();
    estimates_require_success_and_comparable_context();
    size_and_configuration_changes_do_not_accumulate_models();
    dependency_and_admission_timestamps_are_observational();
    profiling_limits_are_explicit();
    profiling_charges_worker_elapsed_without_double_counting();
    profiling_overrun_does_not_invent_preemption();
    profiling_unknown_cost_is_not_free_work();
    return 8;
}
