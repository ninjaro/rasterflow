#include "rasterflow/qt/image_service.hpp"
#include <cstdlib>

using rasterflow::scheduler_limits;
using rasterflow::qt::image_service;

extern "C" void make_service(image_service*, QObject*, scheduler_limits) asm(
    "__real__ZN10rasterflow2qt13image_serviceC1EP7QObjectNS_16scheduler_limitsE"
);
extern "C" void
vary_worker_count(image_service*, QObject*, scheduler_limits) asm(
    "__wrap__ZN10rasterflow2qt13image_serviceC1EP7QObjectNS_16scheduler_limitsE"
);

void vary_worker_count(
    image_service* service, QObject* owner, scheduler_limits limits
) {
    if (const char* workers = std::getenv("RF_PROBE_WORKERS")) {
        limits.maximum_jobs = workers[0] == '1' ? 1u : 2u;
    }
    make_service(service, owner, limits);
}
