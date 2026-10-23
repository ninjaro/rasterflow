#include "../benchmarks/svg_fidelity.hpp"
#include "include/image_service_tests.hpp"
#include "rasterflow/qt/image_service.hpp"

#include <QChildEvent>
#include <QCoreApplication>
#include <QtTest>

#include <functional>
#include <limits>
#include <memory>

namespace {
using namespace rasterflow;
using namespace rasterflow::qt;

QByteArray drawing(const char* color = "red") {
    return QByteArray(
               "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 20 "
               "40\">"
               "<rect id=\"face\" width=\"20\" height=\"40\" fill=\""
           )
        + color
        + "\"/><circle id=\"other\" cx=\"10\" cy=\"20\" r=\"5\" "
          "fill=\"blue\"/></svg>";
}

image_request desired(image_service& service) {
    return {
        service.register_source(drawing(), {}, preparation_intent::deferred),
        QStringLiteral("face"),
        { 40, 80 },
        true,
        0,
        {},
        {}
    };
}

// Observe a real admitted raster before owner acknowledgement. No assumptions
// about worker speed, sleeps or alternate executor are needed for cancellation.
class before_acknowledgement final : public QObject {
public:
    before_acknowledgement(image_service& service, std::function<void()> action)
        : action_(std::move(action)) {
        service.installEventFilter(this);
    }

private:
    bool eventFilter(QObject* watched, QEvent* event) override {
        static_cast<void>(watched);
        if (auto* child = dynamic_cast<QChildEvent*>(event);
            child && event->type() == QEvent::ChildAdded)
            child->child()->installEventFilter(this);
        if (event->type() == QEvent::FutureCallOut)
            action_();
        return false;
    }

    std::function<void()> action_;
};
}

void image_service_tests::
    cached_fallback_requires_explicit_coverage_and_is_read_only() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto low = desired(service);
    const auto withdrawn = consumer->cached_image_for(low, low.physical_size);
    QVERIFY(!withdrawn.revision);
    QVERIFY(!withdrawn.actual_size);
    consumer->replace_desired({ low });
    QCOMPARE(
        consumer->cached_image_for(low).state, cached_image_state::unavailable
    );
    QVERIFY(!low.source.is_ready());
    QCOMPARE(service.observations().observed_operations, 0U);
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(low).isNull(), 5000);
    const auto image = consumer->image_for(low);
    auto high = low;
    high.physical_size *= 4;
    service.set_limits({ 1, 1000000, 1 });
    consumer->replace_desired({ high });
    const auto before = service.observations();
    const auto work = consumer->remaining_for(high);
    for (int repetition = 0; repetition < 20; ++repetition) {
        const auto strict = consumer->cached_image_for(high);
        QCOMPARE(strict.state, cached_image_state::unavailable);
        QVERIFY(strict.image.isNull());
        QVERIFY(!strict.minimum_size);
        const auto fallback
            = consumer->cached_image_for(high, low.physical_size);
        QCOMPARE(fallback.state, cached_image_state::usable_fallback);
        QCOMPARE(fallback.image.constBits(), image.constBits());
        QCOMPARE(fallback.resource, high.resource());
        QCOMPARE(fallback.requested_size, (pixel_size { 160, 320 }));
        QCOMPARE(fallback.minimum_size.value(), (pixel_size { 40, 80 }));
        QCOMPARE(
            fallback.actual_size.value(),
            (pixel_size { image.width(), image.height() })
        );
        QCOMPARE(fallback.revision, work.revision);
        QCOMPARE(consumer->remaining_for(high).raster.state, work.raster.state);
        QCOMPARE(consumer->status_for(high).state, work.status.state);
        QVERIFY(consumer->is_pending_required());
        QVERIFY(consumer->image_for(high).isNull());
    }
    for (const auto minimum :
         { image.size(), QSize(image.width(), 1), QSize(1, image.height()),
           high.physical_size }) {
        const auto result = consumer->cached_image_for(high, minimum);
        QCOMPARE(result.state, cached_image_state::unavailable);
        QVERIFY(result.image.isNull());
        QVERIFY(result.actual_size.has_value());
    }
    for (const auto minimum : { QSize(), QSize(0, 1), QSize(1, -1) })
        QVERIFY_THROWS_EXCEPTION(
            std::invalid_argument,
            static_cast<void>(consumer->cached_image_for(high, minimum))
        );
    QCOMPARE(service.observations().scheduling, before.scheduling);
    QCOMPARE(
        service.observations().observed_operations, before.observed_operations
    );
    QCOMPARE(
        service.observations().element_inspections, before.element_inspections
    );
    QCOMPARE(
        service.observations().operation_cost_records,
        before.operation_cost_records
    );
}

