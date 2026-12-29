Rasterflow
==========

Rasterflow prepares immutable SVG images for in-process consumers. Its C++20
core contains no Qt types or dependencies. The Qt layer supplies source
inspection, raster workers, shared QImage storage and owner-thread delivery.

The default ``mvp`` (``demo:demo``, under ``google/demo``) runs a headless public
scheduler example with a simulated executor. It demonstrates source readiness,
demand, dispatch, completion and consumer retirement; it does not claim to render
SVG pixels. The installed ``core:core`` and optional ``qt:qt`` SDK identities and
their dependency boundaries are unchanged.

Version requirements
--------------------

Both layers require C++20. The Qt adapter requires Qt 6.9 or newer, including
Core, Gui, Svg and Concurrent; QtTest is needed only to build its tests.
The manifest declares a minimum without pinning an exact Qt build version.
CMake discovery and installed Qt SDK exports enforce this floor. The selected
Qt version is recorded in the build configuration. A Core-only build and its
installed package do not discover or require Qt.

Static SVG interpretation
-------------------------

Animated SVG documents are accepted, but Rasterflow does not play animations.
Source preparation, element/catalogue geometry and raster jobs all interpret the
document statically: ordinary attributes and styles define the image; animation
effects do not apply. Pixels do not depend on elapsed time or a sampled frame.
Whole documents and individual elements use the same interpretation, including
after source switching, cache eviction or delivery to multiple consumers.

Each worker disables animations on its own QSvgRenderer before loading content.
Qt 6.10 and 6.11.0 require the individual CSS and SMIL flags to avoid a null
animator during loading. Other versions use QtSvg::DisableAnimations.
Other instance options are preserved. Rasterflow never changes
process-wide Qt defaults or environment variables, and does not affect renderers
owned by its callers. Frame-zero setters are not a substitute for this option.
The option is available in Qt 6.9 and newer; older Qt builds receive an explicit
compile diagnostic. The portable C++ core remains independent of Qt.

Ownership and identity
----------------------

The application owns one image service. Clients load immutable source bytes,
select SVG elements and replace their complete desired sets through
lifetime-owned consumers. Registration derives content identity once from the
bytes; clients need not prehash them or construct path/version labels. An optional
explicit label names a snapshot. Reusing a label for different bytes while the
snapshot is alive is an error. Labels are
scoped to live snapshots, including snapshots held by consumers or jobs; after
complete retirement a label may describe new bytes. Content-only registration
retains no aliases. Equal bytes share content identity;
consumer identity, display generation and size are not resource identity.
An optional source-coordinate viewport is part of effective render identity.
The client chooses framing and fallback elements; Rasterflow has no game rules,
asset paths, theme discovery or card-specific mappings. Snapshots contain SVG
XML; loading files and decoding compressed containers belong to the client.

source_content is an immutable, thread-neutral value. Construct it on a worker
to isolate caller-owned buffers and compute the content hash there. Moving a
uniquely owned QByteArray avoids another full-size copy; borrowed or shared
buffers are detached. Registering prepared content on the service's owner
thread shares its owned bytes without hashing or copying the entire document.
Moving storage transfers ownership: callers must stop writing through any
previously obtained pointer into that storage.
The same value may be registered in separate services; their SVG metadata and
consumer acceptance remain independent. No externally supplied hash is trusted.
Raw-byte registration is a synchronous convenience that constructs this value
on the calling thread. Content retained by a client before registration is
outside the service's live-source byte count.

All service and consumer operations belong to the service's owner thread.
Source registration snapshots bytes. By default it explicitly requires document
parsing and XML validation, without collecting element IDs or inspecting
unrelated geometry. Passing preparation_intent::deferred as the trailing
register_source argument only registers storage: no worker is dispatched until
a live consumer requests readiness, geometry or pixels. Reading a handle never
schedules preparation.
source_ready means the document and its root bounds are ready, not that every
element has been inspected. source_failed and the handle error distinguish
invalid input from pending work. Consumers may submit demand before preparation
completes. Source preparation, metadata inspection and rasterization share the
core admission limits and worker pool. Workers keep thread-local parsed SVGs,
produce QImages and never construct QPixmaps. A worker retains at most one
parsed source.

