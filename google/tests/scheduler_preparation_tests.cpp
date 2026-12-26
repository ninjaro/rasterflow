#include "scheduler_checks.hpp"

#include <vector>

namespace scheduler_test {

void preparation_inherits_live_demand() {
    using enum rasterflow::preparation_intent;
    rasterflow::scheduler queue({ 1, 1000000, 1000000 });
    const auto future = queue.create_consumer();
    const auto current = queue.create_consumer();
    queue.prepare_source("cold", 100, 1, deferred);
    require(queue.dispatch(2).empty(), "deferred registration is idle");
    auto speculative = image("cold");
    speculative.required = false;
    speculative.priority = 100;
    speculative.deadline_us = 0;
    queue.replace_desired(future, { speculative }, 3);
    auto needed = image("ready");
    needed.priority = -100;
    queue.replace_desired(current, { needed }, 4);
    auto job = queue.dispatch(5).at(0);
    require(
        job.resource.source_id == "ready",
        "required raster precedes speculative preparation"
    );
    require(
        queue.complete(job.id, true, job.reserved_bytes, 6, 1),
        "required raster accepted"
    );
    job = queue.dispatch(7).at(0);
    require(
        job.operation == rasterflow::job_operation::prepare_source,
        "speculation owns preparation when alone"
    );
    queue.retire_consumer(future, 8);
    require(
        queue.canceled_jobs() == std::vector { job.id },
        "last owner cancels running preparation"
    );
    queue.replace_inspections(
        current,
        { { { "cold", {}, {} }, rasterflow::job_operation::prepare_source } }, 9
    );
    require(
        queue.dispatch(10).empty(),
        "returning required demand waits for cancellation acknowledgement"
    );
    require(
        !queue.complete(job.id, true, 0, 11, 1),
        "withdrawn preparation cannot publish stale success"
    );
    const auto replacement = queue.dispatch(12).at(0);
    require(
        replacement.id != job.id
            && replacement.operation
                == rasterflow::job_operation::prepare_source,
        "returning readiness gets a new preparation"
    );
    require(
        queue.complete(replacement.id, true, 0, 13, 1), "replacement accepted"
    );
    require(
        queue.observations().failed_jobs == 0
            && queue.observations().completed_source_jobs == 1,
        "cancellation is neither failure nor accepted work"
    );
    require(
        queue.dispatch(14).empty(),
        "readiness does not inspect geometry or render pixels"
    );
}

void preparation_tracks_shared_owners() {
    using enum rasterflow::preparation_intent;
    for (const bool withdraw : { false, true }) {
        rasterflow::scheduler queue({ 1, 1000000, 1000000 });
        const auto future = queue.create_consumer();
        const auto current = queue.create_consumer();
        queue.prepare_source("a", 100, 1, deferred);
        queue.prepare_source("b", 100, 1, deferred);
        queue.replace_inspections(
            future,
            { { { "a", "face", {} },
                rasterflow::job_operation::inspect_element,
                false,
                100,
                0,
                0 } },
            2
        );
        queue.replace_inspections(
            current,
            { { { "a", {}, {} },
                rasterflow::job_operation::prepare_source,
                true,
                -1,
                50,
                50 },
              { { "b", {}, {} },
                rasterflow::job_operation::prepare_source,
                true,
                0,
                100,
                100 } },
            3
        );
        if (withdraw)
            queue.replace_inspections(
                current,
                { { { "b", {}, {} },
                    rasterflow::job_operation::prepare_source,
                    true,
                    -100 } },
                4
            );
        auto job = queue.dispatch(5).at(0);
        require(
            job.resource.source_id == "b",
            withdraw ? "withdrawn required owner demotes shared preparation"
                     : "speculative urgency does not contaminate required "
                       "preparation"
        );
        require(
            queue.complete(job.id, true, 0, 6, 1), "first preparation accepted"
        );
        job = queue.dispatch(7).at(0);
        queue.retire_consumer(current, 8);
        require(
            queue.canceled_jobs().empty(),
            "speculative survivor keeps shared preparation alive"
        );
        queue.retire_consumer(future, 9);
        require(
            queue.canceled_jobs() == std::vector { job.id },
            "all shared owners withdrawn"
        );
        require(
            !queue.complete(job.id, false, 0, 10, 1),
            "canceled failure discarded"
        );
        require(queue.dispatch(11).empty(), "abandoned work is not retried");
    }
}

void preparation_uses_live_hints() {
    using enum rasterflow::preparation_intent;
    for (const bool deadline : { false, true }) {
        rasterflow::scheduler queue({ 1, 1000000, 100 });
        const auto consumer = queue.create_consumer();
        queue.prepare_source("a", 101, 1, deferred);
        queue.prepare_source("b", 101, 1, deferred);
        rasterflow::inspection_demand a {
            { "a", {}, {} }, rasterflow::job_operation::prepare_source
        };
        auto b = a;
        b.resource.source_id = "b";
        if (deadline) {
            a.deadline_us = 10;
            b.deadline_us = 20;
        } else {
            a.expected_use_us = 10;
            b.expected_use_us = 20;
        }
        queue.replace_inspections(consumer, { a, b }, 2);
        require(
            queue.dispatch(3).empty(), "source bytes obey in-flight admission"
        );
        require(
            queue.constraint_for(a.resource)
                == rasterflow::admission_constraint::in_flight_budget,
            "preparation constraint exposed"
        );
        // Replace the live hint ordering while blocked.
        if (deadline)
            b.deadline_us = 0;
        else
            b.expected_use_us = 0;
        queue.replace_inspections(consumer, { a, b }, 4);
        queue.set_limits({ 1, 1000000, 101 }, 5);
        const auto job = queue.dispatch(6).at(0);
        require(
            job.resource.source_id == "b",
            "latest deadline/expected-use ordering inherited by preparation"
        );
        require(
            queue.complete(job.id, true, 0, 7, 1),
            "hinted preparation completes"
        );
        a.priority = 10;
        queue.replace_inspections(consumer, { a }, 8);
        require(
            queue.dispatch(9).at(0).resource.source_id == "a",
            "live priority survives shared updates"
        );
    }
}

void required_registration_is_explicit_and_idempotent() {
    using enum rasterflow::preparation_intent;
    rasterflow::scheduler queue;
    queue.prepare_source("a", 100, 1, deferred);
    queue.prepare_source("a", 100, 2);
    auto job = queue.dispatch(3).at(0);
    require(
        queue.complete(job.id, true, 0, 4, 1),
        "default registration requires readiness"
    );
    queue.prepare_source("a", 100, 5);
    queue.prepare_source("a", 100, 6, deferred);
    require(
        queue.dispatch(7).empty(),
        "duplicate registrations never repeat completed preparation"
    );
    require(
        queue.observations().source_records == 1,
        "one record per source identity"
    );
    queue.forget_source("a");
    require(
        queue.observations().source_records == 0,
        "registration intent retires with source"
    );
}

void source_work_competes_with_independent_rasters() {
    rasterflow::scheduler queue({ 1, 1000000, 1000000 });
    const auto consumer = queue.create_consumer();
    queue.prepare_source("unrelated", 1000, 1);
    auto urgent = image("ready");
    urgent.priority = 5;
    queue.replace_desired(consumer, { urgent }, 2);
    auto jobs = queue.dispatch(3);
    require(
        jobs.size() == 1
            && jobs[0].operation == rasterflow::job_operation::rasterize,
        "source work must not unconditionally precede an urgent independent "
        "raster"
    );
    require(
        queue.complete(jobs[0].id, true, 62500, 4, 1), "publish urgent raster"
    );
    jobs = queue.dispatch(5);
    require(
        jobs.size() == 1
            && jobs[0].operation == rasterflow::job_operation::prepare_source,
        "pending useful source preparation still progresses"
    );

    rasterflow::scheduler fifo({ 1, 1000000, 1000000 });
    const auto other = fifo.create_consumer();
    fifo.replace_desired(other, { image("ready") }, 1);
    fifo.prepare_source("later-source", 1000, 2);
    jobs = fifo.dispatch(3);
    require(
        jobs.size() == 1
            && jobs[0].operation == rasterflow::job_operation::rasterize,
        "equal-importance work uses queue age across both stages"
    );
}

void raster_work_waits_for_its_source() {
    rasterflow::scheduler queue({ 2, 1000000, 1000000 });
    queue.prepare_source("cold", 1000, 1);
    const auto consumer = queue.create_consumer();
    queue.replace_desired(consumer, { image("cold") }, 2);
    auto jobs = queue.dispatch(3);
    require(
        jobs.size() == 1
            && jobs[0].operation == rasterflow::job_operation::prepare_source,
        "element work cannot race unfinished source preparation"
    );
    require(queue.complete(jobs[0].id, true, 0, 4, 1), "source is ready");
    jobs = queue.dispatch(5);
    require(
        jobs.size() == 1
            && jobs[0].operation == rasterflow::job_operation::rasterize,
        "ready dependency admits the element"
    );
    rasterflow::scheduler failure({ 2, 1000000, 1000000 });
    failure.prepare_source("invalid", 1000, 1);
    const auto waiting = failure.create_consumer();
    failure.replace_desired(waiting, { image("invalid") }, 2);
    const auto rejected = failure.dispatch(3);
    require(rejected.size() == 1, "only dependency runs before its failure");
    require(
        !failure.complete(rejected[0].id, false, 0, 4, 1),
        "source failure is retained"
    );
    require(
        failure.dispatch(5).empty(), "failed source cannot admit element work"
    );
    require(failure.observations().failed_jobs == 1, "failure counted once");
}

} // namespace scheduler_test
