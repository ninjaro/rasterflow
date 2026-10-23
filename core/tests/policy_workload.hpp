#ifndef RASTERFLOW_TEST_POLICY_WORKLOAD_HPP
#define RASTERFLOW_TEST_POLICY_WORKLOAD_HPP

#include "rasterflow/scheduler.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>

namespace rasterflow::test {
struct policy_measurement {
    std::uint64_t fingerprint { 14695981039346656037ULL };
    std::size_t admitted {};
    std::int64_t wall_ns {};
};

// Test-only public-API workload. Build the same caller against each real SDK;
// no private-layout assumptions, timers in production or alternate scheduler.
inline policy_measurement
measure_policy(std::size_t arrivals, std::size_t width) {
    scheduler policy({ 2, 0, 125000 });
    const auto blocker = policy.create_consumer();
    const auto waiting = policy.create_consumer();
    const auto arriving = policy.create_consumer();
    const auto demand = [](std::string source, int priority) {
        return image_demand { { std::move(source), "face", {} },
                              { 100, 100 },
                              1.0,
                              true,
                              priority,
                              std::nullopt };
    };
    policy.replace_desired(blocker, { demand("blocker", 1) }, 1);
    const auto blocked = policy.dispatch(2).at(0);
    std::vector<image_demand> desired;
    desired.reserve(width);
    for (std::size_t slot = 0; slot < width; ++slot)
        desired.push_back(demand("waiting-" + std::to_string(slot), 0));
    policy.replace_desired(waiting, desired, 3);
    policy_measurement result;
    const auto number = [&result](std::uint64_t value) {
        for (int byte = 0; byte < 8; ++byte) {
            result.fingerprint ^= value & 255U;
            result.fingerprint *= 1099511628211ULL; // FNV-1a
            value >>= 8;
        }
    };
    const auto text = [&number](const std::string& value) {
        number(value.size());
        for (const char byte : value)
            number(static_cast<unsigned char>(byte));
    };
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t turn = 0; turn < arrivals; ++turn) {
        const auto now = static_cast<std::int64_t>(4 + turn * 3);
        policy.replace_desired(
            arriving, { demand("arrival-" + std::to_string(turn), 1) }, now
        );
        const auto jobs = policy.dispatch(now + 1);
        if (jobs.size() != 1
            || jobs[0].resource.source_id != "arrival-" + std::to_string(turn))
            throw std::runtime_error("policy workload dispatch changed");
        const auto& job = jobs[0];
        ++result.admitted;
        number(job.id);
        for (const auto* value :
             { &job.resource.source_id, &job.resource.element_id,
               &job.resource.render_options })
            text(*value);
        number(static_cast<std::uint64_t>(job.size.width));
        number(static_cast<std::uint64_t>(job.size.height));
        number(static_cast<std::uint64_t>(job.queued_at_us));
        number(job.reserved_bytes);
        number(static_cast<std::uint64_t>(job.operation));
        number(job.dependency_ready_us.has_value());
        if (job.dependency_ready_us)
            number(static_cast<std::uint64_t>(*job.dependency_ready_us));
        number(static_cast<std::uint64_t>(job.admitted_at_us));
        if (!policy.complete(job.id, true, job.reserved_bytes, now + 2, 1))
            throw std::runtime_error("policy workload completion changed");
        const auto observed = policy.observations();
        number(observed.resource_records);
        number(observed.running_jobs);
        number(observed.resident_bytes);
        number(observed.in_flight_bytes);
        number(observed.completed_jobs);
        for (const auto& resource : policy.take_evictions())
            text(resource.source_id);
    }
    result.wall_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now() - start
    )
                         .count();
    policy.retire_consumer(
        blocker, static_cast<std::int64_t>(arrivals * 3 + 5)
    );
    if (policy.complete(
            blocked.id, true, blocked.reserved_bytes,
            static_cast<std::int64_t>(arrivals * 3 + 6), 1
        ))
        throw std::runtime_error("policy workload cancellation changed");
    return result;
}
}
#endif
