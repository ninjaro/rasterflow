#include "bypass_checks.hpp"
#include "rasterflow/scheduler_trace.hpp"

#include <array>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace scheduler_test::bypass {
rasterflow::scheduler_limits
bounded(std::uint64_t bound, std::uint64_t in_flight = 100000) {
    return { 1, 0, in_flight, bound };
}

void bound_serves_waiting_jobs() {
    for (const std::uint64_t bound : { 1U, 2U, 5U, 10U }) {
        scheduler policy(bounded(bound));
        const auto waiting = policy.create_consumer();
        const auto arriving = policy.create_consumer();
        policy.replace_desired(waiting, { image("persistent") }, 1);
        std::int64_t now = 2;
        for (std::uint64_t turn = 0; turn < bound; ++turn, now += 3) {
            const auto next = image("arrival-" + std::to_string(turn), 100, 1);
            policy.replace_desired(arriving, { next }, now);
            const auto job = policy.dispatch(now + 1).at(0);
            require(
                job.resource == next.resource,
                "higher priority keeps winning before the bound"
            );
            finish(policy, job, now + 2);
            require(
                entry(policy, waiting).protection.has_value()
                    == (turn + 1 == bound),
                "protection begins at the B-th bypass, not earlier"
            );
        }
        const auto late = image("arrival-late", 100, 1);
        policy.replace_desired(arriving, { late }, now);
        const auto own = policy.dispatch(now + 1).at(0);
        require(
            own.resource.source_id == "persistent"
                && entry(policy, waiting).required_bypasses == bound
                && entry(policy, waiting).protection == 1U,
            "after exactly B bypasses the persistent request is admitted"
        );
        finish(policy, own, now + 2);
        const auto after = policy.dispatch(now + 3).at(0);
        require(
            after.resource == late.resource,
            "the postponed arrival is delayed, not lost"
        );
        finish(policy, after, now + 4);
        require(
            access::obligations(policy).empty(),
            "served tickets retain no protection history"
        );
    }
}

void protection_drains_speculation() {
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
    require(active.size() == 2, "two small speculative operations run");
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
        require(
            jobs.size() == 1 && jobs[0].resource == next.resource,
            "speculation fits beside running work before the bound"
        );
        active[slot] = jobs[0];
        static_cast<void>(policy.take_evictions());
    }
    require(
        entry(policy, waiting).speculative_interference == bound,
        "speculative interference counts toward the bound"
    );
    finish(policy, active[0], now);
    policy.replace_desired(owners[0], { speculative("blocked") }, now + 1);
    require(
        policy.dispatch(now + 2).empty(),
        "protected required work drains capacity instead of admitting "
        "speculation"
    );
    require(
        entry(policy, waiting).protection.has_value()
            && policy.constraint_for(large.resource)
                == rasterflow::admission_constraint::in_flight_budget,
        "the drained target reports its capacity wait"
    );
    finish(policy, active[1], now + 3);
    const auto served = policy.dispatch(now + 4);
    require(
        served.size() == 1 && served[0].resource == large.resource,
        "the protected target is admitted once running work drains"
    );
    finish(policy, served[0], now + 5);
}

void protection_follows_dependencies() {
    scheduler policy(bounded(1, 1000000));
    policy.prepare_source(
        "cold", 100, 1, rasterflow::preparation_intent::deferred
    );
    const auto waiting = policy.create_consumer();
    const auto arriving = policy.create_consumer();
    policy.replace_desired(waiting, { image("cold") }, 2);
    require(
        entry(policy, waiting).frontier == job_operation::prepare_source,
        "cold image first needs its source"
    );
    policy.replace_desired(arriving, { image("urgent-0", 100, 1) }, 3);
    finish(policy, policy.dispatch(4).at(0), 5);
    policy.replace_desired(arriving, { image("urgent-1", 100, 1) }, 6);
    const auto preparation = policy.dispatch(7).at(0);
    require(
        preparation.operation == job_operation::prepare_source
            && preparation.resource.source_id == "cold",
        "protection transfers to the source dependency"
    );
    finish(policy, preparation, 8);
    policy.replace_desired(arriving, { image("urgent-2", 100, 1) }, 9);
    const auto raster = policy.dispatch(10).at(0);
    require(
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
    require(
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
    require(
        small.size() == 1 && small[0].resource.source_id == "small",
        "protected work that cannot fit alone reserves nothing"
    );
    finish(limited, small[0], 8);
    limited.set_limits({ 1, 0, 100000 }, 9);
    limited.replace_desired(other, { image("arrival-b", 100, 1) }, 10);
    require(
        limited.dispatch(11).at(0).resource.source_id == "arrival-b",
        "removing the bound restores strict rank order"
    );
    bool rejected = false;
    try {
        limited.set_limits(bounded(0), 12);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected, "a zero bound is rejected");
    limited.retire_consumer(waiting, 13);
    const auto returning = limited.create_consumer();
    limited.set_limits(bounded(1), 14);
    limited.replace_desired(returning, { image("persistent") }, 15);
    require(
        !entry(limited, returning).protection,
        "returning intent starts a new unprotected ticket"
    );
}

void promotion_drains_same_dispatch() {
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
        require(
            jobs.size() == (enabled ? 1U : 3U),
            "the admission that reaches the bound stops the same dispatch"
        );
        for (const auto& job : jobs)
            finish(policy, job, 4);
        const auto next = policy.dispatch(5);
        require(
            next.size() == 1 && next[0].resource.source_id == "large",
            "the large target runs once smaller work has drained"
        );
        if (enabled)
            require(
                entry(policy, waiting).protection == 1U,
                "the drained target owns the first protection"
            );
    }
}

#ifndef NDEBUG
void protection_replays() {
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
        require(
            policy.complete(job.id, true, job.reserved_bytes, 4 + turn * 3, 1),
            "recorded completion"
        );
    }
    const auto trace = policy.finish_recording();
    require(
        rasterflow::diagnostics::replay(trace).matched,
        "protection order replays with the ledger"
    );
}
#endif
}
