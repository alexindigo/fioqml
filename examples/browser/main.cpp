// SPDX-License-Identifier: LGPL-3.0-or-later
#include <QDir>
#include <QGuiApplication>
#include <QQmlApplicationEngine>

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    QQmlApplicationEngine engine;
    const auto arguments = app.arguments();
    engine.setInitialProperties(
        {{"initialPath", arguments.size() > 1 ? arguments.at(1) : QDir::homePath()}});
    QObject::connect(
        &engine, &QQmlApplicationEngine::objectCreationFailed, &app,
        [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    engine.load(QUrl("qrc:/browser/Main.qml"));
    return app.exec();
}