Deferred preparation intent
---------------------------

A metadata_request with operation prepare_source and an empty element ID is an
owner-scoped readiness request. It uses the same required, priority, deadline_us
and expected_use_us fields as geometry and image requests, and is withdrawn by
replacing the consumer's desired set or retiring that consumer. Readiness alone
does not inspect elements, enumerate IDs or render pixels. For example::

    auto source = service.register_source(content, {}, preparation_intent::deferred);
    consumer->replace_desired({}, {{source, {}, job_operation::prepare_source}});

Every live image or metadata request owns its source preparation dependency.
If any owner requires it, preparation is required; otherwise it is speculative.
Only owners in that effective class contribute urgency: maximum priority,
earliest absolute deadline and earliest expected-use hint. Updates and
withdrawals are reflected before dispatch; one consumer cannot withdraw another
consumer's dependency. These hints do not guarantee a completion time and do not
use an uncalibrated preparation-cost prediction. Operation-cost observations remain
advisory. Required candidates precede speculative candidates under the existing
worker and in-flight byte admission limits; neither class bypasses those limits.

Default registration is itself an explicit required readiness request at normal
priority, retained until preparation completes or the source retires. Registering
the same bytes as required promotes a deferred source; another deferred
registration does not demote it or repeat completed work. Use deferred
registration with owned demands when readiness must be withdrawable or
speculative. This preserves callers that register and wait for source_ready.

Withdrawing the last owner cancels queued work. Running work is cooperatively
canceled; a Qt load or render already in progress remains non-preemptible and
holds its worker/reservation until acknowledged. Its canceled result and failure
are never published, even if demand returns before acknowledgement. Returning
demand receives a new job. Prepared metadata is not discarded merely because
its last request retires. No fairness aging, bypass bound, adaptive resolution,
profiling or retention-policy change is implied by preparation intent.

Image and metadata demand
-------------------------

An image demand implicitly requests its element's geometry before pixel
admission. Explicit metadata requests in the same atomic desired-set replacement
support geometry-only clients, aliases and framing. Equivalent queries share a
job independently of consumer, requested size or viewport. is_inspected separates
unknown geometry from an inspected missing/non-renderable element; bounds and
contains only read prepared facts and never initiate work. An element can be
requested without a complete ID inventory. Parsing the monolithic SVG, including
references and definitions, remains necessary.

Complete catalogue discovery requires an explicit enumerate_elements request.
is_catalog_ready and list_element_ids describe the sorted renderable catalogue
while such demand is current. Discovery does not construct a semantic subtree
API, change framing or imply image demand. Source validity is independent of
catalogue availability. Required images can become useful while optional catalogue
work is pending. Metadata is retained for current image/inspection demands and
cached masters; withdrawal reclaims unused geometry and negative lookups. Retiring
a catalogue retains known absences still needed by current queries. Previously
read rectangles are values, and root geometry survives while the source is held.

Demand and publication
----------------------

Physical dimensions already include device pixel ratio. Intrinsic aspect ratio
and common-scale headroom determine the master size, which strictly exceeds
both requested dimensions. Consumers may fit or crop for presentation; stored
pixels are never stretched. Equivalent required demands share a job, and
compatible sizes share the largest currently required master. A larger speculative
size does not delay the first useful required raster, even when memory permits
both sizes. Subsequent speculative growth and downsizing compete as background
work; neither borrows the priority of an already satisfied required demand.
A useful master is not shrunk before an outstanding speculative size upgrade.
A larger completion replaces
that resource's previous master. A resolution window begins upsizing before
the strict floor and downsizes after the largest demand retires. Existing
display holders may retain old pixels
through asynchronous cutover.

