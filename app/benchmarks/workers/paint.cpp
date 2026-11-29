#include "arch/asset_locator.hpp"
#include "card_helpers/card_sheet.hpp"
#include "image/image_sources.hpp"
#include "table/card_widget.hpp"
#include "table/table_fixture.hpp"

#include <QApplication>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QTest>
#include <iostream>
#include <stdexcept>

#ifdef MEASURE_WAYLAND_PRESENTATION
#include "presentation.hpp"
#endif

namespace {
QString deck(int n) {
    return bundled_asset_path(QStringLiteral("sets/cards/cards_%1.svg").arg(n));
}

class paint_probe final : public QObject {
public:
    QElapsedTimer clock;
#ifdef MEASURE_WAYLAND_PRESENTATION
    presentation_sample display;
#endif
    qint64 first_us = -1;

private:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::Paint && first_us < 0) {
            auto* card = qobject_cast<card_widget*>(watched);
            if (card && card->isVisible()
                && card->has_presented_card_images()) {
                first_us = clock.nsecsElapsed() / 1000;
#ifdef MEASURE_WAYLAND_PRESENTATION
                display.request(*card);
#endif
            }
        }
        return false;
    }
};

// Current Linux RSS after each phase, separate from peak RSS and logical bytes.
void snapshot(const char* phase) {
    QFile status(QStringLiteral("/proc/self/status"));
    if (!status.open(QIODevice::ReadOnly))
        throw std::runtime_error("cannot read process memory");
    for (const auto& line : status.readAll().split('\n')) {
        if (line.startsWith("VmRSS:")) {
            const auto obs = application_image_service().observations();
            std::cout << "IDLE " << phase << ' '
                      << line.simplified().split(' ').at(1).toLongLong() << ' '
                      << obs.source_bytes << ' '
                      << obs.scheduling.resident_bytes << ' '
                      << obs.metadata_parse_us << ' '
                      << obs.renderer_context_misses << '\n';
            return;
        }
    }
    throw std::runtime_error("process memory missing");
}

int paint_table(int source, card_image_consumer& background) {
    table field;
    field.resize(920, 720);
    paint_probe paint;
    paint.clock.start();
#ifdef MEASURE_WAYLAND_PRESENTATION
    paint.display.start();
#endif
    if (deck(source).isEmpty())
        return 3;
    set_card_sheet_source_path(deck(source));
    if (!field.install_gameplay_session(table_test::owned_table_fixture(4)))
        return 4;
    auto* game = field.active_gameplay_session();
    if (!game->start()
        || game->deal_step().status != gameplay::dealing_step_status::advanced)
        return 5;
    field.refresh_gameplay_session();
    for (auto* card : field.findChildren<card_widget*>())
        card->installEventFilter(&paint);
    field.show();
    if (!QTest::qWaitFor(
            [&] {
                return paint.first_us >= 0 && !field.is_rasterization_busy();
            },
            15000
        ))
        return 6;
    const auto shown = paint.clock.nsecsElapsed() / 1000;
    const auto observed = application_image_service().observations();
#ifdef MEASURE_WAYLAND_PRESENTATION
    if (!QTest::qWaitFor([&] { return paint.display.finished(); }, 3000))
        return 11;
#endif
    const auto image = field.grab().toImage();
    if (image.isNull())
        return 7;
    const auto after_background
        = QTest::qWaitFor([&] { return !background.is_pending(); }, 15000);
    if (!after_background)
        return 8;
    std::cout << "PAINT " << paint.first_us << ' ' << shown << ' '
              << observed.metadata_parse_us << ' ' << observed.worker_parse_us
              << ' ' << observed.scheduling.completed_jobs << ' '
              << observed.renderer_context_hits << ' ' << observed.source_bytes
              << '\n';
    return 0;
}
}

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    if (argc != 3 && argc != 4)
        return 1;
    bool valid_deck = false;
    const int source = QByteArray(argv[1]).toInt(&valid_deck);
    const QByteArray mode(argv[2]);
    if (!valid_deck || (argc == 4 && mode != "reopen")
        || (argc == 3 && mode != "solo" && mode != "contended"))
        return 1;
    card_image_consumer background;
    if (mode == "contended") {
        const auto competing = deck(source == 42 ? 4 : 42);
        if (competing.isEmpty())
            return 2;
        background.set_source(competing, competing);
        std::vector<card_image_demand> wants;
        for (auto index = 0; index < 13; ++index)
            wants.push_back(
                { card_element_ids().at(index), { 120, 180 }, false }
            );
        background.replace_desired(std::move(wants));
    }
    if (mode == "reopen") {
        bool valid = false;
        const int pause_ms = QByteArray(argv[3]).toInt(&valid);
        if (!valid || pause_ms < 0 || deck(source).isEmpty())
            return 9;
        set_card_sheet_source_path(deck(source));
        auto& layout = current_card_sheet_metadata();
        if (!QTest::qWaitFor([&] { return !layout.is_pending(); }, 15000)
            || !layout.is_valid())
            return 10;
        snapshot("selected");
        if (const auto first = paint_table(source, background))
            return first;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QTest::qWait(pause_ms);
        snapshot("idle");
        if (const auto second = paint_table(source, background))
            return second;
        snapshot("reopened");
        return 0;
    }
    return paint_table(source, background);
}
