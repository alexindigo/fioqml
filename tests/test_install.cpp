// SPDX-License-Identifier: LGPL-3.0-or-later
#include <QDir>
#include <QLibraryInfo>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QtTest>

struct Result {
    bool ok = false;
    QByteArray output;
};

static Result run(const QString &program, const QStringList &arguments) {
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(program, arguments);
    const bool ended = process.waitForFinished(60000);
    if (!ended) {
        process.kill();
        process.waitForFinished();
    }
    return {ended && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0,
            process.readAll()};
}

static QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

static bool writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

static bool forbidden(const QByteArray &libraries) {
    static const QRegularExpression pattern(R"(lib(?:KF[0-9]|KDE|kde|Qt[56]Widgets|quickshell))",
                                            QRegularExpression::CaseInsensitiveOption);
    return QString::fromUtf8(libraries).contains(pattern);
}

static QProcessEnvironment installedEnvironment(const QString &imports) {
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto &name : {"QML2_IMPORT_PATH", "LD_LIBRARY_PATH", "LD_PRELOAD"})
        environment.remove(name);
    environment.insert("QML_IMPORT_PATH", imports);
    environment.insert("QT_QPA_PLATFORM", "offscreen");
    environment.insert("QT_QUICK_CONTROLS_STYLE", "Basic");
    return environment;
}

static void stop(QProcess &process) {
    if (process.state() != QProcess::NotRunning) {
        process.kill();
        process.waitForFinished();
    }
}

class InstallTest : public QObject {
    Q_OBJECT
private slots:
    void dependencyChecks() {
        QVERIFY(forbidden("libKF6CoreAddons.so"));
        QVERIFY(forbidden("libQt6Widgets.so"));
        QVERIFY(forbidden("libquickshell-core.so"));
        QVERIFY(!forbidden("libQt6QuickControls2.so libQt6Qml.so"));
        QVERIFY(run("true", {}).ok);
        QVERIFY(!run("false", {}).ok);
        QCOMPARE(installedEnvironment("/prefix").value("QML_IMPORT_PATH"), QString("/prefix"));
        QVERIFY(!installedEnvironment("/prefix").contains("LD_LIBRARY_PATH"));
    }

