#include "scheduler_checks.hpp"

#include <string>
#include <vector>

namespace scheduler_test {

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

void speculation_cannot_starve_required_content() {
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

void required_pixels_do_not_pin_upgrades() {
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

void unused_resource_records_are_reclaimed() {
    rasterflow::scheduler queue({ 1, 0, 1000000 });
    const auto consumer = queue.create_consumer();
    for (int cycle = 0; cycle < 256; ++cycle) {
        const auto desired = image("turnover-" + std::to_string(cycle));
        queue.replace_desired(consumer, { desired }, 1);
        require(queue.observations().resource_records == 1, "current record");
        queue.replace_desired(consumer, {}, 2);
        require(
            queue.observations().resource_records == 0,
            "withdrawn queued resource does not retain historical state"
        );
        queue.replace_desired(consumer, { desired }, 3);
        const auto canceled = queue.dispatch(4).at(0);
        queue.replace_desired(consumer, {}, 5);
        require(queue.observations().resource_records == 1, "running record");
        require(!queue.complete(canceled.id, true, 62500, 6, 1), "canceled");
        require(queue.observations().resource_records == 0, "acknowledged job");
        queue.replace_desired(consumer, { desired }, 7);
        const auto failed = queue.dispatch(8).at(0);
        require(!queue.complete(failed.id, false, 0, 9, 1), "failed");
        require(queue.observations().resource_records == 1, "current failure");
        require(queue.dispatch(10).empty(), "failed demand does not spin");
        queue.replace_desired(consumer, {}, 11);
        require(queue.observations().resource_records == 0, "retired failure");
        queue.replace_desired(consumer, { desired }, 12);
        const auto ready = queue.dispatch(13).at(0);
        require(queue.complete(ready.id, true, 62500, 14, 1), "current pixels");
        require(queue.observations().resource_records == 1, "required master");
        queue.replace_desired(consumer, {}, 15);
        require(queue.observations().resource_records == 0, "evicted record");
        require(
            queue.take_evictions() == std::vector { desired.resource },
            "record retirement preserves executor eviction notification"
        );
    }
    require(queue.observations().completed_jobs == 256, "turnover successes");
    require(queue.observations().failed_jobs == 256, "turnover failures");
}

} // namespace scheduler_test
