#include "image_service_internal.hpp"
#include "rasterflow/qt/image_service.hpp"

#include <QSvgRenderer>
#include <QThread>

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace rasterflow::qt {
using namespace service_detail;

QImage image_service::image_for(const image_request& request) const {
    require_owner(this);
    const auto found = implementation_->images.find(request.resource());
    if (found == implementation_->images.end()
        || !implementation_->policy.ready_size(request.resource())
        || !satisfies(
            { found->second.width(), found->second.height() },
            { request.physical_size.width(), request.physical_size.height() }
        )) {
        return {};
    }
    return found->second;
}

const image_request* image_service::current_request(
    consumer_handle handle, const image_request& request
) const {
    require_owner(this);
    const auto found = implementation_->desired.find(handle);
    if (found == implementation_->desired.end())
        return nullptr;
    const auto resource = request.resource();
    const auto accepted = std::ranges::find_if(
        found->second, [&request, &resource](const auto& item) {
            return item.resource() == resource
                && item.physical_size == request.physical_size;
        }
    );
    return accepted == found->second.end() ? nullptr : &*accepted;
}

cached_image_result image_service::cached_image_for(
    consumer_handle handle, const image_request& request,
    std::optional<QSize> minimum_size
) const {
    cached_image_result result;
    result.resource = request.resource();
    result.requested_size
        = { request.physical_size.width(), request.physical_size.height() };
    if (minimum_size) {
        if (minimum_size->width() <= 0 || minimum_size->height() <= 0)
            throw std::invalid_argument(
                "minimum physical size must be positive"
            );
        result.minimum_size
            = pixel_size { minimum_size->width(), minimum_size->height() };
    }
    if (!current_request(handle, request))
        return result;
    const auto& data = *implementation_;
    result.revision = data.revisions.at(handle);
    const auto found = data.images.find(result.resource);
    if (found == data.images.end() || !data.policy.ready_size(result.resource))
        return result;
    result.actual_size
        = pixel_size { found->second.width(), found->second.height() };
    if (result.minimum_size
        && !satisfies(*result.actual_size, *result.minimum_size))
        return result;
    if (satisfies(*result.actual_size, result.requested_size))
        result.state = cached_image_state::target_ready;
    else if (result.minimum_size)
        result.state = cached_image_state::usable_fallback;
    else
        return result;
    result.image = found->second;
    return result;
}

image_status image_service::status_for(
    consumer_handle handle, const image_request& requested
) const {
    const auto* accepted = current_request(handle, requested);
    if (!accepted)
        return { image_state::withdrawn, admission_constraint::none,
                 QStringLiteral("request is not current for this consumer") };
    const auto& request = *accepted;
    if (!image_for(request).isNull())
        return { image_state::ready, admission_constraint::none, {} };
    if (!request.source.error().isEmpty())
        return { image_state::failed, admission_constraint::none,
                 request.source.error() };
    if (!request.source.is_inspected(request.element_id))
        return metadata_status({ request.source, request.element_id });
    const auto constraint
        = implementation_->policy.constraint_for(request.resource());
    if (!request.source.contains(request.element_id))
        return { image_state::missing, admission_constraint::none,
                 QStringLiteral("unknown SVG element") };
    if (const auto failed
        = implementation_->failed_resources.find(request.resource());
        failed != implementation_->failed_resources.end())
        return { image_state::failed, admission_constraint::none,
                 failed->second };
    if (constraint != admission_constraint::none)
        return {
            image_state::resource_constrained, constraint,
            constraint == admission_constraint::in_flight_budget
                ? QStringLiteral(
                      "rasterization is waiting for in-flight memory capacity"
                  )
                : QStringLiteral(
                      "speculative rasterization is waiting for "
                      "resident memory capacity"
                  )
        };
    return { image_state::pending, admission_constraint::none, {} };
}

request_work image_service::remaining_for(
    consumer_handle handle, const image_request& requested
) const {
    const auto* current = current_request(handle, requested);
    request_work result { requested.resource(),
                          { requested.physical_size.width(),
                            requested.physical_size.height() } };
    result.status = status_for(handle, requested);
    if (!current)
        return result;
    const auto& data = *implementation_;
    result.revision = data.revisions.at(handle);
    const resource_id source { current->source.content_id(), {}, {} };
    const resource_id element { source.source_id,
                                current->element_id.toStdString(),
                                {} };
    const auto canceled = data.policy.canceled_jobs();
    const bool no_worker_capacity = data.policy.observations().running_jobs
        >= static_cast<std::size_t>(data.pool.maxThreadCount());
    const auto blocked = [](work_wait reason) {
        return operation_work { work_state::blocked, reason,
                                admission_constraint::none,
                                work_state::unknown };
    };
    const auto work = [&](job_operation operation, const resource_id& id) {
        auto stage = operation_work { work_state::pending, work_wait::unknown,
                                      admission_constraint::none,
                                      work_state::unknown };
        for (const auto& [job_id, running] : data.running) {
            const auto& job = running.job;
            if (job.operation != operation || job.resource != id)
                continue;
            if (running.canceled->load()
                || std::ranges::find(canceled, job_id) != canceled.end())
                return blocked(work_wait::cancellation_acknowledgement);
            if (operation == job_operation::rasterize
                && !satisfies(job.size, result.requested_size))
                return blocked(work_wait::preceding_raster);
            stage.state = work_state::in_flight;
            stage.in_flight = job;
            if (operation == job_operation::rasterize)
                stage.actual_size = job.size;
            // Admission is observable; Qt worker start/load/delivery phase is
            // not. A QFuture's "started" flag is not a worker-start clock.
            return stage;
        }
        stage.constraint = data.policy.constraint_for(id, operation);
        if (stage.constraint != admission_constraint::none) {
            stage.state = work_state::blocked;
            stage.wait = work_wait::resource_capacity;
        } else if (no_worker_capacity)
            stage = blocked(work_wait::worker_capacity);
        return stage;
    };
    const auto& input = current->source;
    if (!input.error().isEmpty()) {
        result.preparation.state = work_state::failed;
        result.inspection.state = work_state::unavailable;
        result.raster.state = work_state::unavailable;
        return result;
    }
    const bool prepared = input.is_ready();
    const bool inspected_element = input.is_inspected(current->element_id);
    result.preparation = prepared ? operation_work { work_state::complete }
                                  : work(job_operation::prepare_source, source);
    if (!prepared)
        result.inspection = blocked(work_wait::source_preparation);
    else if (inspected_element)
        result.inspection.state = work_state::complete;
    else if (
        metadata_status({ input, current->element_id }).state
        == image_state::failed
    )
        result.inspection.state = work_state::failed;
    else
        result.inspection = work(job_operation::inspect_element, element);
    if (const auto image = image_for(*current); !image.isNull()) {
        result.raster.state = work_state::satisfied_from_cache;
        result.raster.actual_size
            = pixel_size { image.width(), image.height() };
    } else if (
        result.status.state == image_state::missing
        || result.inspection.state == work_state::failed
    )
        result.raster.state = work_state::unavailable;
    else if (result.status.state == image_state::failed)
        result.raster.state = work_state::failed;
    else if (!prepared)
        result.raster = blocked(work_wait::source_preparation);
    else if (!inspected_element)
        result.raster = blocked(work_wait::element_inspection);
    else
        result.raster = work(job_operation::rasterize, current->resource());
    const auto attach = [&](operation_work& stage, job_operation operation,
                            const resource_id& id) {
        if (stage.state == work_state::not_needed
            || stage.state == work_state::failed
            || stage.state == work_state::unavailable
            || (operation == job_operation::rasterize && !stage.actual_size))
            return;
        const auto found = data.costs.find({ operation, id });
        if (found == data.costs.end())
            return;
        const auto& cost = found->second.latest;
        if (cost.outcome != operation_outcome::accepted
            || cost.job.operation != operation || cost.job.resource != id
            || cost.job.size != stage.actual_size.value_or(pixel_size {})
            || cost.renderer_configuration != renderer_configuration
            || cost.context == renderer_context::not_observed
            || !cost.renderer_options
            || ((*cost.renderer_options
                 & static_cast<std::uint64_t>(QtSvg::DisableAnimations))
                == 0)
            || !elapsed_for(cost).worker_elapsed_us)
            return;
        stage.observation = conditional_cost_observation { cost };
    };
    attach(result.preparation, job_operation::prepare_source, source);
    attach(result.inspection, job_operation::inspect_element, element);
    attach(result.raster, job_operation::rasterize, current->resource());
    return result;
}

image_status image_service::status_for(
    consumer_handle handle, const metadata_request& requested
) const {
    require_owner(this);
    const auto found = implementation_->inspections.find(handle);
    if (found != implementation_->inspections.end())
        for (const auto& accepted : found->second)
            if (accepted.operation == requested.operation
                && accepted.resource() == requested.resource())
                return metadata_status(accepted);
    return {
        image_state::withdrawn, admission_constraint::none,
        QStringLiteral("metadata request is not current for this consumer")
    };
}

image_status
image_service::metadata_status(const metadata_request& request) const {
    if (!request.source.error().isEmpty())
        return { image_state::failed, admission_constraint::none,
                 request.source.error() };
    if (inspected(request)) {
        if (request.operation == job_operation::inspect_element
            && !request.source.contains(request.element_id))
            return { image_state::missing, admission_constraint::none,
                     QStringLiteral("unknown SVG element") };
        return { image_state::ready, admission_constraint::none, {} };
    }
    if (const auto failed = implementation_->failed_inspections.find(
            { request.operation, request.resource() }
        );
        failed != implementation_->failed_inspections.end())
        return { image_state::failed, admission_constraint::none,
                 failed->second };
    const auto constraint = implementation_->policy.constraint_for(
        request.resource(), request.operation
    );
    if (constraint != admission_constraint::none)
        return { image_state::resource_constrained, constraint,
                 request.source.is_ready()
                     ? QStringLiteral(
                           "metadata inspection is waiting for "
                           "in-flight memory capacity"
                       )
                     : QStringLiteral(
                           "source preparation is waiting for "
                           "in-flight memory capacity"
                       ) };
    return { request.source.is_ready() ? image_state::inspecting_metadata
                                       : image_state::preparing_source,
             admission_constraint::none,
             {} };
}

bool image_service::is_pending(
    consumer_handle handle, bool required_only
) const {
    require_owner(this);
    const auto found = implementation_->desired.find(handle);
    if (found == implementation_->desired.end()) {
        return false;
    }
    const bool images_pending = std::ranges::any_of(
        found->second, [this, handle, required_only](const auto& request) {
            return (!required_only || request.required)
                && pending(status_for(handle, request));
        }
    );
    return images_pending
        || std::ranges::any_of(
               implementation_->inspections.at(handle),
               [this, handle, required_only](const auto& request) {
                   return (!required_only || request.required)
                       && pending(status_for(handle, request));
               }
        );
}

image_consumer::image_consumer(
    image_service* service, consumer_handle handle, QObject* parent
)
    : QObject(parent)
    , service_(service)
    , handle_(handle) { }

image_consumer::~image_consumer() {
    if (service_) {
        service_->retire_consumer(handle_);
    }
}

void image_consumer::replace_desired(
    std::vector<image_request> desired,
    std::vector<metadata_request> inspections, bool retry_failed
) {
    if (!service_) {
        throw std::logic_error("image service has retired");
    }
    service_->replace_desired(
        handle_, std::move(desired), std::move(inspections), retry_failed
    );
}

QImage image_consumer::image_for(const image_request& request) const {
    if (!service_)
        return {};
    // Shared cache residency cannot authorize a retired consumer request.
    return service_->current_request(handle_, request)
        ? service_->image_for(request)
        : QImage {};
}

cached_image_result image_consumer::cached_image_for(
    const image_request& request, std::optional<QSize> minimum_size
) const {
    require_owner(this);
    if (service_)
        return service_->cached_image_for(handle_, request, minimum_size);
    // The retired-service result retains selection inputs, never shared pixels
    // or an authority to use a request from a previous service lifetime.
    if (minimum_size
        && (minimum_size->width() <= 0 || minimum_size->height() <= 0))
        throw std::invalid_argument("minimum physical size must be positive");
    cached_image_result result;
    result.resource = request.resource();
    result.requested_size
        = { request.physical_size.width(), request.physical_size.height() };
    if (minimum_size)
        result.minimum_size
            = pixel_size { minimum_size->width(), minimum_size->height() };
    return result;
}

image_status image_consumer::status_for(const image_request& request) const {
    return service_
        ? service_->status_for(handle_, request)
        : image_status { image_state::withdrawn, admission_constraint::none,
                         QStringLiteral("image service has retired") };
}

request_work image_consumer::remaining_for(const image_request& request) const {
    require_owner(this);
    if (service_)
        return service_->remaining_for(handle_, request);
    request_work result { request.resource(),
                          { request.physical_size.width(),
                            request.physical_size.height() } };
    result.status.reason = QStringLiteral("image service has retired");
    return result;
}

image_status image_consumer::status_for(const metadata_request& request) const {
    return service_
        ? service_->status_for(handle_, request)
        : image_status { image_state::withdrawn, admission_constraint::none,
                         QStringLiteral("image service has retired") };
}

bool image_consumer::is_pending() const {
    return service_ && service_->is_pending(handle_, false);
}

bool image_consumer::is_pending_required() const {
    return service_ && service_->is_pending(handle_, true);
}
} // namespace rasterflow::qt
