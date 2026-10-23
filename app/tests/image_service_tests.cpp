#include "include/image_service_tests.hpp"
#include "../benchmarks/svg_fidelity.hpp"
#include "rasterflow/qt/image_service.hpp"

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

using rasterflow::qt::image_consumer;
using rasterflow::qt::image_request;
using rasterflow::qt::image_service;
using rasterflow::qt::metadata_request;
using rasterflow::qt::source_handle;

namespace {
QByteArray svg(const char* color = "red") {
    return QByteArray(
               "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"20\" "
               "height=\"40\" viewBox=\"0 0 20 40\">"
               "<rect id=\"face\" width=\"20\" height=\"40\" fill=\""
           )
        + color + "\"/></svg>";
}

image_request request(source_handle source, QSize physical = { 100, 100 }) {
    return { std::move(source),
             QStringLiteral("face"),
             physical,
             true,
             0,
             std::nullopt,
             {} };
}
enum class replacement_kind { withdrawal, source, geometry };

void verify_replacement(
    QObject* parent, bool already_ready, replacement_kind replacement
) {
    image_service service(parent, { 1, 1000000, 1000000 });
    QObject owner;
    auto* changed = service.create_consumer(&owner);
    auto* survivor = service.create_consumer(&owner);
    const auto original
        = request(service.register_source(svg(), QStringLiteral("original")));
    changed->replace_desired({ original });
    survivor->replace_desired({ original });
    if (already_ready)
        QTRY_VERIFY_WITH_TIMEOUT(!survivor->image_for(original).isNull(), 5000);

    std::vector<image_request> next;
    if (replacement == replacement_kind::source)
        next.push_back(request(
            service.register_source(svg("blue"), QStringLiteral("replacement"))
        ));
    else if (replacement == replacement_kind::geometry)
        next.push_back(request(original.source, { 200, 200 }));
    changed->replace_desired(next);
    QVERIFY(changed->image_for(original).isNull());
    QCOMPARE(
        changed->status_for(original).state,
        rasterflow::qt::image_state::withdrawn
    );
    QTRY_VERIFY_WITH_TIMEOUT(!survivor->image_for(original).isNull(), 5000);
    // The other subscription deliberately keeps these pixels available. Cache
    // eviction cannot accidentally satisfy the withdrawal assertion.
    const auto held = survivor->image_for(original);
    const auto* backing = held.constBits();
    QVERIFY(changed->image_for(original).isNull());
    if (!next.empty()) {
        QTRY_VERIFY_WITH_TIMEOUT(
            !changed->image_for(next.front()).isNull(), 5000
        );
        const auto current = changed->image_for(next.front());
        QCOMPARE(
            current.pixelColor(current.width() / 2, current.height() / 2),
            QColor(replacement == replacement_kind::source ? Qt::blue : Qt::red)
        );
        changed->replace_desired({});
        QVERIFY(changed->image_for(next.front()).isNull());
    }
    QVERIFY(!changed->is_pending());
    QCOMPARE(held.constBits(), backing);
    QCOMPARE(
        held.pixelColor(held.width() / 2, held.height() / 2), QColor(Qt::red)
    );
    changed->replace_desired({ original });
    QCOMPARE(
        changed->image_for(original).constBits(),
        survivor->image_for(original).constBits()
    );
}

}

void image_service_tests::
    deferred_sources_remain_idle_and_support_readiness_only() {
    image_service service(this);
    QSignalSpy ready(&service, &image_service::source_ready);
    const auto source = service.register_source(
        svg(), {}, rasterflow::preparation_intent::deferred
    );
    // Flush the queued pump; absence of work is a state assertion, not a sleep.
    QCoreApplication::processEvents();
    QVERIFY(!source.is_ready());
    QCOMPARE(service.observations().scheduling.running_jobs, 0U);
    QCOMPARE(service.observations().observed_operations, 0U);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    metadata_request readiness { source,
                                 {},
                                 rasterflow::job_operation::prepare_source };
    consumer->replace_desired({}, { readiness });
    QVERIFY(consumer->is_pending_required());
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(readiness).state,
        rasterflow::qt::image_state::ready, 5000
    );
    QCOMPARE(ready.size(), 1);
    QCOMPARE(service.observations().scheduling.completed_source_jobs, 1U);
    QCOMPARE(service.observations().element_inspections, 0U);
    QCOMPARE(service.observations().scheduling.completed_jobs, 0U);
    QVERIFY(!consumer->is_pending());
    QVERIFY(!source.is_inspected(QStringLiteral("face")));
}

void image_service_tests::deferred_preparation_follows_live_demand_data() {
    QTest::addColumn<bool>("pixels");
    QTest::newRow("geometry") << false;
    QTest::newRow("image") << true;
}

void image_service_tests::deferred_preparation_follows_live_demand() {
    QFETCH(bool, pixels);
    image_service service(this, { 1, 1000000, 1 });
#ifndef NDEBUG
    service.start_debug_recording();
#endif
    const auto source = service.register_source(
        svg(), {}, rasterflow::preparation_intent::deferred
    );
    QObject owner;
    auto* future = service.create_consumer(&owner);
    auto* current = service.create_consumer(&owner);
    auto desired = request(source);
    metadata_request geometry { source, QStringLiteral("face") };
    geometry.required = false;
    geometry.priority = 100;
    desired.required = false;
    desired.priority = 100;
    if (pixels)
        future->replace_desired({ desired });
    else
        future->replace_desired({}, { geometry });
    QTRY_COMPARE_WITH_TIMEOUT(
        service.observations().scheduling.running_jobs, 0U, 5000
    );
    QCoreApplication::processEvents();
    metadata_request readiness {
        source, {}, rasterflow::job_operation::prepare_source, true, -10,
        500,    400
    };
    current->replace_desired({}, { readiness });
    QCOMPARE(
        current->status_for(readiness).state,
        rasterflow::qt::image_state::preparing_source
    );
    QVERIFY(!future->is_pending_required());
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(source.is_ready(), 5000);
    delete current;
    QTRY_VERIFY_WITH_TIMEOUT(!future->is_pending(), 5000);
    if (pixels)
        QVERIFY(!future->image_for(desired).isNull());
    else
        QVERIFY(source.is_inspected(QStringLiteral("face")));
    QCOMPARE(service.observations().scheduling.completed_source_jobs, 1U);
#ifndef NDEBUG
    const auto trace = service.finish_debug_recording();
    QVERIFY(rasterflow::diagnostics::replay(trace).matched);
    const auto registration
        = std::ranges::find_if(trace.events, [](const auto& event) {
              return event.input.operation
                  == rasterflow::diagnostics::trace_operation::prepare_source;
          });
    QVERIFY(registration != trace.events.end());
    QCOMPARE(
        registration->input.intent, rasterflow::preparation_intent::deferred
    );
#endif
}

void image_service_tests::
    canceled_source_preparation_rejects_stale_completion() {
    image_service service(this, { 1, 1000000, 1000000 });
    QSignalSpy ready(&service, &image_service::source_ready);
    QSignalSpy failed(&service, &image_service::source_failed);
    const auto source = service.register_source(
        svg(), {}, rasterflow::preparation_intent::deferred
    );
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    metadata_request readiness {
        source, {}, rasterflow::job_operation::prepare_source, false
    };
    bool withdrew = false;
    connect(consumer, &image_consumer::images_changed, &owner, [&] {
        if (!withdrew && service.observations().scheduling.running_jobs == 1
            && !source.is_ready()) {
            withdrew = true;
            // Pump notifications occur after dispatch, before the owner can
            // accept the worker completion. No timing-dependent polling.
            consumer->replace_desired({});
            readiness.required = true;
            consumer->replace_desired({}, { readiness });
        }
    });
    consumer->replace_desired({}, { readiness });
    QTRY_VERIFY_WITH_TIMEOUT(source.is_ready(), 5000);
    QTRY_COMPARE_WITH_TIMEOUT(
        service.observations().scheduling.running_jobs, 0U, 5000
    );
    QCOMPARE(ready.size(), 1);
    QCOMPARE(failed.size(), 0);
    QVERIFY(withdrew);
    QCOMPARE(service.observations().canceled_operations, 1U);
    QCOMPARE(service.observations().scheduling.completed_source_jobs, 1U);
    QCOMPARE(service.observations().scheduling.failed_jobs, 0U);
    QVERIFY(!consumer->is_pending());
}

void image_service_tests::
    deferred_source_switch_retires_abandoned_preparation() {
    image_service service(this, { 1, 1000000, 1 });
    const auto original = service.register_source(
        svg(), {}, rasterflow::preparation_intent::deferred
    );
    const auto replacement = service.register_source(
        svg("blue"), {}, rasterflow::preparation_intent::deferred
    );
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    consumer->replace_desired({ request(original) });
    QCoreApplication::processEvents();
    consumer->replace_desired({ request(replacement) });
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->is_pending(), 5000);
    QVERIFY(!consumer->image_for(request(replacement)).isNull());
    QVERIFY(!original.is_ready());
    QCOMPARE(service.observations().scheduling.completed_source_jobs, 1U);
    QCOMPARE(service.observations().scheduling.failed_jobs, 0U);
}

