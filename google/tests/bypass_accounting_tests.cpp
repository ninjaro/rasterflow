#include "bypass_checks.hpp"

#include <array>
#include <limits>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace scheduler_test::bypass {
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
    require(jobs.size() == 2, "two ordinary admissions fit");
    // The first admission left a worker and bytes: only the second postpones
    // low.
    require(
        entry(policy, waiting).required_bypasses == 1,
        "co-admissible work must not be counted twice"
    );
    require(
        entry(policy, first).required_bypasses == 0
            && entry(policy, second).required_bypasses == 0,
        "shared/self/already admitted work cannot accrue bypasses"
    );
    require(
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
        require(
            policy.dispatch(3 + repeat).empty(),
            "occupied worker polls stay idle"
        );
    }
    require(
        entry(policy, waiting).ticket == ticket
            && entry(policy, waiting).required_bypasses == 1,
        "polls/clock/hints/duplicate refreshes must not age obligations"
    );
    result.push_back(entry(policy, waiting).required_bypasses);
    finish(policy, jobs[0], 30);
    policy.replace_desired(first, { image("c", 100, 1) }, 31);
    const auto next = policy.dispatch(32).at(0);
    require(
        next.resource.source_id == "c",
        "accounting must not change priority order"
    );
    result.push_back(entry(policy, waiting).required_bypasses);
    require(
        result == std::vector<std::uint64_t> { 1, 1, 2 },
        "actual admission must age the waiting ticket once"
    );
    require(
        entry(policy, waiting).speculative_interference == 0,
        "required versus speculative counts distinct"
    );
    require(
        entry(policy, coowner).required_bypasses == 2,
        "every coalesced owner is accounted independently"
    );
    policy.retire_consumer(waiting, 33);
    require(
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
    require(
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
        require(
            jobs.size() == 1 && jobs[0].resource == next.resource,
            "memory starvation behavior must remain unchanged"
        );
        active[slot] = jobs[0];
        const auto observation = entry(policy, waiting);
        require(
            observation.ticket == ticket,
            "capacity contention cannot replace the ticket"
        );
        require(
            observation.required_bypasses == (speculative ? 0 : turn + 1)
                && observation.speculative_interference
                    == (speculative ? turn + 1 : 0),
            "temporarily occupied capacity must count each actual competing "
            "admission"
        );
        if (speculative)
            require(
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
        require(
            !policy.complete(job.id, true, job.reserved_bytes, 61, 1),
            "canceled work cannot publish"
        );
    const auto large = policy.dispatch(62).at(0);
    require(
        large.resource.source_id == "large",
        "large target still runs only after ordinary capacity drains"
    );
    require(
        entry(policy, waiting).required_bypasses == (speculative ? 0 : 16),
        "serving admission cannot count itself"
    );
    finish(policy, large, 63);
    require(
        access::obligations(policy).empty(), "completed counters reclaimed"
    );
    return result;
}

std::vector<std::uint64_t> dependencies_inherit_counts() {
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
        require(
            urgent.operation == job_operation::rasterize,
            "required urgency still wins"
        );
        result.push_back(entry(policy, waiting).required_bypasses);
        require(
            result.back() == static_cast<std::uint64_t>(stage) + 1,
            "counter follows next live dependency"
        );
        finish(policy, urgent, now + 2);
        policy.replace_desired(other, {}, now + 3);
        const auto own = policy.dispatch(now + 4).at(0);
        require(
            entry(policy, waiting).required_bypasses == result.back(),
            "shared own dependency cannot increment its counter"
        );
        finish(policy, own, now + 5);
        if (stage == 1) {
            require(
                !entry(policy, waiting).frontier,
                "post-inspection handoff is not an accounting candidate"
            );
            policy.replace_desired(
                other, { image("handoff", 100, 1) }, now + 6
            );
            const auto gap = policy.dispatch(now + 7).at(0);
            require(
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
            require(
                entry(policy, waiting).ticket == original
                    && entry(policy, waiting).required_bypasses
                        == result.back(),
                "handoff/own completion must preserve cumulative counts"
            );
    }
    require(
        access::obligations(policy).empty(),
        "completed chain retains no accounting history"
    );
    return result;
}

}

int bypass_model_examples(std::ostream& output) {
    using namespace scheduler_test::bypass;
    for (const auto& [name, values] : std::array {
             std::pair { "workers", coadmission_and_polls() },
             std::pair { "memory", alternating_memory_admissions(false) },
             std::pair { "chain", dependencies_inherit_counts() } }) {
        output << name;
        for (const auto value : values)
            output << ' ' << value;
        output << '\n';
    }
    return 0;
}
