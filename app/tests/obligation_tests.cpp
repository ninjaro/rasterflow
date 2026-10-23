#include "../src/image_service_access.hpp"
#include "include/image_service_tests.hpp"

#include <QCoreApplication>
#include <QtTest>

#include <algorithm>

namespace {
using rasterflow::job_operation;
using rasterflow::detail::image_service_access;
using rasterflow::detail::scheduler_access;
using rasterflow::qt::image_request;
using rasterflow::qt::image_service;
using rasterflow::qt::metadata_request;

QByteArray source_bytes() {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"20\" "
           "height=\"40\">"
           "<rect id=\"face\" width=\"20\" height=\"40\" fill=\"red\"/></svg>";
}

image_request
image(const rasterflow::qt::source_handle& source, QSize size = { 100, 100 }) {
    return { source, QStringLiteral("face"), size, true, 0, std::nullopt, {} };
}

std::vector<scheduler_access::obligation>
entries(const image_service& service) {
    return image_service_access::obligations(service);
}
}

void image_service_tests::
    shared_catalogue_does_not_bypass_geometry_obligations() {
    image_service service(this, { 1, 1000000, 1 });
#ifndef NDEBUG
    service.start_debug_recording();
#endif
    QObject owner;
    auto* inspecting = service.create_consumer(&owner);
    auto* cataloguing = service.create_consumer(&owner);
    const auto source = service.register_source(
        source_bytes(), {}, rasterflow::preparation_intent::deferred
    );
    const metadata_request geometry { source, QStringLiteral("face"),
                                      job_operation::inspect_element };
    inspecting->replace_desired({}, { geometry });
    const auto original = entries(service).at(0);
    const metadata_request catalogue {
        source, {}, job_operation::enumerate_elements, true, 10
    };
    cataloguing->replace_desired({}, { catalogue });
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_COMPARE_WITH_TIMEOUT(
        inspecting->status_for(geometry).state,
        rasterflow::qt::image_state::ready, 5000
    );
    QCOMPARE(
        cataloguing->status_for(catalogue).state,
        rasterflow::qt::image_state::ready
    );
    QVERIFY(source.is_inspected(QStringLiteral("face")));
    QCOMPARE(service.observations().scheduling.completed_inspection_jobs, 1U);
    QVERIFY(entries(service).empty());
#ifndef NDEBUG
    const auto trace = service.finish_debug_recording();
    QVERIFY(rasterflow::diagnostics::replay(trace).matched);
    for (const auto& event : trace.events)
        for (const auto& current : event.output.obligations)
            if (current.ticket == original.ticket)
                QCOMPARE(current.required_bypasses, 0U);
#else
    static_cast<void>(original);
#endif
}

void image_service_tests::required_bypass_counts_survive_the_qt_handoff() {
    image_service service(this, { 1, 1000000, 1 });
#ifndef NDEBUG
    service.start_debug_recording();
#endif
    QObject owner;
    auto* low = service.create_consumer(&owner);
    auto* high = service.create_consumer(&owner);
    const auto source = service.register_source(
        source_bytes(), {}, rasterflow::preparation_intent::deferred
    );
    const auto other = service.register_source(
        source_bytes().replace("red", "blue"), {},
        rasterflow::preparation_intent::deferred
    );
    auto delayed = image(source);
    delayed.priority = -1;
    auto urgent = image(other);
    urgent.priority = 10;
    low->replace_desired({ delayed });
    high->replace_desired({ urgent });
    const auto initial = entries(service).at(0);
    std::uint64_t maximum = 0;
    bool stable = true;
    bool refreshed = false;
    const auto observe = [&] {
        for (const auto& current : entries(service)) {
            if (current.owner != initial.owner)
                continue;
            stable = stable && current.ticket == initial.ticket
                && current.required_bypasses >= maximum
                && current.speculative_interference == 0;
            maximum = current.required_bypasses;
            if (!refreshed && maximum > 0) {
                refreshed = true;
                delayed.expected_use_us = service.now_us();
                low->replace_desired({ delayed });
            }
        }
    };
    connect(
        low, &rasterflow::qt::image_consumer::images_changed, this, observe
    );
    connect(
        high, &rasterflow::qt::image_consumer::images_changed, this, observe
    );
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(
        !low->image_for(delayed).isNull() && !high->image_for(urgent).isNull(),
        5000
    );
    QVERIFY(stable && refreshed);
    QCOMPARE(
        maximum, 3U
    ); // urgent preparation, inspection and raster admissions
    QVERIFY(entries(service).empty());
#ifndef NDEBUG
    const auto trace = service.finish_debug_recording();
    QVERIFY(rasterflow::diagnostics::replay(trace).matched);
    bool counted_raster_frontier = false;
    for (const auto& event : trace.events)
        for (const auto& current : event.output.obligations)
            if (current.owner == initial.owner) {
                QCOMPARE(current.ticket, initial.ticket);
                if (current.frontier == job_operation::rasterize
                    && current.required_bypasses == 3)
                    counted_raster_frontier = true;
            }
    QVERIFY(counted_raster_frontier);
#endif
}

