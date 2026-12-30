// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys.h"
#include "directory/directorymodel.h"
#include "directory/pathwatcher.h"
#include "qml/files.h"
#include <QAbstractItemModelTester>
#include <QProcess>
#include <QScopeGuard>
#include <QSocketNotifier>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QtTest>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace Fio;

class UnwatchedModel : public DirectoryModel {
public:
    UnwatchedModel(DirectoryServices *services, QObject *parent)
        : DirectoryModel(services, parent) {
        setWatch(false);
    }
};

namespace {

QString testRoot() { return qEnvironmentVariable("TMPDIR") + "/fioqml-hang"; }

MountTable::Entries realMounts() {
    QFile file("/proc/self/mountinfo");
    return file.open(QIODevice::ReadOnly) ? MountTable::parse(file.readAll())
                                          : MountTable::Entries{};
}

bool mounted(const QString &path) {
    for (const auto &mount : realMounts())
        if (mount.path == path.toUtf8())
            return true;
    return false;
}

bool unmount(const QString &path) {
    QProcess process;
    process.start("fusermount3", {"-u", path});
    if (!process.waitForFinished(5000))
        return false;
    if (process.exitCode() != 0) {
        process.start("fusermount3", {"-uz", path});
        if (!process.waitForFinished(5000))
            return false;
    }
    return !mounted(path);
}

bool recover(const QString &mountpoint) {
    const auto pipe = QFileInfo(mountpoint).dir().filePath("control").toUtf8();
    const int fd = ::open(pipe.constData(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0) {
        const QByteArray command = "release-all\nstop\n";
        const bool sent =
            ::write(fd, command.constData(), size_t(command.size())) == command.size();
        ::close(fd);
        if (!sent)
            return false;
        if (QTest::qWaitFor([&] { return !mounted(mountpoint); }, 5000))
            return true;
    }
    return unmount(mountpoint);
}

bool cleanupStaleMounts() {
    for (const auto &mount : realMounts())
        if (mount.filesystem == "fuse.hangfs" && mount.path.startsWith(testRoot().toUtf8() + "/") &&
            !recover(QString::fromUtf8(mount.path)))
            return false;
    return true;
}

class HangMount {
public:
    QTemporaryDir folder{testRoot() + "/mount-XXXXXX"};
    QProcess process;
    QStringList lines;
    QByteArray pending;

    HangMount() { folder.setAutoRemove(false); }
    ~HangMount() { stop(); }
    QString path(const QString &name = {}) const {
        return folder.filePath(name.isEmpty() ? "mount" : "mount/" + name);
    }
    bool start(bool interruptible = false) {
        if (!folder.isValid() || !QDir().mkdir(path()))
            return false;
        QStringList arguments{path(), folder.filePath("control")};
        if (interruptible)
            arguments.append("--interruptible");
        process.start(HANGFS_PROGRAM, arguments);
        // The kernel answers only when it has agreed on parallel lookups with the server.
        // Before that, two names in one folder would wait for each other.
        struct stat facts{};
        return process.waitForStarted(5000) && waitLine("ready") && mounted(path()) &&
               ::stat(path().toUtf8().constData(), &facts) == 0;
    }
    void collect() {
        pending += process.readAllStandardOutput();
        for (;;) {
            const auto end = pending.indexOf('\n');
            if (end < 0)
                return;
            lines.append(QString::fromUtf8(pending.first(end)));
            pending.remove(0, end + 1);
        }
    }
    bool seen(const QString &line) {
        collect();
        return lines.contains(line);
    }
    bool waitLine(const QString &line) {
        // Waiting timeout only, not an elapsed-time assertion.
        while (!seen(line))
            if (!process.waitForReadyRead(5000))
                return seen(line);
        return true;
    }
    bool command(const QString &line) {
        lines.removeAll("ok " + line);
        const auto bytes = line.toUtf8() + '\n';
        return process.write(bytes) == bytes.size() && process.waitForBytesWritten(5000) &&
               waitLine("ok " + line);
    }
    bool release() { return process.state() == QProcess::NotRunning || command("release-all"); }
    bool stop() {
        bool clean = true;
        if (process.state() != QProcess::NotRunning) {
            clean = command("release-all");
            process.closeWriteChannel();
            if (!process.waitForFinished(5000)) {
                clean = recover(path()) && clean;
                if (!process.waitForFinished(5000)) {
                    process.kill();
                    process.waitForFinished(5000);
                    clean = false;
                }
            }
            clean =
                process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0 && clean;
        }
        if (mounted(path()))
            clean = recover(path()) && clean;
        if (!mounted(path()) && folder.isValid())
            clean = QDir(folder.path()).removeRecursively() && clean;
        return clean;
    }
};

QList<QString> names(const DirectoryModel &model) {
    QList<QString> result;
    for (int row = 0; row < model.count(); ++row)
        result.append(model.get(row).toMap().value("name").toString());
    return result;
}

bool makeFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write("local") == 5;
}

ReadPool::Result probe(const QString &path, const QString &operation) {
    const auto bytes = path.toUtf8();
    bool success = false;
    if (operation == "facts") {
        struct stat facts{};
        success = ::stat(bytes.constData(), &facts) == 0;
    } else if (auto directory = ::opendir(bytes.constData())) {
        if (operation == "read") {
            errno = 0;
            while (::readdir(directory)) {
            }
            success = errno == 0;
        } else {
            success = true;
        }
        ::closedir(directory);
    }
    return {success, {}};
}

int exitReader(QCoreApplication &app, const QString &path) {
    int result = 0;
    {
        DirectoryServices services(nullptr, [] { return 0; });
        UnwatchedModel model(&services, nullptr);
        QSocketNotifier input(STDIN_FILENO, QSocketNotifier::Read);
        QObject::connect(&input, &QSocketNotifier::activated, &app, [&] {
            char byte = 0;
            if (::read(STDIN_FILENO, &byte, 1) == 1)
                app.quit();
        });
        model.setPath(path);
        result = app.exec();
    }
    // No fioqml object remains on the application's thread at this point.
    std::puts("main-return");
    std::fflush(stdout);
    return result;
}

char stateFromStat(const QByteArray &stat) {
    const auto end = stat.lastIndexOf(')');
    return end >= 0 && end + 2 < stat.size() && stat[end + 1] == ' ' ? stat[end + 2] : '\0';
}

char processState(qint64 pid) {
    QFile file("/proc/" + QString::number(pid) + "/stat");
    return file.open(QIODevice::ReadOnly) ? stateFromStat(file.readAll()) : '\0';
}

bool hasWaitingReader(qint64 pid) {
    const QDir tasks("/proc/" + QString::number(pid) + "/task");
    for (const auto &tid : tasks.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (tid == QString::number(pid))
            continue;
        QFile channel(tasks.filePath(tid + "/wchan"));
        if (processState(tid.toLongLong()) == 'D' && channel.open(QIODevice::ReadOnly) &&
            channel.readAll().contains("request_wait_answer"))
            return true;
    }
    return false;
}

QProcessEnvironment uninterruptibleChildEnvironment(QProcessEnvironment environment) {
    // LeakSanitizer cannot suspend this child's deliberately uninterruptible worker at exit.
    const auto options = environment.value("ASAN_OPTIONS");
    environment.insert("ASAN_OPTIONS",
                       options.isEmpty() ? "detect_leaks=0" : options + ":detect_leaks=0");
    return environment;
}

int mountOwner(QCoreApplication &app) {
    HangMount mount;
    if (!mount.start() || !mount.command("hang read /"))
        return 2;
    QObject::connect(&mount.process, &QProcess::readyReadStandardOutput, &app, [&] {
        const auto output = mount.process.readAllStandardOutput();
        std::fwrite(output.constData(), 1, size_t(output.size()), stdout);
        std::fflush(stdout);
    });
    std::printf("%s\n", mount.path().toUtf8().constData());
    std::fflush(stdout);
    return app.exec();
}

} // namespace

class HangTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() {
        QVERIFY(!qEnvironmentVariable("TMPDIR").isEmpty());
        QVERIFY(QDir().mkpath(testRoot()));
        QVERIFY(cleanupStaleMounts());
    }

    void filesEngineGoneDuringBlockedFacts() {
        HangMount mount;
        QVERIFY(mount.start());
        const auto services = DirectoryServices::instance();
        QTRY_VERIFY(services->mounts->loaded());
        auto engine = std::make_unique<QQmlEngine>();
        QQmlComponent component(engine.get());
        component.setData("import QtQml\nimport Fio\nQtObject {}", QUrl());
        std::unique_ptr<QObject> object(component.create());
        QVERIFY2(object, qPrintable(component.errorString()));
        object.reset();
        const auto files = engine->singletonInstance<Files *>("Fio", "Files");
        QVERIFY(files);
        engine->globalObject().setProperty("Files", engine->newQObject(files));
        engine->globalObject().setProperty("target", mount.path("one"));
        QVERIFY(mount.command("hang facts /one"));
        auto value = engine->evaluate("Files.stat(target)");
        QPointer<FileOperation> operation = qobject_cast<FileOperation *>(value.toQObject());
        QVERIFY(operation);
        const auto task = operation->task();
        value = QJSValue();
        QTRY_VERIFY(mount.seen("blocked facts /one"));
        QVERIFY(task->state().started);
        engine->collectGarbage();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(operation);
        QVERIFY(operation->running());
        engine.reset();
        QVERIFY(operation.isNull());
        QVERIFY(task->state().running);
        QVERIFY(mount.release());
        QTRY_VERIFY(!task->state().running);
        QCOMPARE(task->state().result.value("status").toString(), "done");
        QTRY_COMPARE(services->reads->threads(), 0);
        QVERIFY(mount.stop());
    }

    void factsDoNotBlockContainingFolder_data() {
        QTest::addColumn<bool>("link");
        QTest::addColumn<QString>("method");
        QTest::newRow("mount-point") << false << QString("stat");
        QTest::newRow("link-into-mount") << true << QString("stat");
        QTest::newRow("read-mount") << false << QString("read");
        QTest::newRow("text-mount") << false << QString("text");
        QTest::newRow("read-link") << true << QString("read");
        QTest::newRow("text-link") << true << QString("text");
    }

    void factsDoNotBlockContainingFolder() {
        QFETCH(bool, link);
        QFETCH(QString, method);
        HangMount mount;
        QVERIFY(mount.start());
        QTemporaryDir local(testRoot() + "/local-XXXXXX");
        const auto parent = link ? local.path() : mount.folder.path();
        const auto target = parent + (link ? "/remote" : "/mount");
        const QString key = link ? "facts /one" : "facts /";
        QVERIFY(makeFile(parent + "/local"));
        if (link)
            QVERIFY(::symlink(mount.path("one").toUtf8().constData(),
                              target.toUtf8().constData()) == 0);
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        QTRY_VERIFY(services.mounts->loaded());
        Files files(&services, nullptr);
        QVERIFY(mount.command("hang " + key));
        std::unique_ptr<FileOperation> blocked(method == "stat"   ? files.stat(target)
                                               : method == "read" ? files.read(target, 0, 100)
                                                                  : files.readText(target, 100));
        QTRY_VERIFY(mount.seen("blocked " + key));
        UnwatchedModel model(&services, nullptr);
        for (int phase = 0; phase < 2; ++phase) {
            if (phase) {
                *now = 6000;
                services.reads->poll();
                QTRY_VERIFY(!blocked->running());
                QCOMPARE(blocked->result().value("code").toString(), "not-responding");
            }
            model.setPath(QString());
            model.setPath(parent);
            QTRY_COMPARE(model.status(), DirectoryModel::Ready);
            QVERIFY(model.indexOf(parent + "/local") >= 0);
            std::unique_ptr<FileOperation> sibling(files.stat(parent + "/local"));
            QTRY_VERIFY(!sibling->running());
            QCOMPARE(sibling->result().value("status").toString(), "done");
            const auto item = sibling->result().value("items").toList().first().toMap();
            QVERIFY(item.value("exists").toBool());
        }
        QVERIFY(mount.release());
        QTRY_COMPARE(services.reads->threads(), 0);
        QVERIFY(mount.stop());
    }

    void pollingSkipsHungKeyAndRecovers() {
        HangMount mount;
        QVERIFY(mount.start());
        auto now = std::make_shared<std::atomic<qint64>>(0);
        auto scans = std::make_shared<std::atomic<int>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        services.pollInterval = 60000;
        services.gatherInterval = 0;
        services.scan = [scans](const auto &path, const auto &mounts, const auto &options) {
            ++*scans;
            return scanFolder(path, mounts, options);
        };
        DirectoryModel model(&services, nullptr);
        const auto timer = [&]() -> QTimer * {
            for (auto candidate : model.findChildren<QTimer *>("fioqml-poll"))
                if (candidate->isActive())
                    return candidate;
            return nullptr;
        };
        const auto tick = [&] {
            auto current = timer();
            if (!current)
                return false;
            current->stop();
            return QMetaObject::invokeMethod(current, "timeout", Qt::DirectConnection);
        };
        model.setPath(mount.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(model.watching(), DirectoryModel::Polling);
        QTRY_VERIFY(timer());
        QCOMPARE(scans->load(), 1);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        QVERIFY(tick());
        QTRY_COMPARE(refreshed.count(), 1);
        QTRY_VERIFY(timer());
        QCOMPARE(scans->load(), 2);
        QVERIFY(mount.command("hang read /"));
        QVERIFY(tick());
        QTRY_VERIFY(mount.seen("blocked read /"));
        QVERIFY(model.refreshing());
        QVERIFY(!timer());
        *now = 6000;
        services.reads->poll();
        QTRY_VERIFY(model.stale());
        QTRY_VERIFY(timer());
        QCOMPARE(model.refreshError().value("code").toString(), "not-responding");
        QCOMPARE(scans->load(), 3);
        for (int i = 0; i < 3; ++i) {
            QVERIFY(tick());
            QTRY_VERIFY(timer());
            QCOMPARE(scans->load(), 3);
            QVERIFY(!model.refreshing());
        }
        QVERIFY(mount.command("release read /"));
        QTRY_COMPARE(services.reads->threads(), 0);
        QVERIFY(tick());
        QTRY_COMPARE(refreshed.count(), 2);
        QVERIFY(!model.stale());
        QVERIFY(model.refreshError().isEmpty());
        QCOMPARE(names(model), (QList<QString>{"sub", "one", "two"}));
        QCOMPARE(scans->load(), 4);
        QTRY_VERIFY(timer());
        model.setWatch(false);
        QVERIFY(!timer());
        QTRY_COMPARE(services.reads->threads(), 0);
        QVERIFY(mount.stop());
    }

    void pathWatcherKeepsStampAndSkipsHungKey() {
        HangMount mount;
        QVERIFY(mount.start());
        auto now = std::make_shared<std::atomic<qint64>>(0);
        auto calls = std::make_shared<std::atomic<int>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        services.pollInterval = 60000;
        services.gatherInterval = 0;
        services.stamp = [calls](const auto &path, const auto &mounts, auto &hub,
                                 const auto &watches, const auto &progress) {
            ++*calls;
            return readPathStamp(path, mounts, hub, watches, progress);
        };
        PathWatcher watcher(&services, nullptr);
        const auto timer = [&]() -> QTimer * {
            for (auto candidate : watcher.findChildren<QTimer *>("fioqml-poll"))
                if (candidate->isActive())
                    return candidate;
            return nullptr;
        };
        const auto tick = [&] {
            const auto current = timer();
            if (!current)
                return false;
            current->stop();
            return QMetaObject::invokeMethod(current, "timeout", Qt::DirectConnection);
        };
        QSignalSpy changed(&watcher, &PathWatcher::changed);
        watcher.setPaths({mount.path("one")});
        QTRY_VERIFY(watcher.ready());
        QCOMPARE(watcher.watching(), PathWatcher::Polling);
        QTRY_VERIFY(timer());
        QTRY_COMPARE(services.reads->threads(), 0);
        const int baseline = *calls;
        QVERIFY(mount.command("hang facts /one"));
        QVERIFY(tick());
        QTRY_VERIFY(mount.seen("blocked facts /one"));
        QVERIFY(watcher.ready());
        QVERIFY(!timer());
        *now = 6000;
        services.reads->poll();
        QTRY_VERIFY(timer());
        QCOMPARE(changed.count(), 0);
        QCOMPARE(calls->load(), baseline + 1);
        for (int i = 0; i < 3; ++i) {
            QVERIFY(tick());
            QVERIFY(timer());
            QCOMPARE(calls->load(), baseline + 1);
        }
        QVERIFY(mount.command("release facts /one"));
        QTRY_COMPARE(services.reads->threads(), 0);
        QVERIFY(tick());
        QTRY_COMPARE(calls->load(), baseline + 2);
        QTRY_VERIFY(timer());
        QTRY_COMPARE(services.reads->threads(), 0);
        QCOMPARE(changed.count(), 0);
        // A timeout during the initial stamp still completes readiness.
        watcher.setPaths({});
        QVERIFY(mount.command("hang facts /two"));
        watcher.setPaths({mount.path("two")});
        QTRY_VERIFY(mount.seen("blocked facts /two"));
        QVERIFY(!watcher.ready());
        *now = 12000;
        services.reads->poll();
        QTRY_VERIFY(watcher.ready());
        QCOMPARE(watcher.watching(), PathWatcher::Polling);
        QCOMPARE(changed.count(), 0);
        watcher.setPaths({});
        QVERIFY(mount.release());
        QTRY_COMPARE(services.reads->threads(), 0);
        QTRY_COMPARE(services.hub->threads(), 0);
        QVERIFY(mount.stop());
    }

    void realMountIsNeitherLocalNorNetwork() {
        HangMount mount;
        QVERIFY(mount.start());
        MountTable table;
        QTRY_VERIFY(table.loaded());
        const auto entry = MountTable::covering(*table.snapshot(), Location(mount.path()));
        QVERIFY(entry.has_value());
        QCOMPARE(entry->path, mount.path().toUtf8());
        QCOMPARE(entry->filesystem, "fuse.hangfs");
        QVERIFY(!entry->local);
        QVERIFY(!entry->network);
        QVERIFY(mount.stop());
    }

    void controlsHangAndRelease_data() {
        QTest::addColumn<QString>("operation");
        QTest::addColumn<QString>("name");
        QTest::newRow("open-root") << QString("open") << QString();
        QTest::newRow("open-sub") << QString("open") << QString("sub");
        QTest::newRow("read-root") << QString("read") << QString();
        QTest::newRow("read-sub") << QString("read") << QString("sub");
        QTest::newRow("lookup-one") << QString("facts") << QString("one");
        QTest::newRow("facts-root") << QString("facts") << QString();
    }

    void controlsHangAndRelease() {
        QFETCH(QString, operation);
        QFETCH(QString, name);
        HangMount mount;
        QVERIFY(mount.start());
        const auto key = operation + " /" + name;
        QVERIFY(mount.command("hang " + key));
        ReadPool pool([] { return 0; }, {});
        bool completed = false;
        pool.submit(
            "probe", false, this,
            [path = mount.path(name), operation](const auto &) { return probe(path, operation); },
            [&](auto result) { completed = result.value.toBool(); });
        QTRY_VERIFY(mount.seen("blocked " + key));
        QVERIFY(!completed);
        QVERIFY(mount.command("release " + key));
        QTRY_VERIFY(completed);
        QTRY_COMPARE(pool.threads(), 0);
        QVERIFY(mount.seen("released " + key));
        QVERIFY(mount.stop());
    }

    void namesReleaseSeparately() {
        HangMount mount;
        QVERIFY(mount.start());
        QVERIFY(mount.command("hang facts /one"));
        QVERIFY(mount.command("hang facts /two"));
        ReadPool pool([] { return 0; }, {});
        QStringList completed;
        for (const auto &name : {QString("one"), QString("two")})
            pool.submit(
                name.toUtf8(), false, this,
                [path = mount.path(name)](const auto &) { return probe(path, "facts"); },
                [&, name](auto result) {
                    QVERIFY(result.value.toBool());
                    completed.append(name);
                });
        QTRY_VERIFY(mount.seen("blocked facts /one"));
        QTRY_VERIFY(mount.seen("blocked facts /two"));
        QVERIFY(mount.command("release facts /one"));
        QTRY_COMPARE(completed, QStringList{"one"});
        QCOMPARE(pool.threads(), 1);
        QVERIFY(mount.command("release facts /two"));
        QTRY_COMPARE(completed, (QStringList{"one", "two"}));
        QTRY_COMPARE(pool.threads(), 0);
        QVERIFY(mount.stop());
    }

    void navigationTimeoutReleaseAndRecovery_data() {
        QTest::addColumn<QString>("key");
        QTest::newRow("open") << QString("open /");
        QTest::newRow("read") << QString("read /");
        QTest::newRow("lookup") << QString("facts /one");
    }

    void navigationTimeoutReleaseAndRecovery() {
        QFETCH(QString, key);
        HangMount mount;
        QVERIFY(mount.start());
        QTemporaryDir local(testRoot() + "/local-XXXXXX");
        QVERIFY(makeFile(local.filePath("local")));
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        UnwatchedModel model(&services, nullptr);
        QAbstractItemModelTester tester(&model,
                                        QAbstractItemModelTester::FailureReportingMode::QtTest);
        Sys::resetUiThreadCalls();
        model.setPath(local.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QVERIFY(mount.command("hang " + key));
        model.setPath(mount.path());
        QTRY_VERIFY(mount.seen("blocked " + key));
        QCOMPARE(model.status(), DirectoryModel::Loading);
        QCOMPARE(names(model), QList<QString>{"local"});
        *now = 6000;
        services.reads->poll();
        QTRY_COMPARE(model.status(), DirectoryModel::Error);
        QCOMPARE(model.error().value("code").toString(), "not-responding");
        // Repeated retries hit the stuck key without another kernel request.
        model.refresh();
        QTRY_COMPARE(model.status(), DirectoryModel::Error);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        model.setPath(local.path());
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(names(model), QList<QString>{"local"});
        QTRY_COMPARE(services.reads->threads(), 1);
        QVERIFY(mount.command("release " + key));
        QTRY_COMPARE(services.reads->threads(), 0);
        QCoreApplication::processEvents();
        QCOMPARE(model.loadedPath(), Location(local.path()));
        QCOMPARE(names(model), QList<QString>{"local"});
        model.setPath(mount.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(model.loadedPath(), Location(mount.path()));
        QCOMPARE(names(model), (QList<QString>{"sub", "one", "two"}));
        QTRY_COMPARE(services.reads->threads(), 0);
        QCOMPARE(Sys::uiThreadCalls(), quint64(0));
        QVERIFY(mount.stop());
    }

    void rapidABADropsLateResult() {
        HangMount mount;
        QVERIFY(mount.start());
        QTemporaryDir local(testRoot() + "/local-XXXXXX");
        QVERIFY(makeFile(local.filePath("local")));
        DirectoryServices services(nullptr, [] { return 0; });
        UnwatchedModel model(&services, nullptr);
        model.setPath(local.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QVERIFY(mount.command("hang read /"));
        model.setPath(mount.path());
        QTRY_VERIFY(mount.seen("blocked read /"));
        model.setPath(local.path());
        QTRY_VERIFY(!model.refreshing());
        QCOMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(model.loadedPath(), Location(local.path()));
        QCOMPARE(names(model), QList<QString>{"local"});
        QVERIFY(mount.command("release read /"));
        QTRY_COMPARE(services.reads->threads(), 0);
        QCoreApplication::processEvents();
        QCOMPARE(model.loadedPath(), Location(local.path()));
        QCOMPARE(names(model), QList<QString>{"local"});
        QVERIFY(mount.stop());
    }

    void containedMountAndLinkDoNotBlockFolder_data() {
        QTest::addColumn<bool>("link");
        QTest::newRow("mount-folder") << false;
        QTest::newRow("link-target") << true;
    }

    void containedMountAndLinkDoNotBlockFolder() {
        QFETCH(bool, link);
        HangMount mount;
        QVERIFY(mount.start());
        // For a mount row A is its parent; for a link A is a separate folder.
        QTemporaryDir local(testRoot() + "/local-XXXXXX");
        const auto a = link ? local.path() : mount.folder.path();
        QVERIFY(makeFile(a + "/local"));
        if (link)
            QVERIFY(::symlink(mount.path("one").toUtf8().constData(),
                              (a + "/remote").toUtf8().constData()) == 0);
        const QString remote = link ? "remote" : "mount";
        const QString key = link ? "facts /one" : "facts /";
        QVERIFY(mount.command("hang " + key));
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        UnwatchedModel model(&services, nullptr);
        Sys::resetUiThreadCalls();
        model.setPath(a);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QTRY_VERIFY(mount.seen("blocked " + key));
        const auto row = [&] { return model.get(model.indexOf(a + "/" + remote)).toMap(); };
        QVERIFY(!row().isEmpty());
        QVERIFY(!row().value("size").isValid());
        QVERIFY(!row().value("modified").toDateTime().isValid());
        QCOMPARE(row().value("isLink").toBool(), link);
        QCOMPARE(row().value("isFolder").toBool(), !link);
        QVERIFY(model.indexOf(a + "/local") >= 0);
        *now = 6000;
        services.reads->poll();
        QTRY_VERIFY(!row().value("entry").value<Entry>().data()->pending);
        // The same route commit 9's poller uses stays usable while the key is stuck.
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        model.refreshLoaded();
        QTRY_COMPARE(refreshed.count(), 1);
        QTRY_VERIFY(!row().value("entry").value<Entry>().data()->pending);
        QVERIFY(!row().value("size").isValid());
        QVERIFY(mount.command("release " + key));
        QTRY_COMPARE(services.reads->threads(), 0);
        model.refreshLoaded();
        QTRY_COMPARE(refreshed.count(), 2);
        QTRY_VERIFY(row().value("size").isValid());
        QVERIFY(row().value("modified").toDateTime().isValid());
        if (link)
            QCOMPARE(row().value("size").toULongLong(), 7);
        QTRY_COMPARE(services.reads->threads(), 0);
        QCOMPARE(Sys::uiThreadCalls(), quint64(0));
        QVERIFY(mount.stop());
    }

    void moreHungMountsThanSpareThreads() {
        std::vector<std::unique_ptr<HangMount>> mounts;
        for (int i = 0; i < 9; ++i) {
            auto mount = std::make_unique<HangMount>();
            QVERIFY(mount->start());
            QVERIFY(mount->command("hang read /"));
            mounts.push_back(std::move(mount));
        }
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        std::vector<std::unique_ptr<DirectoryModel>> models;
        for (const auto &mount : mounts) {
            auto model = std::make_unique<UnwatchedModel>(&services, nullptr);
            model->setPath(mount->path());
            models.push_back(std::move(model));
        }
        const auto blocked = [&] {
            int count = 0;
            for (const auto &mount : mounts)
                count += mount->seen("blocked read /");
            return count;
        };
        QTRY_COMPARE(blocked(), 6);
        QTRY_COMPARE(services.reads->threads(), 6);
        QTemporaryDir local(testRoot() + "/local-XXXXXX");
        QVERIFY(makeFile(local.filePath("local")));
        UnwatchedModel model(&services, nullptr);
        model.setPath(local.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(names(model), QList<QString>{"local"});
        *now = 6000;
        services.reads->poll();
        for (const auto &remote : models) {
            QTRY_COMPARE(remote->status(), DirectoryModel::Error);
            QCOMPARE(remote->error().value("code").toString(), "not-responding");
        }
        QCOMPARE(blocked(), 6);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        model.refresh();
        QTRY_COMPARE(refreshed.count(), 1);
        for (const auto &mount : mounts)
            QVERIFY(mount->command("release-all"));
        QTRY_COMPARE(services.reads->threads(), 0);
        models.back()->refresh();
        QTRY_COMPARE(models.back()->status(), DirectoryModel::Ready);
        QCOMPARE(names(*models.back()), (QList<QString>{"sub", "one", "two"}));
        QTRY_COMPARE(services.reads->threads(), 0);
        for (const auto &mount : mounts)
            QVERIFY(mount->stop());
    }

    void statStateParsing_data() {
        QTest::addColumn<QByteArray>("stat");
        QTest::addColumn<char>("state");
        QTest::newRow("zombie") << QByteArray("123 (test_hang) Z 1 2 3") << 'Z';
        QTest::newRow("sleeping-name-with-parentheses")
            << QByteArray("123 (a (b) c) D 1 2 3") << 'D';
        QTest::newRow("missing-parenthesis") << QByteArray("123 test_hang Z 1 2") << '\0';
        QTest::newRow("truncated") << QByteArray("123 (test_hang)") << '\0';
        QTest::newRow("missing-space") << QByteArray("123 (test_hang)Z") << '\0';
    }

    void statStateParsing() {
        QFETCH(QByteArray, stat);
        QFETCH(char, state);
        QCOMPARE(stateFromStat(stat), state);
    }

    void processExitsNormallyWithHungRead_data() {
        QTest::addColumn<QString>("key");
        QTest::newRow("open") << QString("open /");
        QTest::newRow("read") << QString("read /");
        QTest::newRow("facts") << QString("facts /one");
    }

    void processExitsNormallyWithHungRead() {
        QFETCH(QString, key);
        HangMount mount;
        QVERIFY2(mount.start(true), mount.process.readAllStandardError().constData());
        // Hold a real scan before asking the child to leave its event loop.
        QVERIFY(mount.command("hang " + key));
        QProcess child;
        const auto release = qScopeGuard([&] { mount.release(); });
        child.start(QCoreApplication::applicationFilePath(), {"--exit-reader", mount.path()});
        QVERIFY(child.waitForStarted(5000));
        QTRY_VERIFY(mount.seen("blocked " + key));
        QCOMPARE(child.write("q"), qint64(1));
        QVERIFY(child.waitForBytesWritten(5000));
        QVERIFY(child.waitForFinished(5000));
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        QCOMPARE(child.exitCode(), 0);
        const auto diagnostics = child.readAllStandardError();
        QVERIFY2(diagnostics.isEmpty(), diagnostics.constData());
        QVERIFY(child.readAllStandardOutput().contains("main-return"));
        QTRY_VERIFY(mount.seen("interrupted " + key));
        QVERIFY(!mount.seen("released " + key));
        QVERIFY(!mount.seen("ok release-all"));
        QVERIFY(mount.stop());
    }

    void uninterruptibleChildEnvironmentPreservesOptions_data() {
        QTest::addColumn<QString>("options");
        QTest::addColumn<bool>("present");
        QTest::newRow("absent") << QString() << false;
        QTest::newRow("empty") << QString() << true;
        QTest::newRow("existing") << QString("halt_on_error=1:allocator_may_return_null=1") << true;
        QTest::newRow("override-last") << QString("detect_leaks=1") << true;
    }

    void uninterruptibleChildEnvironmentPreservesOptions() {
        QFETCH(QString, options);
        QFETCH(bool, present);
        QProcessEnvironment environment;
        if (present)
            environment.insert("ASAN_OPTIONS", options);
        environment.insert("UBSAN_OPTIONS", "halt_on_error=1");
        const auto child = uninterruptibleChildEnvironment(environment);
        QCOMPARE(child.value("ASAN_OPTIONS"),
                 options.isEmpty() ? "detect_leaks=0" : options + ":detect_leaks=0");
        QCOMPARE(child.value("UBSAN_OPTIONS"), "halt_on_error=1");
        QCOMPARE(environment.contains("ASAN_OPTIONS"), present);
        QCOMPARE(environment.value("ASAN_OPTIONS"), options);
    }

    void uninterruptibleReadDoesNotDelayLibraryTeardown() {
        HangMount mount;
        QVERIFY(mount.start());
        QVERIFY(mount.command("hang read /"));
        QProcess child;
        child.setProcessEnvironment(
            uninterruptibleChildEnvironment(QProcessEnvironment::systemEnvironment()));
        const auto release = qScopeGuard([&] { mount.release(); });
        child.start(QCoreApplication::applicationFilePath(), {"--exit-reader", mount.path()});
        QVERIFY(child.waitForStarted(5000));
        QTRY_VERIFY(mount.seen("blocked read /"));
        QCOMPARE(child.write("q"), qint64(1));
        QVERIFY(child.waitForBytesWritten(5000));
        QByteArray output;
        QTRY_VERIFY((output += child.readAllStandardOutput()).contains("main-return"));
        QTRY_COMPARE(processState(child.processId()), 'Z');
        QTRY_VERIFY(hasWaitingReader(child.processId()));
        QVERIFY(!mount.seen("interrupted read /"));
        QVERIFY(!mount.seen("released read /"));
        QVERIFY(mount.command("release read /"));
        QTRY_COMPARE(child.state(), QProcess::NotRunning);
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        QCOMPARE(child.exitCode(), 0);
        const auto diagnostics = child.readAllStandardError();
        QVERIFY2(diagnostics.isEmpty(), diagnostics.constData());
        QVERIFY(mount.stop());
    }

    void crashedOwnerReleasesAndUnmounts() {
        QProcess owner;
        owner.start(QCoreApplication::applicationFilePath(), {"--mount-owner"});
        QVERIFY(owner.waitForStarted(5000));
        QByteArray output;
        QTRY_VERIFY((output += owner.readAllStandardOutput()).contains('\n'));
        const auto path = QString::fromUtf8(output.trimmed());
        QVERIFY(path.startsWith(testRoot() + "/"));
        QVERIFY(mounted(path));
        QProcess reader;
        reader.start(QCoreApplication::applicationFilePath(), {"--exit-reader", path});
        QVERIFY(reader.waitForStarted(5000));
        QTRY_VERIFY((output += owner.readAllStandardOutput()).contains("blocked read /"));
        owner.kill();
        QVERIFY(owner.waitForFinished(5000));
        QTRY_VERIFY(!mounted(path));
        QCOMPARE(reader.write("q"), qint64(1));
        QVERIFY(reader.waitForBytesWritten(5000));
        QVERIFY(reader.waitForFinished(5000));
        QCOMPARE(reader.exitStatus(), QProcess::NormalExit);
        QCOMPARE(reader.exitCode(), 0);
        QVERIFY(cleanupStaleMounts());
    }

    void staleRecoveryReleasesBeforeUnmounting() {
        HangMount mount;
        QVERIFY(mount.start());
        QVERIFY(mount.command("hang read /"));
        ReadPool pool([] { return 0; }, {});
        bool completed = false;
        pool.submit(
            "read", false, this,
            [path = mount.path()](const auto &) { return probe(path, "read"); },
            [&](auto) { completed = true; });
        QTRY_VERIFY(mount.seen("blocked read /"));
        QVERIFY(cleanupStaleMounts());
        QTRY_VERIFY(completed);
        QTRY_COMPARE(pool.threads(), 0);
        QVERIFY(!mounted(mount.path()));
        QTRY_COMPARE(mount.process.state(), QProcess::NotRunning);
        QCOMPARE(mount.process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(mount.process.exitCode(), 0);
        QVERIFY(mount.stop());
    }

    void cleanupTestCase() {
        QVERIFY(cleanupStaleMounts());
        for (const auto &mount : realMounts())
            QVERIFY(!mount.path.startsWith(testRoot().toUtf8() + "/"));
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto arguments = app.arguments();
    if (arguments.size() == 3 && arguments[1] == "--exit-reader")
        return exitReader(app, arguments[2]);
    if (arguments.size() == 2 && arguments[1] == "--mount-owner")
        return mountOwner(app);
    HangTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_hang.moc"