The deterministic core admits bounded jobs, prioritizing required demand,
priority, cost-adjusted deadlines, expected-use hints, queue age and fan-out.
Expected use is optional and distinct from a deadline: within the same required
status and priority, declared deadlines precede anticipated-use ordering. The
earlier current consumer hint, adjusted for observed render cost, orders otherwise
equal work. A hint neither delays idle dispatch until that time nor promises
completion; late work remains useful. Both times use the same monotonic clock.
Clients may omit prediction entirely. Source preparation
competes in the same ordering at normal importance; it does not unconditionally
precede independent urgent rasters. Element jobs wait for known source
preparation, and failed preparation cannot admit dependent raster work. Deadlines use the service-local monotonic
microsecond clock exposed by now_us(). Oversized speculative requests cannot
block a required size that fits the in-flight budget. Withdrawal cancels only work
without remaining demand. Canceled completion cannot publish, even if demand
returns before the executor acknowledges cancellation. Failed work does not
spin; an explicit new desired set permits recovery. Internal dependency refreshes
can use retry_failed=false to retain terminal failures instead of retrying
unrelated operations. Results are delivered
asynchronously, including cache hits. Notification handlers may retire a
consumer or the service.

Required-obligation identity
~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The owner-thread policy keeps an internal ledger of continuously unsatisfied
required intent. Each distinct consumer, immutable source, element, render
configuration/viewport, target physical size and operation has one monotonic
ticket. Equivalent duplicate entries in one desired set share that ticket;
different owners or sizes do not. Urgency hints, unchanged refreshes, coalesced
jobs and preparation/geometry/raster transitions preserve identity. Qt image
intent exists before geometry is known; its temporary metadata demand is not a
separate required obligation. Explicit metadata requests remain independent.

Strict cache coverage or successful metadata/readiness completion retires only
the satisfied obligation. Withdrawal, consumer destruction, demotion, changed
target identity and terminal failure retire it; a later unsatisfied return or
accepted explicit retry creates a new ticket. Cancellation acknowledgement cannot retire
or satisfy returning intent. Changing DPR changes identity only when the supplied
physical target changes. Maintenance of already usable pixels owns no unsatisfied
ticket. Readiness registration has a separate internal owner per live source;
forgetting an idle source retires it. Forgetting a running source retains the
existing no-op semantics until work completes.

Only live unsatisfied entries and current adapter intent are retained, with no
completed-ticket history. Shared dependencies retain separate owner attribution;
a smaller delivery cannot retire another owner's larger pending target. A
completed inspection may temporarily leave no runnable frontier until the
adapter supplies normalized image work. A frontier names a dependency, not
feasibility or permission to dispatch. All mutation/snapshots remain on the
owner thread. Native Debug recording accounts for these snapshots within its
existing capture limits and checks them during replay. Tickets are internal
bookkeeping, never a scheduling input: there is no aging, protection, capacity
reservation, selected bypass bound or elapsed-time guarantee.

Each live ticket also retains separate required-bypass and speculative-interference
counts. An actual admission counts once when a different required frontier was
pending, its current shared operation fits the configured hard in-flight limit
alone, and it cannot co-admit after that admission. Occupied capacity does not
remove eligibility. Already running operations, shared service of the same
frontier, absent candidates, handoff gaps and shared operations exceeding current
hard limits do not count. A full catalogue admission also serves same-source
geometry; its live running work does not compete with those inspection tickets.
Required pixel residency remains a soft budget. Core's
unchanged dispatch class determines which counter grows; required-ranked
headroom maintenance can interfere despite owning no unsatisfied ticket itself.
These are admission-order observations, not elapsed delay or the origin of a
shared operation's urgency hints. Speculation owns no required ticket.