void image_service_tests::
    required_bypass_counts_reset_when_qt_intent_changes() {
    image_service service(this, { 1, 1000000, 1 });
    QObject owner;
    auto* low = service.create_consumer(&owner);
    auto* high = service.create_consumer(&owner);
    const auto source = service.register_source(
        source_bytes(), {}, rasterflow::preparation_intent::deferred
    );
    const auto other = service.register_source(
        source_bytes().replace("red", "blue"), {},
        rasterflow::preparation_intent::deferred
    );
    auto delayed = image(source);
    delayed.priority = -1;
    auto urgent = image(other);
    urgent.priority = 10;
    low->replace_desired({ delayed });
    high->replace_desired({ urgent });
    const auto original = entries(service).at(0);
    bool changed = false;
    bool reset = false;
    connect(high, &rasterflow::qt::image_consumer::images_changed, this, [&] {
        const auto current = entries(service);
        const auto found
            = std::ranges::find_if(current, [&](const auto& value) {
                  return value.owner == original.owner;
              });
        if (changed || found == current.end() || found->required_bypasses == 0)
            return;
        changed = true;
        delayed.source = other;
        delayed.physical_size = { 200, 200 };
        low->replace_desired({ delayed });
        const auto replaced = entries(service);
        const auto replacement
            = std::ranges::find_if(replaced, [&](const auto& value) {
                  return value.owner == original.owner;
              });
        reset = replacement != replaced.end()
            && replacement->ticket > original.ticket
            && replacement->required_bypasses == 0
            && replacement->speculative_interference == 0;
    });
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(
        changed && !low->image_for(delayed).isNull(), 5000
    );
    QVERIFY(reset);
    QVERIFY(entries(service).empty());
}

void image_service_tests::
    required_obligation_survives_cold_handoff_and_refresh() {
    image_service service(this, { 1, 1000000, 1 });
#ifndef NDEBUG
    service.start_debug_recording();
#endif
    const auto source = service.register_source(
        source_bytes(), {}, rasterflow::preparation_intent::deferred
    );
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto desired = image(source);
    consumer->replace_desired({ desired });
    const auto original = entries(service).at(0);
    QCOMPARE(original.target.operation, job_operation::rasterize);
    QCOMPARE(
        original.frontier, std::optional { job_operation::prepare_source }
    );
    for (int turn = 0; turn < 30; ++turn) {
        desired.priority = turn;
        desired.deadline_us = service.now_us() + turn;
        desired.expected_use_us = turn;
        consumer->replace_desired({ desired });
        QCOMPARE(entries(service).size(), 1U);
        QCOMPARE(entries(service)[0].ticket, original.ticket);
    }
    // Permit source/geometry bytes only. Pixels remain resource-blocked.
    service.set_limits(
        { 1, 1000000, static_cast<std::uint64_t>(source_bytes().size()) }
    );
    QTRY_VERIFY_WITH_TIMEOUT(source.is_inspected(desired.element_id), 5000);
    QCOMPARE(entries(service).size(), 1U);
    QCOMPARE(entries(service)[0].ticket, original.ticket);
    QCOMPARE(
        entries(service)[0].frontier, std::optional { job_operation::rasterize }
    );
    QVERIFY(consumer->image_for(desired).isNull());
    consumer->replace_desired({ desired });
    QCOMPARE(entries(service)[0].ticket, original.ticket);
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(desired).isNull(), 5000);
    QVERIFY(entries(service).empty());
    consumer->replace_desired({ desired });
    QVERIFY(entries(service).empty());
