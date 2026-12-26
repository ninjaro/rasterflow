#include <rasterflow/scheduler.hpp>

#include <iostream>
#include <vector>

int main() {
    rasterflow::scheduler policy;
    const auto consumer = policy.create_consumer();
    const rasterflow::resource_id resource { "demo", "field", "" };
    const auto size = rasterflow::normalized_size(160, 90, 90.0 / 160.0);
    policy.prepare_source("demo", 1024, 0);
    rasterflow::image_demand demand;
    demand.resource = resource;
    demand.physical_size = size;
    demand.height_width_ratio = 90.0 / 160.0;
    policy.replace_desired(consumer, { demand }, 0);
    std::int64_t now = 0;
    std::size_t completed = 0;
    while (!policy.ready_size(resource)) {
        const auto jobs = policy.dispatch(++now);
        if (jobs.empty()) {
            std::cerr << "Scheduler has no runnable work for required demand\n";
            return 1;
        }
        for (const auto& job : jobs) {
            const auto bytes
                = job.operation == rasterflow::job_operation::rasterize
                ? rasterflow::pixel_bytes(job.size)
                : 0;
            if (!policy.complete(job.id, true, bytes, ++now, 1))
                return 1;
            ++completed;
        }
    }
    const auto ready = *policy.ready_size(resource);
    std::cout << "Headless scheduler, simulated executor: " << completed
              << " operations, " << ready.width << 'x' << ready.height
              << " ready\n";
    policy.retire_consumer(consumer, ++now);
    return rasterflow::satisfies(ready, size) ? 0 : 1;
}
