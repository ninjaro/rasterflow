#include "monitor_host.hpp"
#include "rasterflow/qt/image_service.hpp"
#include "svg_fidelity.hpp"

#include <QAbstractEventDispatcher>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QSvgRenderer>
#include <QThread>
#include <QTimer>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <malloc/malloc.h>
#elif defined(__linux__)
#include <malloc.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <ctime>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <vector>

using rasterflow::qt::image_consumer;
using rasterflow::qt::image_request;
using rasterflow::qt::image_service;
using rasterflow::qt::image_state;
using rasterflow::qt::metadata_request;
using rasterflow::qt::source_content;
using rasterflow::qt::source_handle;

namespace {
void require(bool condition, const char* reason) {
    if (!condition)
        throw std::runtime_error(reason);
}

QByteArray read(const QString& path) {
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "cannot read input");
    return file.readAll();
}

qint64 cpu_us() {
    return static_cast<qint64>(
        static_cast<double>(std::clock()) * 1000000.0 / CLOCKS_PER_SEC
    );
}

QJsonObject memory() {
    QJsonObject result;
    QFile status(QStringLiteral("/proc/self/status"));
    if (status.open(QIODevice::ReadOnly))
        for (const auto& line : status.readAll().split('\n')) {
            const auto parts = line.simplified().split(' ');
            if (parts.size() < 2)
                continue;
            if (parts[0] == "VmRSS:")
                result["rss_kib"] = parts[1].toLongLong();
            if (parts[0] == "VmHWM:")
                result["peak_rss_kib"] = parts[1].toLongLong();
            if (parts[0] == "Threads:")
                result["threads"] = parts[1].toLongLong();
        }
    return result;
}

quint64 worker_ticks() {
    quint64 result = 0;
    for (const auto& id : QDir(QStringLiteral("/proc/self/task"))
                              .entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        QFile comm(
            QStringLiteral("/proc/self/task/") + id + QStringLiteral("/comm")
        );
        if (!comm.open(QIODevice::ReadOnly)
            || !comm.readAll().startsWith("Thread (pooled)"))
            continue;
        QFile stat(
            QStringLiteral("/proc/self/task/") + id + QStringLiteral("/stat")
        );
        if (!stat.open(QIODevice::ReadOnly))
            continue;
        const auto data = stat.readAll();
        const auto fields
            = data.mid(data.lastIndexOf(')') + 2).simplified().split(' ');
        if (fields.size() > 12)
            result += fields[11].toULongLong() + fields[12].toULongLong();
    }
    return result;
}

QSize physical(QRectF bounds, int edge) {
    require(bounds.width() > 0 && bounds.height() > 0, "empty geometry");
    const double scale = edge / std::max(bounds.width(), bounds.height());
    return {
        std::max(1, static_cast<int>(std::floor(bounds.width() * scale))),
        std::max(1, static_cast<int>(std::floor(bounds.height() * scale)))
    };
}

QRectF bounds(const QJsonObject& object) {
    return { 0, 0, object["width"].toDouble(), object["height"].toDouble() };
}

image_request request(
    const source_handle& source, const QString& element, QRectF geometry,
    int edge = 512
) {
    return { source,       element, physical(geometry, edge), true, 0,
             std::nullopt, {} };
}

QJsonObject counts(const image_service& service) {
    const auto o = service.observations();
    QJsonObject result;
    const auto put = [&](const char* key, auto value) {
        result[key] = static_cast<qint64>(value);
    };
    put("source_records", o.source_records);
    put("source_bytes", o.source_bytes);
    put("element_records", o.element_records);
    put("resource_records", o.scheduling.resource_records);
    put("inspection_records", o.scheduling.inspection_records);
    put("resident_bytes", o.scheduling.resident_bytes);
    put("in_flight_bytes", o.scheduling.in_flight_bytes);
    put("running_jobs", o.scheduling.running_jobs);
    put("completed_rasters", o.scheduling.completed_jobs);
    put("completed_sources", o.scheduling.completed_source_jobs);
    put("completed_inspections", o.scheduling.completed_inspection_jobs);
    put("failed_jobs", o.scheduling.failed_jobs);
    put("inspection_us", o.element_inspection_us);
    put("worker_parse_us", o.worker_parse_us);
    put("source_parse_us", o.metadata_parse_us);
    put("worker_render_us", o.worker_render_us);
    put("queue_wait_us", o.queue_wait_us);
    put("canceled_operations", o.canceled_operations);
    return result;
}

class observation {
public:
    explicit observation(image_service& service)
        : service_(service) {
        QObject::connect(
            QAbstractEventDispatcher::instance(),
            &QAbstractEventDispatcher::aboutToBlock, &lifetime_,
            [this] { sample(); }
        );
        sample();
    }

    void sample() {
        const auto value = counts(service_);
        for (auto it = value.begin(); it != value.end(); ++it)
            maxima[it.key()] = std::max(
                maxima.value(it.key()).toInteger(), it.value().toInteger()
            );
    }

    QJsonObject maxima;

private:
    image_service& service_;
    QObject lifetime_;
};

void wait(
    image_service& service, const std::vector<image_consumer*>& consumers,
    const std::function<bool()>& predicate
) {
    if (predicate())
        return;
    QEventLoop loop;
    QTimer watchdog;
    watchdog.setSingleShot(true);
    const auto check = [&] {
        if (predicate())
            loop.quit();
    };
    QObject::connect(&service, &image_service::source_ready, &loop, check);
    QObject::connect(&service, &image_service::source_failed, &loop, check);
    for (auto* consumer : consumers)
        QObject::connect(
            consumer, &image_consumer::images_changed, &loop, check
        );
    QObject::connect(
        QAbstractEventDispatcher::instance(),
        &QAbstractEventDispatcher::aboutToBlock, &loop, check
    );
    QObject::connect(&watchdog, &QTimer::timeout, &loop, &QEventLoop::quit);
    // Hang detection only, never a performance acceptance threshold.
    watchdog.start(120000);
    loop.exec();
    require(predicate(), "workload watchdog expired");
}

void turn() {
    QEventLoop loop;
    QTimer::singleShot(0, &loop, &QEventLoop::quit);
    loop.exec();
}

void drain(image_service& service) {
    turn();
    wait(service, {}, [&] {
        return service.observations().scheduling.running_jobs == 0;
    });
    turn();
}

void ready(
    image_service& service, image_consumer* consumer,
    const image_request& desired
) {
    wait(service, { consumer }, [&] {
        const auto state = consumer->status_for(desired).state;
        return !consumer->image_for(desired).isNull()
            || state == image_state::failed || state == image_state::missing;
    });
    require(!consumer->image_for(desired).isNull(), "image request failed");
}

void prepare(image_service& service, const source_handle& source) {
    wait(service, {}, [&] {
        return source.is_ready() || !source.error().isEmpty();
    });
    require(source.is_ready(), "source preparation failed");
}

void evict(image_service& service) {
    service.set_limits(
        { 2, 0, rasterflow::scheduler_limits {}.in_flight_bytes }
    );
    drain(service);
    service.set_limits({});
}

QJsonObject probe(const QJsonObject& job) {
    QSvgRenderer renderer;
    require(
        svg_fidelity::load_static(renderer, read(job["input"].toString())),
        "Qt rejected source"
    );
    const auto element = job["element"].toString();
    const auto geometry = element.isEmpty() ? renderer.viewBoxF()
                                            : renderer.boundsOnElement(element);
    require(!geometry.isEmpty(), "primary element has no Qt geometry");
    QJsonObject result { { "width", geometry.width() },
                         { "height", geometry.height() } };
    QJsonArray usable;
    for (const auto& value : job["candidates"].toArray()) {
        const auto id = value.toString();
        if (id == element || !renderer.elementExists(id))
            continue;
        const auto area = renderer.boundsOnElement(id);
        if (!area.isEmpty())
            usable.push_back(
                QJsonObject { { "element", id },
                              { "width", area.width() },
                              { "height", area.height() } }
            );
        if (usable.size() == 3)
            break;
    }
    result["prefetch"] = usable;
    return result;
}

