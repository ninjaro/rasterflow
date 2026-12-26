#include "policy_workload.hpp"
#include "rasterflow/detail/obligations.hpp"
#include "rasterflow/scheduler_trace.hpp"

#include <algorithm>
#include <array>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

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

rasterflow::scheduler_limits
bounded(std::uint64_t bound, std::uint64_t in_flight = 100000) {
    return { 1, 0, in_flight, bound };
}

void bound_serves_sustained_required_arrivals() {
    for (const std::uint64_t bound : { 1, 2, 5, 10 }) {
        scheduler policy(bounded(bound));
        const auto waiting = policy.create_consumer();
        const auto arriving = policy.create_consumer();
        policy.replace_desired(waiting, { image("persistent") }, 1);
        std::int64_t now = 2;
        for (std::uint64_t turn = 0; turn < bound; ++turn, now += 3) {
            const auto next = image("arrival-" + std::to_string(turn), 100, 1);
            policy.replace_desired(arriving, { next }, now);
            const auto job = policy.dispatch(now + 1).at(0);
            check(
                job.resource == next.resource,
                "higher priority keeps winning before the bound"
            );
            finish(policy, job, now + 2);
            check(
                entry(policy, waiting).protection.has_value()
                    == (turn + 1 == bound),
                "protection begins at the B-th bypass, not earlier"
            );
        }
        const auto late = image("arrival-late", 100, 1);
        policy.replace_desired(arriving, { late }, now);
        const auto own = policy.dispatch(now + 1).at(0);
        check(
            own.resource.source_id == "persistent"
                && entry(policy, waiting).required_bypasses == bound
                && entry(policy, waiting).protection == 1U,
            "after exactly B bypasses the persistent request is admitted"
        );
        finish(policy, own, now + 2);
        const auto after = policy.dispatch(now + 3).at(0);
        check(
            after.resource == late.resource,
            "the postponed arrival is delayed, not lost"
        );
        finish(policy, after, now + 4);
        check(
            access::obligations(policy).empty(),
            "served tickets retain no protection history"
        );
    }
}

void protection_drains_speculative_memory_interference() {
    const auto capacity
        = rasterflow::pixel_bytes(rasterflow::normalized_size(150, 150, 1.0));
    constexpr std::uint64_t bound = 4;
    scheduler policy({ 2, capacity, capacity, bound });
    const std::array owners { policy.create_consumer(),
                              policy.create_consumer() };
    const auto speculative = [](std::string source) {
        auto result = image(std::move(source));
        result.required = false;
        return result;
    };
    for (std::size_t slot = 0; slot < owners.size(); ++slot)
        policy.replace_desired(
            owners[slot], { speculative("initial-" + std::to_string(slot)) }, 1
        );
    auto active = policy.dispatch(2);
    check(active.size() == 2, "two small speculative operations run");
    const auto waiting = policy.create_consumer();
    const auto large = image("large", 150, std::numeric_limits<int>::max());
    policy.replace_desired(waiting, { large }, 3);
    std::int64_t now = 4;
    for (std::size_t turn = 0; turn < bound; ++turn, now += 3) {
        const auto slot = turn % owners.size();
        finish(policy, active[slot], now);
        const auto next = speculative("turn-" + std::to_string(turn));
        policy.replace_desired(owners[slot], { next }, now + 1);
        const auto jobs = policy.dispatch(now + 2);
        check(
            jobs.size() == 1 && jobs[0].resource == next.resource,
            "speculation fits beside running work before the bound"
        );
        active[slot] = jobs[0];
        static_cast<void>(policy.take_evictions());
    }
    check(
        entry(policy, waiting).speculative_interference == bound,
        "speculative interference counts toward the bound"
    );
    finish(policy, active[0], now);
    policy.replace_desired(owners[0], { speculative("blocked") }, now + 1);
    check(
        policy.dispatch(now + 2).empty(),
        "protected required work drains capacity instead of admitting "
        "speculation"
    );
    check(
        entry(policy, waiting).protection.has_value()
            && policy.constraint_for(large.resource)
                == rasterflow::admission_constraint::in_flight_budget,
        "the drained target reports its capacity wait"
    );
    finish(policy, active[1], now + 3);
    const auto served = policy.dispatch(now + 4);
    check(
        served.size() == 1 && served[0].resource == large.resource,
        "the protected target is admitted once running work drains"
    );
    finish(policy, served[0], now + 5);
}