Counts survive all unchanged-ticket transitions, retire with their ticket and
saturate independently at the maximum unsigned 64-bit value (meaning at least
that many events). They never wrap or trigger a threshold. Explicit Debug
snapshots/replay include them within existing capture limits. Transient accounting
state is bounded by the current candidate set and retains no dispatch history.
Neither counts nor accounting eligibility change ranking, admission or cache
behavior; protection and capacity draining remain absent.

Image lookup is limited to that consumer's current resource and physical-size
demands. A replaced or withdrawn request returns no image, even if another
consumer keeps its old work or pixels resident. Previously delivered QImage
handles remain safe to retain; withdrawing demand does not invalidate them.
Consumers can inspect pending required work separately from all pending work.
A speculative request, including one waiting for resource admission, does not
make otherwise ready required content pending. A client can use required-only
readiness for a coherent visible-subset transition while prefetch continues.

Each current request also exposes a structured status: source preparation,
metadata inspection, pending raster work, ready pixels, a missing element, a failed
operation or resource pressure. A replaced request reports withdrawn. Resource pressure identifies
in-flight or speculative resident capacity and is not an SVG failure. It reflects
the latest admission decision, rather than diagnosing ordinary worker queueing;
changed intent or limits clear that decision until reevaluation. Useful pixels
remain ready while a speculative size upgrade waits. Status changes use the
existing asynchronous image notification, including changes caused by another
consumer's shared demand. Reasons describe the current operation, and callers
must inspect the state and constraint rather than parse diagnostic strings.

Source aliases and preparation records retire when their immutable snapshots
are no longer held. Resource records retire when they have no current demand,
running job or cached master; cancellation retains its record until the executor
acknowledges completion. Current failures remain terminal until explicit new
intent, but their bookkeeping is removed after the last demand retires. Error
notifications belong to a desired-set revision: replacement, including replacement
from a notification handler, prevents older queued errors from being delivered.
Useful cached masters can survive source retirement and be reused after source
reinspection. Record cleanup does not invalidate externally held QImages.

Memory and observation
----------------------

In-flight admission reserves input bytes for source/metadata preparation and
four-byte pixels for raster jobs before dispatch. These are estimates of working demand,
not bounds on Qt's parser allocations. The residency
budget is soft for required pixels. Speculative demand does not pin a raster:
pressure evicts unused images first, then least-recent speculative images.
Speculative jobs reserve their eventual additional residency across concurrent
workers, reuse available masters and reclaim unused cache when necessary.
Over-budget speculation stays pending rather than causing repeated render/evict
cycles or being reported as malformed SVG. More capacity or promotion to required
demand allows progress. Required work can displace speculative images. A shared
large speculative master shrinks asynchronously to its required size under
pressure, preserving useful pixels until replacement. An impossible prefetch
does not flush reusable cache. QImage handles held by clients may outlive eviction.
Cache accounting is not a process RSS or immediately reclaimable memory bound.
Observations separate logical raster residency, in-flight reservations, live
source bytes, document parsing, element inspection, explicit catalogue discovery,
worker parsing, rendering and queue wait. Inspection and raster completions are
counted separately; element inspection counts and live metadata records expose
work and retention without a production event log.
Qt renderer allocations, GUI pixmaps and allocator overhead are not counted as
raster bytes. Clients own their short-lived GUI presentation objects.
Live source, alias, resource and failure record counts expose lifecycle retention
separately from pixels. Protective capacity limits are ceilings, not targets to
fill or measurements of total process memory.

Operation-cost observations
---------------------------

The service exposes operation_cost_for(operation, resource) and operation_costs()
on its owner thread. They return value snapshots and never schedule work.
Each record describes one latest completion for a live operation/resource:
immutable content and element identity, viewport/render options, actual allocated
physical pixels, operation kind, Qt renderer configuration/options, context hit
or miss, accepted/failed/canceled outcome and observed timings. No per-size or
per-event production history is retained. Scalar completion counts do not retain
individual samples. Reading and retaining a snapshot is caller-owned storage.