QJsonObject fidelity(const QJsonObject& job) {
    const auto bytes = read(job["input"].toString());
    QSvgRenderer direct;
    require(
        svg_fidelity::load_static(direct, bytes), "invalid fidelity reference"
    );
    const auto tags = job["tags"].toObject();
    const auto animation_tags = { "animate", "animateColor", "animateTransform",
                                  "animateMotion", "set" };
    const bool animation_markup = std::any_of(
        animation_tags.begin(), animation_tags.end(),
        [&](const char* tag) { return tags[tag].toInteger() > 0; }
    );
    QJsonArray reference_repeats;
    if (animation_markup) {
        QElapsedTimer clock;
        clock.start();
        const auto initial
            = svg_fidelity::reference(direct, {}, { 1024, 1024 });
        for (int repeat = 0; repeat < 16; ++repeat) {
            auto sample = svg_fidelity::difference(
                svg_fidelity::reference(direct, {}, initial.size()), initial
            );
            sample["elapsed_us"] = clock.nsecsElapsed() / 1000;
            reference_repeats.push_back(sample);
        }
    }
    QStringList elements { QString() };
    const auto primary = job["element"].toString();
    if (!primary.isEmpty())
        elements.push_back(primary);
    for (const auto& candidate : job["prefetch"].toArray()) {
        const auto element = candidate.toObject()["element"].toString();
        if (!elements.contains(element))
            elements.push_back(element);
        if (elements.size() == 3)
            break;
    }
    image_service service;
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* second = service.create_consumer(&owner);
    const source_content content(bytes);
    const auto source = service.register_source(content);
    QJsonArray cases;
    QJsonArray retained;
    qint64 failures = 0;
    const auto record = [&](const QString& label, const QString& element,
                            const QImage& image, QRectF viewport, QSize logical,
                            int dpr) {
        auto result = svg_fidelity::difference(
            image,
            svg_fidelity::reference(direct, element, image.size(), viewport)
        );
        result["case"] = label;
        result["element"] = element;
        result["logical_request"]
            = QJsonArray { logical.width(), logical.height() };
        result["dpr"] = dpr;
        result["physical_master"]
            = QJsonArray { image.width(), image.height() };
        result["viewport"] = QJsonArray { viewport.x(), viewport.y(),
                                          viewport.width(), viewport.height() };
        failures += result["different_pixels"].toInteger() != 0 ? 1 : 0;
        cases.push_back(result);
    };
    for (const auto& element : elements) {
        const auto geometry = element.isEmpty()
            ? direct.viewBoxF()
            : direct.boundsOnElement(element);
        require(!geometry.isEmpty(), "empty fidelity geometry");
        const std::vector<QRectF> frames {
            {},
            { geometry.x() + geometry.width() / 8,
              geometry.y() + geometry.height() / 4, geometry.width() * 5 / 8,
              geometry.height() / 2 },
            { geometry.x() - geometry.width() / 4,
              geometry.y() - geometry.height() / 4, geometry.width() * 3 / 2,
              geometry.height() * 3 / 2 }
        };
        for (int frame = 0; frame < static_cast<int>(frames.size()); ++frame) {
            for (int dpr : { 1, 2 }) {
                for (const auto logical :
                     { QSize(113, 79), QSize(229, 157), QSize(97, 181) }) {
                    auto desired = request(source, element, geometry);
                    desired.physical_size = logical * dpr;
                    desired.viewport = frames[static_cast<std::size_t>(frame)];
                    auto smaller = desired;
                    smaller.physical_size = logical;
                    first->replace_desired({ desired });
                    second->replace_desired({ smaller });
                    ready(service, first, desired);
                    ready(service, second, smaller);
                    drain(service);
                    const auto image = first->image_for(desired);
                    require(
                        image.width() > desired.physical_size.width()
                            && image.height() > desired.physical_size.height(),
                        "fidelity master does not satisfy physical demand"
                    );
                    require(
                        image.constBits()
                            == second->image_for(smaller).constBits(),
                        "equivalent fidelity consumers did not share master"
                    );
                    record(
                        QStringLiteral("frame_%1").arg(frame), element, image,
                        desired.viewport, logical, dpr
                    );
                }
            }
        }
        // Preserve an image through actual replacement by a different corpus
        // source, return to the original, and backend eviction. Reuse the same
        // independent renderer; neither service metadata nor pixels feed it.
        const auto desired = request(source, element, geometry, 128);
        first->replace_desired({ desired });
        second->replace_desired({ desired });
        ready(service, first, desired);
        drain(service);
        const auto held = first->image_for(desired);
        const auto held_digest = svg_fidelity::digest(held);
        const auto before = service.observations().scheduling.completed_jobs;
        first->replace_desired({ desired });
        drain(service);
        require(
            service.observations().scheduling.completed_jobs == before,
            "unchanged fidelity demand rerendered"
        );
        const auto alternate = job["alternate"].toObject();
        const auto replacement
            = service.register_source(read(alternate["input"].toString()));
        require(
            replacement.content_id() != source.content_id(),
            "fidelity switching requires distinct source contents"
        );
        const auto next = request(
            replacement, alternate["element"].toString(), bounds(alternate), 128
        );
        first->replace_desired({ next });
        second->replace_desired({ next });
        ready(service, first, next);
        ready(service, second, next);
        drain(service);
        QSvgRenderer alternate_direct;
        require(
            svg_fidelity::load_static(
                alternate_direct, read(alternate["input"].toString())
            ),
            "invalid switched fidelity reference"
        );
        const auto changed = first->image_for(next);
        auto changed_result = svg_fidelity::difference(
            changed,
            svg_fidelity::reference(
                alternate_direct, next.element_id, changed.size()
            )
        );
        changed_result["case"] = "switched_source";
        changed_result["element"] = next.element_id;
        changed_result["physical_master"]
            = QJsonArray { changed.width(), changed.height() };
        changed_result["source_content_id"]
            = QString::fromStdString(replacement.content_id());
        failures += changed_result["different_pixels"].toInteger() != 0 ? 1 : 0;
        cases.push_back(changed_result);
        first->replace_desired({ desired });
        second->replace_desired({ desired });
        ready(service, first, desired);
        drain(service);
        record(
            QStringLiteral("returned_source"), element,
            first->image_for(desired), {}, desired.physical_size, 1
        );
        first->replace_desired({});
        second->replace_desired({});
        evict(service);
        require(
            service.observations().scheduling.resident_bytes == 0,
            "fidelity eviction retained a backend master"
        );
        require(
            svg_fidelity::digest(held) == held_digest,
            "retained fidelity image changed after source replacement/eviction"
        );
        record(
            QStringLiteral("retained_after_eviction"), element, held, {},
            desired.physical_size, 1
        );
        retained.push_back(
            QJsonObject { { "element", element }, { "sha256", held_digest } }
        );
        // Deliberately retain a small master while the current larger target
        // is admission-blocked. The lookup must return the original pixels,
        // never resample, dispatch, or make strict target readiness true.
        for (int frame = 0; frame < 2; ++frame) {
            for (int dpr : { 1, 2 }) {
                auto low = request(source, element, geometry);
                low.physical_size = QSize(32, 48) * dpr;
                low.viewport = frames[static_cast<std::size_t>(frame)];
                first->replace_desired({ low });
                ready(service, first, low);
                drain(service);
                const auto original = first->image_for(low);
                auto high = low;
                high.physical_size *= 4;
                service.set_limits({ 2, 67108864, 1 });
                first->replace_desired({ high });
                const auto before_query = service.observations();
                const auto fallback
                    = first->cached_image_for(high, low.physical_size);
                require(
                    fallback.state
                            == rasterflow::qt::cached_image_state::
                                usable_fallback
                        && fallback.revision.has_value()
                        && fallback.resource == high.resource()
                        && fallback.image.constBits() == original.constBits()
                        && first->image_for(high).isNull()
                        && first->is_pending_required()
                        && first->cached_image_for(high).image.isNull(),
                    "fallback changed pixels, ownership or strict target "
                    "quality"
                );
                require(
                    service.observations().scheduling == before_query.scheduling
                        && service.observations().observed_operations
                            == before_query.observed_operations,
                    "fallback query changed work or cache state"
                );
                record(
                    QStringLiteral("fallback_frame_%1").arg(frame), element,
                    fallback.image, low.viewport, QSize(32, 48), dpr
                );
                service.set_limits({ 2, 67108864, 67108864 });
                ready(service, first, high);
                drain(service);
                const auto target
                    = first->cached_image_for(high, low.physical_size);
                require(
                    target.state
                            == rasterflow::qt::cached_image_state::target_ready
                        && target.revision == fallback.revision
                        && target.image == first->image_for(high),
                    "target did not complete normally after fallback"
                );
                record(
                    QStringLiteral("fallback_target_frame_%1").arg(frame),
                    element, target.image, high.viewport, QSize(128, 192), dpr
                );
                first->replace_desired({});
                evict(service);
                require(
                    fallback.image == original
                        && !first->cached_image_for(high, low.physical_size)
                                .revision,
                    "retained fallback pixels or withdrawn ownership changed"
                );
            }
        }
    }
    return { { "mode", "fidelity" },
             { "input_animation_markup", animation_markup },
             { "animated", direct.animated() },
             { "static_reference",
               direct.options().testFlag(QtSvg::DisableAnimations) },
             { "qt_svg_options",
               static_cast<qint64>(direct.options().toInt()) },
             { "direct_qt_repeats", reference_repeats },
             { "cases", cases },
             { "failed_comparisons", failures },
             { "retained_images", retained },
             { "elements", QJsonArray::fromStringList(elements) },
             { "counters", counts(service) },
             { "memory_after", memory() } };
}

