#pragma once

#include "image_source_internal.hpp"
#include "rasterflow/qt/image_service.hpp"

#include <atomic>

namespace rasterflow::qt::service_detail {
inline constexpr auto renderer_configuration
    = "QtSvg/" QT_VERSION_STR
      ";DisableAnimations;ARGB32_Premultiplied;Antialiasing";

struct rendered_image {
    QImage image;
    std::shared_ptr<const source_metadata> metadata;
    QString error;
    std::int64_t parse_us {};
    std::int64_t render_us {};
    std::uint64_t element_inspections {};
    std::uint64_t catalog_id_visits {};
    std::int64_t inspection_us {};
    renderer_context context { renderer_context::not_observed };
    operation_timing timing;
    std::optional<std::uint64_t> renderer_options {};
};

rendered_image render(
    const std::shared_ptr<const source_snapshot>& source, const render_job& job,
    const std::shared_ptr<std::atomic_bool>& canceled
);
} // namespace rasterflow::qt::service_detail