void image_service_tests::cached_fallback_does_not_complete_the_target() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto request = desired(service);
    consumer->replace_desired({ request });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(request).isNull(), 5000);
    const auto low = consumer->cached_image_for(request);
    QCOMPARE(low.state, cached_image_state::target_ready);
    QCOMPARE(low.image, consumer->image_for(request));
    const auto minimum = request.physical_size;
    request.physical_size *= 4;
    consumer->replace_desired({ request });
    const auto fallback = consumer->cached_image_for(request, minimum);
    QCOMPARE(fallback.state, cached_image_state::usable_fallback);
    QVERIFY(consumer->image_for(request).isNull());
    QVERIFY(consumer->is_pending_required());
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(request).isNull(), 5000);
    const auto result = consumer->cached_image_for(request, minimum);
    QCOMPARE(result.state, cached_image_state::target_ready);
    QCOMPARE(result.image, consumer->image_for(request));
    QCOMPARE(result.revision, fallback.revision);
    QVERIFY(result.actual_size->width > fallback.actual_size->width);
    QCOMPARE(service.observations().scheduling.completed_jobs, 2U);
    QCOMPARE(
        consumer->cached_image_for(request, result.image.size()).state,
        cached_image_state::unavailable
    );
    QCOMPARE(
        consumer->cached_image_for(request).state,
        cached_image_state::target_ready
    );
}

void image_service_tests::cached_fallback_preserves_physical_geometry_data() {
    QTest::addColumn<QSize>("logical");
    QTest::addColumn<int>("dpr");
    QTest::addColumn<QRectF>("viewport");
    for (int dpr : { 1, 2 }) {
        QTest::newRow(qPrintable(QStringLiteral("portrait_dpr_%1").arg(dpr)))
            << QSize(40, 80) << dpr << QRectF();
        QTest::newRow(qPrintable(QStringLiteral("wide_frame_dpr_%1").arg(dpr)))
            << QSize(80, 40) << dpr << QRectF(-10, 10, 40, 20);
        QTest::newRow(
            qPrintable(QStringLiteral("square_bounds_dpr_%1").arg(dpr))
        ) << QSize(40, 40)
          << dpr << QRectF();
    }
}

void image_service_tests::cached_fallback_preserves_physical_geometry() {
    QFETCH(QSize, logical);
    QFETCH(int, dpr);
    QFETCH(QRectF, viewport);
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto low = desired(service);
    low.physical_size = logical * dpr;
    low.viewport = viewport;
    consumer->replace_desired({ low });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(low).isNull(), 5000);
    const auto image = consumer->image_for(low);
    auto high = low;
    high.physical_size *= 4;
    consumer->replace_desired({ high });
    const auto result = consumer->cached_image_for(high, low.physical_size);
    QCOMPARE(result.state, cached_image_state::usable_fallback);
    QCOMPARE(result.image.size(), image.size());
    QCOMPARE(result.image.constBits(), image.constBits());
    QSvgRenderer reference;
    QVERIFY(svg_fidelity::load_static(reference, drawing()));
    QCOMPARE(
        result.image,
        svg_fidelity::reference(
            reference, low.element_id, image.size(), viewport
        )
    );
    QVERIFY(satisfies(*result.actual_size, *result.minimum_size));
    QVERIFY(!satisfies(*result.actual_size, result.requested_size));
    QCOMPARE(result.image.devicePixelRatio(), 1.0);
}

void image_service_tests::
    cached_fallback_tracks_shared_owners_and_resize_revisions() {
    image_service service(this);
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* second = service.create_consumer(&owner);
    const auto low = desired(service);
    first->replace_desired({ low });
    QTRY_VERIFY_WITH_TIMEOUT(!first->image_for(low).isNull(), 5000);
    service.set_limits({ 1, 1000000, 1 });
    auto high = low;
    high.physical_size *= 4;
    second->replace_desired({ high });
    auto previous = second->cached_image_for(high, low.physical_size);
    for (int resize = 5; resize < 15; ++resize) {
        const auto old = high;
        high.physical_size = low.physical_size * resize;
        second->replace_desired({ high });
        const auto current = second->cached_image_for(high, low.physical_size);
        QCOMPARE(current.state, cached_image_state::usable_fallback);
        QVERIFY(current.revision.value() > previous.revision.value());
        QCOMPARE(current.image.constBits(), previous.image.constBits());
        QVERIFY(!second->cached_image_for(old, low.physical_size).revision);
        QCOMPARE(
            first->cached_image_for(low).state, cached_image_state::target_ready
        );
        previous = current;
    }
    auto old_hints = high;
    old_hints.priority = -100;
    old_hints.deadline_us = 1;
    QCOMPARE(
        second->cached_image_for(old_hints, low.physical_size).revision,
        previous.revision
    );
    second->replace_desired({ high });
    QVERIFY(
        second->cached_image_for(high, low.physical_size).revision.value()
        > previous.revision.value()
    );
    second->replace_desired({});
    QVERIFY(!second->cached_image_for(high, low.physical_size).revision);
    QCOMPARE(
        first->cached_image_for(low).state, cached_image_state::target_ready
    );
}

