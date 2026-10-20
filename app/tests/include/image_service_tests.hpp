#ifndef RASTERFLOW_IMAGE_SERVICE_TESTS_HPP
#define RASTERFLOW_IMAGE_SERVICE_TESTS_HPP

#include <QObject>

class image_service_tests final : public QObject {
    Q_OBJECT
private slots:
    void debug_recording_replays_actual_worker_order();
    void debug_recording_bounds_do_not_change_rendering();
    void debug_recording_requires_fresh_owner_thread_service();
    void required_size_precedes_speculative_growth();
    void speculative_work_does_not_hold_required_readiness();
    void speculative_residency_releases_pressure_and_recovers();
    void expected_use_hint_reaches_the_scheduler();
    void resource_constraints_are_observable_and_recover();
    void source_constraints_are_not_svg_failures();
    void shared_constraint_changes_notify_existing_consumers();
    void constrained_observer_can_retire_service();
    void current_request_states_distinguish_missing_and_failed();
    void immutable_sources();
    void content_addressed_sources_need_no_client_labels();
    void prepared_content_is_thread_neutral_and_immutable();
    void prepared_content_outlives_services_and_keeps_metadata_local();
    void registration_does_not_inspect_unrequested_elements();
    void element_queries_share_work_and_retire_metadata();
    void catalog_is_optional_and_preserves_current_images();
    void metadata_pressure_recovers_without_svg_failure();
    void metadata_replacement_rejects_canceled_publication();
    void metadata_observer_can_retire_service();
    void missing_queries_do_not_accumulate_history();
    void malformed_xml_is_rejected_without_a_catalog();
    void retired_source_labels_are_reclaimable();
    void historical_sources_and_failures_do_not_accumulate();
    void failure_notifications_follow_current_intent();
    void failure_observer_replacement_retires_old_notifications();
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
