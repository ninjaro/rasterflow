#include "rasterflow/detail/obligations.hpp"
#include "rasterflow/scheduler_trace.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>

namespace {
using access = rasterflow::detail::scheduler_access;
using rasterflow::job_operation;

void check(bool condition, const char* reason) {
    if (!condition)
        throw std::runtime_error(reason);
}

rasterflow::image_demand image(std::string source = "source", int side = 100) {
    return { { std::move(source), "face", {} },
             { side, side },
             1.0,
             true,
             0,
             std::nullopt };
}

std::uint64_t ticket(const rasterflow::scheduler& policy) {
    const auto entries = access::obligations(policy);
    check(entries.size() == 1, "exactly one required obligation");
    return entries[0].ticket;
}

void refresh_preserves_identity_without_affecting_priority() {
    rasterflow::scheduler policy;
    const auto owner = policy.create_consumer();
    auto desired = image();
    policy.replace_desired(owner, { desired }, 1);
    const auto original = ticket(policy);
    for (int turn = 0; turn < 100; ++turn) {
        desired.priority = turn;
        desired.deadline_us = 500 - turn;
        desired.expected_use_us = turn;
        policy.replace_desired(owner, { desired, desired }, 2 + turn);
        check(
            ticket(policy) == original, "hints/duplicate refresh reset ticket"
        );
    }
    const auto job = policy.dispatch(103).at(0);
    check(ticket(policy) == original, "dispatch retired required intent");
    check(
        policy.complete(job.id, true, job.reserved_bytes, 104, 1),
        "image accepted"
    );
    check(
        access::obligations(policy).empty(), "successful target retires ticket"
    );
    policy.replace_desired(owner, { desired }, 105);
    check(
        access::obligations(policy).empty(),
        "cache hit manufactures no obligation"
    );
    desired.physical_size = { 115, 115 };
    policy.replace_desired(owner, { desired }, 106);
    check(
        access::obligations(policy).empty(),
        "already usable pixels have no unsatisfied ticket during headroom "
        "maintenance"
    );
    const auto maintenance = policy.dispatch(107).at(0);
    check(
        maintenance.size.width > job.size.width
            && access::obligations(policy).empty(),
        "existing headroom maintenance still dispatches without a ticket"
    );
    check(
        policy.complete(
            maintenance.id, true, maintenance.reserved_bytes, 108, 1
        ),
        "maintenance behavior preserved"
    );
}

void cold_images_and_registration_have_independent_owners() {
    rasterflow::scheduler policy;
    policy.prepare_source("source", 100, 1);
    const auto registration = access::obligations(policy).at(0);
    check(registration.owner == 0, "registration has explicit internal owner");
    const auto owner = policy.create_consumer();
    policy.replace_desired(owner, { image() }, 2);
    auto entries = access::obligations(policy);
    check(
        entries.size() == 2,
        "registration and image have independent obligations"
    );
    const auto image_ticket = entries.at(1).ticket;
    check(
        entries.at(1).frontier == job_operation::prepare_source,
        "cold image depends on preparation"
    );
    const auto prep = policy.dispatch(3).at(0);
    const auto before_forget = access::obligations(policy);
    policy.forget_source("source");
    check(
        access::obligations(policy) == before_forget,
        "forgetting a running source preserves existing no-op semantics"
    );
    check(policy.complete(prep.id, true, 0, 4, 1), "preparation accepted");
    entries = access::obligations(policy);
    check(
        entries.size() == 1 && entries[0].ticket == image_ticket
            && entries[0].frontier == job_operation::rasterize,
        "image survives readiness completion without new ticket"
    );
    policy.retire_consumer(owner, 5);
    policy.forget_source("source");
    check(
        access::obligations(policy).empty(),
        "registration and consumer reclaimed"
    );
}

void logical_intent_survives_metadata_handoff() {
    rasterflow::scheduler policy;
    policy.prepare_source(
        "source", 100, 1, rasterflow::preparation_intent::deferred
    );
    const auto owner = policy.create_consumer();
    const auto desired = image();
    access::intent intent { { desired.resource, job_operation::rasterize,
                              desired.physical_size },
                            job_operation::inspect_element };
    access::replace_obligations(policy, owner, { intent });
    const auto original = ticket(policy);
    policy.replace_inspections(
        owner, { { desired.resource, job_operation::inspect_element } }, 2
    );
    const auto prep = policy.dispatch(3).at(0);
    check(policy.complete(prep.id, true, 0, 4, 1), "prepare logical image");
    check(
        ticket(policy) == original
            && access::obligations(policy)[0].frontier
                == job_operation::inspect_element,
        "preparation transfers to inspection"
    );
    const auto inspect = policy.dispatch(5).at(0);
    check(policy.complete(inspect.id, true, 0, 6, 1), "inspect logical image");
    check(
        ticket(policy) == original && !access::obligations(policy)[0].frontier,
        "metadata handoff retains intent without manufacturing more inspection"
    );
    intent.dependency = job_operation::rasterize;
    access::replace_obligations(policy, owner, { intent });
    policy.replace_desired(owner, { desired }, 7);
    policy.replace_inspections(owner, {}, 8);
    check(
        ticket(policy) == original,
        "normalized raster replacement keeps image ticket"
    );
    const auto raster = policy.dispatch(9).at(0);
    check(
        raster.operation == job_operation::rasterize,
        "only missing raster dispatched"
    );
    check(
        policy.complete(raster.id, true, raster.reserved_bytes, 10, 1),
        "logical image accepted"
    );
    check(
        access::obligations(policy).empty(),
        "logical target completion reclaimed"
    );
}

void smaller_shared_completion_cannot_retire_larger_owner() {
    rasterflow::scheduler policy({ 1, 1000000, 1000000 });
    const auto small_owner = policy.create_consumer();
    const auto large_owner = policy.create_consumer();
    policy.replace_desired(small_owner, { image() }, 1);
    const auto small = policy.dispatch(2).at(0);
    policy.replace_desired(large_owner, { image("source", 200) }, 3);
    const auto before = access::obligations(policy);
    check(
        before.size() == 2 && before[0].ticket != before[1].ticket,
        "coalescing does not merge owners"
    );
    const auto large_ticket = before[1].ticket;
    check(
        policy.complete(small.id, true, small.reserved_bytes, 4, 1),
        "small completion accepted"
    );
    check(
        ticket(policy) == large_ticket,
        "small delivery retired large obligation"
    );
    policy.retire_consumer(small_owner, 5);
    check(
        ticket(policy) == large_ticket,
        "retiring shared smaller owner is independent"
    );
    const auto large = policy.dispatch(6).at(0);
    check(
        policy.complete(large.id, true, large.reserved_bytes, 7, 1),
        "large completion accepted"
    );
    check(
        access::obligations(policy).empty(), "all delivered tickets reclaimed"
    );
}

void replacement_demotion_failure_and_cancellation_retire() {
    rasterflow::scheduler policy;
    const auto owner = policy.create_consumer();
    auto desired = image();
    policy.replace_desired(owner, { desired }, 1);
    auto previous = ticket(policy);
    for (int change = 0; change < 4; ++change) {
        if (change == 0)
            desired.physical_size = { 200, 200 };
        if (change == 1)
            desired.resource.element_id = "other";
        if (change == 2)
            desired.resource.render_options = "viewport";
        if (change == 3)
            desired.resource.source_id = "replacement";
        policy.replace_desired(owner, { desired }, 2 + change);
        check(
            ticket(policy) > previous, "changed target must have new identity"
        );
        previous = ticket(policy);
    }
    desired.required = false;
    policy.replace_desired(owner, { desired }, 6);
    check(access::obligations(policy).empty(), "speculation has no ticket");
    desired.required = true;
    policy.replace_desired(owner, { desired }, 7);
    check(ticket(policy) > previous, "promotion starts new obligation");
    const auto job = policy.dispatch(8).at(0);
    policy.replace_desired(owner, {}, 9);
    check(
        access::obligations(policy).empty(),
        "withdrawal retires before worker acknowledgement"
    );
    policy.replace_desired(owner, { desired }, 10);
    previous = ticket(policy);
    check(
        !policy.complete(job.id, true, job.reserved_bytes, 11, 1),
        "stale completion rejected"
    );
    check(
        ticket(policy) == previous,
        "stale completion retired returning obligation"
    );
    const auto failed = policy.dispatch(12).at(0);
    check(
        !policy.complete(failed.id, false, 0, 13, 1), "terminal raster failure"
    );
    check(
        access::obligations(policy).empty(), "terminal failure retires ticket"
    );
    policy.replace_desired(owner, { desired }, 14, false);
    check(
        access::obligations(policy).empty(),
        "failed automatic refresh cannot revive ticket"
    );
    policy.replace_desired(owner, { desired }, 15);
    check(ticket(policy) > previous, "explicit retry begins new obligation");
    policy.retire_consumer(owner, 16);
    check(
        access::obligations(policy).empty(),
        "consumer destruction reclaims tickets"
    );
}

void metadata_roots_failure_and_bounded_turnover() {
    rasterflow::scheduler policy({ 1, 1000000, 1 });
    const auto owner = policy.create_consumer();
    for (int turn = 0; turn < 150; ++turn) {
        const auto source = "source-" + std::to_string(turn);
        policy.prepare_source(
            source, 2, turn * 10 + 1, rasterflow::preparation_intent::deferred
        );
        check(
            access::obligations(policy).empty(),
            "deferred registration creates no ticket"
        );
        policy.replace_inspections(
            owner, { { { source, {}, {} }, job_operation::prepare_source } },
            turn * 10 + 2
        );
        const auto before = ticket(policy);
        check(
            policy.dispatch(turn * 10 + 3).empty(), "resource pressure retained"
        );
        check(
            ticket(policy) == before,
            "admission block cannot retire or age ticket"
        );
        policy.replace_inspections(owner, {}, turn * 10 + 4);
        policy.forget_source(source);
        check(
            access::obligations(policy).empty()
                && policy.observations().source_records == 0,
            "turnover retains no historical tickets or sources"
        );
    }
    policy.set_limits({ 1, 1000000, 1000000 }, 1600);
    policy.prepare_source(
        "geometry", 1, 1601, rasterflow::preparation_intent::deferred
    );
    policy.replace_inspections(
        owner,
        { { { "geometry", "face", {} }, job_operation::inspect_element } }, 1602
    );
    const auto original = ticket(policy);
    const auto prep = policy.dispatch(1603).at(0);
    check(
        policy.complete(prep.id, true, 0, 1604, 1),
        "metadata-only source prepared"
    );
    check(ticket(policy) == original, "inspection root survives preparation");
    const auto inspect = policy.dispatch(1605).at(0);
    check(
        !policy.complete(inspect.id, false, 0, 1606, 1),
        "terminal inspection failure"
    );
    check(
        access::obligations(policy).empty() && policy.dispatch(1607).empty(),
        "failure retires without manufacturing raster"
    );
    policy.prepare_source("broken", 1, 1608);
    policy.replace_desired(owner, { image("broken") }, 1609);
    const auto broken = policy.dispatch(1610).at(0);
    check(!policy.complete(broken.id, false, 0, 1611, 1), "source failure");
    check(
        access::obligations(policy).empty(),
        "failed source retires readiness and descendants"
    );
}

void canonical_order_and_invalid_replacement() {
    rasterflow::scheduler policy;
    const auto owner = policy.create_consumer();
    policy.replace_desired(owner, { image("z"), image("a"), image("a") }, 1);
    const auto entries = access::obligations(policy);
    check(
        entries.size() == 2 && entries[0].ticket < entries[1].ticket,
        "canonical target order deduplicates tickets"
    );
    auto bad = access::intent {
        { { {}, {}, {} }, job_operation::rasterize, { 100, 100 } }
    };
    bool rejected = false;
    try {
        access::replace_obligations(policy, owner, { bad });
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check(
        rejected && access::obligations(policy) == entries,
        "invalid internal replacement must be atomic"
    );
}

#ifndef NDEBUG
void recording_includes_ledger_without_unbounded_capture() {
    rasterflow::diagnostics::recording_scheduler policy;
    policy.start_recording();
    const auto owner = policy.create_consumer();
    const auto desired = image();
    access::replace_obligations(
        policy, owner,
        { { { desired.resource, job_operation::rasterize,
              desired.physical_size },
            job_operation::inspect_element } }
    );
    policy.prepare_source(
        "source", 1, 1, rasterflow::preparation_intent::deferred
    );
    policy.replace_inspections(
        owner, { { desired.resource, job_operation::inspect_element } }, 2
    );
    const auto prep = policy.dispatch(3).at(0);
    check(policy.complete(prep.id, true, 0, 4, 1), "recorded preparation");
    policy.retire_consumer(owner, 5);
    auto trace = policy.finish_recording();
    check(
        rasterflow::diagnostics::replay(trace).matched,
        "ledger replay must match ticket/stage/owner snapshots"
    );
    auto& entry = trace.events[1].output.obligations.at(0);
    ++entry.ticket;
    check(
        !rasterflow::diagnostics::replay(trace).matched,
        "ledger corruption must fail replay"
    );
    rasterflow::diagnostics::recording_scheduler bounded;
    bounded.start_recording(
        { 100, sizeof(rasterflow::diagnostics::trace_event) * 2 }
    );
    const auto bounded_owner = bounded.create_consumer();
    bounded.replace_desired(
        bounded_owner, { image(std::string(2000, 'x')) }, 1
    );
    const auto dropped = bounded.finish_recording();
    check(
        dropped.dropped_events > 0
            && !rasterflow::diagnostics::replay(dropped).matched,
        "oversized ledger capture must be bounded and explicitly incomplete"
    );
}
#endif
}

int obligation_test_groups() {
    refresh_preserves_identity_without_affecting_priority();
    cold_images_and_registration_have_independent_owners();
    logical_intent_survives_metadata_handoff();
    smaller_shared_completion_cannot_retire_larger_owner();
    replacement_demotion_failure_and_cancellation_retire();
    metadata_roots_failure_and_bounded_turnover();
    canonical_order_and_invalid_replacement();
#ifndef NDEBUG
    recording_includes_ledger_without_unbounded_capture();
    return 8;
#else
    return 7;
#endif
}