    void installedModule() {
        QTemporaryDir temporary(qEnvironmentVariable("TMPDIR") + "/install-XXXXXX");
        QVERIFY(temporary.isValid());
        const auto prefix = temporary.filePath("prefix");
        const auto imports = prefix + "/" FIO_QMLDIR;
        const auto module = imports + "/Fio";
        const auto library = prefix + "/" FIO_LIBDIR "/libfioqml.so";
        const auto receipts = QString(FIO_BUILD_DIR "/tests/install-evidence");
        QVERIFY(QDir().mkpath(receipts));
        auto result = run("cmake", {"--install", FIO_BUILD_DIR, "--prefix", prefix});
        QVERIFY2(result.ok, result.output.constData());
        QVERIFY(writeFile(receipts + "/install.log", result.output));
        for (const auto &file :
             {library, module + "/qmldir", module + "/fioqml.qmltypes",
              module + "/libfioqmlplugin.so", prefix + "/" FIO_DOCDIR "/README.md",
              prefix + "/" FIO_DOCDIR "/UPSTREAM.md", prefix + "/" FIO_DOCDIR "/CHANGELOG.md",
              prefix + "/" FIO_DATADIR "/licenses/fioqml/COPYING",
              prefix + "/" FIO_DATADIR "/licenses/fioqml/COPYING.LESSER"})
            QVERIFY2(QFileInfo::exists(file), qPrintable(file));
        QVERIFY(!QFileInfo::exists(prefix + "/include"));
        QVERIFY(!QFileInfo::exists(prefix + "/" FIO_LIBDIR "/cmake"));
        for (const auto &file : {library, module + "/libfioqmlplugin.so"}) {
            result = run("readelf", {"-d", file});
            QVERIFY2(result.ok, result.output.constData());
            QVERIFY(!forbidden(result.output));
            QVERIFY(!result.output.contains(FIO_BUILD_DIR));
            QVERIFY(!result.output.contains("libQt6Quick"));
            QVERIFY(!result.output.contains("libQt6Gui"));
            QVERIFY(writeFile(receipts + "/" + QFileInfo(file).fileName() + "-readelf.log",
                              result.output));
        }
        result = run("ldd", {library});
        QVERIFY2(result.ok, result.output.constData());
        QVERIFY(!forbidden(result.output));
        QVERIFY(!result.output.contains("libQt6Quick"));
        if (result.output.contains("libQt6Gui")) {
            const auto qml =
                run("ldd", {QLibraryInfo::path(QLibraryInfo::LibrariesPath) + "/libQt6Qml.so.6"});
            QVERIFY(qml.ok);
            QVERIFY(qml.output.contains("libQt6Gui"));
        }
        QVERIFY(writeFile(receipts + "/library-ldd.log", result.output));

        // This independent app has no fioqml link target, headers or build-tree import.
        const auto appBuild = temporary.filePath("app");
        result = run("cmake", {"-S", FIO_SOURCE_DIR "/tests/installed", "-B", appBuild, "-G",
                               "Ninja", "-DCMAKE_BUILD_TYPE=Debug", "-DQt6_DIR=" FIO_QT6_DIR});
        QVERIFY2(result.ok, result.output.constData());
        result = run("cmake", {"--build", appBuild, "--parallel", "2"});
        QVERIFY2(result.ok, result.output.constData());
        QVERIFY(writeFile(receipts + "/consumer-build.log", result.output));
        const auto fixture = temporary.filePath("folder");
        QVERIFY(QDir().mkpath(fixture));
        QVERIFY(writeFile(fixture + "/first.txt", "first"));
        QVERIFY(writeFile(fixture + "/second.txt", "second"));

        const QString buildModule = FIO_BUILD_DIR "/qml/Fio";
        const auto hidden = buildModule + ".install-test-hidden";
        QVERIFY(!QFileInfo::exists(hidden));
        QVERIFY(QDir().rename(buildModule, hidden));
        const auto restore = qScopeGuard([&] {
            if (!QDir().rename(hidden, buildModule))
                qFatal("Could not restore the build-tree module");
        });
        QVERIFY(!QFileInfo::exists(buildModule));
        QProcess app;
        auto environment = installedEnvironment(imports);
        environment.insert("HOME", temporary.filePath("home"));
        environment.insert("XDG_DATA_HOME", temporary.filePath("home/data"));
        app.setProcessEnvironment(environment);
        app.start(appBuild + "/installed-consumer", {imports, fixture});
        const auto cleanup = qScopeGuard([&] { stop(app); });
        QTRY_VERIFY2(app.canReadLine(), app.readAllStandardError().constData());
        QCOMPARE(app.readLine(), QByteArray("ready\n"));
        QVERIFY(QFileInfo(temporary.filePath("home/data/Trash/files/unwanted")).isDir());
        QCOMPARE(QDir(fixture).entryList(QDir::AllEntries | QDir::NoDotAndDotDot),
                 (QStringList{"first.txt", "second.txt"}));
        const auto maps = readFile(QString("/proc/%1/maps").arg(app.processId()));
        QVERIFY(!maps.isEmpty());
        QVERIFY(!forbidden(maps));
        QVERIFY(maps.contains(QFileInfo(library).canonicalFilePath().toUtf8()));
        QVERIFY(maps.contains((module + "/libfioqmlplugin.so").toUtf8()));
        QVERIFY(!maps.contains(FIO_BUILD_DIR));
        QVERIFY(writeFile(receipts + "/consumer-maps.log", maps));
        QCOMPARE(app.write("\n"), qint64(1));
        QTRY_COMPARE(app.state(), QProcess::NotRunning);
        QCOMPARE(app.exitStatus(), QProcess::NormalExit);
        QCOMPARE(app.exitCode(), 0);
        QVERIFY2(app.readAllStandardError().isEmpty(), "Installed app emitted QML warnings");
#ifdef FIO_BROWSER_PROGRAM
        QProcess browser;
        browser.setProcessEnvironment(environment);
        browser.start(FIO_BROWSER_PROGRAM, {fixture});
        const auto closeBrowser = qScopeGuard([&] { stop(browser); });
        QByteArray browserMaps;
        QTRY_VERIFY((browserMaps = readFile(QString("/proc/%1/maps").arg(browser.processId())))
                        .contains((module + "/libfioqmlplugin.so").toUtf8()));
        QVERIFY(browserMaps.contains(QFileInfo(library).canonicalFilePath().toUtf8()));
        QVERIFY(!forbidden(browserMaps));
        QVERIFY(!browserMaps.contains((QString(FIO_BUILD_DIR) + "/libfioqml").toUtf8()));
        QVERIFY(writeFile(receipts + "/browser-maps.log", browserMaps));
        QVERIFY2(browser.readAllStandardError().isEmpty(), "Example emitted QML warnings");
#endif
    }
};

QTEST_GUILESS_MAIN(InstallTest)
#include "test_install.moc"
