#include "scheduler_checks.hpp"

#include <limits>
#include <stdexcept>
#include <vector>

namespace scheduler_test {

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

} // namespace scheduler_test
