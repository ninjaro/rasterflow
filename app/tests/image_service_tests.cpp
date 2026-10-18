#include "include/image_service_tests.hpp"
#include "rasterflow/qt/image_service.hpp"

#include <QCoreApplication>
#include <QPainter>
#include <QSignalSpy>
#include <QSvgRenderer>
#include <QtTest>

#include <memory>
#include <vector>

using rasterflow::qt::image_consumer;
using rasterflow::qt::image_request;
using rasterflow::qt::image_service;
using rasterflow::qt::source_handle;

namespace {
QByteArray svg(const char* color = "red") {
    return QByteArray("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"20\" "
                      "height=\"40\" viewBox=\"0 0 20 40\">"
                      "<rect id=\"face\" width=\"20\" height=\"40\" fill=\"")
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

void image_service_tests::speculative_residency_releases_pressure_and_recovers(
) {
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

void image_service_tests::different_service_and_bad_element_rejected_atomically(
) {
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

void image_service_tests::asynchronous_source_failure_is_terminal_and_reported(
) {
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

void image_service_tests::source_reinspection_preserves_cached_document_raster(
) {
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

QTEST_GUILESS_MAIN(image_service_tests)