QJsonObject benchmark(const QJsonObject& job) {
    const auto mode = job["mode"].toString();
    const auto element = job["element"].toString();
    const auto geometry = bounds(job);
    const int iterations = job["iterations"].toInt(100);
    require(iterations > 0, "iterations must be positive");
    QElapsedTimer total;
    total.start();
    const auto cpu_begin = cpu_us();
    QJsonObject result { { "mode", mode }, { "memory_before", memory() } };
    QElapsedTimer stage;
    stage.start();
    auto bytes = read(job["input"].toString());
    result["read_us"] = stage.nsecsElapsed() / 1000;
    stage.restart();
    const source_content content(std::move(bytes));
    result["content_us"] = stage.nsecsElapsed() / 1000;
    image_service service;
    observation observer(service);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto* other = service.create_consumer(&owner);
    auto* metadata = service.create_consumer(&owner);
    stage.restart();
    QElapsedTimer registration;
    registration.start();
    const auto source = service.register_source(content);
    result["register_us"] = stage.nsecsElapsed() / 1000;
    QObject::connect(
        &service, &image_service::source_ready, &owner, [&](const QString& id) {
            if (id == QString::fromStdString(source.content_id()))
                result["source_ready_us"] = registration.nsecsElapsed() / 1000;
        }
    );
    const auto desired = request(source, element, geometry);
    QJsonArray latencies;
    QJsonArray settled;
    QJsonArray registrations;
    QJsonArray control;

    if (mode == QStringLiteral("cold")) {
        QElapsedTimer first;
        first.start();
        consumer->replace_desired({ desired });
        ready(service, consumer, desired);
        result["demand_us"] = first.nsecsElapsed() / 1000;
        result["first_use_us"]
            = total.nsecsElapsed() / 1000 - result["read_us"].toInteger();
        latencies.push_back(result["first_use_us"]);
    } else {
        stage.restart();
        prepare(service, source);
        result["preparation_us"] = stage.nsecsElapsed() / 1000;
        if (mode == QStringLiteral("warm")) {
            consumer->replace_desired({ desired });
            ready(service, consumer, desired);
            drain(service);
            const auto completed
                = service.observations().scheduling.completed_jobs;
            const auto* pixels = consumer->image_for(desired).constBits();
            for (int index = 0; index < iterations; ++index) {
                stage.restart();
                require(
                    service.register_source(content) == source,
                    "warm source mismatch"
                );
                registrations.push_back(stage.nsecsElapsed() / 1000);
                other->replace_desired({});
                stage.restart();
                other->replace_desired({ desired });
                ready(service, other, desired);
                latencies.push_back(stage.nsecsElapsed() / 1000);
                require(
                    other->image_for(desired).constBits() == pixels,
                    "cache backing mismatch"
                );
            }
            require(
                service.observations().scheduling.completed_jobs == completed,
                "warm demand unexpectedly rerendered"
            );
            result["cache_hits"] = iterations;
            result["additional_rasters"] = 0;
        } else if (mode == QStringLiteral("consumers")) {
            auto* third = service.create_consumer(&owner);
            auto* fourth = service.create_consumer(&owner);
            const std::vector<image_consumer*> clients { consumer, other, third,
                                                         fourth };
            for (int index = 0; index < iterations; ++index) {
                for (auto* client : clients)
                    client->replace_desired({});
                evict(service);
                const auto before
                    = service.observations().scheduling.completed_jobs;
                stage.restart();
                for (auto* client : clients)
                    client->replace_desired({ desired });
                for (auto* client : clients) {
                    ready(service, client, desired);
                    latencies.push_back(stage.nsecsElapsed() / 1000);
                    require(
                        client->image_for(desired).constBits()
                            == consumer->image_for(desired).constBits(),
                        "concurrent master not shared"
                    );
                }
                drain(service);
                require(
                    service.observations().scheduling.completed_jobs
                        == before + 1,
                    "duplicate concurrent raster"
                );
            }
            result["coalesced_deliveries"] = iterations * 4;
            result["dedup_excess_rasters"] = 0;
        } else if (mode == QStringLiteral("resize")) {
            const std::vector<int> edges { 256, 512, 1024, 512, 256 };
            for (int index = 0; index < iterations; ++index) {
                const auto next = request(
                    source, element, geometry,
                    edges[static_cast<std::size_t>(index) % edges.size()]
                );
                stage.restart();
                consumer->replace_desired({ next });
                ready(service, consumer, next);
                latencies.push_back(stage.nsecsElapsed() / 1000);
                drain(service);
                settled.push_back(stage.nsecsElapsed() / 1000);
            }
        } else if (mode == QStringLiteral("switch")) {
            const source_content alternate_content(
                read(job["alternate_input"].toString())
            );
            const auto alternate = service.register_source(alternate_content);
            prepare(service, alternate);
            const auto second = request(
                alternate, job["alternate_element"].toString(),
                bounds(job["alternate"].toObject())
            );
            for (int index = 0; index < iterations; ++index) {
                const auto& next = index % 2 == 0 ? desired : second;
                stage.restart();
                consumer->replace_desired({ next });
                ready(service, consumer, next);
                latencies.push_back(stage.nsecsElapsed() / 1000);
                drain(service);
            }
            const auto expected = std::min(
                static_cast<unsigned long long>(iterations),
                alternate == source ? 1ULL : 2ULL
            );
            require(
                service.observations().scheduling.completed_jobs == expected,
                "cached source switch rerendered"
            );
            result["cache_hits"]
                = std::max(0, iterations - static_cast<int>(expected));
        } else if (mode == QStringLiteral("pressure")) {
            metadata->replace_desired({}, { { source, element } });
            wait(service, { metadata }, [&] {
                return source.is_inspected(element);
            });
            const auto size = rasterflow::normalized_size(
                desired.physical_size.width(), desired.physical_size.height(),
                geometry.height() / geometry.width()
            );
            const auto reservation = rasterflow::pixel_bytes(size);
            for (int index = 0; index < iterations; ++index) {
                consumer->replace_desired({});
                evict(service);
                service.set_limits({ 2, 0, reservation - 1 });
                stage.restart();
                consumer->replace_desired({ desired });
                wait(service, { consumer }, [&] {
                    return consumer->status_for(desired).state
                        == image_state::resource_constrained;
                });
                control.push_back(stage.nsecsElapsed() / 1000);
                require(
                    service.observations().scheduling.failed_jobs == 0,
                    "pressure misreported as failure"
                );
                stage.restart();
                service.set_limits({ 2, 0, reservation });
                ready(service, consumer, desired);
                latencies.push_back(stage.nsecsElapsed() / 1000);
                drain(service);
            }
            result["recovered_requests"] = iterations;
        } else if (mode == QStringLiteral("prefetch")) {
            std::vector<image_request> speculative;
            std::vector<metadata_request> queries { { source, element } };
            source_handle alternate;
            for (const auto& item : job["prefetch"].toArray()) {
                const auto candidate = item.toObject();
                auto future = request(
                    source, candidate["element"].toString(), bounds(candidate),
                    1024
                );
                future.required = false;
                speculative.push_back(future);
                queries.push_back({ source, future.element_id });
            }
            if (speculative.empty()) {
                alternate = service.register_source(
                    source_content(read(job["alternate_input"].toString()))
                );
                prepare(service, alternate);
                auto future = request(
                    alternate, job["alternate_element"].toString(),
                    bounds(job["alternate"].toObject()), 1024
                );
                future.required = false;
                speculative.push_back(future);
                queries.push_back({ alternate, future.element_id });
            }
            metadata->replace_desired({}, queries);
            wait(service, { metadata }, [&] {
                return !metadata->is_pending();
            });
            result["prefetch_requests_per_trial"]
                = static_cast<qint64>(speculative.size());
            QJsonArray active;
            for (int index = 0; index < iterations; ++index) {
                // Paired AB/BA order; forced eviction is a workload action.
                for (const bool with_prefetch :
                     { index % 2 != 0, index % 2 == 0 }) {
                    consumer->replace_desired({});
                    other->replace_desired({});
                    evict(service);
                    if (with_prefetch) {
                        other->replace_desired(speculative);
                        wait(service, { other }, [&] {
                            return service.observations()
                                       .scheduling.running_jobs
                                > 0
                                || !other->is_pending();
                        });
                        active.push_back(
                            static_cast<qint64>(
                                service.observations().scheduling.running_jobs
                            )
                        );
                    }
                    stage.restart();
                    consumer->replace_desired({ desired });
                    ready(service, consumer, desired);
                    const auto duration = stage.nsecsElapsed() / 1000;
                    (with_prefetch ? latencies : control).push_back(duration);
                    other->replace_desired({});
                    drain(service);
                }
            }
            result["active_prefetch_before_required"] = active;
            // Include completions before required dispatch as well. Canceled
            // worker attempts are not accepted rasters in this counter.
            result["unconsumed_prefetch_rasters"]
                = static_cast<qint64>(
                      service.observations().scheduling.completed_jobs
                  )
                - 2 * static_cast<qint64>(iterations);
        } else {
            throw std::invalid_argument("unknown workload");
        }
    }
    drain(service);
    observer.sample();
    result["latencies_us"] = latencies;
    result["settled_us"] = settled;
    result["register_latencies_us"] = registrations;
    result["control_latencies_us"] = control;
    result["counters"] = counts(service);
    result["observed_maxima"] = observer.maxima;
    result["wall_us"] = total.nsecsElapsed() / 1000;
    result["cpu_us"] = cpu_us() - cpu_begin;
    result["memory_after"] = memory();
    return result;
}

QString state_name(image_state state) {
    switch (state) {
    case image_state::withdrawn:
        return QStringLiteral("withdrawn");
    case image_state::preparing_source:
        return QStringLiteral("preparing_source");
    case image_state::inspecting_metadata:
        return QStringLiteral("inspecting_metadata");
    case image_state::pending:
        return QStringLiteral("pending");
    case image_state::ready:
        return QStringLiteral("ready");
    case image_state::missing:
        return QStringLiteral("missing");
    case image_state::failed:
        return QStringLiteral("failed");
    case image_state::resource_constrained:
        return QStringLiteral("resource_constrained");
    }
    throw std::runtime_error("unknown image state");
}

int unfinished_workers(const image_service& service) {
    int result = 0;
    for (auto* watcher : service.findChildren<QFutureWatcherBase*>())
        result += !watcher->isFinished();
    return result;
}

struct workload_source {
    QJsonObject spec;
    source_content content;
    source_handle handle;
    QString speculative_element;
    QRectF speculative_bounds;
};

workload_source workload_input(const QJsonObject& spec) {
    const auto candidates = spec["prefetch"].toArray();
    const auto future = candidates.isEmpty() ? spec : candidates[0].toObject();
    return { spec,
             source_content(read(spec["input"].toString())),
             {},
             future["element"].toString(),
             bounds(future) };
}

