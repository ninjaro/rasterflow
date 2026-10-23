#include "../benchmarks/svg_fidelity.hpp"
#include "include/image_service_tests.hpp"
#include "rasterflow/qt/image_service.hpp"

#include <QCoreApplication>
#include <QSignalSpy>
#include <QtTest>

#include <limits>
#include <memory>
#include <set>

namespace {
using namespace rasterflow;
using namespace rasterflow::qt;

QByteArray artwork(const char* color = "red") {
    return QByteArray(
               "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"20\" "
               "height=\"40\">"
               "<rect id=\"face\" width=\"20\" height=\"40\" fill=\""
           )
        + color
        + "\"/><rect id=\"other\" width=\"10\" height=\"20\" "
          "fill=\"blue\"/></svg>";
}

profile_plan plan() {
    return { { { QStringLiteral("face"), { 16, 32 } },
               { QStringLiteral("face"), { 64, 128 } },
               { QStringLiteral("other"), { 32, 64 } } },
             { {}, std::numeric_limits<std::int64_t>::max() } };
}

source_handle deferred(image_service& service, const char* color = "red") {
    return service.register_source(
        artwork(color), {}, preparation_intent::deferred
    );
}
}

void image_service_tests::profiles_are_explicit_and_bounded() {
    image_service service(this);
    QObject owner;
    const auto source = deferred(service);
    QCoreApplication::processEvents();
    QCOMPARE(service.observations().observed_operations, 0U);
    auto* profile = service.start_profile(source, plan(), &owner);
    QSignalSpy finished(profile, &source_profile::finished);
    QTRY_VERIFY_WITH_TIMEOUT(profile->result().settled, 5000);
    const auto result = profile->result();
    QCOMPARE(result.state, profile_state::complete);
    QCOMPARE(result.points.size(), 3U);
    QCOMPARE(result.unknown_worker_operations, 0U);
    QVERIFY(result.preparation.has_value());
    QVERIFY(!result.preparation_reused);
    QCOMPARE(service.observations().scheduling.completed_source_jobs, 1U);
    QCOMPARE(service.observations().scheduling.completed_jobs, 3U);
    QCOMPARE(service.observations().element_inspections, 2U);
    QCOMPARE(service.observations().catalog_id_visits, 0U);
    QCOMPARE(service.observations().scheduling.consumers, 0U);
    QTRY_COMPARE(finished.size(), 1);
    std::set<render_job_id> jobs;
    std::uint64_t charged {};
    const auto sum = [&](const auto& cost) {
        if (cost && jobs.insert(cost->latest.job.id).second) {
            const auto elapsed = elapsed_for(cost->latest).worker_elapsed_us;
            QVERIFY(elapsed.has_value());
            charged += static_cast<std::uint64_t>(*elapsed);
        }
    };
    sum(result.preparation);
    for (const auto& point : result.points) {
        QCOMPARE(point.state, profile_point_state::rendered);
        QVERIFY(point.raster.has_value());
        QVERIFY(point.inspection.has_value());
        QCOMPARE(
            point.actual_size.width(), point.raster->latest.job.size.width
        );
        QCOMPARE(
            point.actual_size.height(), point.raster->latest.job.size.height
        );
        QVERIFY(point.actual_size.width() > point.target.physical_size.width());
        sum(point.inspection);
        sum(point.raster);
    }
    auto* pixels = service.create_consumer(&owner);
    const image_request requested {
        source, QStringLiteral("face"), { 64, 128 }, true, 0, {}, {}
    };
    pixels->replace_desired({ requested });
    const auto image = pixels->image_for(requested);
    QVERIFY(!image.isNull());
    QSvgRenderer reference;
    QVERIFY(svg_fidelity::load_static(reference, artwork()));
    QCOMPARE(
        image,
        svg_fidelity::reference(reference, requested.element_id, image.size())
    );

    QCOMPARE(charged, result.charged_worker_us);
    QCOMPARE(result.shared_worker_us, 0U);
    QCOMPARE(
        result.points[0].inspection->latest.job.id,
        result.points[1].inspection->latest.job.id
    );
    QVERIFY(result.points[1].inspection_reused);
}