void protection_follows_the_dependency_chain() {
    scheduler policy(bounded(1, 1000000));
    policy.prepare_source(
        "cold", 100, 1, rasterflow::preparation_intent::deferred
    );
    const auto waiting = policy.create_consumer();
    const auto arriving = policy.create_consumer();
    policy.replace_desired(waiting, { image("cold") }, 2);
    check(
        entry(policy, waiting).frontier == job_operation::prepare_source,
        "cold image first needs its source"
    );
    policy.replace_desired(arriving, { image("urgent-0", 100, 1) }, 3);
    finish(policy, policy.dispatch(4).at(0), 5);
    policy.replace_desired(arriving, { image("urgent-1", 100, 1) }, 6);
    const auto preparation = policy.dispatch(7).at(0);
    check(
        preparation.operation == job_operation::prepare_source
            && preparation.resource.source_id == "cold",
        "protection transfers to the source dependency"
    );
    finish(policy, preparation, 8);
    policy.replace_desired(arriving, { image("urgent-2", 100, 1) }, 9);
    const auto raster = policy.dispatch(10).at(0);
    check(
        raster.operation == job_operation::rasterize
            && raster.resource.source_id == "cold"
            && entry(policy, waiting).protection == 1U,
        "the same ticket keeps protection through the next stage"
    );
    finish(policy, raster, 11);
}

