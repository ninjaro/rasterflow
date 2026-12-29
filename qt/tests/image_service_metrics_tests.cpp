#include "../benchmarks/svg_fidelity.hpp"
#include "include/image_service_fixture.hpp"
#include "include/image_service_tests.hpp"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QPainter>
#include <QSignalSpy>
#include <QSvgRenderer>
#include <QtTest>

#include <algorithm>
#include <future>
#include <memory>
#include <thread>
#include <vector>

using namespace image_service_test;

void image_service_tests::debug_recording_replays_actual_worker_order() {
    image_service service(this, { 2, 1000000, 1000000 });
#ifndef NDEBUG
    service.start_debug_recording();
#else
    bool rejected = false;
    try {
        service.start_debug_recording();
    } catch (const std::logic_error& error) {
        rejected
            = QString::fromUtf8(error.what()).contains(QStringLiteral("Debug"));
    }
    QVERIFY(rejected);
#endif
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* second = service.create_consumer(&owner);
    auto desired = request(service.register_source(svg()));
    desired.expected_use_us = service.now_us() + 100000;
    first->replace_desired({ desired });
    second->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!second->image_for(desired).isNull(), 5000);
    QCOMPARE(
        first->image_for(desired).constBits(),
        second->image_for(desired).constBits()
    );
    QCOMPARE(service.observations().scheduling.completed_jobs, 1ULL);
    // Independent sources admit parallel jobs. Capture the actual completion
    // order rather than assuming which worker finishes first.
    const auto parallel_first
        = request(service.register_source(svg("#00ff00")));
    const auto parallel_second = request(service.register_source(svg("blue")));
    first->replace_desired({ parallel_first });
    second->replace_desired({ parallel_second });
    QTRY_VERIFY_WITH_TIMEOUT(
        !first->image_for(parallel_first).isNull()
            && !second->image_for(parallel_second).isNull(),
        5000
    );
    QCOMPARE(
        first->image_for(parallel_first).pixelColor(10, 10), QColor(Qt::green)
    );
    QCOMPARE(
        second->image_for(parallel_second).pixelColor(10, 10), QColor(Qt::blue)
    );
    first->replace_desired({});
    QVERIFY(!second->image_for(parallel_second).isNull());
    second->replace_desired({});
    service.set_limits({ 2, 0, 1000000 });
    QTRY_COMPARE(
        service.observations().scheduling.resident_images, std::size_t(0)
    );
    const auto broken = service.register_source(QByteArray("not an SVG"));
    QTRY_VERIFY_WITH_TIMEOUT(!broken.error().isEmpty(), 5000);
#ifndef NDEBUG
    const auto trace = service.finish_debug_recording();
    QCOMPARE(trace.dropped_events, 0ULL);
    const auto replayed = rasterflow::diagnostics::replay(trace);
    QVERIFY2(replayed.matched, replayed.reason.c_str());
    QCOMPARE(replayed.checked_events, trace.events.size());
    using rasterflow::diagnostics::trace_operation;
    const auto observed_job = [&](rasterflow::job_operation operation) {
        return std::ranges::any_of(trace.events, [&](const auto& event) {
            return std::ranges::any_of(event.output.jobs, [&](const auto& job) {
                return job.operation == operation;
            });
        });
    };
    QVERIFY(observed_job(rasterflow::job_operation::prepare_source));
    QVERIFY(observed_job(rasterflow::job_operation::inspect_element));
    QVERIFY(observed_job(rasterflow::job_operation::rasterize));
    QVERIFY(std::ranges::any_of(trace.events, [](const auto& event) {
        return event.output.jobs.size() == 2;
    }));
    QVERIFY(std::ranges::any_of(trace.events, [](const auto& event) {
        return event.input.operation == trace_operation::take_evictions
            && !event.output.evictions.empty();
    }));
    QVERIFY(std::ranges::any_of(trace.events, [](const auto& event) {
        return event.input.operation == trace_operation::complete
            && !event.input.success && !event.output.accepted;
    }));
#else
    bool finish_rejected = false;
    try {
        static_cast<void>(service.finish_debug_recording());
    } catch (const std::logic_error&) {
        finish_rejected = true;
    }
    QVERIFY(finish_rejected);
#endif
    // Ending diagnostics does not retire the service or change its rendering.
    const auto next = request(service.register_source(svg("blue")));
    first->replace_desired({ next });
    QTRY_VERIFY_WITH_TIMEOUT(!first->image_for(next).isNull(), 5000);
    QCOMPARE(first->image_for(next).pixelColor(10, 10), QColor(Qt::blue));
}