#ifndef NDEBUG
    const auto trace = service.finish_debug_recording();
    QVERIFY(rasterflow::diagnostics::replay(trace).matched);
    bool preparation = false;
    bool inspection = false;
    bool handoff = false;
    bool raster = false;
    for (const auto& event : trace.events) {
        for (const auto& obligation : event.output.obligations) {
            if (obligation.owner != original.owner)
                continue;
            QCOMPARE(obligation.ticket, original.ticket);
            preparation |= obligation.frontier == job_operation::prepare_source;
            inspection |= obligation.frontier == job_operation::inspect_element;
            handoff |= !obligation.frontier;
            raster |= obligation.frontier == job_operation::rasterize;
        }
    }
    QVERIFY(preparation && inspection && handoff && raster);
#endif
}

void image_service_tests::required_obligations_keep_shared_sizes_independent() {
    image_service service(this, { 1, 1000000, 1000000 });
    const auto source = service.register_source(
        source_bytes(), {}, rasterflow::preparation_intent::deferred
    );
    QObject small_owner;
    QObject large_owner;
    auto* first = service.create_consumer(&small_owner);
    auto* second = service.create_consumer(&large_owner);
    const auto small = image(source);
    const auto large = image(source, { 400, 400 });
    first->replace_desired({ small });
    QTRY_VERIFY_WITH_TIMEOUT(!first->image_for(small).isNull(), 5000);
    QVERIFY(entries(service).empty());
    service.set_limits({ 1, 1000000, 100000 });
    second->replace_desired({ large });
    const auto original = entries(service).at(0);
    first->replace_desired({ small });
    second->replace_desired({ large });
    QCOMPARE(entries(service).size(), 1U);
    QCOMPARE(entries(service)[0].ticket, original.ticket);
    QCOMPARE(
        entries(service)[0].target.physical_size,
        (rasterflow::pixel_size { 400, 400 })
    );
    QVERIFY(!first->image_for(small).isNull());
    QVERIFY(second->image_for(large).isNull());
    delete first;
    QCOMPARE(entries(service)[0].ticket, original.ticket);
    service.set_limits({ 1, 3000000, 3000000 });
    QTRY_VERIFY_WITH_TIMEOUT(!second->image_for(large).isNull(), 5000);
    QVERIFY(entries(service).empty());
}

void image_service_tests::
    required_obligations_retire_on_target_and_owner_changes() {
    image_service service(this, { 1, 1000000, 1 });
    const auto source = service.register_source(
        source_bytes(), {}, rasterflow::preparation_intent::deferred
    );
    const auto replacement = service.register_source(
        source_bytes().replace("red", "blue"), {},
        rasterflow::preparation_intent::deferred
    );
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto desired = image(source);
    consumer->replace_desired({ desired });
    auto previous = entries(service)[0].ticket;
    for (int change = 0; change < 4; ++change) {
        if (change == 0)
            desired.physical_size = { 200, 200 };
        if (change == 1)
            desired.viewport = { 0, 0, 10, 20 };
        if (change == 2)
            desired.element_id = QStringLiteral("other");
        if (change == 3)
            desired.source = replacement;
        consumer->replace_desired({ desired });
        QCOMPARE(entries(service).size(), 1U);
        QVERIFY(entries(service)[0].ticket > previous);
        previous = entries(service)[0].ticket;
    }
    desired.required = false;
    consumer->replace_desired({ desired });
    QVERIFY(entries(service).empty());
    desired.required = true;
    consumer->replace_desired({ desired });
    QVERIFY(entries(service)[0].ticket > previous);
    previous = entries(service)[0].ticket;
    consumer->replace_desired({});
    QVERIFY(entries(service).empty());
    consumer->replace_desired({ desired });
    QVERIFY(entries(service)[0].ticket > previous);
    delete consumer;
    QVERIFY(entries(service).empty());
}

