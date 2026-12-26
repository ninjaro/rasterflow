#pragma once

// Optional executable-host integration only. Neither Rasterflow library knows
// about Monitor, starts a process producer, or assigns worker progress owners.
#ifdef RASTERFLOW_MONITOR_HOST
#include "monitor/client.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#endif

class monitor_host final {
public:
    monitor_host() {
#ifdef RASTERFLOW_MONITOR_HOST
        const auto* enabled = std::getenv("RASTERFLOW_MONITOR");
        if (enabled && std::string_view(enabled) == "1") {
            started_ = monitor::start_process("rasterflow-workload");
            if (started_)
                gate("ready");
            else
                std::cerr << "monitor-host unavailable\n";
        }
#endif
    }

    ~monitor_host() {
#ifdef RASTERFLOW_MONITOR_HOST
        if (started_)
            monitor::client::process().stop();
#endif
    }

    monitor_host(const monitor_host&) = delete;
    monitor_host& operator=(const monitor_host&) = delete;

    void complete() const {
#ifdef RASTERFLOW_MONITOR_HOST
        if (started_)
            gate("complete");
#endif
    }

private:
#ifdef RASTERFLOW_MONITOR_HOST
    bool started_ {};

    static void gate(const char* phase) {
        const auto* requested = std::getenv("RASTERFLOW_MONITOR_GATE");
        if (requested && std::string_view(requested) == "1") {
            // Explicit benchmark-only rendezvous, outside measured workloads.
            // EOF never prevents rendering or cleanup if the controller exits.
            std::cerr << "monitor-host " << phase << '\n' << std::flush;
            std::string command;
            std::getline(std::cin, command);
        }
    }
#endif
};
