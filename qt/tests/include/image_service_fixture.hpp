#pragma once

#include "rasterflow/qt/image_service.hpp"

#include <utility>

namespace image_service_test {

using rasterflow::qt::image_consumer;
using rasterflow::qt::image_request;
using rasterflow::qt::image_service;
using rasterflow::qt::metadata_request;
using rasterflow::qt::source_handle;

inline QByteArray svg(const char* color = "red") {
    return QByteArray(
               "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"20\" "
               "height=\"40\" viewBox=\"0 0 20 40\">"
               "<rect id=\"face\" width=\"20\" height=\"40\" fill=\""
           )
        + color + "\"/></svg>";
}

inline image_request
request(source_handle source, QSize physical = { 100, 100 }) {
    return { std::move(source),
             QStringLiteral("face"),
             physical,
             true,
             0,
             std::nullopt,
             {} };
}
} // namespace image_service_test