std::uint64_t reservation(const image_request& desired, QRectF geometry) {
    return rasterflow::pixel_bytes(
        rasterflow::normalized_size(
            desired.physical_size.width(), desired.physical_size.height(),
            geometry.height() / geometry.width()
        )
    );
}

rasterflow::preparation_intent registration_intent(const QJsonObject& job) {
    return job["deferred_preparation"].toBool()
        ? rasterflow::preparation_intent::deferred
        : rasterflow::preparation_intent::required;
}

// Read the existing bounded observations before withdrawal reclaims records.
// These are per-operation elapsed intervals, not additive request CPU costs.
QJsonObject operation_cost(const rasterflow::operation_cost_record& record) {
    const auto& cost = record.latest;
    const auto latency = rasterflow::elapsed_for(cost);
    QJsonObject row {
        { "source", QString::fromStdString(cost.job.resource.source_id) },
        { "element", QString::fromStdString(cost.job.resource.element_id) },
        { "operation", static_cast<int>(cost.job.operation) },
        { "context", static_cast<int>(cost.context) },
        { "outcome", static_cast<int>(cost.outcome) }
    };
    const auto put
        = [&row](const char* name, std::optional<std::int64_t> value) {
              row[name] = value ? QJsonValue(static_cast<qint64>(*value))
                                : QJsonValue();
          };
    put("dependency_wait_us", latency.dependency_wait_us);
    put("admission_wait_us", latency.admission_wait_us);
    put("submission_us", latency.submission_us);
    put("worker_wait_us", latency.worker_wait_us);
    put("worker_elapsed_us", latency.worker_elapsed_us);
    put("delivery_wait_us", latency.delivery_wait_us);
    put("owner_processing_us", latency.owner_processing_us);
    put("total_elapsed_us", latency.total_elapsed_us);
    put("renderer_load_us", cost.timing.renderer_load_us);
    put("source_validation_us", cost.timing.source_validation_us);
    put("inspection_us", cost.timing.inspection_us);
    put("raster_us", cost.timing.raster_us);
    row["job_id"] = static_cast<qint64>(cost.job.id);
    row["physical_width"] = cost.job.size.width;
    row["physical_height"] = cost.job.size.height;
    row["configuration"] = QString::fromStdString(cost.renderer_configuration);
    row["render_options"]
        = QString::fromStdString(cost.job.resource.render_options);
    row["qt_renderer_options"] = cost.renderer_options
        ? QJsonValue(static_cast<qint64>(*cost.renderer_options))
        : QJsonValue();
    row["comparable_samples"] = record.estimate
        ? QJsonValue(static_cast<qint64>(record.estimate->comparable_samples))
        : QJsonValue();
    return row;
}

QJsonArray operation_costs(const image_service& service) {
    QJsonArray result;
    for (const auto& record : service.operation_costs())
        result.push_back(operation_cost(record));
    return result;
}

QJsonObject phased_contention(const QJsonObject& job) {
    const auto mode = job["mode"].toString();
    const auto phase = mode.mid(mode.lastIndexOf('_') + 1);
    const bool warm = mode.startsWith(QStringLiteral("warm_"));
    // Acquisition is outside first-use timing, as in the original cold probe.
    const auto primary_bytes = read(job["input"].toString());
    std::vector<workload_source> backgrounds;
    for (const auto& value : job["companions"].toArray())
        backgrounds.push_back(workload_input(value.toObject()));
    require(
        backgrounds.size() == 2, "contention requires two distinct companions"
    );
    image_service service;
    observation observer(service);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto* holder = service.create_consumer(&owner);
    source_handle primary;
    const auto geometry = bounds(job);
    const auto element = job["element"].toString();
    QJsonObject result { { "memory_before", memory() },
                         { "target_warm", warm } };
    const auto cpu_begin = cpu_us();
    if (warm) {
        primary = service.register_source(
            source_content(primary_bytes), {}, registration_intent(job)
        );
        holder->replace_desired({}, { { primary, element } });
        wait(service, { holder }, [&] { return !holder->is_pending(); });
        require(primary.is_inspected(element), "warm target metadata missing");
    }
    rasterflow::scheduler_limits limits;
    if (phase == QStringLiteral("budget")) {
        const auto desired = request(primary, element, geometry);
        limits.in_flight_bytes = warm
            ? reservation(desired, geometry)
            : static_cast<std::uint64_t>(primary_bytes.size());
        limits.in_flight_bytes
            = std::max(limits.in_flight_bytes, reservation(desired, geometry));
        for (const auto& background : backgrounds)
            limits.in_flight_bytes = std::max(
                limits.in_flight_bytes, background.content.byte_size()
            );
        service.set_limits(limits);
    }
    std::vector<image_consumer*> clients;
    for (auto& background : backgrounds) {
        background.handle = service.register_source(
            background.content, {}, registration_intent(job)
        );
        clients.push_back(service.create_consumer(&owner));
    }
    if (phase != QStringLiteral("prepare") && phase != QStringLiteral("budget"))
        for (std::size_t index = 0; index < backgrounds.size(); ++index) {
            clients[index]->replace_desired(
                {},
                { { backgrounds[index].handle,
                    {},
                    rasterflow::job_operation::prepare_source } }
            );
            prepare(service, backgrounds[index].handle);
        }
    for (std::size_t index = 0; index < backgrounds.size(); ++index) {
        const auto& background = backgrounds[index];
        metadata_request query { background.handle,
                                 background.speculative_element };
        query.required = false;
        query.priority = -1;
        if (phase == QStringLiteral("raster")) {
            clients[index]->replace_desired({}, { query });
            wait(service, { clients[index] }, [&] {
                return !clients[index]->is_pending();
            });
        } else {
            clients[index]->replace_desired({}, { query });
        }
    }
    if (phase == QStringLiteral("raster"))
        for (std::size_t index = 0; index < backgrounds.size(); ++index) {
            const auto& background = backgrounds[index];
            auto future = request(
                background.handle, background.speculative_element,
                background.speculative_bounds, 1024
            );
            future.required = false;
            future.priority = -1;
            clients[index]->replace_desired({ future });
        }
    if (!job["queued_preparation"].toBool()) {
        turn();
        wait(service, clients, [&] {
            return service.observations().scheduling.running_jobs > 0
                || std::ranges::all_of(clients, [](auto* client) {
                       return !client->is_pending();
                   });
        });
    }
    result["deferred_preparation"] = job["deferred_preparation"].toBool();
    result["queued_preparation"] = job["queued_preparation"].toBool();
    QJsonArray pending_sources, pending_inspections;
    for (const auto& background : backgrounds) {
        pending_sources.push_back(!background.handle.is_ready());
        pending_inspections.push_back(
            !background.handle.is_inspected(background.speculative_element)
        );
    }
    result["background_sources_pending_at_arrival"] = pending_sources;
    result["background_inspections_pending_at_arrival"] = pending_inspections;
    result["counters_at_arrival"] = counts(service);
    result["unfinished_workers_at_arrival"] = unfinished_workers(service);
    result["in_flight_limit"] = static_cast<qint64>(limits.in_flight_bytes);
    result["memory_at_arrival"] = memory();
    QElapsedTimer elapsed;
    elapsed.start();
    if (!warm)
        primary = service.register_source(
            source_content(primary_bytes), {}, registration_intent(job)
        );
    result["unfinished_workers_after_registration"]
        = unfinished_workers(service);
    const auto desired = request(primary, element, geometry);
    QJsonArray timeline;
    QString last_state;
    QObject timing_lifetime;
    result["constraint_with_free_worker_observed"] = false;
    const auto sample = [&] {
        const auto state = state_name(consumer->status_for(desired).state);
        const auto running = service.observations().scheduling.running_jobs;
        if (state == QStringLiteral("resource_constrained")
            && running < limits.maximum_jobs)
            result["constraint_with_free_worker_observed"] = true;
        if (state != last_state) {
            timeline.push_back(
                QJsonObject { { "state", state },
                              { "us", elapsed.nsecsElapsed() / 1000 },
                              { "running_jobs", static_cast<qint64>(running) } }
            );
            last_state = state;
        }
    };
    QObject::connect(
        &service, &image_service::source_ready, &timing_lifetime,
        [&](const QString& id) {
            if (id == QString::fromStdString(primary.content_id()))
                result["source_ready_us"] = elapsed.nsecsElapsed() / 1000;
            sample();
        }
    );
    QObject::connect(
        consumer, &image_consumer::images_changed, &timing_lifetime, sample
    );
    QObject::connect(
        QAbstractEventDispatcher::instance(),
        &QAbstractEventDispatcher::aboutToBlock, &timing_lifetime, sample
    );
    consumer->replace_desired({ desired });
    sample();
    ready(service, consumer, desired);
    const auto duration = elapsed.nsecsElapsed() / 1000;
    sample();
    result["latencies_us"] = QJsonArray { duration };
    result[warm ? "warm_latencies_us" : "cold_latencies_us"]
        = QJsonArray { duration };
    result["timeline"] = timeline;
    result["counters_at_delivery"] = counts(service);
    result["operation_costs_at_delivery"] = operation_costs(service);
    for (auto* client : clients)
        client->replace_desired({});
    drain(service);
    const auto completed = service.observations().scheduling.completed_jobs;
    auto* repeated = service.create_consumer(&owner);
    elapsed.restart();
    repeated->replace_desired({ desired });
    ready(service, repeated, desired);
    result["cache_latencies_us"] = QJsonArray { elapsed.nsecsElapsed() / 1000 };
    require(
        completed == service.observations().scheduling.completed_jobs,
        "repeat demand rerendered"
    );
    require(
        repeated->image_for(desired).constBits()
            == consumer->image_for(desired).constBits(),
        "repeat demand did not share pixels"
    );
    observer.sample();
    result["cache_hits"] = 1;
    result["unconsumed_prefetch_rasters"] = static_cast<qint64>(completed) - 1;
    result["completed_unused_sources"] = static_cast<qint64>(
        std::ranges::count_if(backgrounds, [](const auto& value) {
            return value.handle.is_ready();
        })
    );
    result["retained_unused_inspections"] = static_cast<qint64>(
        std::ranges::count_if(backgrounds, [](const auto& value) {
            return value.handle.is_inspected(value.speculative_element);
        })
    );
    // Withdrawal can reclaim inspected geometry. Accepted-work history is
    // cumulative and must not be inferred from the live metadata gauge.
    const qint64 required_inspections = element.isEmpty() ? 0 : 1;
    result["required_inspection_jobs"] = required_inspections;
    result["completed_unused_inspections"]
        = static_cast<qint64>(
              service.observations().scheduling.completed_inspection_jobs
          )
        - required_inspections;
    result["counters"] = counts(service);
    result["observed_maxima"] = observer.maxima;
    result["cpu_us"] = cpu_us() - cpu_begin;
    result["memory_after"] = memory();
    require(
        service.observations().scheduling.failed_jobs == 0,
        "unexpected failed contention job"
    );
    return result;
}