void image_service_tests::
    required_registration_promotes_equal_deferred_content() {
    image_service service(this);
    const auto deferred = service.register_source(
        svg(), {}, rasterflow::preparation_intent::deferred
    );
    const auto required = service.register_source(svg());
    QCOMPARE(deferred, required);
    QTRY_VERIFY_WITH_TIMEOUT(required.is_ready(), 5000);
    QCOMPARE(service.register_source(svg()), required);
    QCoreApplication::processEvents();
    QCOMPARE(service.observations().scheduling.completed_source_jobs, 1U);
}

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

void image_service_tests::required_size_precedes_speculative_growth() {
    image_service service(this, { 1, 100000000, 100000000 });
    QObject owner;
    const auto source
        = service.register_source(svg(), QStringLiteral("required-first"));
    auto* visible = service.create_consumer(&owner);
    auto* prefetch = service.create_consumer(&owner);
    const auto small = request(source);
    auto large = request(source, { 1000, 1000 });
    large.required = false;
    QSize first_image;
    connect(visible, &image_consumer::images_changed, &owner, [&] {
        const auto image = visible->image_for(small);
        if (first_image.isEmpty() && !image.isNull())
            first_image = image.size();
    });
    visible->replace_desired({ small });
    prefetch->replace_desired({ large });
    QTRY_VERIFY_WITH_TIMEOUT(!first_image.isEmpty(), 5000);
    QCOMPARE(first_image, QSize(125, 250));
    QTRY_VERIFY_WITH_TIMEOUT(!prefetch->image_for(large).isNull(), 5000);
    QCOMPARE(service.observations().scheduling.completed_jobs, 2ULL);
    QCOMPARE(service.observations().scheduling.resident_images, std::size_t(1));
}

void image_service_tests::speculative_work_does_not_hold_required_readiness() {
    image_service service(this, { 1, 10000000, 200000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto source
        = service.register_source(svg(), QStringLiteral("readiness"));
    const auto visible = request(source);
    auto future = request(source, { 300, 300 });
    future.required = false;
    consumer->replace_desired({ visible, future });
    QVERIFY(consumer->is_pending_required());
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->is_pending_required(), 5000);
    QVERIFY(!consumer->image_for(visible).isNull());
    // The speculative upgrade cannot fit the current in-flight budget. Its
    // pending state must not impose a presentation barrier on useful pixels.
    QVERIFY(consumer->is_pending());
    QVERIFY(consumer->image_for(future).isNull());
    consumer->replace_desired({ future });
    QVERIFY(!consumer->is_pending_required());
    QVERIFY(consumer->is_pending());
    service.set_limits({ 1, 10000000, 2000000 });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->is_pending(), 5000);
    QVERIFY(!consumer->image_for(future).isNull());
    QVERIFY(consumer->image_for(visible).isNull());
}

void image_service_tests::
    speculative_residency_releases_pressure_and_recovers() {
    constexpr std::uint64_t bytes = 125000;
    image_service service(this, { 3, bytes * 2, 1000000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto first
        = request(service.register_source(svg("red"), QStringLiteral("a")));
    auto second
        = request(service.register_source(svg("blue"), QStringLiteral("b")));
    auto third
        = request(service.register_source(svg("lime"), QStringLiteral("c")));
    QTRY_VERIFY_WITH_TIMEOUT(
        first.source.is_ready() && second.source.is_ready()
            && third.source.is_ready(),
        5000
    );
    first.required = second.required = third.required = false;
    first.priority = 3;
    second.priority = 2;
    third.priority = 1;
    QSignalSpy changed(consumer, &image_consumer::images_changed);
    QSignalSpy failed(consumer, &image_consumer::image_failed);
    consumer->replace_desired({ first, second, third });
    QTRY_VERIFY_WITH_TIMEOUT(
        !consumer->image_for(first).isNull()
            && !consumer->image_for(second).isNull(),
        5000
    );
    const auto red = consumer->image_for(first);
    const auto blue = consumer->image_for(second);
    QVERIFY(consumer->image_for(third).isNull());
    QVERIFY(consumer->is_pending());
    QVERIFY(!consumer->is_pending_required());
    QCOMPARE(service.observations().scheduling.completed_jobs, 2ULL);
    QCOMPARE(service.observations().scheduling.resident_bytes, bytes * 2);
    const auto previous = changed.count();
    service.set_limits({ 3, bytes, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() > previous, 5000);
    QCOMPARE(service.observations().scheduling.resident_bytes, bytes);
    QCOMPARE(
        static_cast<int>(consumer->image_for(first).isNull())
            + static_cast<int>(consumer->image_for(second).isNull()),
        1
    );
    QCOMPARE(
        red.pixelColor(red.width() / 2, red.height() / 2), QColor(Qt::red)
    );
    QCOMPARE(
        blue.pixelColor(blue.width() / 2, blue.height() / 2), QColor(Qt::blue)
    );
    QCOMPARE(service.observations().scheduling.completed_jobs, 2ULL);
    third.required = true;
    consumer->replace_desired({ first, second, third });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->is_pending_required(), 5000);
    QVERIFY(!consumer->image_for(third).isNull());
    QVERIFY(consumer->image_for(first).isNull());
    QVERIFY(consumer->image_for(second).isNull());
    QCOMPARE(service.observations().scheduling.resident_bytes, bytes);
    service.set_limits({ 3, bytes * 3, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->is_pending(), 5000);
    QCOMPARE(service.observations().scheduling.completed_jobs, 5ULL);
    QCOMPARE(service.observations().scheduling.resident_bytes, bytes * 3);
    QCOMPARE(service.observations().scheduling.failed_jobs, 0ULL);
    QCOMPARE(failed.count(), 0);
    auto large = third;
    large.required = false;
    large.physical_size = { 300, 300 };
    service.set_limits({ 3, 2000000, 2000000 });
    consumer->replace_desired({ third, large });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(large).isNull(), 5000);
    const auto held_large = consumer->image_for(large);
    bool lost_required = false;
    connect(consumer, &image_consumer::images_changed, &owner, [&] {
        lost_required = lost_required || consumer->image_for(third).isNull();
    });
    service.set_limits({ 3, bytes, 2000000 });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->image_for(third).size(), QSize(125, 250), 5000
    );
    QVERIFY(consumer->image_for(large).isNull());
    QVERIFY(!consumer->is_pending_required());
    QVERIFY(consumer->is_pending());
    QVERIFY(!lost_required);
    QCOMPARE(service.observations().scheduling.resident_bytes, bytes);
    QCOMPARE(service.observations().scheduling.completed_jobs, 7ULL);
    QCOMPARE(failed.count(), 0);
    QCOMPARE(
        held_large.pixelColor(held_large.width() / 2, held_large.height() / 2),
        QColor(Qt::green)
    );
}

void image_service_tests::expected_use_hint_reaches_the_scheduler() {
    image_service service(this, { 1, 10000000, 10000000 });
    QObject owner;
    const auto source = service.register_source(
        QByteArray(
            "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 20 40\">"
            "<rect id=\"a\" width=\"20\" height=\"40\" fill=\"red\"/>"
            "<rect id=\"z\" width=\"20\" height=\"40\" fill=\"blue\"/>"
            "</svg>"
        ),
        QStringLiteral("predicted-use")
    );
    QTRY_VERIFY_WITH_TIMEOUT(source.is_ready(), 5000);
    auto later = request(source);
    later.element_id = QStringLiteral("a");
    later.expected_use_us = service.now_us() + 1000000;
    auto sooner = later;
    sooner.element_id = QStringLiteral("z");
    sooner.expected_use_us = service.now_us() + 10000;
    auto* consumer = service.create_consumer(&owner);
    QString first;
    int first_ready_count = 0;
    connect(consumer, &image_consumer::images_changed, &owner, [&] {
        if (!first.isEmpty())
            return;
        const bool later_ready = !consumer->image_for(later).isNull();
        const bool sooner_ready = !consumer->image_for(sooner).isNull();
        first_ready_count
            = static_cast<int>(later_ready) + static_cast<int>(sooner_ready);
        if (later_ready || sooner_ready)
            first = later_ready ? later.element_id : sooner.element_id;
    });
    consumer->replace_desired({ later, sooner });
    QTRY_VERIFY_WITH_TIMEOUT(!first.isEmpty(), 5000);
    QCOMPARE(first, sooner.element_id);
    QCOMPARE(first_ready_count, 1);
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->is_pending(), 5000);
    QCOMPARE(service.observations().scheduling.completed_jobs, 2ULL);
}