void image_service_tests::cached_fallback_rejects_other_resources() {
    image_service service(this);
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* other = service.create_consumer(&owner);
    const auto low = desired(service);
    first->replace_desired({ low });
    other->replace_desired({ low });
    QTRY_VERIFY_WITH_TIMEOUT(!first->image_for(low).isNull(), 5000);
    service.set_limits({ 1, 1000000, 1 });
    auto high = low;
    high.physical_size *= 4;
    const auto check = [&](const image_request& replacement) {
        first->replace_desired({ replacement });
        const auto result
            = first->cached_image_for(replacement, low.physical_size);
        QCOMPARE(result.state, cached_image_state::unavailable);
        QVERIFY(result.revision.has_value());
        QVERIFY(!result.actual_size);
        QVERIFY(result.image.isNull());
        QVERIFY(!first->cached_image_for(low, low.physical_size).revision);
        QCOMPARE(
            other->cached_image_for(low).state, cached_image_state::target_ready
        );
    };
    auto changed = high;
    changed.source = service.register_source(
        drawing("green"), {}, preparation_intent::deferred
    );
    check(changed);
    changed = high;
    changed.element_id = QStringLiteral("other");
    check(changed);
    changed = high;
    changed.viewport = { -10, 10, 40, 20 };
    check(changed);
    first->replace_desired({ high });
    QCOMPARE(
        first->cached_image_for(high, low.physical_size).state,
        cached_image_state::usable_fallback
    );
}

void image_service_tests::
    cached_fallback_rejects_withdrawn_and_canceled_work() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto low = desired(service);
    consumer->replace_desired({ low });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(low).isNull(), 5000);
    auto high = low;
    high.physical_size *= 4;
    bool canceled = false;
    const before_acknowledgement probe(service, [&] {
        const auto work = consumer->remaining_for(high);
        if (canceled || !work.raster.in_flight)
            return;
        canceled = true;
        QCOMPARE(
            consumer->cached_image_for(high, low.physical_size).state,
            cached_image_state::usable_fallback
        );
        consumer->replace_desired({});
        QVERIFY(!consumer->cached_image_for(high, low.physical_size).revision);
        consumer->replace_desired({ high });
        QVERIFY(consumer->image_for(high).isNull());
        QCOMPARE(
            consumer->remaining_for(high).raster.wait,
            work_wait::cancellation_acknowledgement
        );
        const auto before = service.observations();
        QCOMPARE(
            consumer->cached_image_for(high, low.physical_size).state,
            cached_image_state::usable_fallback
        );
        QCOMPARE(service.observations().scheduling, before.scheduling);
    });
    consumer->replace_desired({ high });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(high).isNull(), 5000);
    QVERIFY(canceled);
    QCOMPARE(service.observations().scheduling.completed_jobs, 2U);
    QVERIFY(service.observations().canceled_operations > 0U);
}

void image_service_tests::
    cached_fallback_retains_pixels_after_eviction_and_shutdown() {
    auto service = std::make_unique<image_service>(this);
    QObject owner;
    auto* consumer = service->create_consumer(&owner);
    const auto low = desired(*service);
    consumer->replace_desired({ low });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(low).isNull(), 5000);
    auto high = low;
    high.physical_size *= 4;
    high.required = false;
    consumer->replace_desired({ high });
    const auto held = consumer->cached_image_for(high, low.physical_size);
    QCOMPARE(held.state, cached_image_state::usable_fallback);
    const auto copy = held.image.copy();
    const auto* pixels = held.image.constBits();
    service->set_limits({ 1, 0, 1 });
    QTRY_COMPARE(service->observations().scheduling.resident_bytes, 0U);
    const auto evicted = consumer->cached_image_for(high, low.physical_size);
    QCOMPARE(evicted.state, cached_image_state::unavailable);
    QVERIFY(evicted.revision.has_value());
    QVERIFY(!evicted.actual_size);
    service.reset();
    const auto retired = consumer->cached_image_for(high, low.physical_size);
    QCOMPARE(retired.state, cached_image_state::unavailable);
    QVERIFY(!retired.revision);
    QVERIFY(retired.image.isNull());
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument,
        static_cast<void>(consumer->cached_image_for(high, QSize(0, 1)))
    );
    QCOMPARE(held.image.constBits(), pixels);
    QCOMPARE(held.image, copy);
}

void image_service_tests::cached_fallback_coexists_with_profiling() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto low = desired(service);
    consumer->replace_desired({ low });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(low).isNull(), 5000);
    const profile_plan plan { { { low.element_id, low.physical_size * 4 } },
                              { {},
                                std::numeric_limits<std::int64_t>::max() } };
    auto* profile = service.start_profile(low.source, plan, &owner);
    auto high = low;
    high.physical_size *= 4;
    consumer->replace_desired({ high });
    const auto before = service.observations();
    const auto fallback = consumer->cached_image_for(high, low.physical_size);
    QCOMPARE(fallback.state, cached_image_state::usable_fallback);
    QCOMPARE(service.observations().scheduling, before.scheduling);
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(high).isNull(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(profile->result().settled, 5000);
    QCOMPARE(profile->result().state, profile_state::complete);
    QCOMPARE(
        profile->result().points.front().state, profile_point_state::rendered
    );
    QCOMPARE(service.observations().scheduling.completed_jobs, 2U);
    QCOMPARE(
        consumer->cached_image_for(high).state, cached_image_state::target_ready
    );
}
