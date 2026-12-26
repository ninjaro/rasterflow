#include "scheduler_checks.hpp"

#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

int scheduler_trace_test_groups();
int operation_cost_test_groups();
int obligation_test_groups();
int bypass_test_groups();
int bypass_model_examples(std::ostream& output);
int fairness_order_oracle(std::istream& input, std::ostream& output);
int fairness_oracle_test_groups();
int sustained_arrival_experiment(
    std::istream& input, const std::string& profile, std::ostream& output
);

using namespace scheduler_test;

int main(int argc, char** argv) {
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--sustained-arrivals") {
            std::ifstream costs(argv[2]);
            if (!costs)
                throw std::invalid_argument("cannot open cost table");
            return sustained_arrival_experiment(costs, argv[3], std::cout);
        }
        if (argc == 2 && std::string_view(argv[1]) == "--fairness-order")
            return fairness_order_oracle(std::cin, std::cout);
        if (argc == 2 && std::string_view(argv[1]) == "--bypass-examples")
            return bypass_model_examples(std::cout);
        if (argc != 1)
            throw std::invalid_argument("unknown scheduler test argument");
        preparation_inherits_live_demand();
        preparation_tracks_shared_owners();
        preparation_uses_live_hints();
        required_registration_is_explicit_and_idempotent();
        inspection_jobs_share_capacity_and_lifetime();
        inspection_order_and_failure();
        unused_resource_records_are_reclaimed();
        constraints_follow_live_decisions();
        expected_use_is_distinct_from_deadlines();
        required_pixels_do_not_pin_upgrades();
        speculative_residency_is_bounded();
        speculative_admission_reclaims_unused_cache();
        maintenance_yields_to_required_work();
        required_size_precedes_speculative_upgrade();
        source_work_competes_with_independent_rasters();
        raster_work_waits_for_its_source();
        source_preparation_uses_global_admission();
        resolution_window_drops_historical_maximum();
        speculation_cannot_starve_required_content();
        geometry();
        shared_demand();
        cancellation_and_returning_demand();
        generations_and_growth();
        admission_and_priority();
        priority_arrivals_expose_fairness_limit();
        equal_rank_arrivals_preserve_queue_age();
        deadlines_and_hints_precede_age();
        priority_order_preserves_admission_constraints();
        failure_and_atomic_validation();
        std::cout << 29 + scheduler_trace_test_groups()
                + operation_cost_test_groups() + fairness_oracle_test_groups()
                + obligation_test_groups() + bypass_test_groups()
                  << " scheduler groups passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