void image_service_tests::resource_constraints_are_observable_and_recover() {
    using rasterflow::admission_constraint;
    using rasterflow::qt::image_state;
    image_service service(this, { 1, 125000, 100000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto desired = request(
        service.register_source(svg(), QStringLiteral("budget-state"))
    );
    QSignalSpy errors(consumer, &image_consumer::image_failed);
    bool observed_constraint = false;
    connect(consumer, &image_consumer::images_changed, &owner, [&] {
        observed_constraint = observed_constraint
            || consumer->status_for(desired).state
                == image_state::resource_constrained;
    });
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(observed_constraint, 5000);
    QCOMPARE(
        consumer->status_for(desired).constraint,
        admission_constraint::in_flight_budget
    );
    QVERIFY(!consumer->status_for(desired).reason.isEmpty());
    QVERIFY(consumer->is_pending_required());
    QCOMPARE(errors.size(), 0);
    image_service other(this, { 1, 1000000, 1 });
    const auto equivalent = request(
        other.register_source(svg(), QStringLiteral("equivalent-query"))
    );
    QVERIFY(!equivalent.source.is_ready());
    QVERIFY(consumer->status_for(equivalent)
                .reason.startsWith(QStringLiteral("rasterization")));
    service.set_limits({ 1, 125000, 2000000 });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(desired).state, image_state::ready, 5000
    );
    auto future = request(desired.source, { 300, 300 });
    future.required = false;
    consumer->replace_desired({ desired, future });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(future).state, image_state::resource_constrained,
        5000
    );
    QCOMPARE(
        consumer->status_for(future).constraint,
        admission_constraint::resident_budget
    );
    QCOMPARE(consumer->status_for(desired).state, image_state::ready);
    QVERIFY(!consumer->is_pending_required());
    bool observed_recovery = false;
    connect(consumer, &image_consumer::images_changed, &owner, [&] {
        observed_recovery = observed_recovery
            || consumer->status_for(future).state == image_state::pending;
    });
    service.set_limits({ 1, 2000000, 2000000 });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(future).state, image_state::ready, 5000
    );
    QVERIFY(observed_recovery);
    QCOMPARE(errors.size(), 0);
    consumer->replace_desired({});
    QCOMPARE(consumer->status_for(future).state, image_state::withdrawn);
    QVERIFY(!consumer->status_for(future).reason.isEmpty());
}

void image_service_tests::source_constraints_are_not_svg_failures() {
    using rasterflow::admission_constraint;
    using rasterflow::qt::image_state;
    image_service service(this, { 1, 1000000, 1 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto desired = request(
        service.register_source(svg(), QStringLiteral("source-budget"))
    );
    QSignalSpy failures(&service, &image_service::source_failed);
    consumer->replace_desired({ desired });
    QCOMPARE(
        consumer->status_for(desired).state, image_state::preparing_source
    );
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(desired).state, image_state::resource_constrained,
        5000
    );
    QCOMPARE(
        consumer->status_for(desired).constraint,
        admission_constraint::in_flight_budget
    );
    QVERIFY(consumer->status_for(desired).reason.contains(
        QStringLiteral("source preparation")
    ));
    QVERIFY(desired.source.error().isEmpty());
    QCOMPARE(failures.size(), 0);
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(desired).state, image_state::ready, 5000
    );
    QCOMPARE(failures.size(), 0);
}

void image_service_tests::
    shared_constraint_changes_notify_existing_consumers() {
    using rasterflow::qt::image_state;
    image_service service(this, { 1, 125000, 2000000 });
    QObject owner;
    auto* prefetch = service.create_consumer(&owner);
    auto* visible = service.create_consumer(&owner);
    auto future = request(
        service.register_source(svg(), QStringLiteral("shared-pressure")),
        { 300, 300 }
    );
    future.required = false;
    prefetch->replace_desired({ future });
    QTRY_COMPARE_WITH_TIMEOUT(
        prefetch->status_for(future).state, image_state::resource_constrained,
        5000
    );
    bool observed_progress = false;
    connect(prefetch, &image_consumer::images_changed, &owner, [&] {
        observed_progress = observed_progress
            || prefetch->status_for(future).state == image_state::pending;
    });
    auto required = future;
    required.required = true;
    visible->replace_desired({ required });
    QTRY_COMPARE_WITH_TIMEOUT(
        prefetch->status_for(future).state, image_state::ready, 5000
    );
    QVERIFY(observed_progress);
    const auto held = prefetch->image_for(future);
    QCOMPARE(held.constBits(), visible->image_for(required).constBits());
    visible->replace_desired({});
    QTRY_COMPARE_WITH_TIMEOUT(
        prefetch->status_for(future).state, image_state::resource_constrained,
        5000
    );
    QCOMPARE(
        held.pixelColor(held.width() / 2, held.height() / 2), QColor(Qt::red)
    );
    service.set_limits({ 1, 2000000, 2000000 });
    QTRY_COMPARE_WITH_TIMEOUT(
        prefetch->status_for(future).state, image_state::ready, 5000
    );
    QCOMPARE(service.observations().scheduling.completed_jobs, 2ULL);
    QCOMPARE(service.observations().scheduling.failed_jobs, 0ULL);
}

void image_service_tests::constrained_observer_can_retire_service() {
    using rasterflow::qt::image_state;
    auto service = std::make_unique<image_service>(
        this, rasterflow::scheduler_limits { 1, 1000000, 1 }
    );
    QObject owner;
    auto* consumer = service->create_consumer(&owner);
    const auto desired = request(
        service->register_source(svg(), QStringLiteral("constraint-retirement"))
    );
    connect(consumer, &image_consumer::images_changed, &owner, [&] {
        if (consumer->status_for(desired).state
            == image_state::resource_constrained)
            service.reset();
    });
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!service, 5000);
    QCOMPARE(consumer->status_for(desired).state, image_state::withdrawn);
}

void image_service_tests::
    current_request_states_distinguish_missing_and_failed() {
    using rasterflow::qt::image_state;
    auto service = std::make_unique<image_service>(this);
    QObject owner;
    auto* consumer = service->create_consumer(&owner);
    auto missing = request(
        service->register_source(svg(), QStringLiteral("missing-state"))
    );
    missing.element_id = QStringLiteral("absent");
    consumer->replace_desired({ missing });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(missing).state, image_state::missing, 5000
    );
    QVERIFY(!consumer->status_for(missing).reason.isEmpty());
    QVERIFY(!consumer->is_pending());
    const auto invalid = request(service->register_source(
        QByteArray("invalid"), QStringLiteral("invalid-state")
    ));
    consumer->replace_desired({ invalid });
    QCOMPARE(consumer->status_for(missing).state, image_state::withdrawn);
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(invalid).state, image_state::failed, 5000
    );
    QVERIFY(!consumer->status_for(invalid).reason.isEmpty());
    QVERIFY(!consumer->is_pending());
    service.reset();
    QCOMPARE(consumer->status_for(invalid).state, image_state::withdrawn);
    QVERIFY(
        consumer->status_for(invalid).reason.contains(QStringLiteral("retired"))
    );
}

void image_service_tests::registration_does_not_inspect_unrequested_elements() {
    QByteArray bytes(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 20 40">)"
    );
    for (int index = 0; index < 2048; ++index)
        bytes += R"(<rect id="item-)" + QByteArray::number(index)
            + R"(" width="20" height="40" fill="red"/>)";
    bytes += "</svg>";
    image_service service(this);
    const auto source
        = service.register_source(bytes, QStringLiteral("large-atlas"));
    QTRY_VERIFY_WITH_TIMEOUT(source.is_ready(), 5000);
    QCOMPARE(source.bounds(), QRectF(0, 0, 20, 40));
    QCOMPARE(service.observations().element_inspections, 0ULL);
    QCOMPARE(service.observations().catalog_id_visits, 0ULL);
    QCOMPARE(service.observations().element_records, std::size_t(0));
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto wanted = request(source);
    wanted.element_id = QStringLiteral("item-17");
    consumer->replace_desired({ wanted });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(wanted).isNull(), 5000);
    QCOMPARE(service.observations().element_inspections, 1ULL);
    QCOMPARE(service.observations().catalog_id_visits, 0ULL);
    QCOMPARE(service.observations().element_records, std::size_t(1));
    QVERIFY(!source.is_catalog_ready());
}

void image_service_tests::element_queries_share_work_and_retire_metadata() {
    const QByteArray bytes(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs><linearGradient id="tone"><stop stop-color="red"/>
      <stop offset="1" stop-color="blue"/></linearGradient>
      <g id="shape"><rect width="20" height="40" fill="url(#tone)"/></g></defs>
      <g id="face" transform="translate(13,9)"><use href="#shape"/></g></svg>)svg"
    );
    image_service service(this, { 1, 1000000, 1000000 });
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* second = service.create_consumer(&owner);
    const auto source
        = service.register_source(bytes, QStringLiteral("references"));
    const metadata_request geometry { source, QStringLiteral("face") };
    first->replace_desired({}, { geometry });
    second->replace_desired({}, { geometry });
    QVERIFY(first->is_pending_required());
    QTRY_COMPARE_WITH_TIMEOUT(
        first->status_for(geometry).state, rasterflow::qt::image_state::ready,
        5000
    );
    QSvgRenderer reference(bytes);
    QCOMPARE(
        source.bounds(geometry.element_id),
        reference.boundsOnElement(geometry.element_id)
    );
    QCOMPARE(service.observations().element_inspections, 1ULL);
    QCOMPARE(service.observations().scheduling.completed_inspection_jobs, 1ULL);
    QCOMPARE(service.observations().scheduling.completed_jobs, 0ULL);
    QVERIFY(source.list_element_ids().isEmpty());
    auto invalid = geometry;
    invalid.operation = rasterflow::job_operation::enumerate_elements;
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument, second->replace_desired({}, { invalid })
    );
    QCOMPARE(
        second->status_for(geometry).state, rasterflow::qt::image_state::ready
    );
    image_service foreign_service(this);
    auto foreign = geometry;
    foreign.source
        = foreign_service.register_source(bytes, QStringLiteral("foreign"));
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument, second->replace_desired({}, { foreign })
    );
    QCOMPARE(
        second->status_for(foreign).state, rasterflow::qt::image_state::ready
    );
    delete first;
    QCoreApplication::processEvents();
    QVERIFY(source.is_inspected(geometry.element_id));
    const auto wanted = request(source);
    second->replace_desired({ wanted }, { geometry });
    QTRY_VERIFY_WITH_TIMEOUT(!second->image_for(wanted).isNull(), 5000);
    const auto actual = second->image_for(wanted);
    QImage expected(actual.size(), QImage::Format_ARGB32_Premultiplied);
    expected.fill(Qt::transparent);
    {
        QPainter painter(&expected);
        painter.setRenderHint(QPainter::Antialiasing);
        reference.render(
            &painter, geometry.element_id, QRectF(expected.rect())
        );
    }
    QCOMPARE(actual, expected);
    QCOMPARE(service.observations().element_inspections, 1ULL);
    second->replace_desired({});
    service.set_limits({ 1, 0, 1000000 });
    QTRY_COMPARE_WITH_TIMEOUT(
        service.observations().element_records, std::size_t(0), 5000
    );
    QVERIFY(source.is_ready());
    QVERIFY(!source.is_inspected(geometry.element_id));
    QCOMPARE(
        second->status_for(geometry).state,
        rasterflow::qt::image_state::withdrawn
    );
    QCOMPARE(
        actual.pixelColor(actual.width() / 2, actual.height() / 2).alpha(), 255
    );
}

