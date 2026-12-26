#include "include/image_service_tests.hpp"
#include "rasterflow/qt/image_service.hpp"

#include <QChildEvent>
#include <QCoreApplication>
#include <QtTest>

#include <functional>
#include <memory>

namespace {
using namespace rasterflow;
using namespace rasterflow::qt;

QByteArray drawing(const char* color = "red") {
    return QByteArray(
               "<svg xmlns=\"http://www.w3.org/2000/svg\" "
               "viewBox=\"0 0 20 40\"><rect id=\"face\" "
               "width=\"20\" height=\"40\" fill=\""
           )
        + color + "\"/></svg>";
}

image_request desired(image_service& service, const char* color = "red") {
    return { service.register_source(
                 drawing(color), {}, preparation_intent::deferred
             ),
             QStringLiteral("face"),
             { 40, 80 },
             true,
             0,
             {},
             {} };
}

// Observe admitted jobs before QFutureWatcher handles their owner-thread
// callouts, even if the physical worker has already finished. No sleeps, fake
// rendering, executor hooks or assumptions about tiny-SVG execution speed.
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

void image_service_tests::remaining_work_preserves_dependency_order() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto request = desired(service);
    QCOMPARE(
        consumer->remaining_for(request).raster.state, work_state::not_needed
    );
    consumer->replace_desired({ request });
    const auto before = service.observations();
    for (int repetition = 0; repetition < 10; ++repetition) {
        const auto work = consumer->remaining_for(request);
        QVERIFY(work.revision.has_value());
        QCOMPARE(work.preparation.state, work_state::pending);
        QCOMPARE(work.inspection.wait, work_wait::source_preparation);
        QCOMPARE(work.raster.wait, work_wait::source_preparation);
        QCOMPARE(work.preparation.context_loading, work_state::unknown);
        QCOMPARE(work.raster.context_loading, work_state::unknown);
        QVERIFY(!work.raster.actual_size);
        QVERIFY(!work.raster.observation);
    }
    QCOMPARE(service.observations().scheduling, before.scheduling);
    QCOMPARE(service.observations().observed_operations, 0U);
    QVERIFY(!request.source.is_ready());
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(request).isNull(), 5000);
    QCOMPARE(service.observations().catalog_id_visits, 0U);
    const auto warm = desired(service, "blue");
    auto* readiness = service.create_consumer(&owner);
    readiness->replace_desired(
        {}, { { warm.source, {}, job_operation::prepare_source } }
    );
    QTRY_VERIFY_WITH_TIMEOUT(warm.source.is_ready(), 5000);
    consumer->replace_desired({ warm });
    const auto work = consumer->remaining_for(warm);
    QCOMPARE(work.preparation.state, work_state::complete);
    QCOMPARE(work.inspection.state, work_state::pending);
    QCOMPARE(work.inspection.context_loading, work_state::unknown);
    QCOMPARE(work.raster.wait, work_wait::element_inspection);
}

