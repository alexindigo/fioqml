// SPDX-License-Identifier: LGPL-3.0-or-later
#include <QGuiApplication>
#include <QLibraryInfo>
#include <QQmlApplicationEngine>
#include <QSocketNotifier>
#include <cstdio>
#include <unistd.h>

static void reportReady(QObject *root) {
    if (root->property("verified").toBool()) {
        std::puts("ready");
        std::fflush(stdout);
    }
}

class Probe : public QObject {
    Q_OBJECT
public:
    QObject *root = nullptr;
public slots:
    void check() { reportReady(root); }
};

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    if (app.arguments().size() != 3)
        return 2;
    QQmlApplicationEngine engine;
    // Only the installed Fio prefix and the system Qt modules are available.
    engine.setImportPathList(
        {app.arguments().at(1), QLibraryInfo::path(QLibraryInfo::QmlImportsPath)});
    engine.setInitialProperties({{"startPath", app.arguments().at(2)}});
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().size() != 1)
        return 3;
    Probe probe;
    probe.root = engine.rootObjects().first();
    QObject::connect(probe.root, SIGNAL(verifiedChanged()), &probe, SLOT(check()));
    probe.check();
    QSocketNotifier input(STDIN_FILENO, QSocketNotifier::Read);
    QObject::connect(&input, &QSocketNotifier::activated, &app, [&] {
        char command;
        if (::read(STDIN_FILENO, &command, 1) <= 0 || command == '\n')
            app.quit();
    });
    return app.exec();
}

#include "main.moc"
