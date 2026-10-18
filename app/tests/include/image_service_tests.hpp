#ifndef RASTERFLOW_IMAGE_SERVICE_TESTS_HPP
#define RASTERFLOW_IMAGE_SERVICE_TESTS_HPP

#include <QObject>

class image_service_tests final : public QObject {
    Q_OBJECT
private slots:
    void required_size_precedes_speculative_growth();
    void speculative_work_does_not_hold_required_readiness();
    void speculative_residency_releases_pressure_and_recovers();
    void immutable_sources();
    void coalesced_sizes_and_pixel_parity();
    void one_consumer_retiring_preserves_another();
    void withdrawal_before_delivery_rejects_retired_images();
    void source_before_delivery_rejects_retired_images();
    void geometry_before_delivery_rejects_retired_images();
    void withdrawal_after_delivery_rejects_retired_images();
    void source_after_delivery_rejects_retired_images();
    void geometry_after_delivery_rejects_retired_images();
    void external_holders_survive_eviction();
    void source_change_and_resize_storm();
    void observer_can_retire_owner_or_service();
    void different_service_and_bad_element_rejected_atomically();
    void constrained_admission_recovers_when_budget_changes();
    void client_viewport_preserves_uniform_geometry();
    void caller_owned_bytes_are_snapshotted();
    void asynchronous_source_failure_is_terminal_and_reported();
    void source_reinspection_preserves_cached_document_raster();
    void source_ready_observer_can_retire_service();
    void abandoned_queued_source_is_not_executed_or_failed();
    void compressed_source_requires_client_decoding();
    void service_clock_supplies_monotonic_deadlines();
};
#endif