void image_service_tests::
    remaining_work_cache_observations_match_actual_geometry() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto request = desired(service);
    consumer->replace_desired({ request });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(request).isNull(), 5000);
    const auto before = service.observations();
    const auto work = consumer->remaining_for(request);
    QCOMPARE(work.status.state, image_state::ready);
    QCOMPARE(work.preparation.state, work_state::complete);
    QCOMPARE(work.inspection.state, work_state::complete);
    QCOMPARE(work.raster.state, work_state::satisfied_from_cache);
    QCOMPARE(work.raster.context_loading, work_state::not_needed);
    QCOMPARE(work.raster.wait, work_wait::not_needed);
    QVERIFY(!work.raster.in_flight);
    QVERIFY(work.raster.observation.has_value());
    const auto& observed = work.raster.observation->observed;
    QCOMPARE(observed.job.resource, request.resource());
    QCOMPARE(work.raster.actual_size.value(), observed.job.size);
    QVERIFY(satisfies(observed.job.size, work.requested_size));
    QCOMPARE(observed.outcome, operation_outcome::accepted);
    QVERIFY(observed.context != renderer_context::not_observed);
    QVERIFY(elapsed_for(observed).worker_elapsed_us.has_value());
    QCOMPARE(service.observations().scheduling, before.scheduling);
    QCOMPARE(
        service.observations().observed_operations, before.observed_operations
    );
    const auto next = desired(service, "blue");
    auto larger = next;
    larger.physical_size *= 4;
    auto* other = service.create_consumer(&owner);
    bool checked = false;
    const before_acknowledgement probe(service, [&] {
        const auto current = consumer->remaining_for(next);
        if (checked || !current.raster.in_flight)
            return;
        checked = true;
        other->replace_desired({ larger });
        const auto waiting = other->remaining_for(larger);
        QCOMPARE(waiting.raster.wait, work_wait::preceding_raster);
        QVERIFY(!waiting.raster.in_flight);
        QVERIFY(!waiting.raster.actual_size);
        QVERIFY(!waiting.raster.observation);
        QCOMPARE(
            consumer->remaining_for(next).raster.in_flight->id,
            current.raster.in_flight->id
        );
    });
    consumer->replace_desired({ next });
    QTRY_VERIFY_WITH_TIMEOUT(!other->image_for(larger).isNull(), 5000);
    QVERIFY(checked);
    const auto shared = consumer->remaining_for(next);
    QCOMPARE(shared.raster.state, work_state::satisfied_from_cache);
    QVERIFY(shared.raster.actual_size->height > next.physical_size.height());
    QCOMPARE(
        shared.raster.observation->observed.job.size,
        shared.raster.actual_size.value()
    );
}

