#include "scheduler_checks.hpp"

#include <stdexcept>
#include <string>
#include <vector>

namespace scheduler_test {

void inspection_jobs_share_capacity_and_lifetime() {
    using rasterflow::inspection_demand;
    using rasterflow::job_operation;
    rasterflow::scheduler queue({ 2, 0, 100000 });
    const auto first = queue.create_consumer();
    const auto second = queue.create_consumer();
    const inspection_demand query { { "atlas", "one", {} } };
    queue.replace_inspections(first, { query }, 1);
    require(queue.dispatch(2).empty(), "metadata waits for a source estimate");
    queue.prepare_source("atlas", 80000, 3);
    const auto prepare = queue.dispatch(4);
    require(
        prepare.size() == 1
            && prepare[0].operation == job_operation::prepare_source,
        "document preparation precedes dependent inspection"
    );
    require(queue.complete(prepare[0].id, true, 0, 5, 10), "source ready");
    queue.replace_inspections(second, { query }, 6);
    const auto shared = queue.dispatch(7);
    require(
        shared.size() == 1
            && shared[0].operation == job_operation::inspect_element,
        "equivalent metadata queries share one job"
    );
    require(
        shared[0].reserved_bytes == 80000
            && queue.observations().in_flight_bytes == 80000,
        "metadata reserves source working bytes, not imaginary pixels"
    );
    queue.retire_consumer(first, 8);
    require(
        queue.canceled_jobs().empty(),
        "one subscriber cannot cancel shared inspection"
    );
    queue.replace_inspections(second, {}, 9);
    require(
        queue.canceled_jobs() == std::vector { shared[0].id },
        "withdrawal cancels metadata work"
    );
    queue.replace_inspections(second, { query }, 10);
    require(
        queue.dispatch(11).empty(),
        "cancellation must be acknowledged before replacement"
    );
    require(
        !queue.complete(shared[0].id, true, 0, 12, 10),
        "canceled metadata cannot publish"
    );
    const auto current = queue.dispatch(13).at(0);
    require(
        queue.complete(current.id, true, 0, 14, 10),
        "replacement inspection publishes"
    );
    require(
        queue.dispatch(15).empty(),
        "completed inspection does not repeat while desired"
    );
    require(
        queue.observations().resident_images == 0
            && queue.observations().resident_bytes == 0
            && queue.observations().completed_jobs == 0
            && queue.observations().completed_inspection_jobs == 1,
        "metadata completion is separate from raster completion and residency"
    );
    queue.replace_inspections(second, {}, 16);
    require(
        queue.observations().inspection_records == 0,
        "retired metadata state is reclaimed"
    );
    for (int index = 0; index < 256; ++index) {
        auto item = query;
        item.resource.element_id = std::to_string(index);
        queue.replace_inspections(second, { item }, 17);
        const auto job = queue.dispatch(18).at(0);
        require(queue.complete(job.id, true, 0, 19, 10), "turnover completion");
        queue.replace_inspections(second, {}, 20);
        require(
            queue.observations().inspection_records == 0,
            "metadata turnover has no historical keys"
        );
    }
}

void inspection_order_and_failure() {
    using rasterflow::admission_constraint;
    using rasterflow::inspection_demand;
    using rasterflow::job_operation;
    rasterflow::scheduler queue({ 2, 0, 100000 });
    const auto consumer = queue.create_consumer();
    queue.prepare_source("atlas", 80000, 1);
    require(
        queue.complete(queue.dispatch(2).at(0).id, true, 0, 3, 1),
        "source prepared"
    );
    inspection_demand first { { "atlas", "a", {} } };
    inspection_demand second { { "atlas", "b", {} } };
    first.expected_use_us = 200;
    second.expected_use_us = 100;
    queue.replace_inspections(consumer, { first, second }, 4);
    auto jobs = queue.dispatch(5);
    require(
        jobs.size() == 1 && jobs[0].resource == second.resource,
        "expected-use ordering also applies to dependent metadata work"
    );
    require(
        queue.constraint_for(first.resource, job_operation::inspect_element)
            == admission_constraint::in_flight_budget,
        "metadata shares global in-flight admission"
    );
    require(
        !queue.complete(jobs[0].id, false, 0, 6, 10),
        "inspection failure is terminal"
    );
    jobs = queue.dispatch(7);
    require(
        jobs.size() == 1 && jobs[0].resource == first.resource,
        "other inspection remains usable"
    );
    require(
        queue.complete(jobs[0].id, true, 0, 8, 1), "independent completion"
    );
    require(queue.dispatch(9).empty(), "failed inspection does not spin");
    queue.replace_inspections(consumer, { first, second }, 9, false);
    require(
        queue.dispatch(9).empty(),
        "dependency refresh does not retry terminal failure"
    );
    queue.replace_inspections(consumer, { second }, 10);
    jobs = queue.dispatch(11);
    require(
        jobs.size() == 1 && jobs[0].resource == second.resource,
        "explicit intent retries metadata failure"
    );
    require(queue.complete(jobs[0].id, true, 0, 12, 1), "retry accepted");
    auto catalog = second;
    catalog.operation = job_operation::enumerate_elements;
    catalog.resource.element_id.clear();
    catalog.required = false;
    queue.replace_inspections(consumer, { catalog }, 13);
    auto urgent = image("ready-independent");
    urgent.priority = 100;
    queue.replace_desired(consumer, { urgent }, 14);
    jobs = queue.dispatch(15);
    require(
        jobs.size() == 1 && jobs[0].operation == job_operation::rasterize,
        "required raster precedes speculative catalog and shares its budget"
    );
    require(
        queue.complete(jobs[0].id, true, 62500, 16, 1), "urgent raster ready"
    );
    auto invalid = catalog;
    invalid.resource.element_id = "not-a-whole-catalog";
    bool rejected = false;
    try {
        queue.replace_inspections(consumer, { invalid }, 17);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected, "invalid inspection replacement is rejected atomically");
    jobs = queue.dispatch(18);
    require(
        jobs.size() == 1
            && jobs[0].operation == job_operation::enumerate_elements,
        "invalid replacement preserves the current catalog demand"
    );
    require(
        queue.complete(jobs[0].id, true, 0, 19, 1), "explicit catalog completes"
    );
}

} // namespace scheduler_test