void image_service_tests::debug_recording_bounds_do_not_change_rendering() {
    image_service service(this);
#ifndef NDEBUG
    service.start_debug_recording({ 2, 4096 });
#endif
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto desired = request(service.register_source(svg()));
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    QCOMPARE(consumer->image_for(desired).pixelColor(10, 10), QColor(Qt::red));
#ifndef NDEBUG
    const auto trace = service.finish_debug_recording();
    QVERIFY(trace.events.size() <= 2);
    QVERIFY(trace.payload_bytes <= 4096);
    QVERIFY(trace.dropped_events > 0);
    const auto incomplete = rasterflow::diagnostics::replay(trace);
    QVERIFY(!incomplete.matched);
    QVERIFY(!incomplete.reason.empty());
#endif
}

void image_service_tests::
    debug_recording_requires_fresh_owner_thread_service() {
    image_service service(this);
    auto foreign = std::async(std::launch::async, [&] {
        try {
            service.start_debug_recording();
        } catch (const std::logic_error& error) {
            return QString::fromUtf8(error.what())
                .contains(QStringLiteral("owner"));
        }
        return false;
    });
    QVERIFY(foreign.get());
    QObject owner;
    static_cast<void>(service.create_consumer(&owner));
    bool rejected = false;
    try {
        service.start_debug_recording();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    QVERIFY(rejected);
}

void image_service_tests::operation_costs_attribute_shared_work() {
    image_service service(this, { 1, 1000000, 1000000 });
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* second = service.create_consumer(&owner);
    const auto desired = request(service.register_source(svg()));
    const rasterflow::resource_id source_id { desired.source.content_id(),
                                              {},
                                              {} };
    QVERIFY(!service.operation_cost_for(
        rasterflow::job_operation::prepare_source, source_id
    ));
    first->replace_desired({ desired });
    second->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!first->image_for(desired).isNull(), 5000);
    QCOMPARE(
        first->image_for(desired).constBits(),
        second->image_for(desired).constBits()
    );
    QCOMPARE(service.observations().observed_operations, 3ULL);
    QCOMPARE(service.observations().operation_cost_records, std::size_t(3));
    QCOMPARE(service.observations().renderer_context_misses, 1ULL);
    QCOMPARE(service.observations().renderer_context_hits, 2ULL);
    for (const auto& record : service.operation_costs()) {
        QCOMPARE(record.completions, 1ULL);
        QCOMPARE(
            record.latest.outcome, rasterflow::operation_outcome::accepted
        );
        QCOMPARE(
            record.latest.job.resource.source_id, desired.source.content_id()
        );
        QVERIFY(
            record.latest.renderer_configuration.find("DisableAnimations")
            != std::string::npos
        );
        const auto time = rasterflow::elapsed_for(record.latest);
        QVERIFY(record.latest.renderer_options);
        const auto disabled = static_cast<std::uint64_t>(
            (QtSvg::DisableCSSAnimations | QtSvg::DisableSMILAnimations).toInt()
        );
        QCOMPARE(*record.latest.renderer_options & disabled, disabled);
        QVERIFY(time.worker_elapsed_us);
        QVERIFY(time.dependency_wait_us);
        QVERIFY(time.admission_wait_us);
        QVERIFY(time.submission_us);
        QVERIFY(time.worker_wait_us);
        QVERIFY(time.delivery_wait_us);
        QVERIFY(time.owner_processing_us);
        QCOMPARE(
            *time.dependency_wait_us + *time.admission_wait_us
                + *time.submission_us + *time.worker_wait_us
                + *time.worker_elapsed_us + *time.delivery_wait_us
                + *time.owner_processing_us,
            *time.total_elapsed_us
        );
        QVERIFY(record.estimate);
        QCOMPARE(record.estimate->elapsed_us, *time.worker_elapsed_us);
        QCOMPARE(record.estimate->comparable_samples, 1ULL);
        const auto& timing = record.latest.timing;
        const auto parts = timing.renderer_load_us.value_or(0)
            + timing.source_validation_us.value_or(0)
            + timing.inspection_us.value_or(0) + timing.raster_us.value_or(0);
        QVERIFY(parts <= *time.worker_elapsed_us);
        switch (record.latest.job.operation) {
        case rasterflow::job_operation::prepare_source:
            QCOMPARE(record.latest.context, rasterflow::renderer_context::miss);
            QVERIFY(timing.renderer_load_us);
            QVERIFY(timing.source_validation_us);
            QVERIFY(!timing.inspection_us && !timing.raster_us);
            break;
        case rasterflow::job_operation::inspect_element:
            QCOMPARE(record.latest.context, rasterflow::renderer_context::hit);
            QCOMPARE(timing.renderer_load_us, std::optional<std::int64_t>(0));
            QVERIFY(timing.inspection_us);
            QVERIFY(!timing.source_validation_us && !timing.raster_us);
            break;
        case rasterflow::job_operation::rasterize:
            QCOMPARE(
                record.latest.job.size.width, first->image_for(desired).width()
            );
            QCOMPARE(
                record.latest.job.size.height,
                first->image_for(desired).height()
            );
            QCOMPARE(record.latest.job.resource, desired.resource());
            QVERIFY(timing.raster_us);
            QVERIFY(!timing.source_validation_us && !timing.inspection_us);
            break;
        case rasterflow::job_operation::enumerate_elements:
            QFAIL("ordinary image demand must not enumerate the catalogue");
        }
    }
    first->replace_desired({});
    QCOMPARE(service.observations().operation_cost_records, std::size_t(3));
    QVERIFY(!second->image_for(desired).isNull());
}

