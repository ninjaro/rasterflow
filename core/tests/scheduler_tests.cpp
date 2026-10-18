#include "rasterflow/scheduler.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

rasterflow::image_demand image(std::string source, int side = 100) {
    return { { std::move(source), "face", "" },
             { side, side },
             1.0,
             true,
             0,
             std::nullopt };
}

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

void admission_and_priority() {
    rasterflow::scheduler queue({ 1, 0, 100000 });
    const auto consumer = queue.create_consumer();
    auto speculative = image("a");
    speculative.required = false;
    speculative.priority = 100;
    auto required = image("b");
    required.deadline_us = 100;
    queue.replace_desired(consumer, { speculative, required }, 1);
    const auto job = queue.dispatch(2).at(0);
    require(
        job.resource == required.resource,
        "required content wins over speculative work"
    );
    require(
        queue.observations().in_flight_bytes == 62500, "in-flight reservation"
    );
    require(queue.dispatch(3).empty(), "global concurrency limit");
    require(queue.complete(job.id, true, 62500, 4, 5), "required completion");
    require(
        queue.observations().resident_bytes == 62500,
        "active demand survives soft budget"
    );
    queue.replace_desired(consumer, {}, 5);
    require(
        queue.take_evictions() == std::vector { required.resource },
        "retired master evicted under pressure"
    );
    require(
        !queue.ready_size(required.resource), "no stale residency metadata"
    );
    queue.replace_desired(consumer, { image("oversize", 1000) }, 6);
    require(
        queue.dispatch(7).empty(),
        "oversize work does not bypass in-flight budget"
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

void source_preparation_uses_global_admission() {
    rasterflow::scheduler queue({ 1, 1000000, 1000000 });
    queue.prepare_source("a", 1000, 1);
    const auto consumer = queue.create_consumer();
    queue.replace_desired(consumer, { image("b") }, 2);
    const auto source = queue.dispatch(3).at(0);
    require(
        source.operation == rasterflow::job_operation::prepare_source,
        "prepare dependency first"
    );
    require(
        queue.observations().in_flight_bytes == 1000,
        "source working reservation"
    );
    require(queue.dispatch(4).empty(), "source and rasters share worker limit");
    require(
        queue.complete(source.id, true, 0, 5, 1), "source completion accepted"
    );
    require(
        queue.observations().resident_images == 0, "metadata is not a raster"
    );
    const auto raster = queue.dispatch(6).at(0);
    require(
        raster.operation == rasterflow::job_operation::rasterize,
        "raster dispatch after preparation"
    );
    require(queue.complete(raster.id, true, 62500, 7, 1), "raster completion");
    require(
        queue.observations().completed_source_jobs == 1,
        "separate source metrics"
    );
    require(
        queue.observations().completed_jobs == 1,
        "no fabricated source raster count"
    );
}

void resolution_window_drops_historical_maximum() {
    rasterflow::scheduler queue;
    const auto small = queue.create_consumer();
    const auto large = queue.create_consumer();
    queue.replace_desired(small, { image("a") }, 1);
    queue.replace_desired(large, { image("a", 400) }, 2);
    auto job = queue.dispatch(3).at(0);
    require(job.size.width == 500, "largest useful shared target");
    require(queue.complete(job.id, true, 1000000, 4, 10), "large result ready");
    queue.retire_consumer(large, 5);
    job = queue.dispatch(6).at(0);
    require(
        job.size.width == 125, "retiring largest consumer permits downsizing"
    );
    require(
        queue.ready_size(job.resource)->width == 500,
        "old master remains until cutover"
    );
    require(queue.complete(job.id, true, 62500, 7, 2), "downsize completion");
    require(
        queue.observations().resident_images == 1,
        "only replacement master retained"
    );
    queue.replace_desired(small, { image("a", 120) }, 8);
    job = queue.dispatch(9).at(0);
    require(
        job.size.width == 150,
        "upsize begins before old raster crosses quality floor"
    );
    require(
        rasterflow::satisfies(*queue.ready_size(job.resource), { 120, 120 }),
        "current master still sufficient during preemptive upsize"
    );
}

void speculative_size_cannot_starve_required_content() {
    rasterflow::scheduler queue({ 1, 1000000, 100000 });
    const auto consumer = queue.create_consumer();
    auto speculative = image("a", 1000);
    speculative.required = false;
    queue.replace_desired(consumer, { image("a"), speculative }, 1);
    const auto job = queue.dispatch(2).at(0);
    require(
        job.size.width == 125,
        "oversized speculative request does not block required image"
    );
    require(
        queue.complete(job.id, true, 62500, 3, 1), "required master published"
    );
    require(
        queue.dispatch(4).empty(),
        "budget-blocked speculation does not rerender ready required image"
    );
    queue.set_limits({ 1, 10000000, 10000000 }, 5);
    const auto larger = queue.dispatch(6).at(0);
    require(
        larger.size.width == 1250,
        "speculative size admitted when budget permits"
    );
}

void source_work_competes_with_independent_rasters() {
    rasterflow::scheduler queue({ 1, 1000000, 1000000 });
    const auto consumer = queue.create_consumer();
    queue.prepare_source("unrelated", 1000, 1);
    auto urgent = image("ready");
    urgent.priority = 5;
    queue.replace_desired(consumer, { urgent }, 2);
    auto jobs = queue.dispatch(3);
    require(
        jobs.size() == 1
            && jobs[0].operation == rasterflow::job_operation::rasterize,
        "source work must not unconditionally precede an urgent independent "
        "raster"
    );
    require(
        queue.complete(jobs[0].id, true, 62500, 4, 1), "publish urgent raster"
    );
    jobs = queue.dispatch(5);
    require(
        jobs.size() == 1
            && jobs[0].operation == rasterflow::job_operation::prepare_source,
        "pending useful source preparation still progresses"
    );

    rasterflow::scheduler fifo({ 1, 1000000, 1000000 });
    const auto other = fifo.create_consumer();
    fifo.replace_desired(other, { image("ready") }, 1);
    fifo.prepare_source("later-source", 1000, 2);
    jobs = fifo.dispatch(3);
    require(
        jobs.size() == 1
            && jobs[0].operation == rasterflow::job_operation::rasterize,
        "equal-importance work uses queue age across both stages"
    );
}

void raster_work_waits_for_its_source() {
    rasterflow::scheduler queue({ 2, 1000000, 1000000 });
    queue.prepare_source("cold", 1000, 1);
    const auto consumer = queue.create_consumer();
    queue.replace_desired(consumer, { image("cold") }, 2);
    auto jobs = queue.dispatch(3);
    require(
        jobs.size() == 1
            && jobs[0].operation == rasterflow::job_operation::prepare_source,
        "element work cannot race unfinished source preparation"
    );
    require(queue.complete(jobs[0].id, true, 0, 4, 1), "source is ready");
    jobs = queue.dispatch(5);
    require(
        jobs.size() == 1
            && jobs[0].operation == rasterflow::job_operation::rasterize,
        "ready dependency admits the element"
    );
    rasterflow::scheduler failure({ 2, 1000000, 1000000 });
    failure.prepare_source("invalid", 1000, 1);
    const auto waiting = failure.create_consumer();
    failure.replace_desired(waiting, { image("invalid") }, 2);
    const auto rejected = failure.dispatch(3);
    require(rejected.size() == 1, "only dependency runs before its failure");
    require(
        !failure.complete(rejected[0].id, false, 0, 4, 1),
        "source failure is retained"
    );
    require(
        failure.dispatch(5).empty(), "failed source cannot admit element work"
    );
    require(failure.observations().failed_jobs == 1, "failure counted once");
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

void maintenance_does_not_compete_with_required_work() {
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

void required_pixels_do_not_pin_a_speculative_size() {
    constexpr std::uint64_t bytes = 62500;
    rasterflow::scheduler queue({ 1, 10000000, 10000000 });
    const auto consumer = queue.create_consumer();
    auto speculative = image("a", 1000);
    speculative.required = false;
    queue.replace_desired(consumer, { image("a"), speculative }, 1);
    auto job = queue.dispatch(2).at(0);
    require(
        queue.complete(job.id, true, rasterflow::pixel_bytes(job.size), 3, 1),
        "required pixels ready"
    );
    job = queue.dispatch(4).at(0);
    require(
        queue.complete(job.id, true, rasterflow::pixel_bytes(job.size), 5, 1),
        "large speculative master ready"
    );
    queue.set_limits({ 1, bytes, 10000000 }, 6);
    const auto downsizing = queue.dispatch(7);
    require(
        downsizing.size() == 1 && downsizing[0].size.width == 125,
        "budget pressure removes speculative size even while small required "
        "demand remains"
    );
    require(
        downsizing[0].queued_at_us == 7,
        "pressure maintenance does not inherit a fake service-lifetime queue "
        "wait"
    );
    require(
        queue.ready_size(image("a").resource)->width == 1250,
        "old pixels remain useful until the smaller master completes"
    );
    require(
        queue.complete(downsizing[0].id, true, bytes, 8, 1),
        "required-size replacement published"
    );
    require(
        queue.observations().resident_bytes == bytes
            && queue.dispatch(9).empty(),
        "oversized speculation cannot immediately grow the master again"
    );
}

void speculative_residency_is_bounded() {
    constexpr std::uint64_t bytes = 62500;
    rasterflow::scheduler queue({ 3, bytes * 2, bytes * 3 });
    const auto consumer = queue.create_consumer();
    auto first = image("a");
    auto second = image("b");
    auto third = image("c");
    first.required = second.required = third.required = false;
    queue.replace_desired(consumer, { first, second, third }, 1);
    const auto initial = queue.dispatch(2);
    require(
        initial.size() == 2,
        "reserve resident capacity before admitting concurrent speculation"
    );
    require(queue.complete(initial[0].id, true, bytes, 3, 1), "first prefetch");
    require(
        queue.complete(initial[1].id, true, bytes, 4, 1), "second prefetch"
    );
    require(
        queue.dispatch(5).empty(), "full cache does not churn speculative work"
    );
    queue.set_limits({ 3, bytes, bytes * 3 }, 6);
    require(
        queue.observations().resident_bytes == bytes,
        "current speculative intent cannot pin data above the resident limit"
    );
    require(
        queue.take_evictions() == std::vector { first.resource },
        "evict least-recent speculative master"
    );
    require(
        queue.dispatch(7).empty(),
        "evicted speculation is not immediately rerendered"
    );
    third.required = true;
    queue.replace_desired(consumer, { first, second, third }, 8);
    const auto required = queue.dispatch(9);
    require(
        required.size() == 1 && required[0].resource == third.resource,
        "required promotion progresses despite speculative pressure"
    );
    require(
        queue.complete(required[0].id, true, bytes, 10, 1), "required promotion"
    );
    require(
        queue.observations().resident_bytes == bytes
            && queue.ready_size(third.resource),
        "required pixels displace speculation"
    );
    require(queue.dispatch(11).empty(), "remaining speculation stays bounded");
    queue.set_limits({ 3, bytes * 3, bytes * 3 }, 12);
    const auto recovery = queue.dispatch(13);
    require(recovery.size() == 2, "budget recovery resumes useful speculation");
    for (const auto& job : recovery)
        require(
            queue.complete(job.id, true, bytes, 14, 1), "recovered prefetch"
        );
    require(
        queue.dispatch(15).empty() && queue.observations().failed_jobs == 0,
        "resource pressure is not an SVG failure or retry loop"
    );
}

void speculative_admission_reclaims_unused_cache() {
    constexpr std::uint64_t bytes = 62500;
    rasterflow::scheduler queue({ 1, bytes, 100000000 });
    const auto consumer = queue.create_consumer();
    queue.replace_desired(consumer, { image("a") }, 1);
    auto job = queue.dispatch(2).at(0);
    require(queue.complete(job.id, true, bytes, 3, 1), "warm reusable cache");
    auto impossible = image("z", 1000);
    impossible.required = false;
    queue.replace_desired(consumer, { impossible }, 4);
    require(
        queue.dispatch(5).empty() && queue.ready_size(image("a").resource),
        "an impossible prefetch does not flush reusable cached pixels"
    );
    auto next = image("b");
    next.required = false;
    queue.replace_desired(consumer, { next }, 6);
    job = queue.dispatch(7).at(0);
    require(
        !queue.ready_size(image("a").resource),
        "unused cache releases room for new speculative demand"
    );
    require(
        job.resource == next.resource
            && queue.complete(job.id, true, bytes, 8, 1),
        "new speculation can use reclaimed capacity"
    );
    auto large = next;
    large.physical_size = { 1000, 1000 };
    queue.replace_desired(consumer, { image("b"), large }, 9);
    require(
        queue.dispatch(10).empty() && queue.ready_size(next.resource),
        "speculative growth cannot consume unlimited residency or discard "
        "useful pixels"
    );
    require(
        queue.observations().resident_bytes == bytes,
        "required size stays resident"
    );
}

}

int main() {
    try {
        required_pixels_do_not_pin_a_speculative_size();
        speculative_residency_is_bounded();
        speculative_admission_reclaims_unused_cache();
        maintenance_does_not_compete_with_required_work();
        required_size_precedes_speculative_upgrade();
        source_work_competes_with_independent_rasters();
        raster_work_waits_for_its_source();
        source_preparation_uses_global_admission();
        resolution_window_drops_historical_maximum();
        speculative_size_cannot_starve_required_content();
        geometry();
        shared_demand();
        cancellation_and_returning_demand();
        generations_and_growth();
        admission_and_priority();
        failure_and_atomic_validation();
        std::cout << "16 scheduler groups passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