QJsonObject mixed_contention(const QJsonObject& job) {
    const auto mode = job["mode"].toString();
    const int arrivals = job["iterations"].toInt();
    require(arrivals >= 6, "mixed workload needs at least six arrivals");
    std::vector<workload_source> inputs { workload_input(job) };
    for (const auto& value : job["companions"].toArray())
        inputs.push_back(workload_input(value.toObject()));
    require(inputs.size() == 3, "mixed workload needs three sources");
    image_service service;
    observation observer(service);
    QObject owner;
    const auto cpu_begin = cpu_us();
    QJsonObject result { { "memory_before", memory() } };
    for (auto& input : inputs)
        input.handle = service.register_source(
            input.content, {}, registration_intent(job)
        );
    auto* holder = service.create_consumer(&owner);
    if (mode != QStringLiteral("mixed")) {
        std::vector<metadata_request> queries;
        for (const auto& input : inputs) {
            queries.push_back(
                { input.handle, input.spec["element"].toString() }
            );
            queries.push_back({ input.handle, input.speculative_element });
        }
        holder->replace_desired({}, queries);
        wait(service, { holder }, [&] { return !holder->is_pending(); });
    }
    rasterflow::scheduler_limits limits;
    if (mode == QStringLiteral("mixed_budget")) {
        limits.in_flight_bytes = 0;
        for (const auto& input : inputs) {
            limits.in_flight_bytes = std::max(
                limits.in_flight_bytes,
                reservation(
                    request(
                        input.handle, input.spec["element"].toString(),
                        bounds(input.spec), 1024
                    ),
                    bounds(input.spec)
                )
            );
            limits.in_flight_bytes = std::max(
                limits.in_flight_bytes,
                reservation(
                    request(
                        input.handle, input.speculative_element,
                        input.speculative_bounds, 1024
                    ),
                    input.speculative_bounds
                )
            );
        }
        limits.resident_bytes = limits.in_flight_bytes;
        service.set_limits(limits);
    }
    result["counters_at_start"] = counts(service);
    result["in_flight_limit"] = static_cast<qint64>(limits.in_flight_bytes);
    result["resident_limit"] = static_cast<qint64>(limits.resident_bytes);

    struct slot {
        image_consumer* client {};
        image_request desired;
        std::size_t consumer_index {}, running_at_arrival {};
        int id {};
        std::int64_t started {};
        bool active {}, cold {}, cold_metadata {}, cache_hit {}, constrained {};
    };

    std::vector<slot> window(6);
    std::vector<image_consumer*> clients;
    for (auto& value : window) {
        value.client = service.create_consumer(&owner);
        clients.push_back(value.client);
    }
    int issued = 0, canceled = 0, priority_changes = 0, source_replacements = 0;
    int cache_hits = 0, required_completed = 0, speculative_completed = 0;
    int constrained_requests = 0;
    QJsonArray samples, latencies, cold, warm, speculative;
    std::set<qint64> required_masters, speculative_masters;
    const auto issue = [&](std::size_t index) {
        auto& value = window[index];
        const auto previous = value.desired.source;
        // Offered source/size/intent sequence depends on arrival ID, not which
        // consumer finished first. Cancellation outcomes remain workload
        // feedback.
        auto next = (static_cast<std::size_t>(issued) / window.size()
                     + static_cast<std::size_t>(issued))
            % inputs.size();
        const bool required = issued % 3 != 2;
        for (std::size_t attempt = 0; attempt < inputs.size(); ++attempt) {
            if (required || !inputs[next].speculative_element.isEmpty())
                break;
            next = (next + 1) % inputs.size();
        }
        const auto& input = inputs[next];
        const auto element = required ? input.spec["element"].toString()
                                      : input.speculative_element;
        const auto geometry
            = required ? bounds(input.spec) : input.speculative_bounds;
        const std::vector<int> edges { 256, 512, 1024 };
        const int edge = required
            ? edges
                  [(static_cast<std::size_t>(issued) / window.size())
                   % edges.size()]
            : 1024;
        value.desired = request(input.handle, element, geometry, edge);
        value.desired.required = required;
        value.desired.priority = issued % 3 - 1;
        value.consumer_index = index;
        value.running_at_arrival
            = service.observations().scheduling.running_jobs;
        value.id = issued++;
        value.started = service.now_us();
        value.cold = !input.handle.is_ready();
        value.cold_metadata = !input.handle.is_inspected(element);
        value.constrained = false;
        value.active = true;
        value.client->replace_desired({ value.desired });
        value.cache_hit = !value.client->image_for(value.desired).isNull();
        source_replacements += previous.is_valid() && previous != input.handle;
    };
    const auto record = [&](slot& value, bool complete) {
        const auto latency = service.now_us() - value.started;
        samples.push_back(
            QJsonObject {
                { "id", value.id },
                { "consumer", static_cast<qint64>(value.consumer_index) },
                { "arrival_running_jobs",
                  static_cast<qint64>(value.running_at_arrival) },
                { "arrival_us", static_cast<qint64>(value.started) },
                { "outcome", complete ? "completed" : "canceled" },
                { "required", value.desired.required },
                { "source",
                  QString::fromStdString(value.desired.source.content_id()) },
                { "element", value.desired.element_id },
                { "priority_at_finish", value.desired.priority },
                { "cold_source", value.cold },
                { "cold_metadata", value.cold_metadata },
                { "physical_width", value.desired.physical_size.width() },
                { "physical_height", value.desired.physical_size.height() },
                { "cache_hit", value.cache_hit },
                { "resource_constrained", value.constrained },
                { "latency_us", static_cast<qint64>(latency) } }
        );
        if (complete) {
            const auto image = value.client->image_for(value.desired);
            require(!image.isNull(), "completed mixed demand has no image");
            (value.desired.required ? required_masters : speculative_masters)
                .insert(image.cacheKey());
            cache_hits += value.cache_hit;
            if (value.desired.required) {
                ++required_completed;
                latencies.push_back(static_cast<qint64>(latency));
                (value.cold ? cold : warm)
                    .push_back(static_cast<qint64>(latency));
            } else {
                ++speculative_completed;
                speculative.push_back(static_cast<qint64>(latency));
            }
        } else {
            ++canceled;
        }
        constrained_requests += value.constrained;
        value.client->replace_desired({});
        value.active = false;
    };
    for (std::size_t index = 0; index < window.size(); ++index)
        issue(index);
    QObject sampling_lifetime;
    QObject::connect(
        QAbstractEventDispatcher::instance(),
        &QAbstractEventDispatcher::aboutToBlock, &sampling_lifetime, [&] {
            for (auto& value : window)
                if (value.active)
                    value.constrained = value.constrained
                        || value.client->status_for(value.desired).state
                            == image_state::resource_constrained;
        }
    );
    int wave = 0;
    while (std::ranges::any_of(window, [](const auto& value) {
        return value.active;
    })) {
        // One owner-thread turn per arrival wave permits normal result
        // delivery. Arrivals are completion-driven, not a timed open-loop
        // throughput claim.
        turn();
        wait(service, clients, [&] {
            return std::ranges::any_of(window, [](const auto& value) {
                return value.active
                    && (!value.client->image_for(value.desired).isNull()
                        || value.client->status_for(value.desired).state
                            == image_state::failed
                        || value.client->status_for(value.desired).state
                            == image_state::missing);
            });
        });
        for (auto& value : window) {
            if (!value.active)
                continue;
            const auto state = value.client->status_for(value.desired).state;
            require(
                state != image_state::failed && state != image_state::missing,
                "mixed request failed"
            );
            value.constrained = value.constrained
                || state == image_state::resource_constrained;
            if (!value.client->image_for(value.desired).isNull())
                record(value, true);
        }
        ++wave;
        if (issued < arrivals) {
            for (auto& value : window)
                if (value.active) {
                    value.desired.priority = wave % 3 - 1;
                    value.client->replace_desired({ value.desired });
                    ++priority_changes;
                    break;
                }
            if (wave % 2 == 0)
                for (std::size_t index = 0; index < window.size(); ++index)
                    if (window[index].active) {
                        const auto previous = window[index].desired;
                        record(window[index], false);
                        require(
                            window[index].client->status_for(previous).state
                                == image_state::withdrawn,
                            "replacement left old demand live"
                        );
                        issue(index);
                        break;
                    }
            for (std::size_t index = 0;
                 index < window.size() && issued < arrivals; ++index)
                if (!window[index].active)
                    issue(index);
        }
    }
    drain(service);
    require(
        issued == arrivals
            && required_completed + speculative_completed + canceled == issued,
        "mixed arrival accounting incomplete"
    );
    observer.sample();
    std::set<qint64> all_masters = required_masters;
    all_masters.insert(speculative_masters.begin(), speculative_masters.end());
    std::size_t unused = 0;
    for (const auto key : speculative_masters)
        unused += !required_masters.contains(key);
    const auto completed = service.observations().scheduling.completed_jobs;
    require(
        completed >= all_masters.size(),
        "observed more masters than accepted rasters"
    );
    result["samples"] = samples;
    result["latencies_us"] = latencies;
    result["cold_latencies_us"] = cold;
    result["warm_latencies_us"] = warm;
    result["speculative_latencies_us"] = speculative;
    result["issued"] = issued;
    result["required_completed"] = required_completed;
    result["speculative_completed"] = speculative_completed;
    result["canceled"] = canceled;
    result["priority_changes"] = priority_changes;
    result["source_replacements"] = source_replacements;
    result["cache_hits"] = cache_hits;
    result["constrained_requests"] = constrained_requests;
    result["unused_speculative_masters_observed"] = static_cast<qint64>(unused);
    result["unattributed_rasters"]
        = static_cast<qint64>(completed - all_masters.size());
    result["counters"] = counts(service);
    result["observed_maxima"] = observer.maxima;
    result["cpu_us"] = cpu_us() - cpu_begin;
    result["memory_after"] = memory();
    return result;
}