void image_service_tests::
    profiles_report_missing_elements_without_fabricating_costs() {
    image_service service(this);
    QObject owner;
    auto settings = plan();
    settings.targets[1].element_id = QStringLiteral("missing");
    auto* profile = service.start_profile(deferred(service), settings, &owner);
    QTRY_VERIFY_WITH_TIMEOUT(profile->result().settled, 5000);
    const auto result = profile->result();
    QCOMPARE(result.state, profile_state::complete);
    QCOMPARE(result.points[1].state, profile_point_state::missing);
    QVERIFY(!result.points[1].error.isEmpty());
    QVERIFY(result.points[1].inspection.has_value());
    QVERIFY(!result.points[1].raster.has_value());
    QVERIFY(result.points[1].actual_size.isEmpty());
    QCOMPARE(service.observations().scheduling.completed_jobs, 2U);
    QCOMPARE(service.observations().scheduling.failed_jobs, 0U);
}

void image_service_tests::
    profiles_reuse_current_pixels_without_worker_budget() {
    image_service service(this);
    QObject owner;
    const auto source = deferred(service);
    auto* consumer = service.create_consumer(&owner);
    const image_request requested {
        source, QStringLiteral("face"), { 100, 200 }, true, 0, {}, {}
    };
    consumer->replace_desired({ requested });
    QTRY_VERIFY_WITH_TIMEOUT(!consumer->image_for(requested).isNull(), 5000);
    const auto before = service.observations().observed_operations;
    auto settings = plan();
    settings.targets.resize(2);
    settings.limits = { 0, 0 };
    auto* profile = service.start_profile(source, settings, &owner);
    QTRY_VERIFY(profile->result().settled);
    const auto result = profile->result();
    QCOMPARE(result.state, profile_state::complete);
    QCOMPARE(result.charged_worker_us, 0U);
    QCOMPARE(service.observations().observed_operations, before);
    for (const auto& point : result.points) {
        QCOMPARE(point.state, profile_point_state::reused);
        QCOMPARE(point.actual_size, consumer->image_for(requested).size());
        QVERIFY(point.raster.has_value());
        QVERIFY(point.inspection_reused);
    }
}

void image_service_tests::
    profiles_stop_before_new_work_and_report_partial_cost() {
    image_service service(this);
    QObject owner;
    const auto source = deferred(service);
    auto settings = plan();
    settings.limits = { 0, {} };
    auto* no_time = service.start_profile(source, settings, &owner);
    QTRY_VERIFY(no_time->result().settled);
    QCOMPARE(
        no_time->result().state, profile_state::admission_window_exhausted
    );
    QCOMPARE(service.observations().observed_operations, 0U);
    QVERIFY(!source.is_ready());
    for (const auto& point : no_time->result().points)
        QCOMPARE(point.state, profile_point_state::unattempted);
    settings.limits
        = { {}, 1 }; // Smallest positive budget, not a latency assertion.
    auto* limited = service.start_profile(source, settings, &owner);
    QTRY_VERIFY_WITH_TIMEOUT(limited->result().settled, 5000);
    const auto result = limited->result();
    QCOMPARE(result.state, profile_state::worker_budget_exhausted);
    QVERIFY(result.charged_worker_us >= 1);
    QVERIFY(result.preparation.has_value());
    QCOMPARE(result.points.back().state, profile_point_state::unattempted);
    QCOMPARE(service.observations().scheduling.consumers, 0U);
}

void image_service_tests::profile_wall_window_expires_while_memory_blocked() {
    image_service service(this, { 1, 1000000, 1 });
    QObject owner;
    auto settings = plan();
    settings.limits = { 1000, {} };
    auto* profile = service.start_profile(deferred(service), settings, &owner);
    QTRY_VERIFY_WITH_TIMEOUT(profile->result().settled, 5000);
    QCOMPARE(
        profile->result().state, profile_state::admission_window_exhausted
    );
    QCOMPARE(profile->result().charged_worker_us, 0U);
    QCOMPARE(service.observations().scheduling.running_jobs, 0U);
    QCOMPARE(service.observations().observed_operations, 0U);
    service.set_limits({});
    QCoreApplication::processEvents();
    QCOMPARE(service.observations().observed_operations, 0U);
}

