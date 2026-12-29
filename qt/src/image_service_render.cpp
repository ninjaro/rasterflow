#include "image_service_render.hpp"

#include <QElapsedTimer>
#include <QPainter>
#include <QSvgRenderer>
#include <QXmlStreamReader>

#include <algorithm>
#include <utility>

#if QT_VERSION < QT_VERSION_CHECK(6, 9, 0)
#error "Rasterflow static SVG rendering requires Qt 6.9 or newer."
#endif

namespace rasterflow::qt::service_detail {
rendered_image render(
    const std::shared_ptr<const source_snapshot>& source, const render_job& job,
    const std::shared_ptr<std::atomic_bool>& canceled
) {
    rendered_image result;
    if (canceled->load()) {
        return result;
    }
    if (job.operation == job_operation::prepare_source
        && source->bytes.startsWith(QByteArray("\x1f\x8b", 2))) {
        auto metadata = std::make_shared<source_metadata>();
        metadata->error = QStringLiteral(
            "compressed SVG metadata is unsupported; "
            "provide decoded SVG XML"
        );
        result.error = metadata->error;
        result.metadata = std::move(metadata);
        return result;
    }

    // A worker retains at most one parsed SVG. It retains no raster outputs
    // and no QObject crosses threads. Sequential element jobs reuse that
    // parse.
    struct worker_context {
        std::string content_id;
        std::unique_ptr<QSvgRenderer> renderer;
    };

    thread_local worker_context context;
    QElapsedTimer timer;
    timer.start();
    if (context.content_id != source->content_id) {
        result.context = renderer_context::miss;
        context.renderer = std::make_unique<QSvgRenderer>();
        // Static interpretation must precede parsing, including source
        // geometry and catalogue work. Preserve other instance options;
        // never alter Qt's process-wide defaults or the environment.
        auto options = context.renderer->options();
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)                                   \
    && QT_VERSION < QT_VERSION_CHECK(6, 11, 1)
        // These Qt versions dereference a null animator on load with the
        // aggregate flag. Disable both supported formats individually.
        options.setFlag(QtSvg::DisableAnimations, false);
        options |= QtSvg::DisableSMILAnimations | QtSvg::DisableCSSAnimations;
#else
        options |= QtSvg::DisableAnimations;
#endif
        context.renderer->setOptions(options);
        context.renderer->load(source->bytes);
        context.content_id = source->content_id;
        result.timing.renderer_load_us = timer.nsecsElapsed() / 1000;
    } else {
        result.context = renderer_context::hit;
        result.timing.renderer_load_us = 0;
    }
    result.parse_us = timer.nsecsElapsed() / 1000;
    result.renderer_options
        = static_cast<std::uint64_t>(context.renderer->options().toInt());
    if (job.operation != job_operation::rasterize) {
        auto metadata = std::make_shared<source_metadata>();
        timer.restart();
        if (!context.renderer || !context.renderer->isValid()) {
            result.error = QStringLiteral("invalid SVG snapshot");
        } else if (job.operation == job_operation::prepare_source) {
            metadata->document_bounds = context.renderer->viewBoxF();
            // Retain whole-document XML validation, without extracting IDs
            // or asking the renderer for unrelated element geometry.
            QXmlStreamReader xml(source->bytes);
            while (!xml.atEnd()) {
                if (canceled->load())
                    return result;
                xml.readNext();
            }
            if (xml.hasError() || metadata->document_bounds.isEmpty())
                result.error = QStringLiteral(
                    "SVG snapshot has no valid intrinsic geometry"
                );
        } else if (job.operation == job_operation::inspect_element) {
            const auto id = QString::fromStdString(job.resource.element_id);
            ++result.element_inspections;
            metadata->elements.insert(
                id,
                context.renderer->elementExists(id)
                    ? context.renderer->boundsOnElement(id)
                    : QRectF {}
            );
        } else {
            QXmlStreamReader xml(source->bytes);
            while (!xml.atEnd()) {
                if (canceled->load())
                    return result;
                xml.readNext();
                if (!xml.isStartElement())
                    continue;
                const auto id
                    = xml.attributes().value(QStringLiteral("id")).toString();
                if (id.isEmpty())
                    continue;
                ++result.catalog_id_visits;
                if (metadata->elements.contains(id))
                    continue;
                ++result.element_inspections;
                const auto bounds = context.renderer->elementExists(id)
                    ? context.renderer->boundsOnElement(id)
                    : QRectF {};
                metadata->elements.insert(id, bounds);
                if (!bounds.isEmpty())
                    metadata->catalog.push_back(id);
            }
            if (xml.hasError())
                result.error = QStringLiteral("invalid SVG element catalog");
            metadata->catalog.sort();
            metadata->catalog_ready = result.error.isEmpty();
        }
        result.inspection_us = timer.nsecsElapsed() / 1000;
        if (job.operation == job_operation::prepare_source) {
            result.timing.source_validation_us = result.inspection_us;
            metadata->error = result.error;
            result.parse_us += result.inspection_us;
        } else
            result.timing.inspection_us = result.inspection_us;
        result.metadata = std::move(metadata);
        return result;
    }
    if (!context.renderer || !context.renderer->isValid()) {
        result.error = QStringLiteral("invalid SVG source");
        return result;
    }
    if (canceled->load()) {
        return result;
    }
    timer.restart();
    QImage image(
        job.size.width, job.size.height, QImage::Format_ARGB32_Premultiplied
    );
    if (image.isNull()) {
        result.error = QStringLiteral("raster allocation failed");
        return result;
    }
    image.fill(Qt::transparent);
    {
        QPainter painter(&image);
        painter.setRenderHint(QPainter::Antialiasing);
        const QString element = QString::fromStdString(job.resource.element_id);
        const auto bounds = element.isEmpty()
            ? source->metadata.load()->document_bounds
            : source->metadata.load()->elements.value(element);
        auto viewport = bounds;
        if (!job.resource.render_options.empty()) {
            const auto values
                = QString::fromStdString(job.resource.render_options)
                      .split(',');
            viewport = QRectF(
                values.at(0).toDouble(), values.at(1).toDouble(),
                values.at(2).toDouble(), values.at(3).toDouble()
            );
        }
        const double scale = std::min(
            job.size.width / viewport.width(),
            job.size.height / viewport.height()
        );
        const QPointF padding(
            (job.size.width - viewport.width() * scale) / 2,
            (job.size.height - viewport.height() * scale) / 2
        );
        const QRectF target(
            padding + (bounds.topLeft() - viewport.topLeft()) * scale,
            bounds.size() * scale
        );
        if (element.isEmpty()) {
            context.renderer->render(&painter, target);
        } else {
            context.renderer->render(&painter, element, target);
        }
    }
    result.render_us = timer.nsecsElapsed() / 1000;
    result.timing.raster_us = result.render_us;
    if (!canceled->load()) {
        result.image = std::move(image);
    }
    return result;
}
} // namespace rasterflow::qt::service_detail
