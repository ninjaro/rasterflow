#include "policy_workload.hpp"
#include "rasterflow/detail/obligations.hpp"
#include "rasterflow/scheduler_trace.hpp"

#include <array>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using access = rasterflow::detail::scheduler_access;
using rasterflow::consumer_handle;
using rasterflow::job_operation;
using rasterflow::scheduler;

void check(bool condition, const char* reason) {
    if (!condition)
        throw std::runtime_error(reason);
}

rasterflow::image_demand
image(std::string source, int side = 100, int priority = 0) {
    return { { std::move(source), "face", {} },
             { side, side },
             1.0,
             true,
             priority,
             std::nullopt };
}

access::obligation entry(const scheduler& policy, consumer_handle owner) {
    for (const auto& item : access::obligations(policy))
        if (item.owner == owner)
            return item;
    throw std::runtime_error("missing expected bypass obligation");
}

void finish(
    scheduler& policy, const rasterflow::render_job& job, std::int64_t now
) {
    check(
        policy.complete(job.id, true, job.reserved_bytes, now, 1),
        "bypass fixture completion"
    );
}

std::vector<std::uint64_t> coadmission_and_polls() {
    constexpr std::uint64_t bytes = 62500; // normalized 100px square
    scheduler policy({ 2, 0, bytes * 3 });
    const auto waiting = policy.create_consumer();
    const auto coowner = policy.create_consumer();
    const auto first = policy.create_consumer();
    const auto second = policy.create_consumer();
    auto low = image("low", 100, -1);
    policy.replace_desired(waiting, { low }, 1);
    policy.replace_desired(coowner, { low }, 1);
    const auto shared_ticket = entry(policy, coowner).ticket;
    const auto ticket = entry(policy, waiting).ticket;
    policy.replace_desired(first, { image("a", 100, 1) }, 1);
    policy.replace_desired(second, { image("b", 100, 1) }, 1);
    const auto jobs = policy.dispatch(2);
    check(jobs.size() == 2, "two ordinary admissions fit");
    // The first admission left a worker and bytes: only the second postpones
    // low.
    check(
        entry(policy, waiting).required_bypasses == 1,
        "co-admissible work must not be counted twice"
    );
    check(
        entry(policy, first).required_bypasses == 0
            && entry(policy, second).required_bypasses == 0,
        "shared/self/already admitted work cannot accrue bypasses"
    );
    check(
        entry(policy, coowner).required_bypasses == 1
            && shared_ticket != ticket,
        "a coalesced waiting owner gets one independent count, not one per "
        "demand copy"
    );
    std::vector<std::uint64_t> result { 1 };
    for (int repeat = 0; repeat < 20; ++repeat) {
        low.deadline_us = repeat;
        low.expected_use_us = 20 - repeat;
        policy.replace_desired(waiting, { low, low }, 3 + repeat);
        check(
            policy.dispatch(3 + repeat).empty(),
            "occupied worker polls stay idle"
        );
    }
    check(
        entry(policy, waiting).ticket == ticket
            && entry(policy, waiting).required_bypasses == 1,
        "polls/clock/hints/duplicate refreshes must not age obligations"
    );
    result.push_back(entry(policy, waiting).required_bypasses);
    finish(policy, jobs[0], 30);
    policy.replace_desired(first, { image("c", 100, 1) }, 31);
    const auto next = policy.dispatch(32).at(0);
    check(
        next.resource.source_id == "c",
        "accounting must not change priority order"
    );
    result.push_back(entry(policy, waiting).required_bypasses);
    check(
        result == std::vector<std::uint64_t> { 1, 1, 2 },
        "actual admission must age the waiting ticket once"
    );
    check(
        entry(policy, waiting).speculative_interference == 0,
        "required versus speculative counts distinct"
    );
    check(
        entry(policy, coowner).required_bypasses == 2,
        "every coalesced owner is accounted independently"
    );
    policy.retire_consumer(waiting, 33);
    check(
        entry(policy, coowner).ticket == shared_ticket
            && entry(policy, coowner).required_bypasses == 2,
        "retiring one shared owner must preserve the survivor's accounting"
    );
    return result;
}

