// Standalone Linux measurement client. None of the comparison dependencies
// enter the library, either application, or their build graphs.
#include "../svg_fidelity.hpp"
#include <KGameRenderer>
#include <KGameTheme>
#include <KSvg/Svg>
#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QTimer>
#include <rasterflow/qt/image_service.hpp>
#include <resvg/resvg.h>

#include <cmath>
#include <iostream>
#include <memory>

using namespace rasterflow::qt;

namespace {
QByteArray read_file(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error(file.errorString().toStdString());
    return file.readAll();
}

qint64 memory_kib(QByteArrayView key) {
    const auto status = read_file(QStringLiteral("/proc/self/status"));
    for (const auto& line : status.split('\n')) {
        if (QByteArrayView(line).startsWith(key))
            return line.simplified().split(' ').at(1).toLongLong();
    }
    throw std::runtime_error("missing process memory field");
}

QSizeF fitted(QSizeF bounds, QSize canvas) {
    if (bounds.isEmpty())
        throw std::runtime_error("provider returned empty element bounds");
    return bounds.scaled(canvas, Qt::KeepAspectRatio);
}

// KDE sprite interfaces return an integer-sized image. Preserve the
// element's aspect ratio and center it on the same physical canvas.
template <class Render>
QImage sprite(QSizeF bounds, QSize canvas, Render render) {
    const auto fit = fitted(bounds, canvas).toSize().expandedTo({ 1, 1 });
    const auto image = render(fit);
    if (image.isNull() || image.size() != fit)
        throw std::runtime_error("provider returned an unexpected sprite size");
    if (fit == canvas)
        return image;
    QImage result(canvas, QImage::Format_ARGB32_Premultiplied);
    result.fill(Qt::transparent);
    QPainter painter(&result);
    painter.drawImage(
        QPoint(
            (canvas.width() - fit.width()) / 2,
            (canvas.height() - fit.height()) / 2
        ),
        image
    );
    return result;
}

QImage demand(image_consumer& consumer, const image_request& request) {
    consumer.replace_desired({ request });
    if (consumer.is_pending()) {
        QEventLoop loop;
        QObject::connect(
            &consumer, &image_consumer::images_changed, &loop, [&] {
                if (!consumer.is_pending())
                    loop.quit();
            }
        );
        QTimer::singleShot(30000, &loop, &QEventLoop::quit);
        loop.exec();
    }
    auto image = consumer.image_for(request);
    if (image.isNull())
        throw std::runtime_error(
            "Rasterflow failed to deliver requested image"
        );
    return image;
}

QImage render_tree(resvg_render_tree* tree, const QByteArray& id, QSize size) {
    const auto doc = resvg_get_image_size(tree);
    resvg_rect bounds { 0, 0, doc.width, doc.height };
    if (!id.isEmpty() && !resvg_get_node_stroke_bbox(tree, id, &bounds))
        throw std::runtime_error("resvg missing node bounds");
    const auto fit = fitted({ bounds.width, bounds.height }, size);
    const auto scale = static_cast<float>(fit.width() / bounds.width);
    resvg_transform transform {
        scale,
        0,
        0,
        scale,
        static_cast<float>((size.width() - fit.width()) / 2),
        static_cast<float>((size.height() - fit.height()) / 2)
    };
    QImage image(size, QImage::Format_RGBA8888_Premultiplied);
    image.fill(Qt::transparent);
    auto* pixels = reinterpret_cast<char*>(image.bits());
    if (id.isEmpty())
        resvg_render(tree, transform, size.width(), size.height(), pixels);
    else if (!resvg_render_node(
                 tree, id, transform, size.width(), size.height(), pixels
             ))
        throw std::runtime_error("resvg missing node");
    return image;
}
}

