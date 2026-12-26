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

namespace image_service_test {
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

} // namespace image_service_test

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
