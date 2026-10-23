#include "rasterflow/scheduler.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

int scheduler_trace_test_groups();
int operation_cost_test_groups();
int obligation_test_groups();
int bypass_test_groups();
int bypass_model_examples(std::ostream& output);
int fairness_order_oracle(std::istream& input, std::ostream& output);
int fairness_oracle_test_groups();

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

rasterflow::image_demand image(std::string source, int side = 100) {
    return { { std::move(source), "face", "" },
             { side, side },
             1.0,
             true,
             0,
             std::nullopt };
}

void deferred_preparation_inherits_live_work_class() {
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

void preparation_promotion_and_withdrawal_follow_shared_owners() {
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

void preparation_hints_and_budget_are_live() {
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

void required_registration_remains_explicit_and_idempotent() {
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

void geometry() {
    for (const double ratio : { 0.1, 0.7, 1.0, 1.4, 10.0 }) {
        for (const auto size : { rasterflow::pixel_size { 1, 1 },
                                 rasterflow::pixel_size { 101, 35 },
                                 rasterflow::pixel_size { 37, 311 } }) {
            const auto raster
                = rasterflow::normalized_size(size.width, size.height, ratio);
            require(
                rasterflow::satisfies(raster, size), "strict quality floor"
            );
            require(
                std::abs(raster.height - ratio * raster.width) <= 1 + ratio,
                "intrinsic aspect ratio"
            );
        }
    }
    for (const double invalid :
         { 0.0, -1.0, std::numeric_limits<double>::infinity(),
           std::numeric_limits<double>::quiet_NaN() }) {
        bool rejected = false;
        try {
            static_cast<void>(rasterflow::normalized_size(10, 10, invalid));
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        require(rejected, "invalid geometry rejection");
    }
    bool overflow = false;
    try {
        static_cast<void>(
            rasterflow::normalized_size(std::numeric_limits<int>::max(), 10, 1)
        );
    } catch (const std::overflow_error&) {
        overflow = true;
    }
    require(overflow, "oversize raster rejected");
}

void shared_demand() {
    rasterflow::scheduler queue;
    const auto first = queue.create_consumer();
    const auto second = queue.create_consumer();
    const auto small = image("immutable-a");
    const auto large = image("immutable-a", 200);
    queue.replace_desired(first, { small }, 1);
    queue.replace_desired(second, { large }, 2);
    const auto jobs = queue.dispatch(3);
    require(
        jobs.size() == 1 && jobs[0].size.width == 250, "coalesce largest demand"
    );
    require(queue.dispatch(4).empty(), "one active job per resource");
    queue.retire_consumer(first, 5);
    require(
        queue.canceled_jobs().empty(), "one consumer cannot cancel another"
    );
    require(
        queue.complete(jobs[0].id, true, 250000, 6, 20),
        "publish shared completion"
    );
    const auto third = queue.create_consumer();
    queue.replace_desired(third, { small }, 7);
    require(queue.dispatch(8).empty(), "third consumer reuses master raster");
    require(queue.observations().resident_images == 1, "one logical raster");
    require(
        !queue.complete(jobs[0].id, true, 1, 9, 1),
        "duplicate completion rejected"
    );
}

void cancellation_and_returning_demand() {
    rasterflow::scheduler queue;
    const auto consumer = queue.create_consumer();
    const auto desired = image("immutable-a");
    queue.replace_desired(consumer, { desired }, 1);
    const auto job = queue.dispatch(2).at(0);
    queue.replace_desired(consumer, {}, 3);
    require(
        queue.canceled_jobs() == std::vector { job.id }, "withdraw cancels job"
    );
    queue.replace_desired(consumer, { desired }, 4);
    require(
        queue.dispatch(5).empty(), "canceled job still occupies its worker"
    );
    require(
        !queue.complete(job.id, true, 62500, 6, 1),
        "canceled completion cannot publish"
    );
    const auto replacement = queue.dispatch(7);
    require(
        replacement.size() == 1 && replacement[0].id != job.id,
        "returning demand re-admitted"
    );
    queue.retire_consumer(consumer, 8);
    require(
        !queue.complete(replacement[0].id, false, 0, 9, 1),
        "shutdown acknowledges cancellation"
    );
    require(
        queue.observations().running_jobs == 0, "no lingering worker slots"
    );
}

void generations_and_growth() {
    rasterflow::scheduler queue;
    const auto consumer = queue.create_consumer();
    const auto first = image("content-a");
    queue.replace_desired(consumer, { first }, 1);
    const auto old_job = queue.dispatch(2).at(0);
    queue.replace_desired(consumer, { image("content-b") }, 3);
    require(
        !queue.complete(old_job.id, true, 62500, 4, 10),
        "superseded content rejected"
    );
    auto job = queue.dispatch(5).at(0);
    queue.replace_desired(consumer, { image("content-b", 300) }, 6);
    require(
        queue.dispatch(7).empty(),
        "growth cannot duplicate an active resource job"
    );
    require(
        queue.complete(job.id, true, 62500, 8, 10),
        "useful smaller result retained"
    );
    job = queue.dispatch(9).at(0);
    require(job.size.width == 375, "growth schedules new useful master size");
    require(
        queue.complete(job.id, true, 562500, 10, 20),
        "larger replacement accepted"
    );
    require(
        queue.observations().resident_images == 1,
        "replacement does not accumulate sizes"
    );
}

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

void sustained_higher_priority_arrivals_expose_fairness_limit() {
    // Characterize RF-SCHED-01's unresolved cross-priority fairness contract,
    // not a desired starvation guarantee. No elapsed-time bound is assumed.
    rasterflow::scheduler queue({ 1, 0, 100000 });
    const auto waiting = queue.create_consumer();
    const auto arriving = queue.create_consumer();
    const auto persistent = image("persistent-low");
    queue.replace_desired(waiting, { persistent }, 1);
    for (int index = 0; index < 100; ++index) {
        const auto now = 2 + index * 3;
        auto next = image("priority-arrival-" + std::to_string(index));
        next.priority = 1;
        queue.replace_desired(arriving, { next }, now);
        const auto jobs = queue.dispatch(now + 1);
        require(
            jobs.size() == 1 && jobs[0].resource == next.resource,
            "strict priority lets every new higher-priority request bypass "
            "persistent required work"
        );
        require(
            queue.complete(
                jobs[0].id, true, rasterflow::pixel_bytes(jobs[0].size),
                now + 2, 1
            ),
            "higher-priority arrival completes with available capacity"
        );
        require(
            !queue.ready_size(persistent.resource),
            "persistent required request remains unserved during arrivals"
        );
        static_cast<void>(queue.take_evictions());
    }
    queue.retire_consumer(arriving, 302);
    const auto jobs = queue.dispatch(303);
    require(
        jobs.size() == 1 && jobs[0].resource == persistent.resource
            && jobs[0].queued_at_us == 1,
        "persistent request retains its queue age and runs after higher "
        "priority demand ends"
    );
    require(
        queue.complete(
            jobs[0].id, true, rasterflow::pixel_bytes(jobs[0].size), 304, 1
        ) && queue.observations().completed_jobs == 101,
        "pending request was delayed rather than lost or budget-blocked"
    );
}

void equal_rank_arrivals_preserve_queue_age() {
    rasterflow::scheduler queue({ 1, 0, 100000 });
    const auto waiting = queue.create_consumer();
    const auto arriving = queue.create_consumer();
    const auto persistent = image("z-persistent");
    queue.replace_desired(waiting, { persistent }, 1);
    for (int index = 0; index < 100; ++index) {
        const auto now = 2 + index * 3;
        const auto next = image("a-arrival-" + std::to_string(index));
        queue.replace_desired(arriving, { next }, now);
        // Refreshing unchanged intent must not make older queued work younger.
        queue.replace_desired(waiting, { persistent }, now);
        const auto jobs = queue.dispatch(now + 1);
        const auto& expected = index == 0 ? persistent : next;
        require(
            jobs.size() == 1 && jobs[0].resource == expected.resource,
            "equal-rank arrivals cannot overtake older required work"
        );
        require(
            index != 0 || jobs[0].queued_at_us == 1,
            "unchanged intent preserves original queue age"
        );
        require(
            queue.complete(
                jobs[0].id, true, rasterflow::pixel_bytes(jobs[0].size),
                now + 2, 1
            ),
            "equally ranked required work completes"
        );
        static_cast<void>(queue.take_evictions());
    }
    require(
        queue.observations().completed_jobs == 100
            && queue.ready_size(persistent.resource).has_value()
            && queue.dispatch(302).empty(),
        "persistent result stays useful without duplicate work"
    );
}

void deadlines_and_hints_precede_age_within_priority() {
    const auto first_job = [](rasterflow::image_demand older,
                              rasterflow::image_demand arriving) {
        rasterflow::scheduler queue({ 1, 1000000, 1000000 });
        const auto first = queue.create_consumer();
        const auto second = queue.create_consumer();
        queue.replace_desired(first, { std::move(older) }, 1);
        queue.replace_desired(second, { std::move(arriving) }, 2);
        return queue.dispatch(3).at(0);
    };
    auto older = image("z-older");
    auto arriving = image("a-arriving");
    arriving.priority = 1;
    require(
        first_job(older, arriving).resource == arriving.resource,
        "ordinary explicit priority precedes older queue age"
    );
    older.deadline_us = 0;
    older.expected_use_us = 0;
    require(
        first_job(older, arriving).resource == arriving.resource,
        "even a missed deadline does not currently override explicit priority"
    );
    arriving.priority = 0;
    require(
        first_job(older, arriving).resource == older.resource,
        "an overdue deadline remains useful within its priority class"
    );
    older.deadline_us = 10000;
    arriving.deadline_us = 2000;
    require(
        first_job(older, arriving).resource == arriving.resource,
        "an earlier cost-adjusted deadline precedes queue age"
    );
    arriving.deadline_us.reset();
    arriving.expected_use_us = 0;
    require(
        first_job(older, arriving).resource == older.resource,
        "anticipated use cannot displace a declared deadline of equal priority"
    );
    older.deadline_us.reset();
    older.expected_use_us = 10000;
    require(
        first_job(older, arriving).resource == arriving.resource,
        "earlier anticipated use precedes queue age without becoming a deadline"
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

void failure_and_atomic_validation() {
    rasterflow::scheduler queue;
    const auto consumer = queue.create_consumer();
    const auto desired = image("a");
    queue.replace_desired(consumer, { desired }, 1);
    const auto job = queue.dispatch(2).at(0);
    require(!queue.complete(job.id, false, 0, 3, 1), "failed job rejected");
    require(queue.dispatch(4).empty(), "failure does not spin retry loop");
    auto invalid = desired;
    invalid.physical_size.width = 0;
    bool rejected = false;
    try {
        queue.replace_desired(consumer, { invalid }, 5);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected, "replacement validated before mutation");
    queue.replace_desired(consumer, { desired }, 6);
    require(
        queue.dispatch(7).size() == 1, "explicit fresh demand permits recovery"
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

void resolution_window_drops_historical_maximum() {
    rasterflow::scheduler queue;
    const auto small = queue.create_consumer();
    const auto large = queue.create_consumer();
    queue.replace_desired(small, { image("a") }, 1);
    queue.replace_desired(large, { image("a", 400) }, 2);
    auto job = queue.dispatch(3).at(0);
    require(job.size.width == 500, "largest useful shared target");
    require(queue.complete(job.id, true, 1000000, 4, 10), "large result ready");
    queue.retire_consumer(large, 5);
    job = queue.dispatch(6).at(0);
    require(
        job.size.width == 125, "retiring largest consumer permits downsizing"
    );
    require(
        queue.ready_size(job.resource)->width == 500,
        "old master remains until cutover"
    );
    require(queue.complete(job.id, true, 62500, 7, 2), "downsize completion");
    require(
        queue.observations().resident_images == 1,
        "only replacement master retained"
    );
    queue.replace_desired(small, { image("a", 120) }, 8);
    job = queue.dispatch(9).at(0);
    require(
        job.size.width == 150,
        "upsize begins before old raster crosses quality floor"
    );
    require(
        rasterflow::satisfies(*queue.ready_size(job.resource), { 120, 120 }),
        "current master still sufficient during preemptive upsize"
    );
}

void speculative_size_cannot_starve_required_content() {
    rasterflow::scheduler queue({ 1, 1000000, 100000 });
    const auto consumer = queue.create_consumer();
    auto speculative = image("a", 1000);
    speculative.required = false;
    queue.replace_desired(consumer, { image("a"), speculative }, 1);
    const auto job = queue.dispatch(2).at(0);
    require(
        job.size.width == 125,
        "oversized speculative request does not block required image"
    );
    require(
        queue.complete(job.id, true, 62500, 3, 1), "required master published"
    );
    require(
        queue.dispatch(4).empty(),
        "budget-blocked speculation does not rerender ready required image"
    );
    queue.set_limits({ 1, 10000000, 10000000 }, 5);
    const auto larger = queue.dispatch(6).at(0);
    require(
        larger.size.width == 1250,
        "speculative size admitted when budget permits"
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

void required_size_precedes_speculative_upgrade() {
    rasterflow::scheduler queue({ 1, 100000000, 100000000 });
    const auto consumer = queue.create_consumer();
    auto speculative = image("a", 1000);
    speculative.required = false;
    queue.replace_desired(consumer, { image("a"), speculative }, 1);
    auto job = queue.dispatch(2).at(0);
    require(
        job.size.width == 125,
        "deliver small required pixels before a large speculative upgrade even "
        "when both fit"
    );
    require(
        queue.complete(job.id, true, 62500, 3, 1), "publish first useful image"
    );
    const auto another = queue.create_consumer();
    queue.replace_desired(another, { image("b") }, 4);
    job = queue.dispatch(5).at(0);
    require(
        job.resource.source_id == "b",
        "a speculative upgrade cannot borrow the priority of an "
        "already-satisfied required demand"
    );
    require(
        queue.complete(job.id, true, 62500, 6, 1),
        "publish independent required image"
    );
    job = queue.dispatch(7).at(0);
    require(
        job.resource.source_id == "a" && job.size.width == 1250,
        "bounded speculation can use remaining capacity after visible needs "
        "are served"
    );
}

void maintenance_does_not_compete_with_required_work() {
    rasterflow::scheduler queue({ 1, 100000000, 100000000 });
    const auto consumer = queue.create_consumer();
    auto speculative = image("a", 1000);
    speculative.required = false;
    queue.replace_desired(consumer, { image("a"), speculative }, 1);
    auto job = queue.dispatch(2).at(0);
    require(job.size.width == 125, "serve required size first");
    require(
        queue.complete(job.id, true, rasterflow::pixel_bytes(job.size), 3, 1),
        "publish required size"
    );
    job = queue.dispatch(4).at(0);
    require(job.size.width == 1250, "grow for the current speculative size");
    require(
        queue.complete(job.id, true, rasterflow::pixel_bytes(job.size), 5, 1),
        "publish speculative size"
    );
    speculative.physical_size = { 2000, 2000 };
    queue.replace_desired(consumer, { image("a"), speculative }, 6);
    job = queue.dispatch(7).at(0);
    require(
        job.size.width == 2500,
        "growing speculation must not first downsize an already useful master"
    );
    require(
        queue.complete(job.id, true, rasterflow::pixel_bytes(job.size), 8, 1),
        "publish the new speculative size"
    );
    queue.replace_desired(consumer, { image("a"), image("b") }, 9);
    job = queue.dispatch(10).at(0);
    require(
        job.resource.source_id == "b",
        "missing required pixels precede maintenance of an oversized master"
    );
    require(
        queue.complete(job.id, true, rasterflow::pixel_bytes(job.size), 11, 1),
        "publish the independent required image"
    );
    job = queue.dispatch(12).at(0);
    require(
        job.resource.source_id == "a" && job.size.width == 125,
        "downsizing still progresses after required work"
    );
    require(
        queue.complete(job.id, true, rasterflow::pixel_bytes(job.size), 13, 1),
        "publish downsized master"
    );
    require(queue.dispatch(14).empty(), "settled sizes do not churn");
}

void required_pixels_do_not_pin_a_speculative_size() {
    constexpr std::uint64_t bytes = 62500;
    rasterflow::scheduler queue({ 1, 10000000, 10000000 });
    const auto consumer = queue.create_consumer();
    auto speculative = image("a", 1000);
    speculative.required = false;
    queue.replace_desired(consumer, { image("a"), speculative }, 1);
    auto job = queue.dispatch(2).at(0);
    require(
        queue.complete(job.id, true, rasterflow::pixel_bytes(job.size), 3, 1),
        "required pixels ready"
    );
    job = queue.dispatch(4).at(0);
    require(
        queue.complete(job.id, true, rasterflow::pixel_bytes(job.size), 5, 1),
        "large speculative master ready"
    );
    queue.set_limits({ 1, bytes, 10000000 }, 6);
    const auto downsizing = queue.dispatch(7);
    require(
        downsizing.size() == 1 && downsizing[0].size.width == 125,
        "budget pressure removes speculative size even while small required "
        "demand remains"
    );
    require(
        downsizing[0].queued_at_us == 7,
        "pressure maintenance does not inherit a fake service-lifetime queue "
        "wait"
    );
    require(
        queue.ready_size(image("a").resource)->width == 1250,
        "old pixels remain useful until the smaller master completes"
    );
    require(
        queue.complete(downsizing[0].id, true, bytes, 8, 1),
        "required-size replacement published"
    );
    require(
        queue.observations().resident_bytes == bytes
            && queue.dispatch(9).empty(),
        "oversized speculation cannot immediately grow the master again"
    );
}

void speculative_residency_is_bounded() {
    constexpr std::uint64_t bytes = 62500;
    rasterflow::scheduler queue({ 3, bytes * 2, bytes * 3 });
    const auto consumer = queue.create_consumer();
    auto first = image("a");
    auto second = image("b");
    auto third = image("c");
    first.required = second.required = third.required = false;
    queue.replace_desired(consumer, { first, second, third }, 1);
    const auto initial = queue.dispatch(2);
    require(
        initial.size() == 2,
        "reserve resident capacity before admitting concurrent speculation"
    );
    require(queue.complete(initial[0].id, true, bytes, 3, 1), "first prefetch");
    require(
        queue.complete(initial[1].id, true, bytes, 4, 1), "second prefetch"
    );
    require(
        queue.dispatch(5).empty(), "full cache does not churn speculative work"
    );
    queue.set_limits({ 3, bytes, bytes * 3 }, 6);
    require(
        queue.observations().resident_bytes == bytes,
        "current speculative intent cannot pin data above the resident limit"
    );
    require(
        queue.take_evictions() == std::vector { first.resource },
        "evict least-recent speculative master"
    );
    require(
        queue.dispatch(7).empty(),
        "evicted speculation is not immediately rerendered"
    );
    third.required = true;
    queue.replace_desired(consumer, { first, second, third }, 8);
    const auto required = queue.dispatch(9);
    require(
        required.size() == 1 && required[0].resource == third.resource,
        "required promotion progresses despite speculative pressure"
    );
    require(
        queue.complete(required[0].id, true, bytes, 10, 1), "required promotion"
    );
    require(
        queue.observations().resident_bytes == bytes
            && queue.ready_size(third.resource),
        "required pixels displace speculation"
    );
    require(queue.dispatch(11).empty(), "remaining speculation stays bounded");
    queue.set_limits({ 3, bytes * 3, bytes * 3 }, 12);
    const auto recovery = queue.dispatch(13);
    require(recovery.size() == 2, "budget recovery resumes useful speculation");
    for (const auto& job : recovery)
        require(
            queue.complete(job.id, true, bytes, 14, 1), "recovered prefetch"
        );
    require(
        queue.dispatch(15).empty() && queue.observations().failed_jobs == 0,
        "resource pressure is not an SVG failure or retry loop"
    );
}

void speculative_admission_reclaims_unused_cache() {
    constexpr std::uint64_t bytes = 62500;
    rasterflow::scheduler queue({ 1, bytes, 100000000 });
    const auto consumer = queue.create_consumer();
    queue.replace_desired(consumer, { image("a") }, 1);
    auto job = queue.dispatch(2).at(0);
    require(queue.complete(job.id, true, bytes, 3, 1), "warm reusable cache");
    auto impossible = image("z", 1000);
    impossible.required = false;
    queue.replace_desired(consumer, { impossible }, 4);
    require(
        queue.dispatch(5).empty() && queue.ready_size(image("a").resource),
        "an impossible prefetch does not flush reusable cached pixels"
    );
    auto next = image("b");
    next.required = false;
    queue.replace_desired(consumer, { next }, 6);
    job = queue.dispatch(7).at(0);
    require(
        !queue.ready_size(image("a").resource),
        "unused cache releases room for new speculative demand"
    );
    require(
        job.resource == next.resource
            && queue.complete(job.id, true, bytes, 8, 1),
        "new speculation can use reclaimed capacity"
    );
    auto large = next;
    large.physical_size = { 1000, 1000 };
    queue.replace_desired(consumer, { image("b"), large }, 9);
    require(
        queue.dispatch(10).empty() && queue.ready_size(next.resource),
        "speculative growth cannot consume unlimited residency or discard "
        "useful pixels"
    );
    require(
        queue.observations().resident_bytes == bytes,
        "required size stays resident"
    );
}

void expected_use_is_distinct_from_deadlines() {
    const auto first_job
        = [](rasterflow::image_demand first, rasterflow::image_demand second) {
              rasterflow::scheduler queue({ 1, 10000000, 10000000 });
              const auto consumer = queue.create_consumer();
              queue.replace_desired(
                  consumer, { std::move(first), std::move(second) }, 1
              );
              return queue.dispatch(2).at(0);
          };
    auto later = image("a");
    auto sooner = image("z");
    later.expected_use_us = 1000000;
    sooner.expected_use_us = 10000;
    require(
        first_job(later, sooner).resource == sooner.resource,
        "earlier anticipated use orders otherwise equal required work"
    );
    later.required = sooner.required = false;
    require(
        first_job(later, sooner).resource == sooner.resource,
        "expected-use hints order bounded speculation too"
    );
    later.required = true;
    sooner.priority = 1000;
    sooner.expected_use_us = -10000;
    require(
        first_job(later, sooner).resource == later.resource,
        "a speculative prediction never overrides required work"
    );
    sooner.required = true;
    later.priority = 1001;
    require(
        first_job(later, sooner).resource == later.resource,
        "explicit priority precedes use hints"
    );
    later.priority = sooner.priority = 0;
    later.deadline_us = 20000;
    sooner.deadline_us = 30000;
    require(
        first_job(later, sooner).resource == later.resource,
        "expected use does not replace deadline ordering"
    );
    sooner.deadline_us.reset();
    require(
        first_job(later, sooner).resource == later.resource,
        "an expected-use hint is not promoted to a delivery deadline"
    );
    later.deadline_us.reset();
    sooner.expected_use_us = std::numeric_limits<std::int64_t>::min();
    require(
        first_job(later, sooner).resource == sooner.resource,
        "cost adjustment saturates at the monotonic time minimum"
    );
    rasterflow::scheduler shared({ 1, 10000000, 10000000 });
    const auto first = shared.create_consumer();
    const auto second = shared.create_consumer();
    auto distant = image("a");
    distant.expected_use_us = 100000;
    auto imminent = distant;
    imminent.expected_use_us = 5000;
    auto other = image("b");
    other.expected_use_us = 10000;
    shared.replace_desired(first, { distant, other }, 1);
    shared.replace_desired(second, { imminent }, 2);
    require(
        shared.dispatch(3).at(0).resource == imminent.resource,
        "shared work uses the earliest current consumer hint"
    );
    rasterflow::scheduler withdrawn({ 1, 10000000, 10000000 });
    const auto keeper = withdrawn.create_consumer();
    const auto retiring = withdrawn.create_consumer();
    withdrawn.replace_desired(keeper, { distant, other }, 1);
    withdrawn.replace_desired(retiring, { imminent }, 2);
    withdrawn.retire_consumer(retiring, 3);
    require(
        withdrawn.dispatch(4).at(0).resource == other.resource,
        "withdrawal removes an obsolete early-use hint"
    );
    require(
        first_job(distant, image("b")).resource == distant.resource,
        "a future hint orders work without delaying idle dispatch"
    );

    rasterflow::scheduler measured({ 1, 10000000, 10000000 });
    const auto consumer = measured.create_consumer();
    measured.replace_desired(consumer, { image("a"), image("b") }, 1);
    auto job = measured.dispatch(2).at(0);
    require(measured.complete(job.id, true, 62500, 3, 10), "measure fast work");
    job = measured.dispatch(4).at(0);
    require(
        measured.complete(job.id, true, 62500, 5, 1000), "measure slow work"
    );
    auto fast = image("a", 200);
    auto slow = image("b", 200);
    fast.expected_use_us = 10000;
    slow.expected_use_us = 10100;
    measured.replace_desired(consumer, { fast, slow }, 6);
    require(
        measured.dispatch(7).at(0).resource == slow.resource,
        "observed cost adjusts expected-use start order"
    );
}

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

void inspection_admission_order_and_failure_are_explicit() {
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

void unused_resource_records_are_reclaimed() {
    rasterflow::scheduler queue({ 1, 0, 1000000 });
    const auto consumer = queue.create_consumer();
    for (int cycle = 0; cycle < 256; ++cycle) {
        const auto desired = image("turnover-" + std::to_string(cycle));
        queue.replace_desired(consumer, { desired }, 1);
        require(queue.observations().resource_records == 1, "current record");
        queue.replace_desired(consumer, {}, 2);
        require(
            queue.observations().resource_records == 0,
            "withdrawn queued resource does not retain historical state"
        );
        queue.replace_desired(consumer, { desired }, 3);
        const auto canceled = queue.dispatch(4).at(0);
        queue.replace_desired(consumer, {}, 5);
        require(queue.observations().resource_records == 1, "running record");
        require(!queue.complete(canceled.id, true, 62500, 6, 1), "canceled");
        require(queue.observations().resource_records == 0, "acknowledged job");
        queue.replace_desired(consumer, { desired }, 7);
        const auto failed = queue.dispatch(8).at(0);
        require(!queue.complete(failed.id, false, 0, 9, 1), "failed");
        require(queue.observations().resource_records == 1, "current failure");
        require(queue.dispatch(10).empty(), "failed demand does not spin");
        queue.replace_desired(consumer, {}, 11);
        require(queue.observations().resource_records == 0, "retired failure");
        queue.replace_desired(consumer, { desired }, 12);
        const auto ready = queue.dispatch(13).at(0);
        require(queue.complete(ready.id, true, 62500, 14, 1), "current pixels");
        require(queue.observations().resource_records == 1, "required master");
        queue.replace_desired(consumer, {}, 15);
        require(queue.observations().resource_records == 0, "evicted record");
        require(
            queue.take_evictions() == std::vector { desired.resource },
            "record retirement preserves executor eviction notification"
        );
    }
    require(queue.observations().completed_jobs == 256, "turnover successes");
    require(queue.observations().failed_jobs == 256, "turnover failures");
}

void admission_constraints_follow_current_decisions() {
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

}

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--fairness-order")
            return fairness_order_oracle(std::cin, std::cout);
        if (argc == 2 && std::string_view(argv[1]) == "--bypass-examples")
            return bypass_model_examples(std::cout);
        if (argc != 1)
            throw std::invalid_argument("unknown scheduler test argument");
        deferred_preparation_inherits_live_work_class();
        preparation_promotion_and_withdrawal_follow_shared_owners();
        preparation_hints_and_budget_are_live();
        required_registration_remains_explicit_and_idempotent();
        inspection_jobs_share_capacity_and_lifetime();
        inspection_admission_order_and_failure_are_explicit();
        unused_resource_records_are_reclaimed();
        admission_constraints_follow_current_decisions();
        expected_use_is_distinct_from_deadlines();
        required_pixels_do_not_pin_a_speculative_size();
        speculative_residency_is_bounded();
        speculative_admission_reclaims_unused_cache();
        maintenance_does_not_compete_with_required_work();
        required_size_precedes_speculative_upgrade();
        source_work_competes_with_independent_rasters();
        raster_work_waits_for_its_source();
        source_preparation_uses_global_admission();
        resolution_window_drops_historical_maximum();
        speculative_size_cannot_starve_required_content();
        geometry();
        shared_demand();
        cancellation_and_returning_demand();
        generations_and_growth();
        admission_and_priority();
        sustained_higher_priority_arrivals_expose_fairness_limit();
        equal_rank_arrivals_preserve_queue_age();
        deadlines_and_hints_precede_age_within_priority();
        priority_order_preserves_admission_constraints();
        failure_and_atomic_validation();
        std::cout << 29 + scheduler_trace_test_groups()
                + operation_cost_test_groups() + fairness_oracle_test_groups()
                + obligation_test_groups() + bypass_test_groups()
                  << " scheduler groups passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