Records follow existing source, current demand, metadata, running-job and cached
master lifetimes. Withdrawal/eviction/source retirement reclaims unused records
on the owner-thread pump. They retain neither source snapshots nor images.
Equal consumers share one operation observation, and another consumer's
retirement does not discard still-useful evidence. A canceled result is measured
but cannot publish pixels or replace the last successful advisory estimate.
No monitor, Debug recording or external process is required for observations.

All operation timings are monotonic elapsed wall microseconds, not thread CPU
measurements. Zero is observable; absent means unknown. Renderer load measures
construction/configuration/loading on a context miss; source validation measures
root geometry and XML validation separately. Requested geometry/catalogue work
and raster allocation/clearing/painting have distinct timings. A context hit has
zero renderer-load work. Invalid input or interrupted/exceptional work may have
unknown substages even when total worker elapsed is known.

The latency view separates policy dependency wait, runnable admission wait,
submission overhead, submission-to-worker wait, total worker elapsed,
worker-finish-to-owner wait and owner result processing. These intervals are
disjoint. Load/validation/inspection/raster durations are parts of worker elapsed,
not additional elapsed time to add to it. Totals of dependent or parallel
operations also overlap and cannot be summed into request latency. The admission
timestamp is the dispatch input time; submission overhead includes policy dispatch
processing. Owner processing ends after updating result state, before cost-record
bookkeeping. Dependency readiness is when the core
observes its source dependency ready; wait before a Qt image demand enters the
core, later images_changed delivery, application painting and screen presentation
are not measured by this operation timeline. Worker waiting includes submission
call and OS scheduling effects; it is not an isolated thread-pool implementation cost.

The advisory estimate is the last successful worker-elapsed observation at the
recorded size, context and renderer configuration, with a count of comparable
successful observations. Changed size/context/configuration starts that count
again. Failed, canceled or untimed work cannot create a successful estimate.
Preparation estimates include loading and validation; they do not use the old
validation-only completion duration. Missing evidence is unknown; any observed
estimate remains uncalibrated regardless of its count. There is no confidence
bound, cross-size extrapolation, CPU-time estimate or deadline guarantee.
These advisory estimates do not change scheduler ranking, its existing duration
inputs, fairness, resource admission, resolution or eviction behavior.

Current-request remaining work
------------------------------

consumer->remaining_for(request) is a synchronous owner-thread value query for
that consumer's current image intent. It never prepares, inspects, dispatches,
renders, retries, touches cache recency, records events or processes Qt events.
For example::

    const auto work = consumer->remaining_for(request);
    if (work.status.state == rasterflow::qt::image_state::ready) {
        // Current target pixels are available through consumer->image_for(request).
    }
    // work.preparation, work.inspection and work.raster are independent facts.
    // work.raster.context_loading can remain unknown after preparation completes.

request_work contains resource identity, requested physical pixels, the existing
structured image_status and the consumer's current revision, with exactly three
operation_work values. Query selection uses the same immutable resource/framing
and physical-size identity as image_for/status_for; urgency is current intent,
not a selector from an old request copy. Every desired-set replacement changes
the consumer-scoped revision, including an identical-resource replacement.
Snapshots are ordinary values, not subscriptions or authorization for later
revisions. Compare them only within the same consumer/service lifetime. They keep
no source_handle, QImage or callback alive and create no production history.
The revision tags intent, not every backend transition: completion, eviction or
another owner's shared work can change stage facts without changing this revision.
Re-query before acting; an unchanged revision does not establish snapshot freshness.

An absent revision and withdrawn status mean this consumer has no such current
request, or the service retired. All stages are not_needed and expose no shared
owner's costs or jobs. Changing source content, viewport or size withdraws the old identity
even when another consumer still uses it. Coalescing never changes ownership.

Stage states have these meanings:

* complete: required preparation/geometry facts already exist. Whole-document
  geometry can come from preparation without a separate inspection job. A known
  missing element completes inspection but makes raster work unavailable.
