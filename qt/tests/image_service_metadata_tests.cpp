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
