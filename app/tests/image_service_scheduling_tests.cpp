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