void protection_order_and_feasibility() {
    scheduler policy(bounded(1));
    const auto first = policy.create_consumer();
    const auto second = policy.create_consumer();
    const auto arriving = policy.create_consumer();
    policy.replace_desired(first, { image("first") }, 1);
    auto urgent = image("second");
    urgent.deadline_us = 10;
    policy.replace_desired(second, { urgent }, 2);
    policy.replace_desired(arriving, { image("arrival-0", 100, 1) }, 3);
    finish(policy, policy.dispatch(4).at(0), 5);
    std::vector<std::string> order;
    for (int turn = 1; turn <= 3; ++turn) {
        policy.replace_desired(
            arriving, { image("arrival-" + std::to_string(turn), 100, 1) },
            5 + turn * 3
        );
        const auto job = policy.dispatch(6 + turn * 3).at(0);
        order.push_back(job.resource.source_id);
        finish(policy, job, 7 + turn * 3);
    }
    // Replaced arrivals are withdrawn, so their tickets never protect.
    check(
        order == std::vector<std::string> { "first", "second", "arrival-3" },
        "simultaneous promotions follow ticket order, not deadline rank"
    );

    scheduler limited(bounded(1));
    const auto waiting = limited.create_consumer();
    const auto other = limited.create_consumer();
    limited.replace_desired(waiting, { image("persistent") }, 1);
    limited.replace_desired(other, { image("arrival-a", 100, 1) }, 2);
    finish(limited, limited.dispatch(3).at(0), 4);
    limited.set_limits(bounded(1, 50000), 5);
    limited.replace_desired(other, { image("small", 20, 1) }, 6);
    const auto small = limited.dispatch(7);
    check(
        small.size() == 1 && small[0].resource.source_id == "small",
        "protected work that cannot fit alone reserves nothing"
    );
    finish(limited, small[0], 8);
    limited.set_limits({ 1, 0, 100000 }, 9);
    limited.replace_desired(other, { image("arrival-b", 100, 1) }, 10);
    check(
        limited.dispatch(11).at(0).resource.source_id == "arrival-b",
        "removing the bound restores strict rank order"
    );
    bool rejected = false;
    try {
        limited.set_limits(bounded(0), 12);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check(rejected, "a zero bound is rejected");
    limited.retire_consumer(waiting, 13);
    const auto returning = limited.create_consumer();
    limited.set_limits(bounded(1), 14);
    limited.replace_desired(returning, { image("persistent") }, 15);
    check(
        !entry(limited, returning).protection,
        "returning intent starts a new unprotected ticket"
    );
}

void promotion_drains_within_one_dispatch() {
    const auto capacity
        = rasterflow::pixel_bytes(rasterflow::normalized_size(150, 150, 1.0));
    for (const bool enabled : { false, true }) {
        rasterflow::scheduler_limits limits { 3, 0, capacity };
        if (enabled)
            limits.required_bypass_bound = 1;
        scheduler policy(limits);
        const auto waiting = policy.create_consumer();
        policy.replace_desired(waiting, { image("large", 150) }, 1);
        for (int index = 0; index < 3; ++index)
            policy.replace_desired(
                policy.create_consumer(),
                { image("small-" + std::to_string(index), 20, 1) }, 2
            );
        const auto jobs = policy.dispatch(3);
        check(
            jobs.size() == (enabled ? 1U : 3U),
            "the admission that reaches the bound stops the same dispatch"
        );
        for (const auto& job : jobs)
            finish(policy, job, 4);
        const auto next = policy.dispatch(5);
        check(
            next.size() == 1 && next[0].resource.source_id == "large",
            "the large target runs once smaller work has drained"
        );
        if (enabled)
            check(
                entry(policy, waiting).protection == 1U,
                "the drained target owns the first protection"
            );
    }
}

// Discrete-event drive of the real policy under an unending arrival stream.
// Worker durations are explicit inputs (measured costs in the experiment); no
// rendering, Qt or elapsed-time prediction is modeled.
struct arrival_cost {
    int width {};
    int height {};
    std::int64_t worker_us {};
};

struct arrival_outcome {
    std::vector<std::int64_t> urgent_wait;
    // Admission time after the persistent targets arrived.
    std::vector<std::optional<std::int64_t>> persistent_wait;
    // Later arrivals admitted while a persistent target still waited.
    std::size_t overtakes {};
    std::int64_t stream_after_persistent {};
};

arrival_outcome sustained_arrivals(
    const std::vector<arrival_cost>& costs, std::optional<std::uint64_t> bound,
    std::int64_t interval, std::size_t arrivals, std::size_t persistent_after,
    std::size_t persistent_count
) {
    rasterflow::scheduler_limits limits { 2, 128ULL << 20, 128ULL << 20 };
    limits.required_bypass_bound = bound;
    scheduler policy(limits);
    std::map<std::string, std::int64_t> duration;
    std::map<std::string, consumer_handle> owner;
    std::map<std::string, std::int64_t> arrived;
    arrival_outcome result;
    result.persistent_wait.resize(persistent_count);
    result.stream_after_persistent
        = static_cast<std::int64_t>(arrivals - 1 - persistent_after) * interval;
    std::size_t next_cost = 0;
    const auto add
        = [&](const std::string& name, int priority, std::int64_t now) {
              const auto& item = costs[next_cost++ % costs.size()];
              duration[name] = item.worker_us;
              arrived[name] = now;
              owner[name] = policy.create_consumer();
              policy.replace_desired(
                  owner[name],
                  { { { name, "face", {} },
                      { item.width, item.height },
                      static_cast<double>(item.height) / item.width,
                      true,
                      priority,
                      std::nullopt } },
                  now
              );
          };
    std::int64_t persistent_arrival = 0;
    using event = std::pair<std::int64_t, rasterflow::render_job>;
    const auto later = [](const event& left, const event& right) {
        return std::tie(left.first, left.second.id)
            > std::tie(right.first, right.second.id);
    };
    std::priority_queue<event, std::vector<event>, decltype(later)> running(
        later
    );
    const auto waiting_persistent = [&result] {
        return std::ranges::any_of(
            result.persistent_wait, [](const auto& value) { return !value; }
        );
    };
    constexpr auto never = std::numeric_limits<std::int64_t>::max();
    std::size_t sent = 0;
    while (sent < arrivals || !running.empty()) {
        const auto next_arrival = sent < arrivals
            ? 1 + static_cast<std::int64_t>(sent) * interval
            : never;
        const auto now = std::min(
            next_arrival, running.empty() ? never : running.top().first
        );
        while (!running.empty() && running.top().first == now) {
            const auto job = running.top().second;
            running.pop();
            finish(policy, job, now);
            if (job.resource.source_id.starts_with("urgent-")) {
                policy.retire_consumer(owner.at(job.resource.source_id), now);
                owner.erase(job.resource.source_id);
            }
        }
        if (next_arrival == now) {
            if (sent == persistent_after) {
                persistent_arrival = now;
                for (std::size_t index = 0; index < persistent_count; ++index)
                    add("persistent-" + std::to_string(index), 0, now);
            }
            add("urgent-" + std::to_string(sent++), 1, now);
        }
        for (const auto& job : policy.dispatch(now)) {
            const auto& name = job.resource.source_id;
            if (name.starts_with("urgent-")) {
                result.urgent_wait.push_back(now - arrived.at(name));
                if (persistent_arrival != 0
                    && arrived.at(name) >= persistent_arrival
                    && waiting_persistent())
                    ++result.overtakes;
            } else {
                result.persistent_wait[std::stoul(name.substr(11))]
                    = now - persistent_arrival;
            }
            running.emplace(now + duration.at(name), job);
        }
        static_cast<void>(policy.take_evictions());
    }
    return result;
}

void sustained_arrivals_starve_only_without_a_bound() {
    // Synthetic durations: overload (two 100 us workers, one arrival per
    // 40 us) checks the mechanism only; measured costs use the experiment.
    const std::vector<arrival_cost> costs { { 40, 60, 100 } };
    const auto open = sustained_arrivals(costs, std::nullopt, 40, 400, 50, 2);
    check(
        open.overtakes > 300
            && std::ranges::all_of(
                open.persistent_wait,
                [&open](const auto& value) {
                    return value && *value > open.stream_after_persistent;
                }
            ),
        "without a bound persistent work waits for the stream to end"
    );
    for (const std::uint64_t bound : { 1, 2, 5, 10 }) {
        const auto bounded_run
            = sustained_arrivals(costs, bound, 40, 400, 50, 2);
        check(
            bounded_run.overtakes <= bound * 2
                && std::ranges::all_of(
                    bounded_run.persistent_wait,
                    [&bounded_run](const auto& value) {
                        return value
                            && *value < bounded_run.stream_after_persistent;
                    }
                ),
            "a bound serves persistent work while arrivals continue"
        );
    }
}

#ifndef NDEBUG
void bounded_protection_replays() {
    rasterflow::diagnostics::recording_scheduler policy(bounded(2));
    policy.start_recording();
    const auto waiting = policy.create_consumer();
    const auto arriving = policy.create_consumer();
    policy.replace_desired(waiting, { image("persistent") }, 1);
    for (int turn = 0; turn < 3; ++turn) {
        policy.replace_desired(
            arriving, { image("arrival-" + std::to_string(turn), 100, 1) },
            2 + turn * 3
        );
        const auto job = policy.dispatch(3 + turn * 3).at(0);
        check(
            policy.complete(job.id, true, job.reserved_bytes, 4 + turn * 3, 1),
            "recorded completion"
        );
    }
    const auto trace = policy.finish_recording();
    check(
        rasterflow::diagnostics::replay(trace).matched,
        "protection order replays with the ledger"
    );
}
#endif

int bypass_test_groups() {
    bound_serves_sustained_required_arrivals();
    protection_drains_speculative_memory_interference();
    protection_follows_the_dependency_chain();
    protection_order_and_feasibility();
    promotion_drains_within_one_dispatch();
    sustained_arrivals_starve_only_without_a_bound();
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
    bounded_protection_replays();
    return 19;
#else
    return 17;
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

// Input: fairness_costs.tsv rows (header first). Only the named profile's
// measured raster worker times are used; sources are already prepared.
int sustained_arrival_experiment(
    std::istream& input, const std::string& profile, std::ostream& output
) {
    std::vector<arrival_cost> costs;
    std::string line;
    std::getline(input, line);
    while (std::getline(input, line)) {
        std::vector<std::string> cells;
        std::stringstream row(line);
        for (std::string cell; std::getline(row, cell, '\t');)
            cells.push_back(cell);
        if (cells.size() < 9 || cells[0] != profile || cells[8].empty()
            || cells[8] == "not_needed")
            continue;
        costs.push_back(
            { std::stoi(cells[3]), std::stoi(cells[4]), std::stoll(cells[8]) }
        );
    }
    if (costs.empty())
        throw std::invalid_argument("no measured raster costs for profile");
    double mean = 0;
    for (const auto& item : costs)
        mean += static_cast<double>(item.worker_us);
    mean /= static_cast<double>(costs.size());
    constexpr std::size_t arrivals = 2000;
    constexpr std::size_t persistent_after = 200;
    constexpr std::size_t persistent_count = 4;
    const auto milliseconds = [](std::int64_t value) {
        std::ostringstream text;
        text << std::fixed << std::setprecision(1)
             << static_cast<double>(value) / 1000.0;
        return text.str();
    };
    const auto percentile
        = [&](std::vector<std::int64_t> values, double fraction) {
              std::ranges::sort(values);
              const auto index = static_cast<std::size_t>(
                  fraction * static_cast<double>(values.size() - 1) + 0.5
              );
              return milliseconds(values.at(index));
          };
    output << "profile\tload\tbound\turgent_p50_ms\turgent_p95_ms\t"
              "urgent_p99_ms\tpersistent_first_ms\tpersistent_last_ms\t"
              "stream_after_persistent_ms\tovertakes\n";
    for (const double load : { 0.9, 1.1 }) {
        // Two workers complete 2/mean jobs per microsecond at full load.
        const auto interval
            = static_cast<std::int64_t>(mean / 2.0 / load + 0.5);
        for (const auto bound : { std::optional<std::uint64_t> {},
                                  std::optional<std::uint64_t> { 1 },
                                  std::optional<std::uint64_t> { 2 },
                                  std::optional<std::uint64_t> { 5 },
                                  std::optional<std::uint64_t> { 10 } }) {
            const auto run = sustained_arrivals(
                costs, bound, interval, arrivals, persistent_after,
                persistent_count
            );
            std::int64_t first = std::numeric_limits<std::int64_t>::max();
            std::int64_t last = 0;
            for (const auto& value : run.persistent_wait) {
                if (!value)
                    throw std::logic_error("finite stream left work unserved");
                first = std::min(first, *value);
                last = std::max(last, *value);
            }
            output << profile << '\t' << std::fixed << std::setprecision(1)
                   << load << '\t' << (bound ? std::to_string(*bound) : "none")
                   << '\t' << percentile(run.urgent_wait, 0.50) << '\t'
                   << percentile(run.urgent_wait, 0.95) << '\t'
                   << percentile(run.urgent_wait, 0.99) << '\t'
                   << milliseconds(first) << '\t' << milliseconds(last) << '\t'
                   << milliseconds(run.stream_after_persistent) << '\t'
                   << run.overtakes << '\n';
        }
    }
    return 0;
}