* satisfied_from_cache: the ordinary strict target-coverage lookup succeeds now,
  including newly published pixels. It does not classify a historical cache hit.
* pending: a dependency-ready operation has not been admitted; future dispatch,
  resource feasibility and executor waiting remain unknown until observed.
* in_flight: a non-canceled serving job was admitted and not acknowledged by the
  owner. This includes worker queueing, loading, execution and result delivery;
  it does not assert which physical Qt phase is running.
* blocked: a factual dependency, last admission constraint, exhausted worker
  admission slots, canceled-job acknowledgement or insufficient preceding raster
  prevents current progress. wait identifies that fact, not its duration.
  Policy changes/completions clear admission constraints before reevaluation.
* failed/unavailable: current terminal failure or an unavailable downstream stage;
  status retains the existing diagnostic. not_needed means no owned work remains.
  unknown describes unavailable evidence, never zero duration.

in_flight contains only a serving job. A canceled admission or smaller preceding
raster is a blocker, never evidence that the current request is being rendered.
actual_size is known only from a serving raster admission or usable cached image;
it includes coalesced master headroom. Queued work has no asserted actual size,
even when geometry is inspected: another owner can change the eventual allocation.
No new target calculation or dispatch policy is used by the query.

context_loading is unknown for all unfinished stages: prepared metadata does not
guarantee worker affinity, and a QFuture started flag is not a worker-start clock.
The query does not inspect worker-local QSvgRenderer objects or consume futures.
Completed, cached and terminal stages have no further context load. wait=unknown
on pending/in-flight work preserves unknown contention, executor queueing and
owner-delivery time. Worker-capacity blocking describes policy slots, not CPU load.

A conditional_cost_observation is always **observed, conditional and uncalibrated**.
It copies only the latest accepted, timed operation with matching immutable
source, element, framing/options, actual geometry and this renderer configuration.
Renderer context and the complete Qt option mask in observed are explicit
assumptions for any future reuse; their recurrence is not established by the
query. Static-rendering options must be present. A failed/canceled/untimed latest
record, unknown geometry or mismatched size/configuration attaches no observation;
an older successful estimate is not silently substituted. A completed stage's
observation documents past work, not additional work remaining.

No duration remaining, confidence margin or finish time is returned. Observation
timings include nested worker stages and waits from previous operations; do not
sum them, subtract current elapsed time or treat a single observed context as a
prediction. Fonts/plugins/environment changes are not certified by a configuration
label. Future context loading and waits stay unknown. Image readiness still means
usable QImage pixels, not application painting or screen presentation. The query
does not add notifications for each transition; existing notifications can prompt
a new query, but short in-flight phases need not be externally sampled.

Explicit cached-image fallback
------------------------------

image_for(request) retains its strict target-quality contract. The separate
owner-thread query cached_image_for(request, minimum_size) may return an existing
smaller master only when the caller explicitly supplies a positive physical-pixel
floor. It never starts preparation, inspection, rasterization or admission, changes
cache recency, or processes events. For example::

    const auto cached = consumer->cached_image_for(request, minimum_physical_size);
    if (cached.state == rasterflow::qt::cached_image_state::usable_fallback) {
        // Present cached.image according to this view's readability policy.
        // The target request remains outstanding. No upgrade is created here.
    }

The optional minimum has no default quality floor. Omitting it permits only
target_ready pixels; an explicit invalid (zero or negative) dimension throws
std::invalid_argument, including after withdrawal or service retirement. Both
master dimensions must be strictly greater than the supplied floor, using the
same physical-pixel coverage rule as image_for. Equal width or height does not
satisfy the floor. The minimum is an independent lower bound: even target-quality
pixels are unavailable if they fail an explicitly supplied larger minimum.
No aspect-ratio approximation, implicit cropping, stretch, resampling or upscaling
occurs. Bounds need not have the source's aspect ratio; the stored master keeps
its uniform geometry and framing. Sizes already include application-selected DPR;
the returned QImage contains physical pixels, with devicePixelRatio 1.