void image_service_tests::catalog_is_optional_and_preserves_current_images() {
    image_service service(this, { 1, 1000000, 1000000 });
    QObject owner;
    auto* images = service.create_consumer(&owner);
    auto* browser = service.create_consumer(&owner);
    auto* other_browser = service.create_consumer(&owner);
    const auto source = service.register_source(
        QByteArray(
            "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 20 40\">"
            "<rect id=\"face\" width=\"20\" height=\"40\" fill=\"red\"/>"
            "<rect id=\"back\" width=\"10\" height=\"40\" fill=\"blue\"/></svg>"
        ),
        QStringLiteral("catalog")
    );
    const auto wanted = request(source);
    metadata_request catalog {
        source, {}, rasterflow::job_operation::enumerate_elements, false
    };
    bool first_image = false;
    bool waited_for_catalog = true;
    connect(images, &image_consumer::images_changed, &owner, [&] {
        if (!first_image && !images->image_for(wanted).isNull()) {
            first_image = true;
            waited_for_catalog = source.is_catalog_ready();
        }
    });
    images->replace_desired({ wanted });
    browser->replace_desired({}, { catalog });
    other_browser->replace_desired({}, { catalog });
    QVERIFY(!browser->is_pending_required());
    QTRY_VERIFY_WITH_TIMEOUT(first_image, 5000);
    QVERIFY(!waited_for_catalog);
    QTRY_VERIFY_WITH_TIMEOUT(source.is_catalog_ready(), 5000);
    const auto catalog_cost = service.operation_cost_for(
        rasterflow::job_operation::enumerate_elements, catalog.resource()
    );
    QVERIFY(catalog_cost);
    QCOMPARE(catalog_cost->completions, 1ULL);
    QVERIFY(catalog_cost->latest.timing.inspection_us);
    QVERIFY(!catalog_cost->latest.timing.raster_us);
    QCOMPARE(
        source.list_element_ids(),
        (QStringList { QStringLiteral("back"), QStringLiteral("face") })
    );
    QCOMPARE(service.observations().catalog_id_visits, 2ULL);
    QCOMPARE(service.observations().scheduling.completed_inspection_jobs, 2ULL);
    const auto held = images->image_for(wanted);
    metadata_request absent { source, QStringLiteral("absent") };
    images->replace_desired({ wanted }, { absent });
    QCOMPARE(
        images->status_for(absent).state, rasterflow::qt::image_state::missing
    );
    browser->replace_desired({});
    delete other_browser;
    QTRY_VERIFY_WITH_TIMEOUT(!source.is_catalog_ready(), 5000);
    QVERIFY(source.list_element_ids().isEmpty());
    QCOMPARE(
        images->status_for(absent).state, rasterflow::qt::image_state::missing
    );
    QCOMPARE(service.observations().element_records, std::size_t(2));
    QCOMPARE(images->image_for(wanted).constBits(), held.constBits());
}

void image_service_tests::metadata_pressure_recovers_without_svg_failure() {
    image_service service(this, { 1, 1000000, 1000000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto source
        = service.register_source(svg(), QStringLiteral("metadata-budget"));
    QTRY_VERIFY_WITH_TIMEOUT(source.is_ready(), 5000);
    service.set_limits({ 1, 1000000, 1 });
    const metadata_request geometry { source, QStringLiteral("face") };
    QSignalSpy errors(consumer, &image_consumer::image_failed);
    consumer->replace_desired({}, { geometry });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(geometry).state,
        rasterflow::qt::image_state::resource_constrained, 5000
    );
    QCOMPARE(
        consumer->status_for(geometry).constraint,
        rasterflow::admission_constraint::in_flight_budget
    );
    QVERIFY(consumer->status_for(geometry).reason.contains(
        QStringLiteral("inspection")
    ));
    QVERIFY(consumer->is_pending_required());
    QVERIFY(source.error().isEmpty());
    QCOMPARE(errors.size(), 0);
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(geometry).state,
        rasterflow::qt::image_state::ready, 5000
    );
    QVERIFY(!consumer->is_pending());
    QCOMPARE(errors.size(), 0);
}

void image_service_tests::metadata_replacement_rejects_canceled_publication() {
    image_service service(this, { 1, 1000000, 1000000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto old
        = service.register_source(svg(), QStringLiteral("metadata-old"));
    const auto current = service.register_source(
        svg("blue"), QStringLiteral("metadata-current")
    );
    QTRY_VERIFY_WITH_TIMEOUT(old.is_ready() && current.is_ready(), 5000);
    const metadata_request before { old, QStringLiteral("face") };
    const metadata_request after { current, QStringLiteral("face") };
    bool replaced = false;
    connect(consumer, &image_consumer::images_changed, &owner, [&] {
        if (!replaced
            && consumer->status_for(before).state
                == rasterflow::qt::image_state::inspecting_metadata) {
            QCOMPARE(
                service.observations().scheduling.running_jobs, std::size_t(1)
            );
            replaced = true;
            consumer->replace_desired({}, { after });
        }
    });
    consumer->replace_desired({}, { before });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(after).state, rasterflow::qt::image_state::ready,
        5000
    );
    QVERIFY(replaced);
    QCOMPARE(
        consumer->status_for(before).state,
        rasterflow::qt::image_state::withdrawn
    );
    QVERIFY(!old.is_inspected(before.element_id));
    QCOMPARE(service.observations().scheduling.completed_inspection_jobs, 1ULL);
}

void image_service_tests::metadata_observer_can_retire_service() {
    auto service = std::make_unique<image_service>(this);
    QObject owner;
    auto* consumer = service->create_consumer(&owner);
    const auto source = service->register_source(
        svg(), QStringLiteral("metadata-retirement")
    );
    QTRY_VERIFY_WITH_TIMEOUT(source.is_ready(), 5000);
    const metadata_request query { source, QStringLiteral("face") };
    connect(consumer, &image_consumer::images_changed, &owner, [&] {
        if (consumer->status_for(query).state
            == rasterflow::qt::image_state::inspecting_metadata)
            service.reset();
    });
    consumer->replace_desired({}, { query });
    QTRY_VERIFY_WITH_TIMEOUT(!service, 5000);
    QCOMPARE(
        consumer->status_for(query).state,
        rasterflow::qt::image_state::withdrawn
    );
    QVERIFY(!consumer->is_pending());
}

void image_service_tests::missing_queries_do_not_accumulate_history() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto source
        = service.register_source(svg(), QStringLiteral("missing-metadata"));
    QSignalSpy errors(consumer, &image_consumer::image_failed);
    for (int cycle = 0; cycle < 3; ++cycle) {
        std::vector<metadata_request> queries;
        queries.reserve(64);
        for (int index = 0; index < 64; ++index)
            queries.push_back(
                { source, QStringLiteral("absent-%1-%2").arg(cycle).arg(index) }
            );
        consumer->replace_desired({}, queries);
        QTRY_VERIFY_WITH_TIMEOUT(!consumer->is_pending(), 5000);
        for (const auto& query : queries)
            QCOMPARE(
                consumer->status_for(query).state,
                rasterflow::qt::image_state::missing
            );
        QCOMPARE(service.observations().element_records, std::size_t(64));
        consumer->replace_desired({});
        QTRY_COMPARE_WITH_TIMEOUT(
            service.observations().element_records, std::size_t(0), 5000
        );
        QCOMPARE(
            service.observations().scheduling.inspection_records, std::size_t(0)
        );
    }
    QCOMPARE(service.observations().element_inspections, 192ULL);
    QCOMPARE(service.observations().catalog_id_visits, 0ULL);
    QCOMPARE(errors.size(), 0);
}