int main(int argc, char** argv) try {
    QApplication app(argc, argv);
    if (argc != 4)
        throw std::runtime_error(
            "usage: provider_screen PROVIDER SVG TRACE.json"
        );
    const QString provider = app.arguments()[1], path = app.arguments()[2];
    const auto trace
        = QJsonDocument::fromJson(read_file(app.arguments()[3])).array();
    if (trace.isEmpty())
        throw std::runtime_error("empty trace");
    QJsonArray rows;
    QElapsedTimer timer;
    timer.start();
    {
        std::unique_ptr<image_service> service;
        image_consumer* consumer = nullptr;
        source_handle source;
        std::unique_ptr<QSvgRenderer> qt;
        std::unique_ptr<KSvg::Svg> kde;
        std::unique_ptr<KGameRenderer> game;
        std::unique_ptr<resvg_render_tree, decltype(&resvg_tree_destroy)> tree(
            nullptr, resvg_tree_destroy
        );
        if (provider == "rasterflow") {
            service = std::make_unique<image_service>();
            consumer = service->create_consumer(service.get());
            source = service->register_source(read_file(path), path);
        } else if (provider == "qtsvg" || provider == "qtsvg-last") {
            qt = std::make_unique<QSvgRenderer>();
            if (!svg_fidelity::load_static(*qt, read_file(path)))
                throw std::runtime_error("QtSvg parse failed");
        } else if (provider == "ksvg") {
            kde = std::make_unique<KSvg::Svg>();
            kde->setContainsMultipleImages(
                !trace.at(0).toObject()["id"].toString().isEmpty()
            );
            kde->setImagePath(path);
        } else if (provider == "kgame") {
            auto theme = std::make_unique<KGameTheme>("provider-screen");
            theme->setGraphicsPath(path);
            game = std::make_unique<KGameRenderer>(theme.release());
        } else if (provider == "resvg") {
            std::unique_ptr<resvg_options, decltype(&resvg_options_destroy)>
                options(resvg_options_create(), resvg_options_destroy);
            resvg_options_load_system_fonts(options.get());
            resvg_render_tree* parsed = nullptr;
            if (resvg_parse_tree_from_file(
                    QFile::encodeName(path), options.get(), &parsed
                )
                != 0)
                throw std::runtime_error("resvg parse failed");
            tree.reset(parsed);
        } else {
            throw std::runtime_error("unknown provider");
        }
        const auto prep_us = timer.nsecsElapsed() / 1000;
        QString previous_id;
        QImage last;
        for (auto job : trace) {
            const auto row = job.toObject();
            const auto id = row["id"].toString();
            const QSize size(row["w"].toInt(), row["h"].toInt());
            if (size.isEmpty())
                throw std::runtime_error("empty request");
            QElapsedTimer clock;
            clock.start();
            QImage image;
            if (service)
                image = demand(
                    *consumer,
                    { .source = source,
                      .element_id = id,
                      .physical_size = size }
                );
            else if (qt) {
                if (provider == "qtsvg-last" && id == previous_id
                    && size == last.size())
                    image = last;
                else
                    image = svg_fidelity::reference(*qt, id, size);
                if (provider == "qtsvg-last") {
                    last = image;
                    previous_id = id;
                }
            } else if (kde) {
                image = sprite(
                    id.isEmpty() ? kde->size() : kde->elementSize(id), size,
                    [&](QSize fit) { return kde->image(fit, id); }
                );
            } else if (game) {
                if (id.isEmpty())
                    throw std::runtime_error(
                        "KGameRenderer requires a named sprite"
                    );
                image = sprite(
                    game->boundsOnSprite(id).size(), size, [&](QSize fit) {
                        return game->spritePixmap(id, fit).toImage();
                    }
                );
            } else {
                image = render_tree(tree.get(), id.toUtf8(), size);
            }
            image = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
            const auto elapsed = clock.nsecsElapsed() / 1000;
            if (image.isNull())
                throw std::runtime_error("empty result");
            QFile output(QStringLiteral("frame-%1.raw").arg(rows.size()));
            if (!output.open(QIODevice::WriteOnly)
                || output.write(
                       reinterpret_cast<const char*>(image.constBits()),
                       image.sizeInBytes()
                   ) != image.sizeInBytes())
                throw std::runtime_error("saving pixels failed");
            rows.append(
                QJsonObject { { "id", id },
                              { "w", image.width() },
                              { "h", image.height() },
                              { "prep_us", prep_us },
                              { "request_us", elapsed },
                              { "rss_kib", memory_kib("VmRSS:") } }
            );
        }
    }
    std::cout << QJsonDocument(
                     QJsonObject {
                         { "rows", rows },
                         { "after_destroy_kib", memory_kib("VmRSS:") },
                         { "peak_kib", memory_kib("VmHWM:") } }
    )
                     .toJson(QJsonDocument::Compact)
                     .constData()
              << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
