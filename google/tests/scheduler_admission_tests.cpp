#include "scheduler_checks.hpp"

#include <limits>
#include <vector>

namespace scheduler_test {

void admission_and_priority() {
    rasterflow::scheduler queue({ 1, 0, 100000 });
    const auto consumer = queue.create_consumer();
    auto speculative = image("a");
    speculative.required = false;
    speculative.priority = 100;
    auto required = image("b");
    required.deadline_us = 100;
    queue.replace_desired(consumer, { speculative, required }, 1);
    const auto job = queue.dispatch(2).at(0);
    require(
        job.resource == required.resource,
        "required content wins over speculative work"
    );
    require(
        queue.observations().in_flight_bytes == 62500, "in-flight reservation"
    );
    require(queue.dispatch(3).empty(), "global concurrency limit");
    require(queue.complete(job.id, true, 62500, 4, 5), "required completion");
    require(
        queue.observations().resident_bytes == 62500,
        "active demand survives soft budget"
    );
    queue.replace_desired(consumer, {}, 5);
    require(
        queue.take_evictions() == std::vector { required.resource },
        "retired master evicted under pressure"
    );
    require(
        !queue.ready_size(required.resource), "no stale residency metadata"
    );
    queue.replace_desired(consumer, { image("oversize", 1000) }, 6);
    require(
        queue.dispatch(7).empty(),
        "oversize work does not bypass in-flight budget"
    );
}

void priority_order_preserves_admission_constraints() {
    using rasterflow::admission_constraint;
    rasterflow::scheduler queue({ 1, 0, 100000 });
    const auto waiting = queue.create_consumer();
    const auto arriving = queue.create_consumer();
    const auto prefetching = queue.create_consumer();
    auto blocked = image("oversized-required", 1000);
    blocked.priority = 1;
    blocked.deadline_us = 0;
    auto speculative = image("old-speculative");
    speculative.required = false;
    speculative.priority = std::numeric_limits<int>::max();
    speculative.deadline_us = 0;
    queue.replace_desired(prefetching, { speculative }, 1);
    queue.replace_desired(waiting, { blocked }, 2);
    const auto required = image("fitting-required");
    queue.replace_desired(arriving, { required }, 3);
    auto jobs = queue.dispatch(4);
    require(
        jobs.size() == 1 && jobs[0].resource == required.resource
            && queue.constraint_for(blocked.resource)
                == admission_constraint::in_flight_budget,
        "a constrained higher-priority request cannot block fitting required "
        "work or lend precedence to old high-priority speculation"
    );
    require(
        queue.dispatch(5).empty(), "priority cannot exceed worker capacity"
    );
    require(
        queue.complete(
            jobs[0].id, true, rasterflow::pixel_bytes(jobs[0].size), 6, 1
        ),
        "fitting required work publishes"
    );
    require(
        queue.dispatch(7).empty()
            && queue.constraint_for(blocked.resource)
                == admission_constraint::in_flight_budget
            && queue.constraint_for(speculative.resource)
                == admission_constraint::resident_budget,
        "neither required priority nor speculation bypasses admission budgets"
    );
    queue.set_limits({ 1, 0, 10000000 }, 8);
    jobs = queue.dispatch(9);
    require(
        jobs.size() == 1 && jobs[0].resource == blocked.resource
            && jobs[0].queued_at_us == 2,
        "blocked required work retains its age and recovers when it fits"
    );
    require(
        queue.complete(
            jobs[0].id, true, rasterflow::pixel_bytes(jobs[0].size), 10, 1
        ),
        "required work may exceed the soft residency limit"
    );
    queue.retire_consumer(waiting, 11);
    queue.retire_consumer(arriving, 12);
    queue.set_limits({ 1, 100000, 100000 }, 13);
    jobs = queue.dispatch(14);
    require(
        jobs.size() == 1 && jobs[0].resource == speculative.resource,
        "speculation progresses once required work and resource pressure end"
    );
    require(
        queue.complete(
            jobs[0].id, true, rasterflow::pixel_bytes(jobs[0].size), 15, 1
        ) && queue.observations().running_jobs == 0,
        "admission recovery leaves no outstanding job"
    );
}

void source_preparation_uses_global_admission() {
    rasterflow::scheduler queue({ 1, 1000000, 1000000 });
    queue.prepare_source("a", 1000, 1);
    const auto consumer = queue.create_consumer();
    queue.replace_desired(consumer, { image("b") }, 2);
    const auto source = queue.dispatch(3).at(0);
    require(
        source.operation == rasterflow::job_operation::prepare_source,
        "prepare dependency first"
    );
    require(
        queue.observations().in_flight_bytes == 1000,
        "source working reservation"
    );
    require(queue.dispatch(4).empty(), "source and rasters share worker limit");
    require(
        queue.complete(source.id, true, 0, 5, 1), "source completion accepted"
    );
    require(
        queue.observations().resident_images == 0, "metadata is not a raster"
    );
    const auto raster = queue.dispatch(6).at(0);
    require(
        raster.operation == rasterflow::job_operation::rasterize,
        "raster dispatch after preparation"
    );
    require(queue.complete(raster.id, true, 62500, 7, 1), "raster completion");
    require(
        queue.observations().completed_source_jobs == 1,
        "separate source metrics"
    );
    require(
        queue.observations().completed_jobs == 1,
        "no fabricated source raster count"
    );
}

void constraints_follow_live_decisions() {
    using rasterflow::admission_constraint;
    rasterflow::scheduler queue({ 1, 62500, 50000 });
    const auto consumer = queue.create_consumer();
    const auto required = image("a");
    queue.replace_desired(consumer, { required }, 1);
    require(
        queue.constraint_for(required.resource) == admission_constraint::none,
        "new intent has no fabricated admission result"
    );
    require(
        queue.dispatch(2).empty()
            && queue.constraint_for(required.resource)
                == admission_constraint::in_flight_budget,
        "in-flight rejection has a structured constraint"
    );
    queue.set_limits({ 1, 62500, 1000000 }, 3);
    require(
        queue.constraint_for(required.resource) == admission_constraint::none,
        "changed limits retire stale constraint evidence"
    );
    const auto job = queue.dispatch(4).at(0);
    require(
        queue.constraint_for(required.resource) == admission_constraint::none,
        "admitted work is no longer constrained"
    );
    require(queue.complete(job.id, true, 62500, 5, 1), "required ready");
    auto future = image("a", 200);
    future.required = false;
    queue.replace_desired(consumer, { required, future }, 6);
    require(
        queue.dispatch(7).empty()
            && queue.constraint_for(required.resource)
                == admission_constraint::resident_budget,
        "speculative growth identifies its resident constraint"
    );
    queue.replace_desired(consumer, {}, 8);
    require(
        queue.constraint_for(required.resource) == admission_constraint::none,
        "withdrawal removes obsolete admission status"
    );
    queue.prepare_source("large-source", 2000000, 9);
    const auto source_resource = image("large-source").resource;
    require(
        queue.dispatch(10).empty()
            && queue.constraint_for(source_resource)
                == admission_constraint::in_flight_budget,
        "preparation shares the same constraint vocabulary"
    );
    queue.set_limits({ 1, 62500, 2000000 }, 11);
    const auto source_job = queue.dispatch(12).at(0);
    require(
        source_job.operation == rasterflow::job_operation::prepare_source
            && queue.constraint_for(source_resource)
                == admission_constraint::none,
        "source budget recovery clears its constraint"
    );
}

} // namespace scheduler_test