std::vector<std::uint64_t> alternating_memory_admissions(bool speculative) {
    const auto capacity
        = rasterflow::pixel_bytes(rasterflow::normalized_size(150, 150, 1.0));
    scheduler policy({ 2, capacity, capacity });
    const std::array owners { policy.create_consumer(),
                              policy.create_consumer() };
    for (std::size_t slot = 0; slot < owners.size(); ++slot) {
        auto small = image("initial-" + std::to_string(slot));
        small.required = !speculative;
        policy.replace_desired(owners[slot], { small }, 1);
    }
    auto active = policy.dispatch(2);
    check(
        active.size() == 2, "memory witness has two running small operations"
    );
    const auto waiting = policy.create_consumer();
    policy.replace_desired(
        waiting, { image("large", 150, std::numeric_limits<int>::max()) }, 3
    );
    const auto ticket = entry(policy, waiting).ticket;
    std::vector<std::uint64_t> result;
    for (std::size_t turn = 0; turn < 16; ++turn) {
        const auto now = static_cast<std::int64_t>(4 + turn * 3);
        const auto slot = turn % owners.size();
        finish(policy, active[slot], now);
        auto next = image("turn-" + std::to_string(turn));
        next.required = !speculative;
        policy.replace_desired(owners[slot], { next }, now + 1);
        const auto jobs = policy.dispatch(now + 2);
        check(
            jobs.size() == 1 && jobs[0].resource == next.resource,
            "memory starvation behavior must remain unchanged"
        );
        active[slot] = jobs[0];
        const auto observation = entry(policy, waiting);
        check(
            observation.ticket == ticket,
            "capacity contention cannot replace the ticket"
        );
        check(
            observation.required_bypasses == (speculative ? 0 : turn + 1)
                && observation.speculative_interference
                    == (speculative ? turn + 1 : 0),
            "temporarily occupied capacity must count each actual competing "
            "admission"
        );
        if (speculative)
            check(
                access::obligations(policy).size() == 1,
                "speculation must never own tickets"
            );
        result.push_back(
            speculative ? observation.speculative_interference
                        : observation.required_bypasses
        );
        static_cast<void>(policy.take_evictions());
    }
    for (const auto owner : owners)
        policy.retire_consumer(owner, 60);
    for (const auto& job : active)
        check(
            !policy.complete(job.id, true, job.reserved_bytes, 61, 1),
            "canceled work cannot publish"
        );
    const auto large = policy.dispatch(62).at(0);
    check(
        large.resource.source_id == "large",
        "large target still runs only after ordinary capacity drains"
    );
    check(
        entry(policy, waiting).required_bypasses == (speculative ? 0 : 16),
        "serving admission cannot count itself"
    );
    finish(policy, large, 63);
    check(access::obligations(policy).empty(), "completed counters reclaimed");
    return result;
}

std::vector<std::uint64_t> dependency_chain_inherits_counts() {
    scheduler policy({ 1, 1000000, 1000000 });
    policy.prepare_source(
        "cold", 100, 1, rasterflow::preparation_intent::deferred
    );
    const auto waiting = policy.create_consumer();
    const auto other = policy.create_consumer();
    const auto desired = image("cold");
    access::intent intent { { desired.resource, job_operation::rasterize,
                              desired.physical_size },
                            job_operation::inspect_element };
    access::replace_obligations(policy, waiting, { intent });
    policy.replace_inspections(
        waiting, { { desired.resource, job_operation::inspect_element } }, 2
    );
    const auto original = entry(policy, waiting).ticket;
    std::vector<std::uint64_t> result;
    for (int stage = 0; stage < 3; ++stage) {
        const auto now = 3 + stage * 10;
        policy.replace_desired(
            other, { image("urgent-" + std::to_string(stage), 100, 1) }, now
        );
        const auto urgent = policy.dispatch(now + 1).at(0);
        check(
            urgent.operation == job_operation::rasterize,
            "required urgency still wins"
        );
        result.push_back(entry(policy, waiting).required_bypasses);
        check(
            result.back() == static_cast<std::uint64_t>(stage) + 1,
            "counter follows next live dependency"
        );
        finish(policy, urgent, now + 2);
        policy.replace_desired(other, {}, now + 3);
        const auto own = policy.dispatch(now + 4).at(0);
        check(
            entry(policy, waiting).required_bypasses == result.back(),
            "shared own dependency cannot increment its counter"
        );
        finish(policy, own, now + 5);
        if (stage == 1) {
            check(
                !entry(policy, waiting).frontier,
                "post-inspection handoff is not an accounting candidate"
            );
            policy.replace_desired(
                other, { image("handoff", 100, 1) }, now + 6
            );
            const auto gap = policy.dispatch(now + 7).at(0);
            check(
                entry(policy, waiting).required_bypasses == result.back(),
                "handoff gap cannot accrue bypasses"
            );
            finish(policy, gap, now + 8);
            policy.replace_desired(other, {}, now + 9);
            intent.dependency = job_operation::rasterize;
            access::replace_obligations(policy, waiting, { intent });
            policy.replace_desired(waiting, { desired }, now + 9);
            policy.replace_inspections(waiting, {}, now + 9);
        }
        if (stage != 2)
            check(
                entry(policy, waiting).ticket == original
                    && entry(policy, waiting).required_bypasses
                        == result.back(),
                "handoff/own completion must preserve cumulative counts"
            );
    }
    check(
        access::obligations(policy).empty(),
        "completed chain retains no accounting history"
    );
    return result;
}