void image_service_tests::
    operation_costs_distinguish_reparsing_and_replacement() {
    image_service service(this, { 1, 10000000, 10000000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto desired = request(service.register_source(svg()));
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    const auto held = consumer->image_for(desired);
    const auto first = service.operation_cost_for(
        rasterflow::job_operation::rasterize, desired.resource()
    );
    QVERIFY(first);
    QCOMPARE(first->latest.context, rasterflow::renderer_context::hit);
    const auto another = service.register_source(svg("blue"));
    QTRY_VERIFY_WITH_TIMEOUT(another.is_ready(), 5000);
    desired.physical_size = QSize(200, 200);
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    const auto reparsed = service.operation_cost_for(
        rasterflow::job_operation::rasterize, desired.resource()
    );
    QVERIFY(reparsed);
    QCOMPARE(reparsed->latest.context, rasterflow::renderer_context::miss);
    QVERIFY(reparsed->latest.timing.renderer_load_us);
    QCOMPARE(reparsed->completions, 2ULL);
    QCOMPARE(reparsed->estimate->comparable_samples, 1ULL);
    QCOMPARE(
        reparsed->latest.job.size.width, consumer->image_for(desired).width()
    );
    desired = request(another);
    desired.viewport = QRectF(0, 0, 20, 40);
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    const auto replaced = service.operation_cost_for(
        rasterflow::job_operation::rasterize, desired.resource()
    );
    QVERIFY(replaced);
    QCOMPARE(replaced->completions, 1ULL);
    QCOMPARE(replaced->latest.job.resource, desired.resource());
    QVERIFY(!replaced->latest.job.resource.render_options.empty());
    QCOMPARE(consumer->image_for(desired).pixelColor(10, 10), QColor(Qt::blue));
    QCOMPARE(held.pixelColor(10, 10), QColor(Qt::red));
}

void image_service_tests::operation_costs_cancel_without_retaining_history() {
    image_service service(this, { 1, 0, 1000000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto source = service.register_source(svg());
    QTRY_VERIFY_WITH_TIMEOUT(source.is_ready(), 5000);
    const metadata_request geometry { source, QStringLiteral("face") };
    bool canceled = false;
    connect(consumer, &image_consumer::images_changed, &owner, [&] {
        if (!canceled
            && consumer->status_for(geometry).state
                == rasterflow::qt::image_state::inspecting_metadata
            && service.observations().scheduling.running_jobs == 1) {
            canceled = true;
            consumer->replace_desired({});
        }
    });
    consumer->replace_desired({}, { geometry });
    QTRY_COMPARE_WITH_TIMEOUT(
        service.observations().canceled_operations, 1ULL, 5000
    );
    QVERIFY(canceled);
    QVERIFY(!source.is_inspected(geometry.element_id));
    QTRY_VERIFY_WITH_TIMEOUT(
        !service.operation_cost_for(
            rasterflow::job_operation::inspect_element, geometry.resource()
        ),
        5000
    );
    source = {};
    // geometry owns its snapshot until the scope ends. Preparation is retained
    // for that live handle, but the canceled inspection is not a history entry.
    QCOMPARE(service.observations().operation_cost_records, std::size_t(1));
    QCOMPARE(service.observations().scheduling.completed_inspection_jobs, 0ULL);
}

void image_service_tests::operation_costs_keep_failed_preparation_uncertain() {
    image_service service(this);
    const auto source = service.register_source(QByteArray("invalid SVG"));
    QTRY_VERIFY_WITH_TIMEOUT(!source.error().isEmpty(), 5000);
    const auto record = service.operation_cost_for(
        rasterflow::job_operation::prepare_source,
        { source.content_id(), {}, {} }
    );
    QVERIFY(record);
    QVERIFY(!record->estimate);
    QCOMPARE(record->latest.outcome, rasterflow::operation_outcome::failed);
    QVERIFY(rasterflow::elapsed_for(record->latest).worker_elapsed_us);
}
