// Test-only ready-raster ordering oracle. No alternate production policy.
#include "rasterflow/scheduler_trace.hpp"

#include <array>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
std::optional<std::int64_t> hint(const std::string& value) {
    return value == "-" ? std::nullopt
                        : std::optional<std::int64_t> { std::stoll(value) };
}
}

// Input: owner resource required priority deadline expected_use queued_time.
// All resources are independently ready, square 100x100 physical requests.
// One worker isolates ordinary candidate ordering, not latency prediction.
int fairness_order_oracle(std::istream& input, std::ostream& output) {
    rasterflow::diagnostics::recording_scheduler policy(
        { 1, std::numeric_limits<std::uint64_t>::max(),
          std::numeric_limits<std::uint64_t>::max() }
    );
#ifndef NDEBUG
    policy.start_recording();
#endif
    std::map<std::string, rasterflow::consumer_handle> owners;
    std::map<std::string, std::vector<rasterflow::image_demand>> desired;
    std::int64_t now = 1;
    for (std::string line; std::getline(input, line);) {
        std::istringstream row(line);
        std::string owner;
        std::string resource;
        std::string deadline;
        std::string expected;
        int required = 0;
        int priority = 0;
        std::int64_t queued = 0;
        std::string trailing;
        if (!(row >> owner >> resource >> required >> priority >> deadline
              >> expected >> queued)
            || row >> trailing || queued < now
            || (required != 0 && required != 1))
            throw std::invalid_argument("invalid fairness oracle input");
        now = queued;
        if (!owners.contains(owner))
            owners.emplace(owner, policy.create_consumer());
        desired[owner].push_back(
            { { resource, "face", {} },
              { 100, 100 },
              1.0,
              required != 0,
              priority,
              hint(deadline),
              hint(expected) }
        );
        policy.replace_desired(owners.at(owner), desired.at(owner), now);
    }
    for (;;) {
        const auto jobs = policy.dispatch(++now);
        if (jobs.empty())
            break;
        const auto& job = jobs.at(0);
        output << job.resource.source_id << '\n';
        if (!policy.complete(job.id, true, job.reserved_bytes, ++now, 1))
            throw std::runtime_error("fairness oracle rejected completion");
    }
#ifndef NDEBUG
    const auto replay
        = rasterflow::diagnostics::replay(policy.finish_recording());
    if (!replay.matched)
        throw std::runtime_error(
            "fairness oracle native replay: " + replay.reason
        );
#endif
    return 0;
}

namespace {
void rank_alone_does_not_drain_capacity(bool speculative) {
    // A repeatable current-policy limitation, not a fairness acceptance rule.
    // The large job fits alone, but two alternating small admissions can keep
    // it blocked regardless of priority. Sixteen turns are a finite witness,
    // not a proposed bypass bound or a performance deadline.
    const auto capacity
        = rasterflow::pixel_bytes(rasterflow::normalized_size(150, 150, 1.0));
    rasterflow::scheduler policy({ 2, capacity, capacity });
    const auto request = [](std::string name, int side, bool required) {
        return rasterflow::image_demand { { std::move(name), "face", {} },
                                          { side, side },
                                          1.0,
                                          required,
                                          0,
                                          std::nullopt };
    };
    const std::array owners { policy.create_consumer(),
                              policy.create_consumer() };
    const auto waiting = policy.create_consumer();
    std::int64_t now = 1;
    for (std::size_t slot = 0; slot < owners.size(); ++slot)
        policy.replace_desired(
            owners[slot],
            { request("initial-" + std::to_string(slot), 100, !speculative) },
            now
        );
    auto active = policy.dispatch(++now);
    if (active.size() != 2)
        throw std::runtime_error("memory fairness witness needs two workers");
    auto large = request("large", 150, true);
    large.priority = std::numeric_limits<int>::max();
    policy.replace_desired(waiting, { large }, ++now);
    for (std::size_t turn = 0; turn < 16; ++turn) {
        const auto slot = turn % owners.size();
        const auto old = active.at(slot);
        if (!policy.complete(old.id, true, old.reserved_bytes, ++now, 1))
            throw std::runtime_error("memory fairness witness completion");
        const auto next
            = request("turn-" + std::to_string(turn), 100, !speculative);
        policy.replace_desired(owners[slot], { next }, ++now);
        const auto admitted = policy.dispatch(++now);
        if (admitted.size() != 1 || admitted[0].resource != next.resource
            || policy.ready_size(large.resource)
            || policy.constraint_for(large.resource)
                != rasterflow::admission_constraint::in_flight_budget)
            throw std::runtime_error(
                "memory fairness characterization changed"
            );
        active[slot] = admitted[0];
        static_cast<void>(policy.take_evictions());
    }
    for (const auto owner : owners)
        policy.retire_consumer(owner, ++now);
    for (const auto& job : active)
        if (policy.complete(job.id, true, job.reserved_bytes, ++now, 1))
            throw std::runtime_error("withdrawn witness job published");
    const auto admitted = policy.dispatch(++now);
    if (admitted.size() != 1 || admitted[0].resource != large.resource)
        throw std::runtime_error("large feasible work failed after drain");
}
}

int fairness_oracle_test_groups() {
    std::istringstream input(
        "one alpha 1 0 - - 1\n"
        "two beta 1 2 50 - 1\n"
        "three gamma 1 2 40 - 1\n"
        "four delta 1 2 40 30 1\n"
        "five epsilon 1 2 40 30 1\n"
        "six epsilon 1 2 40 30 1\n"
        "seven zeta 0 99 0 0 1\n"
        "eight eta 1 -1 - - 1\n"
    );
    std::ostringstream output;
    static_cast<void>(fairness_order_oracle(input, output));
    if (output.str() != "epsilon\ndelta\ngamma\nbeta\nalpha\neta\nzeta\n")
        throw std::runtime_error("fairness oracle ordinary ordering changed");
    rank_alone_does_not_drain_capacity(false);
    rank_alone_does_not_drain_capacity(true);
    return 3;
}