void image_service_tests::malformed_xml_is_rejected_without_a_catalog() {
    image_service service(this);
    const auto source = service.register_source(
        svg() + "<broken>", QStringLiteral("malformed-xml")
    );
    QTRY_VERIFY_WITH_TIMEOUT(!source.error().isEmpty(), 5000);
    QVERIFY(!source.is_ready());
    QCOMPARE(service.observations().element_inspections, 0ULL);
    QCOMPARE(service.observations().catalog_id_visits, 0ULL);
}

void image_service_tests::immutable_sources() {
    image_service service(this);
    const auto first
        = service.register_source(svg(), QStringLiteral("first-snapshot"));
    const auto alias
        = service.register_source(svg(), QStringLiteral("independent-label"));
    QCOMPARE(first.content_id(), alias.content_id());
    QVERIFY(!first.is_ready());
    QCOMPARE(service.observations().metadata_parse_us, 0ULL);
    QTRY_VERIFY_WITH_TIMEOUT(first.is_ready(), 5000);
    QVERIFY(first.list_element_ids().isEmpty());
    QObject browser_owner;
    auto* browser = service.create_consumer(&browser_owner);
    browser->replace_desired(
        {}, { { first, {}, rasterflow::job_operation::enumerate_elements } }
    );
    QTRY_VERIFY_WITH_TIMEOUT(first.is_catalog_ready(), 5000);
    QCOMPARE(first.list_element_ids(), QStringList { QStringLiteral("face") });
    QCOMPARE(first.bounds(QStringLiteral("face")), QRectF(0, 0, 20, 40));
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument,
        static_cast<void>(service.register_source(
            svg("blue"), QStringLiteral("first-snapshot")
        ))
    );
    const auto replacement = service.register_source(
        svg("blue"), QStringLiteral("replacement-snapshot")
    );
    QVERIFY(first.content_id() != replacement.content_id());
    const auto invalid = service.register_source(
        QByteArray("invalid"), QStringLiteral("invalid")
    );
    QTRY_VERIFY_WITH_TIMEOUT(!invalid.error().isEmpty(), 5000);
    QVERIFY(!invalid.is_ready());
}

void image_service_tests::content_addressed_sources_need_no_client_labels() {
    image_service service(this);
    auto bytes = svg();
    source_handle first;
    try {
        first = service.register_source(
            QByteArray::fromRawData(bytes.constData(), bytes.size()), {}
        );
    } catch (const std::invalid_argument& error) {
        QFAIL(qPrintable(
            QStringLiteral("content-only snapshot rejected: ") + error.what()
        ));
    }
    const auto shared = service.register_source(bytes, {});
    QVERIFY(first == shared);
    QCOMPARE(service.observations().source_records, std::size_t(1));
    QCOMPARE(service.observations().source_aliases, std::size_t(0));
    bytes.replace("red", "tan");
    const auto replacement = service.register_source(bytes, {});
    QVERIFY(first.content_id() != replacement.content_id());
    const auto named = service.register_source(svg(), QStringLiteral("named"));
    QVERIFY(named == first);
    QCOMPARE(service.observations().source_records, std::size_t(2));
    QCOMPARE(service.observations().source_aliases, std::size_t(1));
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument,
        static_cast<void>(
            service.register_source(bytes, QStringLiteral("named"))
        )
    );
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument,
        static_cast<void>(service.register_source(QByteArray {}, {}))
    );
    QObject owner;
    auto* original = service.create_consumer(&owner);
    auto* changed = service.create_consumer(&owner);
    const auto red = request(first);
    const auto tan = request(replacement);
    original->replace_desired({ red });
    changed->replace_desired({ tan });
    QTRY_VERIFY_WITH_TIMEOUT(
        !original->image_for(red).isNull() && !changed->image_for(tan).isNull(),
        5000
    );
    QCOMPARE(original->image_for(red).pixelColor(10, 10), QColor(Qt::red));
    QCOMPARE(changed->image_for(tan).pixelColor(10, 10), QColor("tan"));
    QCOMPARE(service.observations().scheduling.completed_jobs, 2ULL);
}

void image_service_tests::prepared_content_is_thread_neutral_and_immutable() {
    using rasterflow::qt::source_content;
    image_service service(this);
    auto bytes = svg();
    const auto owner_thread = std::this_thread::get_id();
    std::thread::id preparing_thread;
    auto future = std::async(std::launch::async, [&] {
        preparing_thread = std::this_thread::get_id();
        return source_content(
            QByteArray::fromRawData(bytes.constData(), bytes.size())
        );
    });
    const auto prepared = future.get();
    QVERIFY(preparing_thread != owner_thread);
    QVERIFY(prepared.is_valid());
    QCOMPARE(prepared.byte_size(), static_cast<std::uint64_t>(bytes.size()));
    bytes.replace("red", "tan");
    const auto source = service.register_source(prepared);
    QVERIFY(source == service.register_source(svg()));
    QCOMPARE(source.content_id(), prepared.content_id());
    QCOMPARE(service.observations().source_aliases, std::size_t(0));
    auto wrong_thread = std::async(std::launch::async, [&] {
        try {
            static_cast<void>(service.register_source(prepared));
        } catch (const std::logic_error&) {
            return true;
        }
        return false;
    });
    QVERIFY(wrong_thread.get());
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument, static_cast<void>(source_content(QByteArray {}))
    );
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument,
        static_cast<void>(service.register_source(source_content {}))
    );
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto desired = request(source);
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    QCOMPARE(consumer->image_for(desired).pixelColor(10, 10), QColor(Qt::red));
}

void image_service_tests::
    prepared_content_outlives_services_and_keeps_metadata_local() {
    using rasterflow::qt::source_content;
    const auto prepared = std::async(std::launch::async, [] {
                              return source_content(svg("blue"));
                          }).get();
    {
        image_service retired(this);
        const auto source = retired.register_source(prepared);
        QTRY_VERIFY_WITH_TIMEOUT(source.is_ready(), 5000);
    }
    image_service first(this);
    image_service second(this);
    const auto a = first.register_source(prepared, QStringLiteral("first"));
    const auto b = second.register_source(prepared, QStringLiteral("second"));
    QVERIFY(a != b);
    QCOMPARE(a.content_id(), b.content_id());
    QObject owner;
    auto* consumer = first.create_consumer(&owner);
    consumer->replace_desired({ request(a) });
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument, consumer->replace_desired({ request(b) })
    );
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(request(a)).isNull(), 5000);
    QCOMPARE(
        consumer->image_for(request(a)).pixelColor(10, 10), QColor(Qt::blue)
    );
    QVERIFY(a.is_inspected(QStringLiteral("face")));
    QTRY_VERIFY_WITH_TIMEOUT(b.is_ready(), 5000);
    QVERIFY(!b.is_inspected(QStringLiteral("face")));
    const source_content empty;
    QVERIFY(!empty.is_valid());
    QCOMPARE(empty.byte_size(), 0ULL);
    QVERIFY(empty.content_id().empty());
}

void image_service_tests::retired_source_labels_are_reclaimable() {
    image_service service(this);
    auto first = service.register_source(svg(), QStringLiteral("label"));
    auto alias = service.register_source(svg(), QStringLiteral("alias"));
    QCOMPARE(service.observations().source_records, std::size_t(1));
    QCOMPARE(service.observations().source_aliases, std::size_t(2));
    first = {};
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument,
        static_cast<void>(
            service.register_source(svg("blue"), QStringLiteral("label"))
        )
    );
    alias = {};
    source_handle replacement;
    try {
        replacement
            = service.register_source(svg("blue"), QStringLiteral("label"));
    } catch (const std::invalid_argument& error) {
        QFAIL(qPrintable(
            QStringLiteral("retired label rejected new snapshot: ")
            + error.what()
        ));
    }
    QTRY_VERIFY_WITH_TIMEOUT(replacement.is_ready(), 5000);
    QCOMPARE(service.observations().source_records, std::size_t(1));
    QCOMPARE(service.observations().source_aliases, std::size_t(1));
    // No event delivery between registrations: cleanup must not rely on one
    // idle callback per abandoned source, nor retain every historical label.
    for (int index = 0; index < 2048; ++index) {
        static_cast<void>(service.register_source(
            svg() + "<!-- " + QByteArray::number(index) + " -->",
            QStringLiteral("unused-%1").arg(index)
        ));
        QVERIFY(service.observations().source_records <= 2);
        QVERIFY(service.observations().source_aliases <= 2);
    }
    QTRY_COMPARE_WITH_TIMEOUT(
        service.observations().source_records, std::size_t(1), 5000
    );
    QCOMPARE(service.observations().source_aliases, std::size_t(1));
    QCOMPARE(service.observations().scheduling.source_records, std::size_t(1));
    QCOMPARE(service.observations().scheduling.completed_source_jobs, 1ULL);
}

