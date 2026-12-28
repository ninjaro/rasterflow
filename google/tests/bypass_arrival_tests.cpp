#include "bypass_checks.hpp"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace scheduler_test::bypass {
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

void only_unbounded_arrivals_starve() {
    // Synthetic durations: overload (two 100 us workers, one arrival per
    // 40 us) checks the mechanism only; measured costs use the experiment.
    const std::vector<arrival_cost> costs { { 40, 60, 100 } };
    const auto open = sustained_arrivals(costs, std::nullopt, 40, 400, 50, 2);
    require(
        open.overtakes > 300
            && std::ranges::all_of(
                open.persistent_wait,
                [&open](const auto& value) {
                    return value && *value > open.stream_after_persistent;
                }
            ),
        "without a bound persistent work waits for the stream to end"
    );
    for (const std::uint64_t bound : { 1U, 2U, 5U, 10U }) {
        const auto bounded_run
            = sustained_arrivals(costs, bound, 40, 400, 50, 2);
        require(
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

}

// Input: fairness_costs.tsv rows (header first). Only the named profile's
// measured raster worker times are used; sources are already prepared.
int sustained_arrival_experiment(
    std::istream& input, const std::string& profile, std::ostream& output
) {
    using namespace scheduler_test::bypass;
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
