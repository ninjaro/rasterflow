#include "include/image_service_tests.hpp"

#include <QGuiApplication>
#include <QtTest>

int main(int argc, char** argv) {
    // SVG rendering needs Qt's GUI services even on a headless runner.
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    image_service_tests tests;
    return QTest::qExec(&tests, argc, argv);
}