void image_service_tests::historical_sources_and_failures_do_not_accumulate() {
    image_service service(this, { 1, 0, 1000000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    QSignalSpy errors(consumer, &image_consumer::image_failed);
    for (int index = 0; index < 32; ++index) {
        auto desired = request(service.register_source(
            svg() + "<!-- " + QByteArray::number(index) + " -->",
            QStringLiteral("missing-%1").arg(index)
        ));
        desired.element_id = QStringLiteral("absent");
        consumer->replace_desired({ desired });
        QTRY_COMPARE_WITH_TIMEOUT(errors.size(), index + 1, 5000);
        QCOMPARE(service.observations().failed_resources, std::size_t(1));
        QCOMPARE(
            consumer->status_for(desired).state,
            rasterflow::qt::image_state::missing
        );
        consumer->replace_desired({});
        desired = {};
        QTRY_COMPARE_WITH_TIMEOUT(
            service.observations().source_records, std::size_t(0), 5000
        );
        QCOMPARE(service.observations().source_aliases, std::size_t(0));
        QCOMPARE(service.observations().source_bytes, 0ULL);
        QCOMPARE(service.observations().operation_cost_records, std::size_t(0));
        QCOMPARE(service.observations().failed_resources, std::size_t(0));
        QCOMPARE(
            service.observations().scheduling.resource_records, std::size_t(0)
        );
        QCOMPARE(
            service.observations().scheduling.source_records, std::size_t(0)
        );
    }
    QImage held;
    {
        const auto desired
            = request(service.register_source(svg(), QStringLiteral("live")));
        auto* survivor = service.create_consumer(&owner);
        consumer->replace_desired({ desired });
        survivor->replace_desired({ desired });
        QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
        held = consumer->image_for(desired);
        consumer->replace_desired({});
        QCOMPARE(
            service.observations().scheduling.resource_records, std::size_t(1)
        );
        QCOMPARE(survivor->image_for(desired).constBits(), held.constBits());
        delete survivor;
    }
    QTRY_COMPARE_WITH_TIMEOUT(
        service.observations().source_records, std::size_t(0), 5000
    );
    QCOMPARE(
        service.observations().scheduling.resource_records, std::size_t(0)
    );
    QCOMPARE(service.observations().scheduling.resident_bytes, 0ULL);
    QCOMPARE(service.observations().source_aliases, std::size_t(0));
    QCOMPARE(
        held.pixelColor(held.width() / 2, held.height() / 2), QColor(Qt::red)
    );
    const auto recovered
        = request(service.register_source(svg("blue"), QStringLiteral("live")));
    consumer->replace_desired({ recovered });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(recovered).isNull(), 5000);
    QCOMPARE(
        consumer->image_for(recovered).pixelColor(62, 125), QColor(Qt::blue)
    );
    QCOMPARE(service.observations().scheduling.completed_jobs, 2ULL);
}

void image_service_tests::failure_notifications_follow_current_intent() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto wanted = request(
        service.register_source(svg(), QStringLiteral("replace-failure"))
    );
    auto absent = wanted;
    absent.element_id = QStringLiteral("absent");
    consumer->replace_desired({ absent });
    QSignalSpy failures(consumer, &image_consumer::image_failed);
    connect(&service, &image_service::source_ready, &owner, [&] {
        consumer->replace_desired({ wanted });
    });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(wanted).isNull(), 5000);
    QCOMPARE(failures.size(), 0);
    QCOMPARE(service.observations().failed_resources, std::size_t(0));
}

void image_service_tests::
    failure_observer_replacement_retires_old_notifications() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto wanted = request(
        service.register_source(svg(), QStringLiteral("observer-failure"))
    );
    auto first = wanted;
    auto second = wanted;
    first.element_id = QStringLiteral("absent-a");
    second.element_id = QStringLiteral("absent-b");
    QSignalSpy failures(consumer, &image_consumer::image_failed);
    connect(consumer, &image_consumer::image_failed, &owner, [&] {
        consumer->replace_desired({ wanted });
    });
    consumer->replace_desired({ first, second });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(wanted).isNull(), 5000);
    QCOMPARE(failures.size(), 1);
    QCOMPARE(failures.first().at(0).toString(), QStringLiteral("absent-a"));
    QCOMPARE(service.observations().failed_resources, std::size_t(0));
}

void image_service_tests::coalesced_sizes_and_pixel_parity() {
    image_service service(this);
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* second = service.create_consumer(&owner);
    const auto source = service.register_source(svg(), QStringLiteral("red"));
    const auto small = request(source);
    const auto large = request(source, { 200, 140 });
    first->replace_desired({ small });
    second->replace_desired({ large });
    QTRY_VERIFY_WITH_TIMEOUT(!second->image_for(large).isNull(), 5000);
    const auto image = second->image_for(large);
    QCOMPARE(image.size(), QSize(250, 500));
    QCOMPARE(first->image_for(small).constBits(), image.constBits());
    QCOMPARE(service.observations().scheduling.completed_jobs, 1ULL);
    QCOMPARE(service.observations().scheduling.resident_images, std::size_t(1));
    QImage reference(image.size(), QImage::Format_ARGB32_Premultiplied);
    reference.fill(Qt::transparent);
    {
        QPainter painter(&reference);
        painter.setRenderHint(QPainter::Antialiasing);
        QSvgRenderer renderer(svg());
        renderer.render(
            &painter, QStringLiteral("face"), QRectF(QPointF(), image.size())
        );
    }
    QCOMPARE(image, reference);
    auto* third = service.create_consumer(&owner);
    third->replace_desired({ small });
    QCoreApplication::processEvents();
    QCOMPARE(third->image_for(small).constBits(), image.constBits());
    QCOMPARE(service.observations().scheduling.completed_jobs, 1ULL);
}

void image_service_tests::direct_qt_fidelity_data() {
    QTest::addColumn<int>("dpr");
    QTest::addColumn<QString>("element");
    QTest::addColumn<int>("frame");
    for (int dpr : { 1, 2 })
        for (const auto& element : { QString(), QStringLiteral("scene") })
            for (int frame : { 0, 1, 2 })
                QTest::newRow(
                    qPrintable(QStringLiteral("dpr%1-%2-frame%3")
                                   .arg(dpr)
                                   .arg(element)
                                   .arg(frame))
                ) << dpr
                  << element << frame;
}

void image_service_tests::direct_qt_fidelity() {
    QFETCH(int, dpr);
    QFETCH(QString, element);
    QFETCH(int, frame);
    // Authored test geometry, not a modified corpus asset. Nonzero origins,
    // gradients, clip paths, opacity and curves exercise actual Qt painting.
    const QByteArray bytes(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"10 20 80 60\">"
        "<defs><linearGradient id=\"gradient\"><stop stop-color=\"red\"/>"
        "<stop offset=\"1\" stop-color=\"blue\" stop-opacity=\".3\"/>"
        "</linearGradient><clipPath id=\"clip\">"
        "<circle cx=\"45\" cy=\"45\" r=\"24\"/></clipPath></defs>"
        "<g id=\"scene\" opacity=\".7\" clip-path=\"url(#clip)\">"
        "<rect x=\"15\" y=\"25\" width=\"65\" height=\"45\" "
        "fill=\"url(#gradient)\"/>"
        "<path d=\"M 12,55 Q 55,22 78,62\" fill=\"none\" stroke=\"green\" "
        "stroke-width=\"3\"/>"
        "</g></svg>"
    );
    QSvgRenderer direct;
    QVERIFY(svg_fidelity::load_static(direct, bytes));
    const auto geometry = element.isEmpty() ? direct.viewBoxF()
                                            : direct.boundsOnElement(element);
    const auto viewport = frame == 0 ? QRectF()
        : frame == 1                 ? QRectF(25, 30, 40, 25)
                                     : QRectF(-5, -10, 120, 110);
    image_service service(this);
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* second = service.create_consumer(&owner);
    auto desired = request(service.register_source(bytes));
    desired.element_id = element;
    desired.viewport = viewport;
    QImage held;
    QString held_digest;
    for (const auto logical :
         { QSize(71, 43), QSize(149, 97), QSize(61, 137) }) {
        desired.physical_size = logical * dpr;
        first->replace_desired({ desired });
        second->replace_desired({ desired });
        QTRY_VERIFY_WITH_TIMEOUT(
            !first->image_for(desired).isNull() && !first->is_pending()
                && !second->is_pending(),
            5000
        );
        const auto image = first->image_for(desired);
        QCOMPARE(image.constBits(), second->image_for(desired).constBits());
        const auto difference = svg_fidelity::difference(
            image,
            svg_fidelity::reference(direct, element, image.size(), viewport)
        );
        QVERIFY2(
            difference["different_pixels"].toInteger() == 0,
            QJsonDocument(difference).toJson().constData()
        );
        // The crop can lie wholly inside the translucent shape; the full and
        // outset views must retain a transparent background.
        if (frame != 1)
            QVERIFY(difference["transparent_pixels"].toInteger() > 0);
        QVERIFY(difference["translucent_pixels"].toInteger() > 0);
        if (held.isNull()) {
            held = image;
            held_digest = svg_fidelity::digest(held);
        }
    }
    QVERIFY(!geometry.isEmpty());
    first->replace_desired({});
    second->replace_desired({});
    service.set_limits({ 1, 0, 1000000 });
    QTRY_COMPARE_WITH_TIMEOUT(
        service.observations().scheduling.resident_bytes, 0ULL, 5000
    );
    QCOMPARE(svg_fidelity::digest(held), held_digest);
}