QString profile_state_name(rasterflow::qt::profile_state state) {
    using enum rasterflow::qt::profile_state;
    switch (state) {
    case running:
        return QStringLiteral("running");
    case complete:
        return QStringLiteral("complete");
    case admission_window_exhausted:
        return QStringLiteral("admission_window_exhausted");
    case worker_budget_exhausted:
        return QStringLiteral("worker_budget_exhausted");
    case unknown_worker_cost:
        return QStringLiteral("unknown_worker_cost");
    case canceled:
        return QStringLiteral("canceled");
    case service_retired:
        return QStringLiteral("service_retired");
    }
    throw std::runtime_error("unknown profile state");
}

QJsonValue
profile_cost(const std::optional<rasterflow::operation_cost_record>& cost) {
    return cost ? QJsonValue(operation_cost(*cost)) : QJsonValue();
}

QJsonObject profile_result(const rasterflow::qt::profile_result& result) {
    QJsonArray points;
    for (const auto& point : result.points) {
        points.push_back(
            QJsonObject {
                { "element", point.target.element_id },
                { "requested",
                  QJsonArray { point.target.physical_size.width(),
                               point.target.physical_size.height() } },
                { "actual",
                  QJsonArray { point.actual_size.width(),
                               point.actual_size.height() } },
                { "state", static_cast<int>(point.state) },
                { "inspection", profile_cost(point.inspection) },
                { "raster", profile_cost(point.raster) },
                { "inspection_reused", point.inspection_reused },
                { "raster_reused", point.raster_reused },
                { "error", point.error } }
        );
    }
    return {
        { "state", profile_state_name(result.state) },
        { "settled", result.settled },
        { "elapsed_us", static_cast<qint64>(result.elapsed_us) },
        { "admission_closed_after_us",
          result.admission_closed_after_us
              ? QJsonValue(
                    static_cast<qint64>(*result.admission_closed_after_us)
                )
              : QJsonValue() },
        { "charged_worker_us", static_cast<qint64>(result.charged_worker_us) },
        { "shared_worker_us", static_cast<qint64>(result.shared_worker_us) },
        { "unknown_worker_operations",
          static_cast<qint64>(result.unknown_worker_operations) },
        { "in_flight_operations",
          static_cast<qint64>(result.in_flight_operations) },
        { "preparation", profile_cost(result.preparation) },
        { "preparation_reused", result.preparation_reused },
        { "points", points }
    };
}

QJsonObject profiling(const QJsonObject& job) {
    using rasterflow::qt::profile_plan;
    const auto mode = job["mode"].toString();
    const auto settings = job["profile_plan"].toObject();
    profile_plan plan;
    if (settings.contains("window_us"))
        plan.limits.admission_window_us = settings["window_us"].toInteger();
    if (settings.contains("worker_us"))
        plan.limits.worker_time_us = settings["worker_us"].toInteger();
    const auto primary_content = source_content(read(job["input"].toString()));
    const auto alternate = job["alternate"].toObject();
    source_content alternate_content;
    if (mode == QStringLiteral("profile_contended")
        || mode == QStringLiteral("profile_queued")
        || mode == QStringLiteral("profile_off"))
        alternate_content = source_content(read(alternate["input"].toString()));
    for (const auto& element : settings["elements"].toArray())
        for (const auto& edge : settings["edges"].toArray())
            plan.targets.push_back(
                { element.toString(), physical(bounds(job), edge.toInt()) }
            );
    require(!plan.targets.empty(), "explicit profiling targets required");
    image_service service;
    observation observer(service);
    QObject owner;
    const auto source = service.register_source(
        primary_content, {}, rasterflow::preparation_intent::deferred
    );
    auto* consumer = service.create_consumer(&owner);
    const auto normal = [&](const rasterflow::qt::profile_target& target) {
        const image_request desired {
            source, target.element_id, target.physical_size, true, 0,
            {},     target.viewport
        };
        consumer->replace_desired({ desired });
        ready(service, consumer, desired);
    };
    if (mode == QStringLiteral("profile_warm")) {
        for (const auto& target : plan.targets)
            normal(target);
        consumer->replace_desired({});
        drain(service);
    }
    const auto before = service.observations().observed_operations;
    const auto cpu_begin = cpu_us();
    QElapsedTimer wall;
    wall.start();
    QJsonObject result { { "memory_before", memory() },
                         { "profile_plan", settings } };
    rasterflow::qt::source_profile* profile = nullptr;
    if (mode == QStringLiteral("profile_baseline")) {
        for (const auto& target : plan.targets)
            normal(target);
        result["latencies_us"] = QJsonArray { wall.nsecsElapsed() / 1000 };
    } else {
        if (mode != QStringLiteral("profile_off"))
            profile = service.start_profile(source, plan, &owner);
        if (mode == QStringLiteral("profile_contended")
            || mode == QStringLiteral("profile_queued")
            || mode == QStringLiteral("profile_off")
            || mode == QStringLiteral("profile_shared")) {
            if (mode == QStringLiteral("profile_contended")
                || mode == QStringLiteral("profile_shared")) {
                turn();
                wait(service, {}, [&] {
                    return service.observations().scheduling.running_jobs != 0
                        || profile->result().settled;
                });
            }
            result["unfinished_workers_at_arrival"]
                = unfinished_workers(service);
            result["counters_at_arrival"] = counts(service);
            const bool shared_source = mode == QStringLiteral("profile_shared");
            const auto required_source = shared_source
                ? source
                : service.register_source(
                      alternate_content, {},
                      rasterflow::preparation_intent::deferred
                  );
            const auto required_spec = shared_source ? job : alternate;
            result["required_same_source"] = shared_source;
            const auto desired = request(
                required_source, required_spec["element"].toString(),
                bounds(required_spec)
            );
            QElapsedTimer required;
            required.start();
            consumer->replace_desired({ desired });
            ready(service, consumer, desired);
            result["latencies_us"]
                = QJsonArray { required.nsecsElapsed() / 1000 };
            result["counters_at_delivery"] = counts(service);
        }
        if (profile) {
            wait(service, {}, [&] { return profile->result().settled; });
            result["profile"] = profile_result(profile->result());
        }
        if (!result.contains("latencies_us"))
            result["latencies_us"] = QJsonArray { wall.nsecsElapsed() / 1000 };
    }
    result["wall_us"] = wall.nsecsElapsed() / 1000;
    result["cpu_us"] = cpu_us() - cpu_begin;
    result["operation_delta"] = static_cast<qint64>(
        service.observations().observed_operations - before
    );
    result["counters"] = counts(service);
    result["observed_maxima"] = observer.maxima;
    result["memory_after"] = memory();
    require(
        service.observations().scheduling.failed_jobs == 0,
        "profiling workload had failed work"
    );
    return result;
}

QString work_state_name(rasterflow::qt::work_state state) {
    using enum rasterflow::qt::work_state;
    switch (state) {
    case unknown:
        return QStringLiteral("unknown");
    case not_needed:
        return QStringLiteral("not_needed");
    case complete:
        return QStringLiteral("complete");
    case pending:
        return QStringLiteral("pending");
    case in_flight:
        return QStringLiteral("in_flight");
    case blocked:
        return QStringLiteral("blocked");
    case satisfied_from_cache:
        return QStringLiteral("satisfied_from_cache");
    case failed:
        return QStringLiteral("failed");
    case unavailable:
        return QStringLiteral("unavailable");
    }
    throw std::runtime_error("unknown work state");
}