void image_service_tests::
    required_metadata_obligations_do_not_manufacture_rasters() {
    for (const auto operation :
         { job_operation::prepare_source, job_operation::inspect_element,
           job_operation::enumerate_elements }) {
        image_service service(this, { 1, 1000000, 1 });
        const auto source = service.register_source(
            source_bytes(), {}, rasterflow::preparation_intent::deferred
        );
        QObject owner;
        auto* consumer = service.create_consumer(&owner);
        const metadata_request desired {
            source,
            operation == job_operation::inspect_element ? QStringLiteral("face")
                                                        : QString {},
            operation
        };
        consumer->replace_desired({}, { desired });
        const auto original = entries(service).at(0);
        QCOMPARE(original.target.operation, operation);
        QCOMPARE(original.target.physical_size, rasterflow::pixel_size {});
        consumer->replace_desired({}, { desired });
        QCOMPARE(entries(service)[0].ticket, original.ticket);
        service.set_limits({ 1, 1000000, 1000000 });
        QTRY_COMPARE_WITH_TIMEOUT(
            consumer->status_for(desired).state,
            rasterflow::qt::image_state::ready, 5000
        );
        QVERIFY(entries(service).empty());
        QCOMPARE(service.observations().scheduling.completed_jobs, 0U);
    }
}

void image_service_tests::
    required_obligations_retire_on_missing_and_failed_sources() {
    for (const bool broken : { false, true }) {
        image_service service(this, { 1, 1000000, 1 });
        const auto source = service.register_source(
            broken ? QByteArray("<svg") : source_bytes(), {},
            rasterflow::preparation_intent::deferred
        );
        QObject owner;
        auto* consumer = service.create_consumer(&owner);
        auto desired = image(source);
        if (!broken)
            desired.element_id = QStringLiteral("missing");
        consumer->replace_desired({ desired });
        QCOMPARE(entries(service).size(), 1U);
        service.set_limits({ 1, 1000000, 1000000 });
        QTRY_VERIFY_WITH_TIMEOUT(!consumer->is_pending_required(), 5000);
        QVERIFY(entries(service).empty());
        QCOMPARE(
            consumer->status_for(desired).state,
            broken ? rasterflow::qt::image_state::failed
                   : rasterflow::qt::image_state::missing
        );
        if (broken) {
            consumer->replace_desired({ desired }, {}, false);
            QVERIFY(entries(service).empty());
        }
    }
}

void image_service_tests::
    required_obligations_remain_bounded_during_turnover() {
    image_service service(this, { 1, 1, 1 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    for (int turn = 0; turn < 100; ++turn) {
        auto bytes = source_bytes();
        bytes.replace("red", QByteArray::number(turn));
        const auto source = service.register_source(
            bytes, {}, rasterflow::preparation_intent::deferred
        );
        const auto desired = image(source);
        consumer->replace_desired({ desired });
        QCOMPARE(entries(service).size(), 1U);
        consumer->replace_desired({});
        QVERIFY(entries(service).empty());
    }
    QCoreApplication::processEvents();
    // Reading metrics reclaims expired sources through the ordinary pump.
    QCOMPARE(service.observations().scheduling.source_records, 0U);
    QCOMPARE(service.observations().scheduling.resource_records, 0U);
    QCOMPARE(service.observations().scheduling.inspection_records, 0U);
    QCOMPARE(service.observations().scheduling.completed_jobs, 0U);
}
