#ifndef RASTERFLOW_IMAGE_SERVICE_ACCESS_HPP
#define RASTERFLOW_IMAGE_SERVICE_ACCESS_HPP

#include "rasterflow/detail/obligations.hpp"
#include "rasterflow/qt/image_service.hpp"

namespace rasterflow::detail {
// Internal owner-thread test diagnostics; not part of the installed client API.
struct image_service_access {
    [[nodiscard]] static std::vector<scheduler_access::obligation>
    obligations(const qt::image_service& service);
};
}
#endif
