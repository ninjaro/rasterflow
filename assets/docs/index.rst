Rasterflow
==========

Rasterflow prepares immutable SVG images for in-process consumers. Its C++20
core contains no Qt types or dependencies. The Qt layer supplies source
inspection, raster workers, shared QImage storage and owner-thread delivery.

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
Source registration snapshots bytes and queues document parsing and XML
validation, without collecting element IDs or inspecting unrelated geometry.
source_ready means the document and its root bounds are ready, not that every
element has been inspected. source_failed and the handle error distinguish
invalid input from pending work. Consumers may submit demand before preparation
completes. Source preparation, metadata inspection and rasterization share the
core admission limits and worker pool. Workers keep thread-local parsed SVGs,
produce QImages and never construct QPixmaps. A worker retains at most one
parsed source.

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

Packaging
---------

The installed rasterflow package exports rasterflow::core__core and
rasterflow::qt__qt. The Qt target links the core and Qt Core, Gui, Svg and
Concurrent; it does not require QtTest. Test targets are separate. Package
configuration is generated from the authored artifact manifest.
The generated package configuration currently discovers Qt for the whole
package, including core-only consumers; the core target itself has no Qt link
requirements.