void image_service_tests::pixel_difference_reports_exact_changes() {
    QImage reference(3, 2, QImage::Format_ARGB32_Premultiplied);
    reference.fill(Qt::transparent);
    auto changed = reference;
    // A single one-unit channel difference must fail. No visual tolerance.
    changed.setPixel(2, 1, qRgba(0, 0, 0, 1));
    const auto difference = svg_fidelity::difference(changed, reference);
    QCOMPARE(difference["different_pixels"].toInteger(), 1);
    QCOMPARE(difference["max_channel_delta"].toInt(), 1);
    QCOMPARE(difference["absolute_channel_error"].toInteger(), 1);
    QCOMPARE(
        difference["difference_bounds"].toArray(), (QJsonArray { 2, 1, 1, 1 })
    );
    QVERIFY(difference["actual_sha256"] != difference["reference_sha256"]);
    QCOMPARE(
        svg_fidelity::difference(reference, reference)["different_pixels"]
            .toInteger(),
        0
    );
    QSvgRenderer direct;
    QVERIFY(svg_fidelity::load_static(direct, svg()));
    const auto fitted
        = svg_fidelity::reference(direct, QStringLiteral("face"), { 60, 60 });
    QImage stretched(60, 60, QImage::Format_ARGB32_Premultiplied);
    stretched.fill(Qt::transparent);
    {
        QPainter painter(&stretched);
        painter.setRenderHint(QPainter::Antialiasing);
        direct.render(&painter, QStringLiteral("face"), QRectF(0, 0, 60, 60));
    }
    QVERIFY(
        svg_fidelity::difference(stretched, fitted)["different_pixels"]
            .toInteger()
        > 0
    );
}

void image_service_tests::animated_svg_is_static_data() {
    QTest::addColumn<bool>("css");
    QTest::addColumn<QString>("element");
    QTest::addColumn<int>("dpr");
    for (bool css : { false, true })
        for (const auto& element : { QString(), QStringLiteral("face") })
            for (int dpr : { 1, 2 })
                QTest::newRow(
                    qPrintable(QStringLiteral("%1-%2-dpr%3")
                                   .arg(css ? "css" : "smil")
                                   .arg(element)
                                   .arg(dpr))
                ) << css
                  << element << dpr;
}

void image_service_tests::animated_svg_is_static() {
    QFETCH(bool, css);
    QFETCH(QString, element);
    QFETCH(int, dpr);
    const QByteArray opening(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 20 40">)"
    );
    const QByteArray rectangle(
        R"(<rect id="face" width="20" height="40" fill="red">)"
    );
    const QByteArray ending("</rect></svg>");
    const auto baseline = opening + rectangle + ending;
    // Animation never specifies red. The old frame-zero attempt therefore
    // cannot accidentally satisfy the base-attribute expectation by timing.
    const QByteArray style(
        "<style>@keyframes pulse {from {fill:blue;} to {fill:green;}}"
        "#face {animation: pulse 0.01s infinite;}</style>"
    );
    const QByteArray smil(
        "<animate attributeName=\"fill\" values=\"blue;green;blue\" "
        "dur=\"0.01s\" repeatCount=\"indefinite\"/>"
        "<animateTransform attributeName=\"transform\" type=\"translate\" "
        "values=\"2 0;4 0;2 0\" dur=\"0.01s\" repeatCount=\"indefinite\"/>"
    );
    const auto bytes = css ? opening + style + rectangle + ending
                           : opening + rectangle + smil + ending;
    const auto environment = qgetenv("QT_SVG_DEFAULT_OPTIONS");
    QSvgRenderer external_before(bytes);
    const auto external_options = external_before.options();
    if (external_options == QtSvg::NoOption)
        QVERIFY(external_before.animated());
    QSvgRenderer direct;
    QVERIFY(svg_fidelity::load_static(direct, bytes));
    QVERIFY(!direct.animated());
    QSvgRenderer plain;
    QVERIFY(svg_fidelity::load_static(plain, baseline));

    const rasterflow::scheduler_limits limits { 1, 1000000, 1000000 };
    image_service service(this, limits);
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* second = service.create_consumer(&owner);
    auto* metadata = service.create_consumer(&owner);
    const auto source = service.register_source(bytes);
    metadata_request geometry { source, QStringLiteral("face") };
    auto catalog = geometry;
    catalog.element_id.clear();
    catalog.operation = rasterflow::job_operation::enumerate_elements;
    metadata->replace_desired({}, { geometry, catalog });
    QTRY_VERIFY_WITH_TIMEOUT(
        source.is_ready() && source.is_catalog_ready()
            && source.is_inspected(geometry.element_id),
        5000
    );
    QCOMPARE(source.bounds(), direct.viewBoxF());
    QCOMPARE(
        source.bounds(geometry.element_id),
        plain.boundsOnElement(geometry.element_id)
    );
    QVERIFY(source.list_element_ids().contains(geometry.element_id));
    auto desired = request(source, QSize(71, 43) * dpr);
    desired.element_id = element;
    const auto other
        = request(service.register_source(svg("blue")), desired.physical_size);
    QImage held;
    QString held_digest;
    for (int cycle = 0; cycle < 4; ++cycle) {
        const auto before = service.observations().scheduling.completed_jobs;
        first->replace_desired({ desired });
        second->replace_desired({ desired });
        QTRY_VERIFY_WITH_TIMEOUT(
            !first->image_for(desired).isNull() && !first->is_pending()
                && !second->is_pending(),
            5000
        );
        const auto image = first->image_for(desired);
        QCOMPARE(image.constBits(), second->image_for(desired).constBits());
        QCOMPARE(service.observations().scheduling.completed_jobs, before + 1);
        const auto expected
            = svg_fidelity::reference(plain, element, image.size());
        QCOMPARE(
            svg_fidelity::digest(
                svg_fidelity::reference(direct, element, image.size())
            ),
            svg_fidelity::digest(expected)
        );
        const auto difference = svg_fidelity::difference(image, expected);
        QVERIFY2(
            difference["different_pixels"].toInteger() == 0,
            QJsonDocument(difference).toJson().constData()
        );
        if (held.isNull()) {
            held = image;
            held_digest = svg_fidelity::digest(image);
        }
        QCOMPARE(svg_fidelity::digest(image), held_digest);
        for (int read = 0; read < 3; ++read) {
            first->replace_desired({ desired });
            QCoreApplication::processEvents();
            QCOMPARE(
                svg_fidelity::digest(first->image_for(desired)), held_digest
            );
        }
        QCOMPARE(service.observations().scheduling.completed_jobs, before + 1);
        first->replace_desired({ other });
        second->replace_desired({ other });
        QTRY_VERIFY_WITH_TIMEOUT(
            !first->image_for(other).isNull() && !first->is_pending()
                && !second->is_pending(),
            5000
        );
        QVERIFY(first->image_for(desired).isNull());
        QCOMPARE(first->image_for(other).pixelColor(10, 10), QColor(Qt::blue));
        QCOMPARE(
            source.bounds(geometry.element_id),
            plain.boundsOnElement(geometry.element_id)
        );
        first->replace_desired({});
        second->replace_desired({});
        service.set_limits({ 1, 0, 1000000 });
        QTRY_COMPARE_WITH_TIMEOUT(
            service.observations().scheduling.resident_bytes, 0ULL, 5000
        );
        QCOMPARE(svg_fidelity::digest(held), held_digest);
        service.set_limits(limits);
    }
    QSvgRenderer external_after(bytes);
    QCOMPARE(external_after.options(), external_options);
    QCOMPARE(external_after.animated(), external_before.animated());
    QCOMPARE(qgetenv("QT_SVG_DEFAULT_OPTIONS"), environment);
}

void image_service_tests::one_consumer_retiring_preserves_another() {
    image_service service(this);
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* second = service.create_consumer(&owner);
    const auto desired
        = request(service.register_source(svg(), QStringLiteral("red")));
    first->replace_desired({ desired });
    second->replace_desired({ desired });
    delete first;
    QTRY_VERIFY_WITH_TIMEOUT(!second->image_for(desired).isNull(), 5000);
    QCOMPARE(service.observations().scheduling.completed_jobs, 1ULL);
    QCOMPARE(service.observations().scheduling.consumers, std::size_t(1));
}

void image_service_tests::withdrawal_before_delivery_rejects_retired_images() {
    verify_replacement(this, false, replacement_kind::withdrawal);
}

void image_service_tests::source_before_delivery_rejects_retired_images() {
    verify_replacement(this, false, replacement_kind::source);
}

void image_service_tests::geometry_before_delivery_rejects_retired_images() {
    verify_replacement(this, false, replacement_kind::geometry);
}

void image_service_tests::withdrawal_after_delivery_rejects_retired_images() {
    verify_replacement(this, true, replacement_kind::withdrawal);
}

void image_service_tests::source_after_delivery_rejects_retired_images() {
    verify_replacement(this, true, replacement_kind::source);
}

void image_service_tests::geometry_after_delivery_rejects_retired_images() {
    verify_replacement(this, true, replacement_kind::geometry);
}

