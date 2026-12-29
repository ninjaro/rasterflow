#include "rasterflow/scheduler_trace.hpp"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using rasterflow::diagnostics::recording_scheduler;
using rasterflow::diagnostics::replay;
using rasterflow::diagnostics::trace_operation;

void check(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

rasterflow::image_demand request(std::string source) {
    return { { std::move(source), "face", {} },
             { 100, 100 },
             1.0,
             true,
             0,
             std::nullopt };
}

template <class Policy> void workload(Policy& policy) {
    const auto first = policy.create_consumer();
    const auto second = policy.create_consumer();
    auto required = request("svg");
    auto future = request("future");
    future.required = false;
    future.priority = 3;
    future.expected_use_us = 20000;
    required.deadline_us = 10000;
    policy.prepare_source("svg", 1000, 1);
    policy.replace_desired(first, { required, future }, 2);
    policy.replace_desired(second, { required }, 3);
    const auto parse = policy.dispatch(4).at(0);
    check(
        parse.operation == rasterflow::job_operation::prepare_source,
        "source preparation is recorded"
    );
    check(policy.complete(parse.id, true, 0, 5, 12), "parse completion");
    policy.replace_inspections(
        first,
        { { required.resource, rasterflow::job_operation::inspect_element, true,
            2 } },
        6
    );
    const auto inspection = policy.dispatch(7).at(0);
    check(
        inspection.operation == rasterflow::job_operation::inspect_element,
        "shared worker schedules metadata"
    );
    check(policy.complete(inspection.id, true, 0, 8, 17), "inspection ready");
    const auto raster = policy.dispatch(9).at(0);
    policy.replace_desired(first, { future }, 10);
    check(policy.canceled_jobs().empty(), "other consumer still needs job");
    policy.retire_consumer(second, 11);
    check(
        policy.canceled_jobs() == std::vector { raster.id },
        "last withdrawal requests cancellation"
    );
    check(!policy.complete(raster.id, true, 62500, 12, 80), "stale rejection");
    policy.set_limits({ 1, 100, 1000000 }, 13);
    check(policy.dispatch(14).empty(), "speculative residency is constrained");
    check(
        policy.constraint_for(future.resource)
            == rasterflow::admission_constraint::resident_budget,
        "constraint is recorded"
    );
    future.required = true;
    policy.replace_desired(first, { future }, 15, false);
    const auto current = policy.dispatch(16).at(0);
    check(policy.complete(current.id, false, 0, 17, 50) == false, "failure");
    policy.replace_desired(first, { future }, 18, false);
    check(policy.dispatch(19).empty(), "internal refresh preserves failure");
    policy.replace_desired(first, { future }, 20);
    const auto recovery = policy.dispatch(21).at(0);
    check(policy.complete(recovery.id, true, 62500, 22, 35), "retry recovery");
    policy.retire_consumer(first, 23);
    check(policy.take_evictions().size() == 1, "pressure eviction is recorded");
    policy.forget_source("svg");
    bool rejected = false;
    try {
        policy.replace_desired(first, {}, 24);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check(rejected, "original policy exception is preserved");
}

void disabled_recording_preserves_policy() {
    rasterflow::scheduler original({ 1, 62500, 1000000 });
    recording_scheduler decorated({ 1, 62500, 1000000 });
    workload(original);
    workload(decorated);
    check(
        original.observations() == decorated.observations(),
        "disabled diagnostics preserve state without retaining events"
    );
    bool rejected = false;
    try {
        static_cast<void>(decorated.finish_recording());
    } catch (const std::logic_error&) {
        rejected = true;
    }
    check(rejected, "disabled capture is not a fabricated successful trace");
}

void arrivals_export_lists_client_timeline() {
    using rasterflow::diagnostics::trace_event;
    rasterflow::diagnostics::scheduler_trace trace;
    trace.initial_limits.maximum_jobs = 2;
    trace.dropped_events = 1;
    trace.payload_bytes = 640;
    auto required = request("deck\tone");
    required.deadline_us = 900;
    auto future = request("deck\tone");
    future.required = false;
    future.expected_use_us = 700;
    trace_event create { 1, { trace_operation::create_consumer }, {} };
    create.output.consumer = 4;
    trace_event desire { 2, { trace_operation::replace_desired }, {} };
    desire.input.consumer = 4;
    desire.input.now_us = 50;
    desire.input.images = { required, future };
    desire.output.state.running_jobs = 0;
    trace_event dispatch { 3, { trace_operation::dispatch }, {} };
    dispatch.input.now_us = 60;
    dispatch.output.jobs = {
        { 7,
          required.resource,
          { 100, 100 },
          50,
          40000,
          rasterflow::job_operation::rasterize },
        { 8,
          future.resource,
          { 100, 100 },
          55,
          0,
          rasterflow::job_operation::prepare_source },
    };
    dispatch.output.state.running_jobs = 2;
    dispatch.output.state.in_flight_bytes = 40000;
    trace_event done { 4, { trace_operation::complete }, {} };
    done.input.job = 7;
    done.input.now_us = 90;
    done.input.elapsed_us = 25;
    done.input.bytes = 40000;
    done.input.success = true;
    done.output.accepted = true;
    done.output.state.resident_bytes = 40000;
    done.output.error = "late\nnote";
    trace_event prepare { 5, { trace_operation::prepare_source }, {} };
    prepare.input.source_id = "deck\tone";
    prepare.input.now_us = 95;
    prepare.input.bytes = 2048;
    trace.events = { create, desire, dispatch, done, prepare };
    std::ostringstream text;
    rasterflow::diagnostics::write_arrivals(trace, text);
    std::istringstream lines(text.str());
    std::vector<std::string> rows;
    for (std::string line; std::getline(lines, line);)
        rows.push_back(line);
    check(rows.size() == 7, "one header pair plus one row per event");
    check(
        rows[0]
            == "# rasterflow scheduler arrivals v1 events=5 dropped=1 "
               "payload_bytes=640 maximum_jobs=2",
        "capture completeness is stated before any row"
    );
    check(
        std::ranges::count(rows[1], '\t') == 21
            && std::ranges::count(rows[3], '\t') == 21
            && std::ranges::count(rows[5], '\t') == 21,
        "every row has the header's columns"
    );
    check(
        rows[2].starts_with("1\tcreate_consumer\t0\t4\t"),
        "created consumer handle comes from the recorded result"
    );
    check(
        rows[3]
            == "2\treplace_desired\t50\t4\t\t2\t1\t0\t900\t700"
               "\t\t\t\t\t\t\t0\t0\t0\t0\t0\t",
        "demand shape and earliest needed-time hints"
    );
    check(
        rows[4].find("\t7:raster:50,8:source:55\t") != std::string::npos,
        "dispatched jobs keep id, work and queue time"
    );
    check(
        rows[5]
            == "4\tcomplete\t90\t0\t\t0\t0\t0\t\t\t\t7\t25\t40000"
               "\t1\t1\t0\t0\t0\t40000\t0\tlate note",
        "measured completion and text-safe error"
    );
    check(
        rows[6]
            == "5\tprepare_source\t95\t0\tdeck one\t0\t0\t0"
               "\t\t\t\t\t\t2048\t\t\t0\t0\t0\t0\t0\t",
        "source registration keeps its working bytes and a text-safe id"
    );
}

#ifndef NDEBUG
void complete_recording_replays() {
    recording_scheduler policy({ 1, 62500, 1000000 });
    policy.start_recording();
    workload(policy);
    const auto trace = policy.finish_recording();
    const auto result = replay(trace);
    check(
        result.matched && result.checked_events == trace.events.size(),
        "complete mixed workload reproduces every policy decision"
    );
    for (const auto operation :
         { trace_operation::create_consumer, trace_operation::prepare_source,
           trace_operation::forget_source, trace_operation::replace_desired,
           trace_operation::replace_inspections,
           trace_operation::retire_consumer, trace_operation::dispatch,
           trace_operation::complete, trace_operation::take_evictions,
           trace_operation::set_limits, trace_operation::constraint })
        check(
            std::ranges::any_of(
                trace.events,
                [operation](const auto& event) {
                    return event.input.operation == operation;
                }
            ),
            "all scheduler operation families are captured"
        );
    check(
        !trace.events.back().output.error.empty(),
        "rejected input is captured without replacing the original exception"
    );
    auto changed = trace;
    changed.events.front().output.consumer += 1;
    const auto mismatch = replay(changed);
    check(
        !mismatch.matched && mismatch.mismatch_sequence == 1,
        "changed output is a precise replay failure"
    );
    changed = trace;
    changed.events.erase(changed.events.begin());
    check(!replay(changed).matched, "missing prefix cannot replay as complete");
}

void limits_are_enforced_without_changing_work() {
    for (const auto limits :
         { rasterflow::diagnostics::trace_limits { 2, 100000 },
           rasterflow::diagnostics::trace_limits {
               100, 2 * sizeof(rasterflow::diagnostics::trace_event) } }) {
        recording_scheduler policy({ 1, 62500, 1000000 });
        policy.start_recording(limits);
        workload(policy);
        const auto trace = policy.finish_recording();
        check(
            trace.events.size() <= limits.maximum_events
                && trace.payload_bytes <= limits.maximum_payload_bytes,
            "event and payload limits bound retained history"
        );
        check(trace.dropped_events > 0, "overflow counts discarded events");
        check(!replay(trace).matched, "truncation cannot pass replay");
    }
    recording_scheduler policy;
    policy.start_recording(
        { 10, sizeof(rasterflow::diagnostics::trace_event) }
    );
    const auto consumer = policy.create_consumer();
    auto large = request(std::string(100000, 'x'));
    policy.replace_desired(consumer, { large }, 1);
    check(
        policy.dispatch(2).size() == 1, "oversized recording never rejects work"
    );
    const auto trace = policy.finish_recording();
    check(trace.dropped_events == 2, "large input/output are visibly dropped");
    check(
        trace.events.size() == 1, "oversized events are not copied into history"
    );
}

void capture_requires_full_initialization() {
    recording_scheduler policy;
    bool rejected = false;
    try {
        policy.start_recording({ 0, 1000 });
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check(rejected, "invalid trace capacity rejected");
    static_cast<void>(policy.create_consumer());
    rejected = false;
    try {
        policy.start_recording();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    check(rejected, "mid-session capture cannot omit prior initialization");
    recording_scheduler fresh;
    fresh.start_recording();
    check(
        replay(fresh.finish_recording()).matched, "empty fresh trace is valid"
    );
    rejected = false;
    try {
        fresh.start_recording();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    check(rejected, "capture restart cannot discard previous initialization");
}
#else
void release_rejects_capture() {
    recording_scheduler policy;
    bool rejected = false;
    try {
        policy.start_recording();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    check(rejected, "Release cannot enable event tracing");
    static_cast<void>(policy.create_consumer());
    rejected = false;
    try {
        policy.start_recording();
    } catch (const std::logic_error& error) {
        rejected = std::string(error.what()).find("fresh") != std::string::npos;
    }
    check(rejected, "Release preserves the same fresh-instance precondition");
    rejected = false;
    try {
        static_cast<void>(policy.finish_recording());
    } catch (const std::logic_error& error) {
        rejected
            = std::string(error.what()).find("no active") != std::string::npos;
    }
    check(rejected, "Release validates active capture on the instance");
}
#endif
}

int scheduler_trace_test_groups() {
    disabled_recording_preserves_policy();
    arrivals_export_lists_client_timeline();
#ifndef NDEBUG
    complete_recording_replays();
    limits_are_enforced_without_changing_work();
    capture_requires_full_initialization();
    return 5;
#else
    release_rejects_capture();
    return 3;
#endif
}
