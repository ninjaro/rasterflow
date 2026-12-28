#include "rasterflow/render_job.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace rasterflow {
pixel_size normalized_size(
    double width, double height, double height_width_ratio, double headroom
) {
    if (!std::isfinite(width) || !std::isfinite(height)
        || !std::isfinite(height_width_ratio) || !std::isfinite(headroom)
        || width <= 0 || height <= 0 || height_width_ratio <= 0
        || headroom <= 1) {
        throw std::invalid_argument("invalid physical raster geometry");
    }
    const double normalized_width
        = std::max(width, height / height_width_ratio);
    const double normalized_height = normalized_width * height_width_ratio;
    const double target_width = std::ceil(headroom * normalized_width);
    const double target_height = std::ceil(headroom * normalized_height);
    constexpr double maximum = std::numeric_limits<int>::max();
    if (target_width > maximum || target_height > maximum
        || target_width <= width || target_height <= height) {
        throw std::overflow_error(
            "physical raster geometry exceeds integer pixels"
        );
    }
    return { static_cast<int>(target_width), static_cast<int>(target_height) };
}

bool satisfies(pixel_size raster, pixel_size requested) {
    return requested.width > 0 && requested.height > 0
        && raster.width > requested.width && raster.height > requested.height;
}

std::uint64_t pixel_bytes(pixel_size size) {
    if (size.width <= 0 || size.height <= 0) {
        return 0;
    }
    // int dimensions cannot overflow uint64_t at four bytes per pixel.
    return static_cast<std::uint64_t>(size.width)
        * static_cast<std::uint64_t>(size.height) * 4;
}
}
