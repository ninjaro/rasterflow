// Optional Linux benchmark instrument. Generated protocol declarations come
// from the host's wayland-protocols package. Nothing here links into the SDK.
#pragma once
#include "presentation-time.h"
#include <QGuiApplication>
#include <QWidget>
#include <QWindow>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <iostream>
#include <qpa/qplatformwindow_p.h>

class presentation_sample final {
public:
    presentation_sample() {
        auto* app
            = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
        if (!app)
            qFatal("The presentation probe requires a Wayland window");
        auto* display = app->display();
        auto* registry = wl_display_get_registry(display);
        static const wl_registry_listener globals {
            [](void* data, wl_registry* reg, uint32_t name, const char* type,
               uint32_t) {
                if (std::strcmp(type, wp_presentation_interface.name) == 0)
                    static_cast<presentation_sample*>(data)->manager
                        = static_cast<wp_presentation*>(wl_registry_bind(
                            reg, name, &wp_presentation_interface, 1
                        ));
            },
            [](void*, wl_registry*, uint32_t) { }
        };
        wl_registry_add_listener(registry, &globals, this);
        if (wl_display_roundtrip(display) < 0 || !manager)
            qFatal("The compositor did not advertise presentation feedback");
        wl_registry_destroy(registry);
        static const wp_presentation_listener clocks {
            [](void* data, wp_presentation*, uint32_t id) {
                static_cast<presentation_sample*>(data)->clock_id
                    = static_cast<clockid_t>(id);
            }
        };
        wp_presentation_add_listener(manager, &clocks, this);
        if (wl_display_roundtrip(display) < 0 || clock_id < 0)
            qFatal("Missing compositor presentation clock");
    }

    ~presentation_sample() {
        if (pending)
            wp_presentation_feedback_destroy(pending);
        wp_presentation_destroy(manager);
    }

    void start() { start_ns = now(); }

    void request(QWidget& card) {
        auto* window = card.window()
                           ->windowHandle()
                           ->nativeInterface<
                               QNativeInterface::Private::QWaylandWindow>();
        if (!window || !window->surface())
            qFatal("Missing table surface");
        paint_ns = now();
        pending = wp_presentation_feedback(manager, window->surface());
        static const wp_presentation_feedback_listener events {
            [](void*, struct wp_presentation_feedback*, wl_output*) { },
            [](void* data, struct wp_presentation_feedback*, uint32_t hi,
               uint32_t lo, uint32_t nsec, uint32_t refresh, uint32_t, uint32_t,
               uint32_t flags) {
                auto& sample = *static_cast<presentation_sample*>(data);
                const uint64_t ns
                    = ((uint64_t { hi } << 32) + lo) * 1000000000u + nsec;
                if (ns < sample.paint_ns)
                    qFatal("Compositor timestamp predates the sampled paint");
                std::cout << "DISPLAY " << (ns - sample.start_ns) / 1000u << ' '
                          << (ns - sample.paint_ns) / 1000u << ' ' << refresh
                          << ' ' << flags << '\n';
                wp_presentation_feedback_destroy(sample.pending);
                sample.pending = nullptr;
            },
            [](void* data, struct wp_presentation_feedback* frame) {
                std::cout << "DISPLAY_DISCARDED\n";
                wp_presentation_feedback_destroy(frame);
                static_cast<presentation_sample*>(data)->pending = nullptr;
            }
        };
        wp_presentation_feedback_add_listener(pending, &events, this);
    }

    bool finished() const { return !pending; }

private:
    uint64_t now() const {
        timespec ts {};
        if (clock_gettime(clock_id, &ts) != 0)
            qFatal("Cannot read the advertised presentation clock");
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000u
            + static_cast<uint64_t>(ts.tv_nsec);
    }

    wp_presentation* manager {};
    struct wp_presentation_feedback* pending {};
    clockid_t clock_id = -1;
    uint64_t start_ns {}, paint_ns {};
};