void hard_infeasibility_and_coalesced_size_are_distinct() {
    scheduler policy({ 1, 0, 62500 });
    const auto feasible = policy.create_consumer();
    const auto oversized = policy.create_consumer();
    const auto other = policy.create_consumer();
    policy.replace_desired(feasible, { image("shared") }, 1);
    policy.replace_desired(oversized, { image("shared", 200) }, 1);
    policy.prepare_source("oversized-source", 62501, 1);
    policy.replace_desired(other, { image("other", 100, 1) }, 1);
    auto job = policy.dispatch(2).at(0);
    check(
        entry(policy, feasible).required_bypasses == 0
            && entry(policy, oversized).required_bypasses == 0,
        "permanently oversized shared operation is not temporary capacity "
        "contention"
    );
    for (const auto& item : access::obligations(policy))
        check(
            item.required_bypasses == 0,
            "oversized preparation must not accrue bypasses"
        );
    finish(policy, job, 3);
    policy.retire_consumer(oversized, 4);
    policy.replace_desired(other, { image("next", 100, 1) }, 5);
    job = policy.dispatch(6).at(0);
    check(
        entry(policy, feasible).required_bypasses == 1,
        "removing oversized co-owner restores shared candidate feasibility"
    );
    const auto before_limits = entry(policy, feasible);
    policy.set_limits({ 1, 0, 62499 }, 6);
    check(
        entry(policy, feasible).ticket == before_limits.ticket
            && entry(policy, feasible).required_bypasses == 1,
        "temporary limit changes cannot erase a continuously live accounting "
        "lifetime"
    );
    policy.set_limits({ 1, 0, 62500 }, 6);
    finish(policy, job, 7);
    policy.replace_desired(other, {}, 8);
    const auto own = policy.dispatch(9).at(0);
    check(
        own.resource.source_id == "shared",
        "zero resident budget is soft for required work"
    );
    finish(policy, own, 10);
}

void shared_owners_partial_delivery_and_running_work() {
    scheduler policy({ 2, 1000000, 1000000 });
    const auto first = policy.create_consumer();
    const auto second = policy.create_consumer();
    const auto urgent = policy.create_consumer();
    policy.replace_desired(first, { image("shared") }, 1);
    policy.replace_desired(second, { image("shared") }, 1);
    const auto shared = policy.dispatch(2).at(0);
    check(
        policy.observations().running_jobs == 1,
        "coalesced owners dispatch once"
    );
    policy.replace_desired(second, { image("shared", 200) }, 3);
    const auto large = entry(policy, second);
    policy.replace_desired(urgent, { image("urgent", 100, 1) }, 4);
    const auto other = policy.dispatch(5).at(0);
    check(
        entry(policy, first).required_bypasses == 0
            && entry(policy, second).required_bypasses == 0,
        "running own resource, even insufficient size, waits for "
        "acknowledgement rather than competing"
    );
    finish(policy, shared, 6);
    check(
        entry(policy, second).ticket == large.ticket,
        "smaller shared delivery must retain larger obligation"
    );
    policy.replace_desired(first, {}, 7);
    policy.retire_consumer(first, 8);
    finish(policy, other, 9);
    policy.set_limits({ 1, 1000000, 1000000 }, 10);
    policy.replace_desired(urgent, { image("another", 100, 1) }, 11);
    const auto next = policy.dispatch(12).at(0);
    check(
        entry(policy, second).required_bypasses == 1,
        "larger remaining request begins counting after previous raster "
        "completes"
    );
    policy.retire_consumer(urgent, 13);
    check(
        !policy.complete(next.id, true, next.reserved_bytes, 14, 1),
        "unrelated cancellation acknowledgement"
    );
    const auto own = policy.dispatch(15).at(0);
    finish(policy, own, 16);
    check(access::obligations(policy).empty(), "all shared accounting retired");
}