QString work_wait_name(rasterflow::qt::work_wait state) {
    using enum rasterflow::qt::work_wait;
    switch (state) {
    case unknown:
        return QStringLiteral("unknown");
    case not_needed:
        return QStringLiteral("not_needed");
    case source_preparation:
        return QStringLiteral("source_preparation");
    case element_inspection:
        return QStringLiteral("element_inspection");
    case resource_capacity:
        return QStringLiteral("resource_capacity");
    case worker_capacity:
        return QStringLiteral("worker_capacity");
    case cancellation_acknowledgement:
        return QStringLiteral("cancellation_acknowledgement");
    case preceding_raster:
        return QStringLiteral("preceding_raster");
    }
    throw std::runtime_error("unknown work wait");
}

QJsonObject remaining_work(const rasterflow::qt::request_work& work) {
    const auto stage = [](const rasterflow::qt::operation_work& part) {
        return QJsonObject {
            { "state", work_state_name(part.state) },
            { "wait", work_wait_name(part.wait) },
            { "context_loading", work_state_name(part.context_loading) },
            { "constraint", static_cast<int>(part.constraint) },
            { "actual",
              part.actual_size ? QJsonValue(
                                     QJsonArray { part.actual_size->width,
                                                  part.actual_size->height }
                                 )
                               : QJsonValue() },
            { "job_id",
              part.in_flight
                  ? QJsonValue(static_cast<qint64>(part.in_flight->id))
                  : QJsonValue() },
            { "evidence",
              part.observation
                  ? QJsonValue(
                        QJsonObject {
                            { "kind", "observed_conditional_uncalibrated" },
                            { "cost",
                              operation_cost(
                                  { part.observation->observed, {}, 0 }
                              ) } }
                    )
                  : QJsonValue() }
        };
    };
    return { { "source", QString::fromStdString(work.resource.source_id) },
             { "element", QString::fromStdString(work.resource.element_id) },
             { "render_options",
               QString::fromStdString(work.resource.render_options) },
             { "revision",
               work.revision ? QJsonValue(static_cast<qint64>(*work.revision))
                             : QJsonValue() },
             { "status", static_cast<int>(work.status.state) },
             { "preparation", stage(work.preparation) },
             { "inspection", stage(work.inspection) },
             { "raster", stage(work.raster) } };
}

// Explicit finite calibration requests, never SVG catalogue enumeration. Each
// increasing size is measured before the next replaces its bounded observation.
QJsonObject calibration(const QJsonObject& job) {
    const auto settings = job["calibration_plan"].toObject();
    const auto elements = settings["elements"].toArray();
    const auto edges = settings["edges"].toArray();
    const bool mixed = job["mode"] == QStringLiteral("calibration_mixed");
    const auto workers = settings["workers"].toInteger();
    require(
        !elements.empty() && elements.size() <= 60 && !edges.empty()
            && workers > 0,
        "calibration requires explicit bounded elements, sizes and workers"
    );
    rasterflow::scheduler_limits limits;
    limits.maximum_jobs = static_cast<std::size_t>(workers);
    image_service service(nullptr, limits);
    observation observer(service);
    QObject owner;
    const auto content = source_content(read(job["input"].toString()));
    const auto source = service.register_source(
        content, {}, rasterflow::preparation_intent::deferred
    );
    auto* consumer = service.create_consumer(&owner);
    auto* background = service.create_consumer(&owner);
    source_handle alternate;
    const auto alternate_spec = job["alternate"].toObject();
    if (mixed)
        alternate = service.register_source(
            read(alternate_spec["input"].toString()), {},
            rasterflow::preparation_intent::deferred
        );
    const auto background_elements = settings["background_elements"].toArray();
    const bool capture_remaining = settings["capture_remaining_work"].toBool();
    require(
        !mixed || background_elements.size() >= elements.size() * edges.size(),
        "mixed calibration needs explicit distinct background targets"
    );
    QJsonArray samples;
    QJsonArray latencies;
    const auto cpu_begin = cpu_us();
    QElapsedTimer wall;
    wall.start();
    QJsonObject result { { "memory_before", memory() },
                         { "calibration_plan", settings } };
    qsizetype index = 0;
    std::set<rasterflow::render_job_id> seen_rasters;
    for (const auto& element : elements) {
        int previous_edge = 0;
        for (const auto& edge : edges) {
            require(edge.toInt() > previous_edge, "sizes must increase");
            previous_edge = edge.toInt();
            const auto desired = request(
                source, element.toString(), bounds(job), edge.toInt()
            );
            QJsonObject sample { { "element", element }, { "edge", edge } };
            if (mixed) {
                auto prefetch = request(
                    alternate, background_elements[index].toString(),
                    bounds(alternate_spec), settings["background_edge"].toInt()
                );
                prefetch.required = false;
                background->replace_desired({ prefetch });
                turn();
                wait(service, { background }, [&] {
                    return service.observations().scheduling.running_jobs != 0
                        || !background->is_pending();
                });
            }
            sample["unfinished_at_arrival"] = unfinished_workers(service);
            sample["source_ready_at_arrival"] = source.is_ready();
            sample["inspected_at_arrival"]
                = source.is_inspected(element.toString());
            QElapsedTimer arrival;
            arrival.start();
            QJsonArray active_stages;
            std::array<bool, 3> captured {};
            bool observing = capture_remaining;
            QObject capture_owner;
            if (observing)
                QObject::connect(
                    QAbstractEventDispatcher::instance(),
                    &QAbstractEventDispatcher::aboutToBlock, &capture_owner,
                    [&] {
                        if (!observing)
                            return;
                        const auto work = consumer->remaining_for(desired);
                        const std::array stages { work.preparation,
                                                  work.inspection,
                                                  work.raster };
                        for (std::size_t stage = 0; stage < stages.size();
                             ++stage)
                            if (!captured[stage]
                                && stages[stage].state
                                    == rasterflow::qt::work_state::in_flight) {
                                captured[stage] = true;
                                active_stages.push_back(remaining_work(work));
                            }
                    }
                );
            consumer->replace_desired({ desired });
            if (capture_remaining)
                sample["remaining_arrival"]
                    = remaining_work(consumer->remaining_for(desired));
            ready(service, consumer, desired);
            const auto elapsed = arrival.nsecsElapsed() / 1000;
            observing = false;
            if (capture_remaining) {
                sample["remaining_ready"]
                    = remaining_work(consumer->remaining_for(desired));
                sample["remaining_active"] = active_stages;
            }
            const auto image = consumer->image_for(desired);
            sample["latency_us"] = elapsed;
            sample["actual"] = QJsonArray { image.width(), image.height() };
            const auto raster = service.operation_cost_for(
                rasterflow::job_operation::rasterize, desired.resource()
            );
            sample["raster"] = profile_cost(raster);
            sample["inspection"] = profile_cost(service.operation_cost_for(
                rasterflow::job_operation::inspect_element,
                { source.content_id(), element.toString().toStdString(), {} }
            ));
            sample["preparation"] = profile_cost(service.operation_cost_for(
                rasterflow::job_operation::prepare_source,
                { source.content_id(), {}, {} }
            ));
            sample["new_raster"] = raster
                && raster->latest.job.size
                    == rasterflow::pixel_size { image.width(), image.height() }
                && seen_rasters.insert(raster->latest.job.id).second;
            // Pure lookup: neither a repeated render nor a fresh timing sample.
            QElapsedTimer cache;
            cache.start();
            require(
                !consumer->image_for(desired).isNull(), "lost cached image"
            );
            sample["cached_lookup_us"] = cache.nsecsElapsed() / 1000;
            latencies.push_back(elapsed);
            samples.push_back(sample);
            background->replace_desired({});
            drain(service);
            ++index;
        }
    }
    result["samples"] = samples;
    result["latencies_us"] = latencies;
    result["cpu_us"] = cpu_us() - cpu_begin;
    result["wall_us"] = wall.nsecsElapsed() / 1000;
    result["counters"] = counts(service);
    result["observed_maxima"] = observer.maxima;
    result["memory_after"] = memory();
    return result;
}

QJsonObject shutdown(const QJsonObject& job) {
    const bool preparing = job["mode"] == QStringLiteral("shutdown_prepare");
    auto service = std::make_unique<image_service>(
        nullptr,
        rasterflow::scheduler_limits {
            1, rasterflow::scheduler_limits {}.resident_bytes,
            rasterflow::scheduler_limits {}.in_flight_bytes }
    );
    QObject owner;
    auto* consumer = service->create_consumer(&owner);
    auto initial_ticks = worker_ticks();
    const auto source = service->register_source(
        source_content(read(job["input"].toString()))
    );
    const auto desired
        = request(source, job["element"].toString(), bounds(job), 2048);
    if (!preparing) {
        prepare(*service, source);
        consumer->replace_desired({}, { { source, desired.element_id } });
        wait(*service, { consumer }, [&] { return !consumer->is_pending(); });
        initial_ticks = worker_ticks();
        consumer->replace_desired({ desired });
    }
    wait(*service, { consumer }, [&] {
        return service->observations().scheduling.running_jobs != 0
            || (preparing ? source.is_ready()
                          : !consumer->image_for(desired).isNull());
    });
    const auto unfinished = [&] {
        int count = 0;
        for (auto* watcher : service->findChildren<QFutureWatcherBase*>())
            if (!watcher->isFinished())
                ++count;
        return count;
    };
    QElapsedTimer activity;
    activity.start();
    // Observe actual work where possible. Fast work is classified as finished,
    // never artificially held open to produce a shutdown measurement.
    while (unfinished() && worker_ticks() == initial_ticks
           && activity.elapsed() < 120000)
        QThread::yieldCurrentThread();
    QJsonObject result { { "memory_before_close", memory() },
                         { "counters_at_close", counts(*service) } };
    result["unfinished_futures_at_close"] = unfinished();
    result["worker_cpu_tick_observed"] = worker_ticks() > initial_ticks;
    result["activity_observation_us"] = activity.nsecsElapsed() / 1000;
    QElapsedTimer timer;
    const auto cpu_begin = cpu_us();
    timer.start();
    service.reset();
    result["shutdown_us"] = timer.nsecsElapsed() / 1000;
    result["cpu_us"] = cpu_us() - cpu_begin;
    require(
        !consumer->is_pending() && consumer->image_for(desired).isNull(),
        "shutdown retained subscription"
    );
    result["memory_after_close"] = memory();
    return result;
}