void image_service_tests::
    profiles_share_dependencies_and_survive_one_cancellation() {
    image_service service(this, { 1, 1000000, 1 });
    QObject owner;
    const auto source = deferred(service);
    auto settings = plan();
    settings.targets.resize(1);
    auto* first = service.start_profile(source, settings, &owner);
    auto* second = service.start_profile(source, settings, &owner);
    auto* required = service.create_consumer(&owner);
    image_request requested {
        source, QStringLiteral("face"), { 100, 200 }, true, 0, {}, {}
    };
    required->replace_desired({ requested });
    bool canceled = false;
    connect(first, &source_profile::progress_changed, &owner, [&] {
        if (!canceled && first->result().in_flight_operations != 0) {
            canceled = true;
            first->cancel();
        }
    });
    QCoreApplication::processEvents();
    service.set_limits({ 1, 1000000, 1000000 });
    QTRY_VERIFY_WITH_TIMEOUT(
        first->result().settled && second->result().settled, 5000
    );
    QVERIFY(canceled);
    QCOMPARE(first->result().state, profile_state::canceled);
    QCOMPARE(second->result().state, profile_state::complete);
    QVERIFY(!required->image_for(requested).isNull());
    QCOMPARE(service.observations().scheduling.completed_source_jobs, 1U);
    QCOMPARE(service.observations().scheduling.completed_jobs, 1U);
    QCOMPARE(service.observations().canceled_operations, 0U);
    QCOMPARE(
        second->result().shared_worker_us, second->result().charged_worker_us
    );
}

void image_service_tests::profile_work_remains_below_required_arrivals() {
    image_service service(this, { 1, 1000000, 1000000 });
    QObject owner;
    const auto background = deferred(service);
    auto* profile = service.start_profile(background, plan(), &owner);
    const auto source = deferred(service, "blue");
    auto* consumer = service.create_consumer(&owner);
    image_request requested {
        source, QStringLiteral("face"), { 32, 64 }, true, -100, {}, {}
    };
    bool required_first = false;
    connect(consumer, &image_consumer::images_changed, &owner, [&] {
        if (!consumer->image_for(requested).isNull() && !required_first) {
            required_first = true;
            QVERIFY(!background.is_ready());
        }
    });
    consumer->replace_desired({ requested });
    QTRY_VERIFY_WITH_TIMEOUT(profile->result().settled, 5000);
    QVERIFY(required_first);
    QCOMPARE(profile->result().state, profile_state::complete);
}

void image_service_tests::profiles_release_sources_and_reject_invalid_plans() {
    image_service service(this);
    QObject owner;
    auto source = deferred(service);
    auto invalid = plan();
    invalid.limits = {};
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument,
        static_cast<void>(service.start_profile(source, invalid, &owner))
    );
    invalid = plan();
    invalid.targets.push_back(invalid.targets[0]);
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument,
        static_cast<void>(service.start_profile(source, invalid, &owner))
    );
    image_service other(this);
    QVERIFY_THROWS_EXCEPTION(
        std::invalid_argument,
        static_cast<void>(other.start_profile(source, plan(), &owner))
    );
    QCOMPARE(service.observations().scheduling.consumers, 0U);
    auto* profile = service.start_profile(source, plan(), &owner);
    source = {};
    profile->cancel();
    QTRY_VERIFY(profile->result().settled);
    QCoreApplication::processEvents();
    QCOMPARE(service.observations().source_records, 0U);
    QCOMPARE(service.observations().scheduling.consumers, 0U);
    delete profile;
    QCOMPARE(owner.findChildren<source_profile*>().size(), 0);
}

void image_service_tests::
    profiling_service_destruction_reports_unknown_outstanding_cost() {
    auto service = std::make_unique<image_service>(this);
    QObject owner;
    auto* closed = service->start_profile(deferred(*service), plan(), &owner);
    closed->cancel();
    QTRY_VERIFY(closed->result().settled);
    const auto closed_elapsed = closed->result().elapsed_us;
    auto* profile = service->start_profile(deferred(*service), plan(), &owner);
    QSignalSpy finished(profile, &source_profile::finished);
    connect(profile, &source_profile::progress_changed, &owner, [&] {
        if (service && profile->result().in_flight_operations != 0)
            service.reset();
    });
    QTRY_VERIFY_WITH_TIMEOUT(!service, 5000);
    const auto result = profile->result();
    QCOMPARE(result.state, profile_state::service_retired);
    QVERIFY(result.settled);
    QCOMPARE(result.in_flight_operations, 0U);
    QVERIFY(result.unknown_worker_operations != 0);
    QTRY_COMPARE(finished.size(), 1);
    QCOMPARE(closed->result().elapsed_us, closed_elapsed);
    profile->cancel();
}

void image_service_tests::profile_observers_can_delete_the_profile() {
    image_service service(this);
    QObject owner;
    QPointer<source_profile> profile
        = service.start_profile(deferred(service), plan(), &owner);
    connect(profile, &source_profile::progress_changed, &owner, [&] {
        delete profile.data();
    });
    QTRY_VERIFY(profile.isNull());
    QTRY_COMPARE(service.observations().scheduling.running_jobs, 0U);
    QCOMPARE(service.observations().scheduling.consumers, 0U);
}
