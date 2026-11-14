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

void image_service_tests::deferred_sources_support_readiness_without_rasters() {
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

void image_service_tests::prepared_content_outlives_service_metadata() {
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

void image_service_tests::abandoned_source_never_executes_or_fails() {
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