// IMG03 parser residency. Allocator in-use bytes isolate what one QtSvg
// renderer context keeps alive after load, element lookup and one render, the
// quantity Rasterflow's logical accounting cannot estimate. Process footprint
// and RSS stay separate: allocators keep freed pages, so neither is a heap
// count. Everything runs on the owner thread, so glibc's main-arena statistics
// cover it; worker-thread arenas and GPU/compositor memory are not measured.
QJsonObject residency_sample() {
    QJsonObject result;
#if defined(__APPLE__)
    malloc_statistics_t heap {};
    malloc_zone_statistics(nullptr, &heap);
    result["heap_bytes"] = static_cast<qint64>(heap.size_in_use);
    task_vm_info_data_t info {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(
            mach_task_self(), TASK_VM_INFO,
            reinterpret_cast<task_info_t>(&info), &count
        )
        == KERN_SUCCESS) {
        result["footprint_bytes"] = static_cast<qint64>(info.phys_footprint);
        result["rss_bytes"] = static_cast<qint64>(info.resident_size);
    }
#elif defined(__linux__)
    const auto heap = mallinfo2();
    result["heap_bytes"] = static_cast<qint64>(heap.uordblks + heap.hblkhd);
    const auto status = memory();
    if (status.contains("rss_kib"))
        result["rss_bytes"] = status["rss_kib"].toInteger() * 1024;
#endif
    return result;
}

QJsonObject parser_residency(const QJsonObject& job) {
    const auto path = job["source"].toString();
    const auto size_value = job["size"].toArray();
    const QSize size(size_value.at(0).toInt(400), size_value.at(1).toInt(600));
    require(size.isValid() && !size.isEmpty(), "invalid render size");
    QStringList elements;
    for (const auto& value : job["elements"].toArray())
        elements.push_back(value.toString());

    QJsonArray steps;
    QElapsedTimer clock;
    const auto mark = [&](const char* name, const qint64 elapsed_us) {
        auto step = residency_sample();
        step["step"] = name;
        step["elapsed_us"] = elapsed_us;
        steps.append(step);
    };
    const auto bytes = read(path);
    require(!bytes.isEmpty(), "empty source");
    mark("source_read", 0);

    const auto load = [&] {
        auto renderer = std::make_unique<QSvgRenderer>();
        // Same options as the Rasterflow worker context.
        renderer->setOptions(renderer->options() | QtSvg::DisableAnimations);
        clock.restart();
        renderer->load(bytes);
        const auto elapsed = clock.nsecsElapsed() / 1000;
        require(renderer->isValid(), "source did not parse");
        return std::pair { std::move(renderer), elapsed };
    };

    auto [first, first_load_us] = load();
    mark("context_1_loaded", first_load_us);

    clock.restart();
    QString rendered;
    qint64 found = 0;
    for (const auto& id : elements) {
        if (!first->elementExists(id))
            continue;
        static_cast<void>(first->boundsOnElement(id));
        ++found;
        if (rendered.isEmpty())
            rendered = id;
    }
    mark("context_1_metadata", clock.nsecsElapsed() / 1000);

    {
        QImage image(size, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        clock.restart();
        {
            QPainter painter(&image);
            if (rendered.isEmpty())
                first->render(&painter, QRectF(QPointF(), size));
            else
                first->render(&painter, rendered, QRectF(QPointF(), size));
        }
        mark("context_1_rendered", clock.nsecsElapsed() / 1000);
    }
    mark("render_target_released", 0);

    auto [second, second_load_us] = load();
    mark("context_2_loaded", second_load_us);
    second.reset();
    mark("context_2_released", 0);
    first.reset();
    mark("context_1_released", 0);

    return { { "source", path },
             { "source_bytes", static_cast<qint64>(bytes.size()) },
             { "requested_elements", static_cast<qint64>(elements.size()) },
             { "found_elements", found },
             { "rendered",
               rendered.isEmpty() ? QStringLiteral("<document>") : rendered },
             { "render_size", QJsonArray { size.width(), size.height() } },
             { "steps", steps } };
}

// IMG03 context lifetime through the real service: each worker keeps its last
// parsed renderer in thread-local storage. Logical observations drop to zero
// when the client releases the source; the allocator shows what the idle pool
// threads still hold until they expire or parse another source.
QJsonObject context_retention(const QJsonObject& job) {
    const auto bytes = read(job["source"].toString());
    QStringList elements;
    for (const auto& value : job["elements"].toArray())
        elements.push_back(value.toString());
    require(!elements.isEmpty(), "context retention needs card elements");
    QJsonArray steps;
    QJsonArray idle;
    for (const auto& value : job["idle_ms"].toArray())
        idle.push_back(value.toInt());

    const auto mark = [&](const char* name, const image_service* service) {
        auto step = residency_sample();
        step["step"] = name;
        if (service)
            step["counters"] = counts(*service);
        steps.append(step);
    };
    const auto idle_for = [](const int milliseconds) {
        QEventLoop loop;
        QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
        loop.exec();
    };
    mark("start", nullptr);
    {
        image_service service;
        QObject owner;
        auto* consumer = service.create_consumer(&owner);
        std::optional<source_handle> source
            = service.register_source(source_content(bytes));
        prepare(service, *source);
        drain(service);
        mark("source_prepared", &service);
        std::vector<image_request> desired;
        // A 2:3 card at the table's preview edge; only aspect matters here.
        for (const auto& id : elements)
            desired.push_back(request(*source, id, QRectF(0, 0, 2, 3), 336));
        consumer->replace_desired(desired);
        for (const auto& item : desired)
            ready(service, consumer, item);
        drain(service);
        mark("rendered", &service);
        consumer->replace_desired({});
        // Requests own source handles too; release every client reference.
        desired.clear();
        source.reset();
        drain(service);
        evict(service);
        mark("source_released", &service);
        int elapsed = 0;
        for (const auto& value : idle) {
            const auto target = value.toInt();
            idle_for(std::max(0, target - elapsed));
            elapsed = std::max(elapsed, target);
            auto name = QStringLiteral("idle_%1ms").arg(target).toUtf8();
            mark(name.constData(), &service);
        }
    }
    mark("service_destroyed", nullptr);
    return { { "source", job["source"].toString() },
             { "source_bytes", static_cast<qint64>(bytes.size()) },
             { "elements", static_cast<qint64>(elements.size()) },
             { "steps", steps } };
}

QJsonObject cancel_source(const QJsonObject& job) {
    image_service service;
    observation observer(service);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto source = service.register_source(
        source_content(read(job["input"].toString())), {},
        rasterflow::preparation_intent::deferred
    );
    metadata_request readiness {
        source, {}, rasterflow::job_operation::prepare_source, false
    };
    bool canceled = false;
    QObject::connect(consumer, &image_consumer::images_changed, &owner, [&] {
        if (!canceled && !source.is_ready()
            && service.observations().scheduling.running_jobs != 0) {
            canceled = true;
            consumer->replace_desired({});
            readiness.required = true;
            consumer->replace_desired({}, { readiness });
        }
    });
    consumer->replace_desired({}, { readiness });
    prepare(service, source);
    drain(service);
    require(canceled, "source cancellation was not exercised");
    require(
        service.observations().canceled_operations == 1,
        "canceled preparation was not acknowledged"
    );
    require(
        service.observations().scheduling.completed_source_jobs == 1,
        "canceled preparation published as accepted work"
    );
    return { { "canceled", canceled },
             { "counters", counts(service) },
             { "observed_maxima", observer.maxima },
             { "memory_after", memory() } };
}
}

int main(int argc, char** argv) {
    QGuiApplication application(argc, argv);
    const monitor_host monitoring;
    try {
        require(argc == 2, "usage: rasterflow_real_svg_workloads JOB.json");
        const auto document
            = QJsonDocument::fromJson(read(QString::fromLocal8Bit(argv[1])));
        require(document.isObject(), "job must be a JSON object");
        const auto job = document.object();
        const auto mode = job["mode"].toString();
        const auto result = mode.startsWith(QStringLiteral("profile"))
            ? profiling(job)
            : mode.startsWith(QStringLiteral("calibration")) ? calibration(job)
            : mode.startsWith(QStringLiteral("mixed")) ? mixed_contention(job)
            : mode.contains(QStringLiteral("_prefetch_"))
            ? phased_contention(job)
            : mode == QStringLiteral("fidelity")         ? fidelity(job)
            : mode == QStringLiteral("probe")            ? probe(job)
            : mode == QStringLiteral("cancel_source")    ? cancel_source(job)
            : mode == QStringLiteral("parser_residency") ? parser_residency(job)
            : mode == QStringLiteral("context_retention")
            ? context_retention(job)
            : mode.startsWith(QStringLiteral("shutdown_")) ? shutdown(job)
                                                           : benchmark(job);
        std::cout
            << QJsonDocument(result).toJson(QJsonDocument::Compact).constData()
            << '\n';
        monitoring.complete();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "workload failed: " << error.what() << '\n';
        return 1;
    }
}
