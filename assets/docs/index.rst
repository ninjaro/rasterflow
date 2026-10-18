Rasterflow
==========

Rasterflow prepares immutable SVG images for in-process consumers. Its C++20
core contains no Qt types or dependencies. The Qt layer supplies source
inspection, raster workers, shared QImage storage and owner-thread delivery.

Ownership and identity
----------------------

The application owns one image service. Clients load source bytes, register an
explicit immutable snapshot identity, select SVG elements and replace their
complete desired sets through lifetime-owned consumers. Reusing a snapshot
identity for different bytes is an error. Equal bytes share content identity;
consumer identity, display generation and size are not resource identity.
An optional source-coordinate viewport is part of effective render identity.
The client chooses framing and fallback elements; Rasterflow has no game rules,
asset paths, theme discovery or card-specific mappings. Snapshots contain SVG
XML; loading files and decoding compressed containers belong to the client.

All service and consumer operations belong to the service's owner thread.
Source registration snapshots bytes and queues metadata inspection. Until
source_ready is delivered, bounds and element enumeration are unavailable;
source_failed and the handle error distinguish invalid input from pending work.
Consumers may submit demand before inspection completes. Source preparation
and rasterization share the core admission limits and worker pool. Workers
keep thread-local parsed SVGs, produce QImages and never construct QPixmaps. A worker retains at most one parsed source.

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
priority, cost-adjusted deadlines, queue age and fan-out. Source preparation
competes in the same ordering at normal importance; it does not unconditionally
precede independent urgent rasters. Element jobs wait for known source
preparation, and failed preparation cannot admit dependent raster work. Deadlines use the service-local monotonic
microsecond clock exposed by now_us(). Oversized speculative requests cannot
block a required size that fits the in-flight budget. Withdrawal cancels only work
without remaining demand. Canceled completion cannot publish, even if demand
returns before the executor acknowledges cancellation. Failed work does not
spin; an explicit new desired set permits recovery. Results are delivered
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

Memory and observation
----------------------

In-flight admission reserves input bytes for source preparation and four-byte
pixels for raster jobs before dispatch. These are estimates of working demand,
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
source bytes, metadata parsing, worker parsing, rendering and queue wait.
Qt renderer allocations, GUI pixmaps and allocator overhead are not counted as
raster bytes. Clients own their short-lived GUI presentation objects.

Packaging
---------

The installed rasterflow package exports rasterflow::core__core and
rasterflow::qt__qt. The Qt target links the core and Qt Core, Gui, Svg and
Concurrent; it does not require QtTest. Test targets are separate. Package
configuration is generated from the authored artifact manifest.
The generated package configuration currently discovers Qt for the whole
package, including core-only consumers; the core target itself has no Qt link
requirements.