void image_service_tests::
    remaining_work_reports_resource_and_worker_constraints() {
    image_service service(this, { 1, 1000000, 1 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto request = desired(service);
    consumer->replace_desired({ request });
    QCoreApplication::processEvents();
    auto work = consumer->remaining_for(request);
    QCOMPARE(work.preparation.state, work_state::blocked);
    QCOMPARE(work.preparation.wait, work_wait::resource_capacity);
    QCOMPARE(
        work.preparation.constraint, admission_constraint::in_flight_budget
    );
    QCOMPARE(work.inspection.wait, work_wait::source_preparation);
    auto* blocker = service.create_consumer(&owner);
    auto urgent = desired(service, "blue");
    urgent.priority = 100;
    blocker->replace_desired({ urgent });
    bool capacity_checked = false;
    const before_acknowledgement probe(service, [&] {
        if (capacity_checked
            || !blocker->remaining_for(urgent).preparation.in_flight)
            return;
        const auto waiting = consumer->remaining_for(request);
        QCOMPARE(waiting.preparation.wait, work_wait::worker_capacity);
        QCOMPARE(waiting.preparation.constraint, admission_constraint::none);
        capacity_checked = true;
    });
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(request).isNull(), 5000);
    QVERIFY(capacity_checked);
    auto larger = request;
    larger.physical_size = { 200, 400 };
    service.set_limits({ 1, 1000000, 1 });
    consumer->replace_desired({ larger });
    QCoreApplication::processEvents();
    work = consumer->remaining_for(larger);
    QCOMPARE(work.preparation.state, work_state::complete);
    QCOMPARE(work.inspection.state, work_state::complete);
    QCOMPARE(work.raster.wait, work_wait::resource_capacity);
    QCOMPARE(work.raster.context_loading, work_state::unknown);
    QVERIFY(!work.raster.actual_size);
    QVERIFY(!work.raster.observation);
    larger.required = false;
    service.set_limits({ 1, 0, 1000000 });
    consumer->replace_desired({ larger });
    QCoreApplication::processEvents();
    work = consumer->remaining_for(larger);
    QCOMPARE(work.raster.wait, work_wait::resource_capacity);
    QCOMPARE(work.raster.constraint, admission_constraint::resident_budget);
}

void image_service_tests::remaining_work_tracks_shared_owners_and_revisions() {
    image_service service(this, { 1, 1000000, 1 });
    QObject owner;
    auto* first = service.create_consumer(&owner);
    auto* survivor = service.create_consumer(&owner);
    auto request = desired(service);
    first->replace_desired({ request });
    survivor->replace_desired({ request });
    const auto original = first->remaining_for(request);
    ++request.priority;
    first->replace_desired({ request });
    QVERIFY(first->remaining_for(request).revision > original.revision);
    first->replace_desired({});
    const auto retired = first->remaining_for(request);
    QVERIFY(!retired.revision);
    QCOMPARE(retired.status.state, image_state::withdrawn);
    QCOMPARE(retired.preparation.state, work_state::not_needed);
    QVERIFY(survivor->remaining_for(request).revision.has_value());
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(!survivor->image_for(request).isNull(), 5000);
    QVERIFY(!first->remaining_for(request).raster.observation);
    QCOMPARE(
        survivor->remaining_for(request).raster.state,
        work_state::satisfied_from_cache
    );
    QCOMPARE(original.preparation.state, work_state::pending);
}

void image_service_tests::remaining_work_rejects_canceled_admissions() {
    image_service service(this, { 1, 1000000, 1000000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto request = desired(service);
    consumer->replace_desired({ request });
    bool checked = false;
    const before_acknowledgement probe(service, [&] {
        const auto before = consumer->remaining_for(request);
        if (checked || !before.preparation.in_flight)
            return;
        checked = true;
        QCOMPARE(before.preparation.state, work_state::in_flight);
        QCOMPARE(before.preparation.context_loading, work_state::unknown);
        consumer->replace_desired({});
        consumer->replace_desired({ request });
        const auto returning = consumer->remaining_for(request);
        QCOMPARE(returning.preparation.state, work_state::blocked);
        QCOMPARE(
            returning.preparation.wait, work_wait::cancellation_acknowledgement
        );
        QVERIFY(!returning.preparation.in_flight);
    });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(request).isNull(), 5000);
    QVERIFY(checked);
}

void image_service_tests::
    remaining_work_preserves_source_and_viewport_identity() {
    image_service service(this, { 1, 1000000, 1 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    const auto old = desired(service);
    consumer->replace_desired({ old });
    auto next = desired(service, "blue");
    consumer->replace_desired({ next });
    QCOMPARE(consumer->remaining_for(old).status.state, image_state::withdrawn);
    QCOMPARE(consumer->remaining_for(next).resource, next.resource());
    next.viewport = { 0, 0, 10, 20 };
    consumer->replace_desired({ next });
    auto stale = next;
    stale.viewport = {};
    QCOMPARE(
        consumer->remaining_for(stale).status.state, image_state::withdrawn
    );
    QVERIFY(!consumer->remaining_for(stale).preparation.observation);
}

void image_service_tests::remaining_work_reports_missing_and_failed_stages() {
    image_service service(this);
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto missing = desired(service);
    missing.element_id = QStringLiteral("missing");
    consumer->replace_desired({ missing });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(missing).state, image_state::missing, 5000
    );
    auto work = consumer->remaining_for(missing);
    QCOMPARE(work.inspection.state, work_state::complete);
    QCOMPARE(work.raster.state, work_state::unavailable);
    QCOMPARE(work.raster.context_loading, work_state::not_needed);
    QVERIFY(!work.raster.observation);
    auto broken = missing;
    broken.source = service.register_source(
        QByteArray("<svg broken"), {}, preparation_intent::deferred
    );
    consumer->replace_desired({ broken });
    QTRY_COMPARE_WITH_TIMEOUT(
        consumer->status_for(broken).state, image_state::failed, 5000
    );
    work = consumer->remaining_for(broken);
    QCOMPARE(work.preparation.state, work_state::failed);
    QCOMPARE(work.inspection.state, work_state::unavailable);
    QCOMPARE(work.raster.state, work_state::unavailable);
    QVERIFY(!work.preparation.observation);
}

void image_service_tests::remaining_work_is_conditional_and_size_scoped() {
    image_service service(this, { 1, 1000000, 1000000 });
    QObject owner;
    auto* consumer = service.create_consumer(&owner);
    auto request = desired(service);
    request.required = false;
    consumer->replace_desired({ request });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(request).isNull(), 5000);
    const auto ready_snapshot = consumer->remaining_for(request);
    const auto original = ready_snapshot.raster.observation;
    QVERIFY(original.has_value());
    service.set_limits({ 1, 0, 1 });
    QCoreApplication::processEvents();
    QVERIFY(consumer->image_for(request).isNull());
    const auto queued = consumer->remaining_for(request);
    QCOMPARE(queued.revision, ready_snapshot.revision);
    QCOMPARE(ready_snapshot.raster.state, work_state::satisfied_from_cache);
    QCOMPARE(queued.raster.wait, work_wait::resource_capacity);
    QVERIFY(!queued.raster.actual_size);
    QVERIFY(!queued.raster.observation);
    bool checked = false;
    const before_acknowledgement probe(service, [&] {
        const auto work = consumer->remaining_for(request);
        if (checked || !work.raster.in_flight)
            return;
        checked = true;
        QCOMPARE(work.raster.context_loading, work_state::unknown);
        QVERIFY(work.raster.observation.has_value());
        QCOMPARE(
            work.raster.observation->observed.job.id, original->observed.job.id
        );
        QCOMPARE(
            work.raster.actual_size, std::optional(original->observed.job.size)
        );
    });
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(
        checked && !consumer->image_for(request).isNull(), 5000
    );
    auto larger = request;
    larger.physical_size *= 4;
    service.set_limits({ 1, 1000000, 1 });
    consumer->replace_desired({ larger });
    QVERIFY(!consumer->remaining_for(larger).raster.observation);
}

void image_service_tests::remaining_work_handles_service_retirement() {
    auto service = std::make_unique<image_service>(this);
    QObject owner;
    auto* consumer = service->create_consumer(&owner);
    const auto request = desired(*service);
    consumer->replace_desired({ request });
    const auto snapshot = consumer->remaining_for(request);
    service.reset();
    const auto retired = consumer->remaining_for(request);
    QCOMPARE(retired.status.state, image_state::withdrawn);
    QVERIFY(!retired.revision);
    QCOMPARE(retired.raster.state, work_state::not_needed);
    QVERIFY(!retired.status.reason.isEmpty());
    QVERIFY(snapshot.revision.has_value());
}

void image_service_tests::
    progress_follows_owner_acknowledgement_and_retirement() {
    auto service = std::make_unique<image_service>(this);
    QCOMPARE(service->progress().expectation, progress_expectation::idle);
    QObject owner;
    auto* consumer = service->create_consumer(&owner);
    QCOMPARE(service->progress().expectation, progress_expectation::idle);
    std::vector<progress_evidence> delivered;
    const before_acknowledgement probe(*service, [&] {
        if (service)
            delivered.push_back(service->progress());
    });
    const auto request = desired(*service);
    consumer->replace_desired({ request });
    progress_tracker tracker;
    QVERIFY(tracker.observe(service->progress()).began);
    QCOMPARE(service->progress().expectation, progress_expectation::owner);
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(request).isNull(), 5000);
    QVERIFY(!delivered.empty());
    for (const auto& evidence : delivered) {
        // A finished worker is unacknowledged until the owner thread runs.
        QCOMPARE(evidence.expectation, progress_expectation::executor);
        QVERIFY(evidence.oldest_running_job.has_value());
    }
    const auto settled = service->progress();
    QCOMPARE(settled.expectation, progress_expectation::idle);
    QCOMPARE(settled.acknowledged_jobs, settled.admitted_jobs);
    QVERIFY(settled.admitted_jobs >= 2);
    const auto step = tracker.observe(settled);
    QVERIFY(step.advanced && step.ended && !step.expected);

    // Host exit with admitted work: the service cancels and joins its own
    // workers. The host retires its adapter first; nothing is published after.
    consumer->replace_desired({ desired(*service, "blue") });
    QCoreApplication::sendPostedEvents(service.get(), QEvent::MetaCall);
    const auto exiting = service->progress();
    QCOMPARE(exiting.expectation, progress_expectation::executor);
    QVERIFY(exiting.running_jobs > 0);
    QVERIFY(tracker.observe(exiting).began);
    tracker.reset();
    service.reset();
    QCOMPARE(consumer->status_for(request).state, image_state::withdrawn);
}
