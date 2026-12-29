#ifndef RASTERFLOW_SVG_FIDELITY_HPP
#define RASTERFLOW_SVG_FIDELITY_HPP

// Test/measurement oracle only. No Rasterflow implementation or metadata is
// used to obtain the source bounds, render pixels, or calculate differences.
#include <QCryptographicHash>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QPainter>
#include <QSvgRenderer>

#include <algorithm>
#include <stdexcept>

namespace svg_fidelity {
inline void configure_static(QSvgRenderer& renderer) {
    auto options = renderer.options();
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)                                   \
    && QT_VERSION < QT_VERSION_CHECK(6, 11, 1)
    // Keep Qt's animator allocated on versions affected by the loader crash.
    options.setFlag(QtSvg::DisableAnimations, false);
    options.setFlag(QtSvg::DisableCSSAnimations);
    options.setFlag(QtSvg::DisableSMILAnimations);
#else
    options.setFlag(QtSvg::DisableAnimations);
#endif
    renderer.setOptions(options);
}

inline bool static_options(const QSvgRenderer& renderer) {
    return renderer.options().testFlag(QtSvg::DisableCSSAnimations)
        && renderer.options().testFlag(QtSvg::DisableSMILAnimations);
}

inline bool load_static(QSvgRenderer& renderer, const QByteArray& bytes) {
    // An independent direct-Qt oracle, configured before parsing any SVG.
    configure_static(renderer);
    return renderer.load(bytes);
}

inline QImage reference(
    QSvgRenderer& renderer, const QString& element, QSize size,
    QRectF viewport = {}
) {
    if (!renderer.isValid() || !static_options(renderer)
        || (!element.isEmpty() && !renderer.elementExists(element)))
        throw std::runtime_error("invalid direct Qt reference source/element");
    const auto geometry = element.isEmpty() ? renderer.viewBoxF()
                                            : renderer.boundsOnElement(element);
    if (viewport.isNull())
        viewport = geometry;
    if (viewport.isEmpty() || geometry.isEmpty() || size.isEmpty())
        throw std::runtime_error("invalid direct Qt reference geometry");
    QImage image(size, QImage::Format_ARGB32_Premultiplied);
    if (image.isNull())
        throw std::runtime_error("direct Qt reference allocation failed");
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    // Explicit uniform fit of the source-coordinate viewport to the physical
    // canvas. QSvgRenderer's default stretching is not an equivalent oracle.
    const double scale = std::min(
        size.width() / viewport.width(), size.height() / viewport.height()
    );
    const QPointF padding(
        (size.width() - viewport.width() * scale) / 2,
        (size.height() - viewport.height() * scale) / 2
    );
    const QRectF target(
        padding + (geometry.topLeft() - viewport.topLeft()) * scale,
        geometry.size() * scale
    );
    if (element.isEmpty())
        renderer.render(&painter, target);
    else
        renderer.render(&painter, element, target);
    return image;
}

inline QString digest(const QImage& image) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    // Hash actual pixels, never uninitialized row padding.
    for (int y = 0; y < image.height(); ++y)
        hash.addData(QByteArrayView(
            reinterpret_cast<const char*>(image.constScanLine(y)),
            static_cast<qsizetype>(image.width()) * 4
        ));
    return QString::fromLatin1(hash.result().toHex());
}

inline QJsonObject difference(const QImage& actual, const QImage& expected) {
    if (actual.isNull() || actual.size() != expected.size()
        || actual.format() != QImage::Format_ARGB32_Premultiplied
        || expected.format() != actual.format())
        throw std::runtime_error("non-equivalent pixel comparison layout");
    qint64 different = 0;
    qint64 transparent = 0;
    qint64 translucent = 0;
    qint64 opaque = 0;
    qint64 channel_sum = 0;
    int maximum = 0;
    QRect box;
    for (int y = 0; y < actual.height(); ++y) {
        const auto* row
            = reinterpret_cast<const QRgb*>(actual.constScanLine(y));
        const auto* other
            = reinterpret_cast<const QRgb*>(expected.constScanLine(y));
        for (int x = 0; x < actual.width(); ++x) {
            const auto a = row[x];
            const auto b = other[x];
            transparent += qAlpha(a) == 0 ? 1 : 0;
            opaque += qAlpha(a) == 255 ? 1 : 0;
            translucent += qAlpha(a) > 0 && qAlpha(a) < 255 ? 1 : 0;
            if (a == b)
                continue;
            ++different;
            box = box.united(QRect(x, y, 1, 1));
            for (int shift : { 0, 8, 16, 24 }) {
                const int delta = std::abs(
                    static_cast<int>((a >> shift) & 255U)
                    - static_cast<int>((b >> shift) & 255U)
                );
                channel_sum += delta;
                maximum = std::max(maximum, delta);
            }
        }
    }
    return { { "different_pixels", different },
             { "max_channel_delta", maximum },
             { "absolute_channel_error", channel_sum },
             { "difference_bounds",
               QJsonArray { box.x(), box.y(), box.width(), box.height() } },
             { "transparent_pixels", transparent },
             { "translucent_pixels", translucent },
             { "opaque_pixels", opaque },
             { "actual_sha256", digest(actual) },
             { "reference_sha256", digest(expected) } };
}
}
#endif