cached_image_result states are:

* target_ready: existing pixels pass strict target coverage and any explicit
  minimum. image_for can return the same master.
* usable_fallback: existing pixels pass the explicit minimum but not the target.
  image_for remains empty; status_for and remaining_for still describe the target.
* unavailable: no permitted pixels exist. image is empty. The query does not retry
  failed work, load a source, preserve a resident master or promise later delivery.

The result identifies resource (immutable content, element and viewport), requested
physical size, optional minimum, actual resident master size and current consumer
revision. actual_size may describe an insufficient resident master even when image
is empty; absent actual_size means no current resident master is exposed. All cache
masters use this service's static Qt renderer configuration. A different viewport,
element or content identity cannot provide fallback pixels. The same current-request
selection as image_for applies, regardless of another owner's shared residency.

An absent revision denotes a withdrawn request or retired service. Every desired-set
replacement changes the consumer revision, including identical replacements; urgency
fields do not select a historical request. Revisions identify intent within one
consumer/service lifetime, not completion or eviction epochs. Re-query before making
a new presentation decision. A retained result does not authorize later revisions.
Returned QImage values keep their existing shared pixel storage alive across eviction,
replacement, cancellation and service destruction. Caller-held pixels are outside
backend resident accounting and do not pin cache ownership. Querying never satisfies,
withdraws, reprioritizes or cancels the target, or adds a second render. Normal target
completion and existing notifications remain unchanged.

Optional source profiling
-------------------------

start_profile(source, plan, owner) is an explicit owner-thread Qt API. No source
registration or ordinary image request starts a profile. The caller supplies a
nonempty ordered list of distinct profile_target values: element ID, physical
output size (including DPR), and optional viewport. There is no implicit element
enumeration, sample-count preset, duration or size list. Use deferred registration
for profile-only cold work. An independently required registration or consumer
keeps its own required preparation intent.

For example, a client with known card IDs and chosen startup budgets can use::

    auto source = service.register_source(content, {},
        rasterflow::preparation_intent::deferred);
    rasterflow::qt::profile_plan plan;
    plan.limits = {startup_admission_window_us, startup_worker_allowance_us};
    for (const auto& element : selected_card_ids)
        for (const auto& size : representative_physical_sizes)
            plan.targets.push_back({element, size});
    auto* profile = service.start_profile(source, std::move(plan), owner);
    QObject::connect(profile, &rasterflow::qt::source_profile::finished, owner,
        [profile] { auto observations = profile->result(); });

All profiling demands, including preparation and geometry dependencies, are
speculative. Required clients retain precedence and can promote shared work.
Each profile has one active target; independent profiles and ordinary clients
still share the same scheduler, workers, metadata and image cache. There is no
global serialization lock or change to dispatch fairness or eviction.

At least one nonnegative profiling_limits bound is required. admission_window_us
closes new admission at the service-local monotonic deadline; worker_time_us caps
new admissions after observed worker elapsed reaches the allowance. Both bounds
may be supplied. Zero allows cache reuse but no new profiling work. Before every
policy dispatch the service checks current time and completed-cost accounting;
a bounded timer also wakes profiles blocked on resource capacity. A worker-only
budget cannot time out work that never fits the existing resource limits.

Worker accounting uses elapsed_for measurements of wall time. It excludes
CPU time and learned estimates. Each operation newly owned at admission is charged once at its
full worker duration, including context-miss loading and canceled work. Shared
new work is charged conservatively and separately identified by shared_worker_us;
overlapping profiles must not sum their ledgers as unique process work. Work
already running when a profile joins, or already completed in a cache, can supply
observations without a new worker charge. Missing worker timing is unknown;
when a worker budget is present, unknown cost stops further profiling admissions
instead of being treated as free work. Nested load/validation/inspection/raster
parts are not added again to full worker elapsed.

