#ifndef RASTERFLOW_DETAIL_OBLIGATIONS_HPP
#define RASTERFLOW_DETAIL_OBLIGATIONS_HPP

#include "rasterflow/scheduler.hpp"

namespace rasterflow::diagnostics {
class recording_scheduler;
}

namespace rasterflow::detail {
/// Internal adapter/diagnostic access, not a client scheduling API.
/// Owner-thread snapshots retain identities only, never sources, images or
/// historical tickets.
struct scheduler_access {
    using target = scheduler::obligation_target;
    using intent = scheduler::obligation_intent;
    using obligation = scheduler::required_obligation;
    static void replace_obligations(
        scheduler& policy, consumer_handle owner, std::vector<intent> desired
    );
    static void replace_obligations(
        diagnostics::recording_scheduler& policy, consumer_handle owner,
        std::vector<intent> desired
    );
    [[nodiscard]] static std::vector<obligation>
    obligations(const scheduler& policy);
    [[nodiscard]] static std::vector<obligation>
    obligations(const diagnostics::recording_scheduler& policy);
    [[nodiscard]] static std::size_t payload_bytes(const scheduler& policy);
};
}
#endif