void image_service_tests::external_holders_survive_eviction() {
    image_service service(this, { 2, 0, 1000000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto desired
        = request(service.register_source(svg(), QStringLiteral("red")));
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    const QImage held = consumer->image_for(desired);
    const auto* pixels = held.constBits();
    consumer->replace_desired({});
    QCoreApplication::processEvents();
    QCOMPARE(service.observations().scheduling.resident_bytes, 0ULL);
    QCOMPARE(held.constBits(), pixels);
    QCOMPARE(
        held.pixelColor(held.width() / 2, held.height() / 2), QColor(Qt::red)
    );
    QVERIFY(consumer->image_for(desired).isNull());
}

void image_service_tests::source_change_and_resize_storm() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto desired
        = request(service.register_source(svg(), QStringLiteral("red")));
    consumer->replace_desired({ desired });
    QCoreApplication::processEvents();
    desired.source
        = service.register_source(svg("blue"), QStringLiteral("blue"));
    for (int side = 80; side <= 160; ++side) {
        desired.physical_size = { side * 2, side };
        consumer->replace_desired({ desired });
    }
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    const auto result = consumer->image_for(desired);
    QVERIFY(result.width() > 320 && result.height() > 160);
    QCOMPARE(
        result.pixelColor(result.width() / 2, result.height() / 2),
        QColor(Qt::blue)
    );
    QTRY_COMPARE_WITH_TIMEOUT(
        service.observations().scheduling.running_jobs, std::size_t(0), 5000
    );
}

void image_service_tests::observer_can_retire_owner_or_service() {
    auto service = std::make_unique<image_service>(this);
    auto owner = std::make_unique<QObject>();
    QPointer<image_consumer> consumer = service->create_consumer(owner.get());
    const auto desired
        = request(service->register_source(svg(), QStringLiteral("red")));
    bool published = false;
    connect(consumer, &image_consumer::images_changed, &*owner, [&] {
        if (consumer->image_for(desired).isNull()) {
            return;
        }
        published = true;
        owner.reset();
        service.reset();
    });
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(published, 5000);
    QVERIFY(consumer.isNull());
    QVERIFY(!service);
}

void image_service_tests::
    different_service_and_bad_element_rejected_atomically() {
    image_service first(this);
    image_service second(this);
    QObject owner;
    auto* consumer = second.create_consumer(&owner);
    auto desired = request(first.register_source(svg(), QStringLiteral("red")));
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument, consumer->replace_desired({ desired })
    );
    desired.source = second.register_source(svg(), QStringLiteral("red"));
    QTRY_VERIFY_WITH_TIMEOUT(desired.source.is_ready(), 5000);
    auto bad = desired;
    bad.element_id = QStringLiteral("absent");
    auto* inspector = second.create_consumer(&owner);
    inspector->replace_desired({}, { { desired.source, bad.element_id } });
    QTRY_VERIFY_WITH_TIMEOUT(desired.source.is_inspected(bad.element_id), 5000);
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument, consumer->replace_desired({ desired, bad })
    );
    QCOMPARE(second.observations().scheduling.running_jobs, std::size_t(0));
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
}

void image_service_tests::constrained_admission_recovers_when_budget_changes() {
    image_service service(this, { 1, 1000000, 1 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto desired
        = request(service.register_source(svg(), QStringLiteral("red")));
    consumer->replace_desired({ desired });
    QCoreApplication::processEvents();
    QVERIFY(consumer->is_pending());
    QCOMPARE(service.observations().scheduling.running_jobs, std::size_t(0));
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    QVERIFY(!consumer->is_pending());
}

void image_service_tests::client_viewport_preserves_uniform_geometry() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const QByteArray bytes(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 20 40\">"
        "<g id=\"face\"><rect width=\"20\" height=\"40\" fill=\"red\"/>"
        "<rect x=\"5\" y=\"10\" width=\"10\" height=\"20\" "
        "fill=\"green\"/></g></svg>"
    );
    auto desired
        = request(service.register_source(bytes, QStringLiteral("framed")));
    const auto unframed = desired.resource();
    desired.viewport = QRectF(5, 10, 10, 20);
    QVERIFY(desired.resource() != unframed);
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    const auto image = consumer->image_for(desired);
    QCOMPARE(image.size(), QSize(125, 250));
    QCOMPARE(image.pixelColor(10, 10), QColor("green"));
    QCOMPARE(
        image.pixelColor(image.width() - 10, image.height() - 10),
        QColor("green")
    );
}

void image_service_tests::caller_owned_bytes_are_snapshotted() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto bytes = svg();
    const auto desired = request(service.register_source(
        QByteArray::fromRawData(bytes.constData(), bytes.size()),
        QStringLiteral("caller-buffer")
    ));
    const auto color = bytes.indexOf("red");
    QVERIFY(color >= 0);
    bytes.replace(color, 3, "tan");
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    const auto image = consumer->image_for(desired);
    QCOMPARE(
        image.pixelColor(image.width() / 2, image.height() / 2), QColor(Qt::red)
    );
}

void image_service_tests::
    asynchronous_source_failure_is_terminal_and_reported() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    QSignalSpy source_errors(&service, &image_service::source_failed);
    QSignalSpy image_errors(consumer, &image_consumer::image_failed);
    const auto desired = request(service.register_source(
        QByteArray("invalid"), QStringLiteral("invalid")
    ));
    consumer->replace_desired({ desired });
    QVERIFY(consumer->is_pending());
    QTRY_COMPARE_WITH_TIMEOUT(source_errors.size(), 1, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(image_errors.size(), 1, 5000);
    QVERIFY(!consumer->is_pending());
    QVERIFY(consumer->image_for(desired).isNull());
    QVERIFY(!image_errors.first().at(1).toString().isEmpty());
    QCOMPARE(service.observations().scheduling.failed_jobs, 1ULL);
    QCOMPARE(service.observations().scheduling.completed_jobs, 0ULL);
}

void image_service_tests::
    source_reinspection_preserves_cached_document_raster() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    QImage held;
    {
        auto desired
            = request(service.register_source(svg(), QStringLiteral("first")));
        desired.element_id.clear();
        consumer->replace_desired({ desired });
        QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
        held = consumer->image_for(desired);
        consumer->replace_desired({});
    }
    QTRY_COMPARE_WITH_TIMEOUT(service.observations().source_bytes, 0ULL, 5000);
    const auto source = service.register_source(svg(), QStringLiteral("again"));
    QTRY_VERIFY_WITH_TIMEOUT(source.is_ready(), 5000);
    auto desired = request(source);
    desired.element_id.clear();
    consumer->replace_desired({ desired });
    QCoreApplication::processEvents();
    QCOMPARE(consumer->image_for(desired).constBits(), held.constBits());
    QCOMPARE(service.observations().scheduling.completed_source_jobs, 2ULL);
    QCOMPARE(service.observations().scheduling.completed_jobs, 1ULL);
}

void image_service_tests::source_ready_observer_can_retire_service() {
    auto service = std::make_unique<image_service>(this);
    QObject owner;
    auto* consumer = service->create_consumer(&owner);
    const auto desired = request(
        service->register_source(svg(), QStringLiteral("source-retirement"))
    );
    connect(service.get(), &image_service::source_ready, this, [&service] {
        service.reset();
    });
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!service, 5000);
    QVERIFY(!consumer->is_pending());
    QVERIFY_THROWS_EXCEPTION(
        std::logic_error, consumer->replace_desired({ desired })
    );
}

void image_service_tests::abandoned_queued_source_is_not_executed_or_failed() {
    image_service service(this);
    static_cast<void>(
        service.register_source(svg(), QStringLiteral("abandoned"))
    );
    QCoreApplication::processEvents();
    QCOMPARE(service.observations().scheduling.running_jobs, std::size_t(0));
    QCOMPARE(service.observations().scheduling.completed_source_jobs, 0ULL);
    QCOMPARE(service.observations().scheduling.failed_jobs, 0ULL);
    QCOMPARE(service.observations().source_bytes, 0ULL);
}

void image_service_tests::compressed_source_requires_client_decoding() {
    image_service service(this);
    const QByteArray compressed = QByteArray::fromHex(
        "1f8b08000000000002ff15cc410e83201005d0ab4cfe016442bb6a1816bd49232390a0"
        "36481c8f5fbb7f79e138335d6bdb0e4119e3fb72cecc267b4c7bcfce33b3bb05e8ac6a"
        "effd12303179a6272386aef3a09a04cb675690d5348ac033a868cd65086e464b6d4dd0"
        "35c1c5f0dfe20fffe5a1d575000000"
    );
    const auto source
        = service.register_source(compressed, QStringLiteral("compressed"));
    QTRY_VERIFY_WITH_TIMEOUT(!source.error().isEmpty(), 5000);
    QVERIFY(source.error().contains(QStringLiteral("decoded SVG XML")));
    QVERIFY(!source.is_ready());
}

void image_service_tests::service_clock_supplies_monotonic_deadlines() {
    image_service service(this);
    QObject owner;
    const auto before = service.now_us();
    auto desired
        = request(service.register_source(svg(), QStringLiteral("deadline")));
    desired.deadline_us = before + 1000000;
    auto* consumer = service.create_consumer(&owner);
    consumer->replace_desired({ desired });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    QVERIFY(service.now_us() >= before);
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
        QVERIFY(
            (*record.latest.renderer_options
             & static_cast<std::uint64_t>(QtSvg::DisableAnimations))
            != 0
        );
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

QTEST_GUILESS_MAIN(image_service_tests)
