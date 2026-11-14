#include "scheduler_checks.hpp"

#include <limits>
#include <string>
#include <utility>

namespace scheduler_test {

void priority_arrivals_expose_fairness_limit() {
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

void deadlines_and_hints_precede_age() {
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

void maintenance_yields_to_required_work() {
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

} // namespace scheduler_test
