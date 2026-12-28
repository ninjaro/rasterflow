#include "bypass_checks.hpp"
#include "policy_workload.hpp"
#include "rasterflow/scheduler_trace.hpp"

#include <limits>
#include <stdexcept>
#include <string>

namespace scheduler_test::bypass {
access::obligation entry(const scheduler& policy, consumer_handle owner) {
    for (const auto& item : access::obligations(policy))
        if (item.owner == owner)
            return item;
    throw std::runtime_error("missing expected bypass obligation");
}

void finish(
    scheduler& policy, const rasterflow::render_job& job, std::int64_t now
) {
    require(
        policy.complete(job.id, true, job.reserved_bytes, now, 1),
        "bypass fixture completion"
    );
}

void coalescing_preserves_hard_limits() {
    scheduler policy({ 1, 0, 62500 });
    const auto feasible = policy.create_consumer();
    const auto oversized = policy.create_consumer();
    const auto other = policy.create_consumer();
    policy.replace_desired(feasible, { image("shared") }, 1);
    policy.replace_desired(oversized, { image("shared", 200) }, 1);
    policy.prepare_source("oversized-source", 62501, 1);
    policy.replace_desired(other, { image("other", 100, 1) }, 1);
    auto job = policy.dispatch(2).at(0);
    require(
        entry(policy, feasible).required_bypasses == 0
            && entry(policy, oversized).required_bypasses == 0,
        "permanently oversized shared operation is not temporary capacity "
        "contention"
    );
    for (const auto& item : access::obligations(policy))
        require(
            item.required_bypasses == 0,
            "oversized preparation must not accrue bypasses"
        );
    finish(policy, job, 3);
    policy.retire_consumer(oversized, 4);
    policy.replace_desired(other, { image("next", 100, 1) }, 5);
    job = policy.dispatch(6).at(0);
    require(
        entry(policy, feasible).required_bypasses == 1,
        "removing oversized co-owner restores shared candidate feasibility"
    );
    const auto before_limits = entry(policy, feasible);
    policy.set_limits({ 1, 0, 62499 }, 6);
    require(
        entry(policy, feasible).ticket == before_limits.ticket
            && entry(policy, feasible).required_bypasses == 1,
        "temporary limit changes cannot erase a continuously live accounting "
        "lifetime"
    );
    policy.set_limits({ 1, 0, 62500 }, 6);
    finish(policy, job, 7);
    policy.replace_desired(other, {}, 8);
    const auto own = policy.dispatch(9).at(0);
    require(
        own.resource.source_id == "shared",
        "zero resident budget is soft for required work"
    );
    finish(policy, own, 10);
}

void shared_delivery_during_work() {
    scheduler policy({ 2, 1000000, 1000000 });
    const auto first = policy.create_consumer();
    const auto second = policy.create_consumer();
    const auto urgent = policy.create_consumer();
    policy.replace_desired(first, { image("shared") }, 1);
    policy.replace_desired(second, { image("shared") }, 1);
    const auto shared = policy.dispatch(2).at(0);
    require(
        policy.observations().running_jobs == 1,
        "coalesced owners dispatch once"
    );
    policy.replace_desired(second, { image("shared", 200) }, 3);
    const auto large = entry(policy, second);
    policy.replace_desired(urgent, { image("urgent", 100, 1) }, 4);
    const auto other = policy.dispatch(5).at(0);
    require(
        entry(policy, first).required_bypasses == 0
            && entry(policy, second).required_bypasses == 0,
        "running own resource, even insufficient size, waits for "
        "acknowledgement rather than competing"
    );
    finish(policy, shared, 6);
    require(
        entry(policy, second).ticket == large.ticket,
        "smaller shared delivery must retain larger obligation"
    );
    policy.replace_desired(first, {}, 7);
    policy.retire_consumer(first, 8);
    finish(policy, other, 9);
    policy.set_limits({ 1, 1000000, 1000000 }, 10);
    policy.replace_desired(urgent, { image("another", 100, 1) }, 11);
    const auto next = policy.dispatch(12).at(0);
    require(
        entry(policy, second).required_bypasses == 1,
        "larger remaining request begins counting after previous raster "
        "completes"
    );
    policy.retire_consumer(urgent, 13);
    require(
        !policy.complete(next.id, true, next.reserved_bytes, 14, 1),
        "unrelated cancellation acknowledgement"
    );
    const auto own = policy.dispatch(15).at(0);
    finish(policy, own, 16);
    require(
        access::obligations(policy).empty(), "all shared accounting retired"
    );
}

void retirement_and_counter_saturation() {
    scheduler policy({ 1, 1000000, 1000000 });
    const auto waiting = policy.create_consumer();
    const auto other = policy.create_consumer();
    auto desired = image("low");
    policy.replace_desired(waiting, { desired }, 1);
    policy.replace_desired(other, { image("urgent", 100, 1) }, 1);
    const auto job = policy.dispatch(2).at(0);
    const auto old = entry(policy, waiting);
    require(old.required_bypasses == 1, "one initial bypass");
    desired.required = false;
    policy.replace_desired(waiting, { desired }, 3);
    desired.required = true;
    desired.resource.source_id = "new-source";
    policy.replace_desired(waiting, { desired }, 4);
    require(
        entry(policy, waiting).ticket > old.ticket
            && entry(policy, waiting).required_bypasses == 0,
        "demotion/replacement must not leak historical counts"
    );
    finish(policy, job, 5);
    policy.retire_consumer(other, 6);
    const auto failed = policy.dispatch(7).at(0);
    require(
        !policy.complete(failed.id, false, 0, 8, 1), "failed current operation"
    );
    require(access::obligations(policy).empty(), "failure reclaims accounting");
    policy.replace_desired(waiting, { desired }, 9);
    require(
        entry(policy, waiting).required_bypasses == 0,
        "retry is a new accounting lifetime"
    );
    auto copy = entry(policy, waiting);
    copy.required_bypasses = std::numeric_limits<std::uint64_t>::max() - 1;
    copy.speculative_interference
        = std::numeric_limits<std::uint64_t>::max() - 1;
    for (int repeat = 0; repeat < 3; ++repeat) {
        copy.record_interference(true);
        copy.record_interference(false);
    }
    require(
        copy.required_bypasses == std::numeric_limits<std::uint64_t>::max()
            && copy.speculative_interference
                == std::numeric_limits<std::uint64_t>::max(),
        "both counters saturate deterministically without wraparound"
    );
    policy.retire_consumer(waiting, 10);
    require(
        access::obligations(policy).empty(), "consumer lifetime bounds counters"
    );
}

void strict_priority_can_starve() {
    scheduler policy({ 1, 0, 100000 });
    const auto waiting = policy.create_consumer();
    const auto arriving = policy.create_consumer();
    policy.replace_desired(waiting, { image("persistent") }, 1);
    const auto ticket = entry(policy, waiting).ticket;
    for (int turn = 0; turn < 100; ++turn) {
        const auto now = 2 + turn * 3;
        const auto desired = image("arrival-" + std::to_string(turn), 100, 1);
        policy.replace_desired(arriving, { desired }, now);
        const auto job = policy.dispatch(now + 1).at(0);
        require(
            job.resource == desired.resource,
            "counters must not protect persistent work yet"
        );
        finish(policy, job, now + 2);
        const auto observation = entry(policy, waiting);
        require(
            observation.ticket == ticket
                && observation.required_bypasses
                    == static_cast<std::uint64_t>(turn) + 1
                && observation.speculative_interference == 0,
            "continuous required arrivals must be counted without enforcing "
            "fairness"
        );
        static_cast<void>(policy.take_evictions());
    }
    policy.retire_consumer(arriving, 302);
    const auto own = policy.dispatch(303).at(0);
    require(
        own.resource.source_id == "persistent",
        "persistent work runs only after competing arrivals stop"
    );
    finish(policy, own, 304);
    require(
        access::obligations(policy).empty(),
        "retired 100-bypass history must be reclaimed"
    );
}

void maintenance_counts_as_interference() {
    scheduler policy({ 1, 1000000, 1000000 });
    const auto maintaining = policy.create_consumer();
    const auto waiting = policy.create_consumer();
    auto ready = image("maintenance", 100, 10);
    policy.replace_desired(maintaining, { ready }, 1);
    finish(policy, policy.dispatch(2).at(0), 3);
    ready.physical_size = { 115, 115 };
    policy.replace_desired(maintaining, { ready }, 4);
    require(
        access::obligations(policy).empty(),
        "usable headroom maintenance owns no required ticket"
    );
    policy.replace_desired(waiting, { image("waiting") }, 5);
    const auto job = policy.dispatch(6).at(0);
    require(
        job.resource == ready.resource
            && entry(policy, waiting).required_bypasses == 1
            && entry(policy, waiting).speculative_interference == 0,
        "accounting must follow Core's unchanged required dispatch class, "
        "including headroom maintenance"
    );
    finish(policy, job, 7);
    finish(policy, policy.dispatch(8).at(0), 9);
    require(
        access::obligations(policy).empty(),
        "maintenance accounting retires with the waiting target"
    );
}

void catalogue_advances_geometry() {
    scheduler policy({ 2, 1000000, 1000000 });
    policy.prepare_source("source", 100, 1);
    finish(policy, policy.dispatch(2).at(0), 3);
    const auto inspecting = policy.create_consumer();
    const auto cataloguing = policy.create_consumer();
    const auto arriving = policy.create_consumer();
    const auto waiting = policy.create_consumer();
    policy.replace_inspections(
        inspecting,
        { { { "source", "face", {} }, job_operation::inspect_element } }, 4
    );
    const auto ticket = entry(policy, inspecting).ticket;
    policy.replace_inspections(
        cataloguing,
        { { { "source", {}, {} },
            job_operation::enumerate_elements,
            true,
            10 } },
        4
    );
    policy.replace_desired(arriving, { image("urgent", 100, 1) }, 4);
    policy.replace_desired(waiting, { image("waiting", 100, -1) }, 4);
    const auto jobs = policy.dispatch(5);
    require(
        jobs.size() == 2
            && jobs[0].operation == job_operation::enumerate_elements
            && jobs[1].resource.source_id == "urgent",
        "catalogue/ordinary priority order is preserved"
    );
    require(
        entry(policy, inspecting).required_bypasses == 0
            && entry(policy, waiting).required_bypasses == 1,
        "shared catalogue admission serves geometry, not unrelated images"
    );
    finish(policy, jobs[1], 6);
    policy.replace_desired(arriving, { image("next", 100, 1) }, 7);
    const auto next = policy.dispatch(8).at(0);
    require(
        next.resource.source_id == "next"
            && entry(policy, inspecting).required_bypasses == 0
            && entry(policy, waiting).required_bypasses == 2,
        "running catalogue serves geometry across dispatch calls"
    );
    finish(policy, next, 9);
    require(
        !policy.complete(jobs[0].id, false, 0, 10, 1),
        "catalogue failure remains an ordinary metadata completion"
    );
    policy.replace_desired(arriving, { image("after-failure", 100, 1) }, 11);
    const auto last = policy.dispatch(12);
    require(
        last.size() == 2 && last[1].operation == job_operation::inspect_element
            && entry(policy, inspecting).ticket == ticket
            && entry(policy, inspecting).required_bypasses == 0,
        "failed catalogue restores independent co-admissible inspection"
    );
    for (const auto& job : last)
        finish(policy, job, 13);
    require(
        !policy.dispatch(14).empty(),
        "unrelated waiting image remains ordinary dispatch work"
    );
}

void deterministic_workload() {
    const auto first = rasterflow::test::measure_policy(16, 10);
    const auto second = rasterflow::test::measure_policy(16, 10);
    require(
        first.admitted == 16 && second.admitted == 16
            && first.fingerprint == second.fingerprint,
        "public-API overhead fixture must preserve deterministic complete job "
        "fingerprints"
    );
}

#ifndef NDEBUG
void replay_checks_counters() {
    rasterflow::diagnostics::recording_scheduler policy({ 1, 0, 1000000 });
    policy.start_recording();
    const auto low = policy.create_consumer();
    const auto high = policy.create_consumer();
    policy.replace_desired(low, { image("low") }, 1);
    policy.replace_desired(high, { image("high", 100, 1) }, 1);
    static_cast<void>(policy.dispatch(2));
    auto trace = policy.finish_recording();
    require(
        rasterflow::diagnostics::replay(trace).matched,
        "new counters replay deterministically"
    );
    auto& observations = trace.events.back().output.obligations;
    require(
        observations.at(0).required_bypasses == 1,
        "capture contains actual bypass count"
    );
    ++observations.at(0).required_bypasses;
    require(
        !rasterflow::diagnostics::replay(trace).matched,
        "counter corruption must fail replay"
    );
}
#endif
}

int bypass_test_groups() {
    using namespace scheduler_test::bypass;
    bound_serves_waiting_jobs();
    protection_drains_speculation();
    protection_follows_dependencies();
    protection_order_and_feasibility();
    promotion_drains_same_dispatch();
    only_unbounded_arrivals_starve();
    static_cast<void>(coadmission_and_polls());
    static_cast<void>(alternating_memory_admissions(false));
    static_cast<void>(alternating_memory_admissions(true));
    static_cast<void>(dependencies_inherit_counts());
    coalescing_preserves_hard_limits();
    shared_delivery_during_work();
    retirement_and_counter_saturation();
    strict_priority_can_starve();
    deterministic_workload();
    maintenance_counts_as_interference();
    catalogue_advances_geometry();
#ifndef NDEBUG
    replay_checks_counters();
    protection_replays();
    return 19;
#else
    return 17;
#endif
}