void retirement_resets_counts_and_saturation_is_independent() {
    scheduler policy({ 1, 1000000, 1000000 });
    const auto waiting = policy.create_consumer();
    const auto other = policy.create_consumer();
    auto desired = image("low");
    policy.replace_desired(waiting, { desired }, 1);
    policy.replace_desired(other, { image("urgent", 100, 1) }, 1);
    const auto job = policy.dispatch(2).at(0);
    const auto old = entry(policy, waiting);
    check(old.required_bypasses == 1, "one initial bypass");
    desired.required = false;
    policy.replace_desired(waiting, { desired }, 3);
    desired.required = true;
    desired.resource.source_id = "new-source";
    policy.replace_desired(waiting, { desired }, 4);
    check(
        entry(policy, waiting).ticket > old.ticket
            && entry(policy, waiting).required_bypasses == 0,
        "demotion/replacement must not leak historical counts"
    );
    finish(policy, job, 5);
    policy.retire_consumer(other, 6);
    const auto failed = policy.dispatch(7).at(0);
    check(
        !policy.complete(failed.id, false, 0, 8, 1), "failed current operation"
    );
    check(access::obligations(policy).empty(), "failure reclaims accounting");
    policy.replace_desired(waiting, { desired }, 9);
    check(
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
    check(
        copy.required_bypasses == std::numeric_limits<std::uint64_t>::max()
            && copy.speculative_interference
                == std::numeric_limits<std::uint64_t>::max(),
        "both counters saturate deterministically without wraparound"
    );
    policy.retire_consumer(waiting, 10);
    check(
        access::obligations(policy).empty(), "consumer lifetime bounds counters"
    );
}

void sustained_required_arrivals_preserve_the_original_limitation() {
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
        check(
            job.resource == desired.resource,
            "counters must not protect persistent work yet"
        );
        finish(policy, job, now + 2);
        const auto observation = entry(policy, waiting);
        check(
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
    check(
        own.resource.source_id == "persistent",
        "persistent work runs only after competing arrivals stop"
    );
    finish(policy, own, 304);
    check(
        access::obligations(policy).empty(),
        "retired 100-bypass history must be reclaimed"
    );
}

void ranked_maintenance_is_required_interference() {
    scheduler policy({ 1, 1000000, 1000000 });
    const auto maintaining = policy.create_consumer();
    const auto waiting = policy.create_consumer();
    auto ready = image("maintenance", 100, 10);
    policy.replace_desired(maintaining, { ready }, 1);
    finish(policy, policy.dispatch(2).at(0), 3);
    ready.physical_size = { 115, 115 };
    policy.replace_desired(maintaining, { ready }, 4);
    check(
        access::obligations(policy).empty(),
        "usable headroom maintenance owns no required ticket"
    );
    policy.replace_desired(waiting, { image("waiting") }, 5);
    const auto job = policy.dispatch(6).at(0);
    check(
        job.resource == ready.resource
            && entry(policy, waiting).required_bypasses == 1
            && entry(policy, waiting).speculative_interference == 0,
        "accounting must follow Core's unchanged required dispatch class, "
        "including headroom maintenance"
    );
    finish(policy, job, 7);
    finish(policy, policy.dispatch(8).at(0), 9);
    check(
        access::obligations(policy).empty(),
        "maintenance accounting retires with the waiting target"
    );
}

void shared_catalogue_advances_geometry_without_a_bypass() {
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
    check(
        jobs.size() == 2
            && jobs[0].operation == job_operation::enumerate_elements
            && jobs[1].resource.source_id == "urgent",
        "catalogue/ordinary priority order is preserved"
    );
    check(
        entry(policy, inspecting).required_bypasses == 0
            && entry(policy, waiting).required_bypasses == 1,
        "shared catalogue admission serves geometry, not unrelated images"
    );
    finish(policy, jobs[1], 6);
    policy.replace_desired(arriving, { image("next", 100, 1) }, 7);
    const auto next = policy.dispatch(8).at(0);
    check(
        next.resource.source_id == "next"
            && entry(policy, inspecting).required_bypasses == 0
            && entry(policy, waiting).required_bypasses == 2,
        "running catalogue serves geometry across dispatch calls"
    );
    finish(policy, next, 9);
    check(
        !policy.complete(jobs[0].id, false, 0, 10, 1),
        "catalogue failure remains an ordinary metadata completion"
    );
    policy.replace_desired(arriving, { image("after-failure", 100, 1) }, 11);
    const auto last = policy.dispatch(12);
    check(
        last.size() == 2 && last[1].operation == job_operation::inspect_element
            && entry(policy, inspecting).ticket == ticket
            && entry(policy, inspecting).required_bypasses == 0,
        "failed catalogue restores independent co-admissible inspection"
    );
    for (const auto& job : last)
        finish(policy, job, 13);
    check(
        !policy.dispatch(14).empty(),
        "unrelated waiting image remains ordinary dispatch work"
    );
}

void public_workload_is_deterministic() {
    const auto first = rasterflow::test::measure_policy(16, 10);
    const auto second = rasterflow::test::measure_policy(16, 10);
    check(
        first.admitted == 16 && second.admitted == 16
            && first.fingerprint == second.fingerprint,
        "public-API overhead fixture must preserve deterministic complete job "
        "fingerprints"
    );
}

#ifndef NDEBUG
void debug_replay_checks_counters() {
    rasterflow::diagnostics::recording_scheduler policy({ 1, 0, 1000000 });
    policy.start_recording();
    const auto low = policy.create_consumer();
    const auto high = policy.create_consumer();
    policy.replace_desired(low, { image("low") }, 1);
    policy.replace_desired(high, { image("high", 100, 1) }, 1);
    static_cast<void>(policy.dispatch(2));
    auto trace = policy.finish_recording();
    check(
        rasterflow::diagnostics::replay(trace).matched,
        "new counters replay deterministically"
    );
    auto& observations = trace.events.back().output.obligations;
    check(
        observations.at(0).required_bypasses == 1,
        "capture contains actual bypass count"
    );
    ++observations.at(0).required_bypasses;
    check(
        !rasterflow::diagnostics::replay(trace).matched,
        "counter corruption must fail replay"
    );
}
#endif
}

int bypass_test_groups() {
    static_cast<void>(coadmission_and_polls());
    static_cast<void>(alternating_memory_admissions(false));
    static_cast<void>(alternating_memory_admissions(true));
    static_cast<void>(dependency_chain_inherits_counts());
    hard_infeasibility_and_coalesced_size_are_distinct();
    shared_owners_partial_delivery_and_running_work();
    retirement_resets_counts_and_saturation_is_independent();
    sustained_required_arrivals_preserve_the_original_limitation();
    public_workload_is_deterministic();
    ranked_maintenance_is_required_interference();
    shared_catalogue_advances_geometry_without_a_bypass();
#ifndef NDEBUG
    debug_replay_checks_counters();
    return 12;
#else
    return 11;
#endif
}

int bypass_model_examples(std::ostream& output) {
    for (const auto& [name, values] : std::array {
             std::pair { "workers", coadmission_and_polls() },
             std::pair { "memory", alternating_memory_admissions(false) },
             std::pair { "chain", dependency_chain_inherits_counts() } }) {
        output << name;
        for (const auto value : values)
            output << ' ' << value;
        output << '\n';
    }
    return 0;
}