Budget closure or cancel() withdraws the profiling consumer immediately. Already
admitted Qt work is non-preemptible within a Qt call and may overrun either bound;
no reservation or admission window is a process-memory limit. result() reports
the stop reason, admission-closure time, elapsed time, charged/shared worker cost,
unknown costs and in-flight count. settled and the single finished signal mean
in-flight observations have been acknowledged, not forcibly interrupted. Shared
required work survives another profile's cancellation. Owner destruction removes
its subscription and all pending notifications. Service destruction waits for
workers and explicitly marks uncollected observations unknown. Value results
remain readable after service retirement.

Results contain one preparation record and at most one inspection/raster record
per caller-selected point, bounded by the supplied plan. Actual master dimensions,
context hit/miss, renderer configuration and reused/new evidence stay explicit.
Ordinary headroom and cache coverage remain in effect: an existing larger master
can satisfy a selected size without measuring a fresh render at that size. Point
states distinguish rendered, reused, missing, failed, unattempted and incomplete
work. complete means the plan was processed; missing/failed points are not valid
measurements. Unknown durations remain absent and a single observation is not a
calibrated prediction or confidence bound. No cross-size curve is inferred.

Stopping releases the profile's source/demand ownership and internal consumer;
retained profiles hold observations, never QImages or source snapshots. Useful
masters remain in the ordinary evictable cache. User-retained result copies are
caller-owned memory. There are no persistent calibration files, environment
fingerprints, automatic upgrades, client modes or adaptive-resolution decisions.

Debug policy recording
----------------------

The optional diagnostics::recording_scheduler decorates the same core policy.
Capture is off by default and must start before any scheduler operation. It
records native policy inputs, completion ordering and measured durations,
dispatched jobs, cancellation state, admission constraints, evictions, rejected
operations and aggregate state. It retains no SVG bytes, pixels or application
objects. A Debug build is required to start or finish recording; Release
explicitly rejects the request.

Both event count and logical payload bytes bound retained history. Payload
accounting includes record objects and copied string/vector contents, excluding
allocator overhead. One pending record adds temporary storage; explicitly
returned snapshots are caller-owned storage outside the ring limit. Oversized
records and ring overflow increment dropped_events without rejecting application
work or waiting for diagnostic capacity. Enabled capture has measurement overhead.
Finishing capture releases its internal history. Capture cannot restart midway
through an existing session.

diagnostics::replay runs the captured inputs against the core without workers or
wall-clock timing. It checks every recorded result, cancellation set and
aggregate state, reporting the first differing sequence. Dropped events and
sequence gaps are incomplete captures, never successful replay. Replay tests
policy consistency with the supplied completion costs/order; they do not
reproduce SVG pixels, machine scheduling, process memory or interactive latency.
These are current native diagnostic values, not a persisted data format.

The Qt image_service exposes start_debug_recording and finish_debug_recording
on its owner thread. Start immediately after constructing a fresh service,
before registering sources or creating consumers. Worker preparation,
inspection and raster completions then enter the same capture with their actual
owner-thread delivery order and measured costs. Finishing diagnostics leaves
the service and its consumers usable. The Release service uses the ordinary
scheduler directly and contains no recorder or event ring. No environment
variable enables capture implicitly, and Peepbooth is not consulted.

An executable host may independently opt into an external process observer.
Rasterflow never starts that producer, assigns its progress channels or depends
on its presence. Process RSS/CPU and liveness are distinct from per-request
completion and Rasterflow's logical memory accounting. Aggregate worker activity
does not establish the health of every independent operation.

Packaging
---------

The installed rasterflow package exports rasterflow::core__core and
rasterflow::qt__qt. The Qt target links the core and Qt Core, Gui, Svg and
Concurrent; it does not require QtTest. Test targets are separate. Package
configuration is generated from the authored artifact manifest.
The generated package configuration currently discovers Qt for the whole
package, including core-only consumers; the core target itself has no Qt link
requirements.
