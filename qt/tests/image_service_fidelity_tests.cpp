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
