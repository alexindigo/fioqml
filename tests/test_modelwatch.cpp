// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys.h"
#include "directory/directorymodel.h"
#include <QAbstractItemModelTester>
#include <QProcess>
#include <QScopeGuard>
#include <QtTest>
#include <atomic>
#include <condition_variable>
#include <fcntl.h>
#include <future>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace Fio;

static bool put(const QString &path, const QByteArray &bytes = "data") {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

static QStringList shown(const DirectoryModel &model) {
    QStringList result;
    for (int row = 0; row < model.count(); ++row)
        result.append(model.data(model.index(row), DirectoryModel::NameRole).toString());
    return result;
}

struct Fixture {
    QTemporaryDir folder{qEnvironmentVariable("TMPDIR") + "/modelwatch-XXXXXX"};
    DirectoryServices services;
    DirectoryModel model{&services, nullptr};
    QAbstractItemModelTester tester{&model, QAbstractItemModelTester::FailureReportingMode::QtTest};
    std::atomic<int> full = 0;
    std::atomic<int> named = 0;
    Fixture() {
        services.gatherInterval = 0;
        services.scan = [this](const auto &path, const auto &mounts, const auto &options) {
            options.names.isEmpty() ? ++full : ++named;
            return scanFolder(path, mounts, options);
        };
    }
    QString path(const QString &name = {}) const {
        return name.isEmpty() ? folder.path() : folder.filePath(name);
    }
    void drain() { services.hub->setPausedForTest(false); }
};

struct Gate {
    std::mutex mutex;
    std::condition_variable condition;
    std::atomic<int> entered = 0;
    int permits = 0;
    bool stopped = false;
    void wait() {
        std::unique_lock lock(mutex);
        const int step = ++entered;
        condition.wait(lock, [&] { return stopped || permits >= step; });
    }
    void allow(int step) {
        std::lock_guard lock(mutex);
        permits = step;
        condition.notify_all();
    }
    void release() {
        std::lock_guard lock(mutex);
        stopped = true;
        condition.notify_all();
    }
};

class MountSource final : public MountTable::Source {
public:
    std::mutex mutex;
    std::condition_variable condition;
    QByteArray text = "1 0 0:1 / / rw - mystery disk rw\n";
    bool changed = false;
    bool stopped = false;
    std::optional<QByteArray> read() override {
        std::lock_guard lock(mutex);
        return text;
    }
    bool waitForChange() override {
        std::unique_lock lock(mutex);
        condition.wait(lock, [&] { return changed || stopped; });
        return !stopped && std::exchange(changed, false);
    }
    void interrupt() override {
        std::lock_guard lock(mutex);
        stopped = true;
        condition.notify_all();
    }
    void replace(QByteArray value) {
        std::lock_guard lock(mutex);
        text = std::move(value);
        changed = true;
        condition.notify_all();
    }
};

static QTimer *pollTimer(const DirectoryModel &model) {
    for (auto timer : model.findChildren<QTimer *>("fioqml-poll"))
        if (timer->isActive())
            return timer;
    return nullptr;
}

static bool tick(QTimer *timer) {
    if (!timer)
        return false;
    timer->stop();
    return QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection);
}

static bool runMount(const QStringList &arguments) {
    QProcess process;
    process.start("timeout", QStringList{"5", "sudo", "-n"} + arguments);
    return process.waitForFinished(6000) && process.exitStatus() == QProcess::NormalExit &&
           process.exitCode() == 0;
}

static int watchLimitChild() {
    QFile quota("/proc/sys/user/max_inotify_watches");
    if (!quota.open(QIODevice::WriteOnly) || quota.write("1\n") != 2)
        return 10;
    quota.close();
    QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/modelwatch-limit-XXXXXX");
    if (!folder.isValid())
        return 11;
    DirectoryServices services;
    services.pollInterval = 60000;
    DirectoryModel model(&services, nullptr);
    model.setPath(folder.path());
    if (!QTest::qWaitFor([&] { return model.status() == DirectoryModel::Ready; }) ||
        model.watching() != DirectoryModel::Polling || !pollTimer(model))
        return 12;
    if (!put(folder.filePath("later")) || !tick(pollTimer(model)) ||
        !QTest::qWaitFor([&] { return shown(model) == QStringList{"later"}; }))
        return 13;
    model.setWatch(false);
    return !pollTimer(model) && services.hub->watches() == 0 &&
                   QTest::qWaitFor([&] { return services.hub->threads() == 0; })
               ? 0
               : 14;
}

class ModelWatchTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { QVERIFY(!qEnvironmentVariable("TMPDIR").isEmpty()); }

    void idleAndSwitching() {
        Fixture f;
        QCOMPARE(f.model.watching(), DirectoryModel::Off);
        QCOMPARE(f.services.hub->watches(), 0);
        QCOMPARE(f.services.hub->threads(), 0);
        QVERIFY(f.model.findChildren<QTimer *>().isEmpty());
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(f.model.watching(), DirectoryModel::Live);
        QVERIFY(f.services.hub->watches() > 0);
        QVERIFY(f.model.findChildren<QTimer *>().isEmpty());
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        f.model.setWatch(false);
        QCOMPARE(f.model.watching(), DirectoryModel::Off);
        QCOMPARE(f.services.hub->watches(), 0);
        QTRY_COMPARE(f.services.hub->threads(), 0);
        QVERIFY(f.model.findChildren<QTimer *>().isEmpty());
        QVERIFY(put(f.path("later")));
        f.drain();
        QCoreApplication::processEvents();
        QCOMPARE(f.model.count(), 0);
        QCOMPARE(refreshed.count(), 0);
        f.model.setWatch(true);
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(shown(f.model), QStringList{"later"});
        QCOMPARE(f.model.watching(), DirectoryModel::Live);
        f.model.setPath("");
        QCOMPARE(f.model.watching(), DirectoryModel::Off);
        QCOMPARE(f.services.hub->watches(), 0);
        QTRY_COMPARE(f.services.hub->threads(), 0);
        QVERIFY(f.model.findChildren<QTimer *>().isEmpty());
    }

    void firstEventStartsGatherWithoutRestarting() {
        Fixture f;
        f.services.gatherInterval = 60000;
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QVERIFY(put(f.path("one")));
        f.drain();
        QTRY_COMPARE(f.model.findChildren<QTimer *>().size(), 1);
        const auto timer = f.model.findChildren<QTimer *>().first();
        const auto id = timer->timerId();
        QCOMPARE(timer->interval(), 60000);
        QVERIFY(put(f.path("two")));
        f.drain();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCOMPARE(timer->timerId(), id);
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        QVERIFY(tick(timer));
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(shown(f.model), (QStringList{"one", "two"}));
        QCOMPARE(f.named.load(), 1);
        QCOMPARE(f.full.load(), 1);
    }

    void pollingStartsAtReadEndAndUsesExistingEvents() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/modelwatch-XXXXXX");
        auto source = std::make_shared<MountSource>();
        DirectoryServices services(nullptr, {}, {}, source);
        services.pollInterval = 60000;
        services.gatherInterval = 0;
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        gate->allow(1);
        services.scan = [gate](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            gate->wait();
            return result;
        };
        DirectoryModel model(&services, nullptr);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(model.watching(), DirectoryModel::Polling);
        QVERIFY(pollTimer(model));
        QCOMPARE(pollTimer(model)->interval(), 60000);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        QVERIFY(tick(pollTimer(model)));
        QTRY_COMPARE(gate->entered.load(), 2);
        QVERIFY(model.refreshing());
        QVERIFY(!pollTimer(model));
        gate->allow(2);
        QTRY_COMPARE(refreshed.count(), 1);
        QTRY_VERIFY(pollTimer(model));
        QVERIFY(put(folder.filePath("event")));
        services.hub->setPausedForTest(false);
        QTRY_COMPARE(gate->entered.load(), 3);
        QVERIFY(!pollTimer(model));
        gate->allow(3);
        QTRY_COMPARE(refreshed.count(), 2);
        QCOMPARE(shown(model), QStringList{"event"});
        QVERIFY(pollTimer(model));
        model.setWatch(false);
        QVERIFY(!pollTimer(model));
        QTRY_COMPARE(services.hub->threads(), 0);
        QTRY_VERIFY(model.findChildren<QTimer *>().isEmpty());
    }

    void failedRegistrationPollsLocalFolder() {
        Fixture f;
        f.services.pollInterval = 60000;
        f.services.scan = [](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            if (result.watches)
                result.watches->installChain({{}, false, ENOSPC});
            return result;
        };
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(f.model.watching(), DirectoryModel::Polling);
        QVERIFY(pollTimer(f.model));
        // A contents watch that succeeded is still used in Polling mode.
        QVERIFY(put(f.path("event")));
        f.drain();
        QTRY_COMPARE(shown(f.model), QStringList{"event"});
        QCOMPARE(f.model.watching(), DirectoryModel::Polling);
        f.model.setWatch(false);
        QCOMPARE(f.services.hub->watches(), 0);
        QVERIFY(!pollTimer(f.model));
    }

    void folderBelowDeniedParentStaysLive() {
        Fixture f;
        QVERIFY(QDir().mkpath(f.path("closed/folder")));
        const auto parent = f.path("closed").toUtf8();
        const auto reopen = qScopeGuard([&] { ::chmod(parent.constData(), 0700); });
        QCOMPARE(::chmod(parent.constData(), 0111), 0);
        f.model.setPath(f.path("closed/folder"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(f.model.watching(), DirectoryModel::Live);
        QVERIFY(!pollTimer(f.model));
        QVERIFY(put(f.path("closed/folder/event")));
        f.drain();
        QTRY_COMPARE(shown(f.model), QStringList{"event"});
        QCOMPARE(f.model.watching(), DirectoryModel::Live);
    }

    void searchPermissionLostAndRegained_data() {
        QTest::addColumn<bool>("named");
        QTest::newRow("watched") << false;
        QTest::newRow("named") << true;
    }
    void searchPermissionLostAndRegained() {
        QFETCH(bool, named);
        Fixture f;
        const auto folder = QFile::encodeName(f.path("shown"));
        QCOMPARE(::mkdir(folder.constData(), 0700), 0);
        QVERIFY(put(f.path("shown/one")));
        // Without a watch only the named read below looks at the folder.
        f.model.setWatch(!named);
        f.model.setPath(f.path("shown"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QTRY_VERIFY(!f.model.refreshing() && !f.model.arranging());
        QCOMPARE(f.model.watching(), named ? DirectoryModel::Off : DirectoryModel::Live);
        QVERIFY(f.model.canWrite());
        bool writableWhenStale = false;
        connect(&f.model, &DirectoryModel::stateChanged, this,
                [&] { writableWhenStale |= f.model.stale() && f.model.canWrite(); });
        const int reads = f.full;
        const auto look = [&] {
            if (named)
                f.model.recheck({"one"}, [] {});
        };
        const auto reopen = qScopeGuard([&] { ::chmod(folder.constData(), 0700); });
        QCOMPARE(::chmod(folder.constData(), 0400), 0);
        look();
        QTRY_VERIFY(f.model.stale());
        QTRY_VERIFY(!f.model.refreshing() && !f.model.arranging());
        QCOMPARE(f.model.refreshError().value("code").toString(), "permission");
        QVERIFY(!f.model.canWrite());
        QVERIFY(!writableWhenStale);
        QCOMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(f.model.loadedPath(), Location(f.path("shown")));
        QCOMPARE(shown(f.model), QStringList{"one"});
        QCOMPARE(::chmod(folder.constData(), 0700), 0);
        look();
        QTRY_VERIFY(!f.model.stale());
        QVERIFY(f.model.refreshError().isEmpty());
        QVERIFY(f.model.canWrite());
        QCOMPARE(shown(f.model), QStringList{"one"});
        QCOMPARE(f.named.load(), named ? 2 : 0);
        QCOMPARE(f.full.load() == reads, named);
        if (!named) {
            QCOMPARE(f.model.watching(), DirectoryModel::Live);
            QVERIFY(put(f.path("shown/two")));
            QTRY_COMPARE(shown(f.model), (QStringList{"one", "two"}));
        }
    }

    void realWatchLimitFallsBackToPolling() {
        QProcess child;
        child.start("timeout", {"15", "unshare", "-Ur", QCoreApplication::applicationFilePath(),
                                "--watch-limit-child"});
        QVERIFY(child.waitForFinished(20000));
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        QVERIFY2(child.exitCode() == 0, child.readAllStandardError().constData());
    }

    void initialUnwatchedReadEnablingWatchRereads() {
        Fixture f;
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.scan = [gate](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            gate->wait();
            return result;
        };
        f.model.setWatch(false);
        f.model.setPath(f.path());
        QTRY_COMPARE(gate->entered.load(), 1);
        f.model.setWatch(true);
        gate->release();
        QTRY_COMPARE(f.model.watching(), DirectoryModel::Live);
        QCOMPARE(gate->entered.load(), 2);
    }

    void mountChangesAffectOnlyCoveringOrDirectChildren() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/modelwatch-XXXXXX");
        auto source = std::make_shared<MountSource>();
        const QByteArray root = "1 0 0:1 / / rw - ext4 disk rw\n";
        source->text = root;
        DirectoryServices services(nullptr, {}, {}, source);
        services.gatherInterval = 0;
        services.pollInterval = 60000;
        DirectoryModel model(&services, nullptr);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(model.watching(), DirectoryModel::Live);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        QSignalSpy changed(services.mounts.get(), &MountTable::changed);
        source->replace(root + "2 1 0:2 / /unrelated rw - tmpfs x rw\n");
        QTRY_COMPARE(changed.count(), 1);
        QCoreApplication::processEvents();
        QCOMPARE(refreshed.count(), 0);
        source->replace(root + "3 1 0:3 / " + folder.path().toUtf8() + "/child rw - tmpfs x rw\n");
        QTRY_COMPARE(refreshed.count(), 1);
        source->replace(root + "3 1 0:3 / " + folder.path().toUtf8() +
                        "/child/deeper rw - tmpfs x rw\n");
        QTRY_COMPARE(refreshed.count(), 2); // Direct child removed.
        source->replace(root + "4 1 0:4 / " + folder.path().toUtf8() +
                        "/child/deeper rw - tmpfs x rw\n");
        QTRY_COMPARE(changed.count(), 4);
        QCoreApplication::processEvents();
        QCOMPARE(refreshed.count(), 2);
        source->replace("1 0 0:1 / / rw - mystery disk rw\n");
        QTRY_COMPARE(refreshed.count(), 3);
        QCOMPARE(model.watching(), DirectoryModel::Polling);
        QVERIFY(pollTimer(model));
        source->replace(root);
        QTRY_COMPARE(refreshed.count(), 4);
        QCOMPARE(model.watching(), DirectoryModel::Live);
        QVERIFY(!pollTimer(model));
    }

    void namedReadDoesNotAcknowledgeWholeMountTable() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/modelwatch-XXXXXX");
        auto source = std::make_shared<MountSource>();
        source->text = "1 0 0:1 / / rw - ext4 disk rw\n";
        DirectoryServices services(nullptr, {}, {}, source);
        services.gatherInterval = 0;
        services.pollInterval = 60000;
        auto full = std::make_shared<std::atomic<int>>(0);
        auto named = std::make_shared<std::atomic<int>>(0);
        services.scan = [full, named](const auto &path, const auto &mounts, const auto &options) {
            options.names.isEmpty() ? ++*full : ++*named;
            return scanFolder(path, mounts, options);
        };
        DirectoryModel model(&services, nullptr);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(model.watching(), DirectoryModel::Live);
        // Publication can precede notification: a named job sees the new
        // snapshot before the model hears that the covering mount changed.
        const QSignalBlocker delayedNotification(services.mounts.get());
        source->replace("1 0 0:1 / / rw - mystery disk rw\n");
        QTRY_COMPARE(services.mounts->snapshot()->first().filesystem, "mystery");
        QVERIFY(put(folder.filePath("named")));
        services.hub->setPausedForTest(false);
        QTRY_COMPARE(model.watching(), DirectoryModel::Polling);
        QCOMPARE(shown(model), QStringList{"named"});
        QCOMPARE(named->load(), 1);
        QCOMPARE(full->load(), 2);
        QVERIFY(pollTimer(model));
    }

    void realMountAppearingInsideTriggersRead() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("mount")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        const auto old = f.model.get(0).toMap().value("entry").value<Entry>();
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        bool mounted = false;
        const auto cleanup = qScopeGuard([&] {
            f.model.setWatch(false);
            if (mounted)
                QVERIFY(runMount({"umount", f.path("mount")}) ||
                        runMount({"umount", "-l", f.path("mount")}));
        });
        QVERIFY(runMount({"mount", "-t", "tmpfs", "tmpfs", f.path("mount")}));
        mounted = true;
        QTRY_VERIFY(!refreshed.isEmpty());
        auto entry = f.model.get(0).toMap().value("entry").value<Entry>();
        QVERIFY(entry.data()->own);
        QVERIFY(old.data()->own);
        QVERIFY(entry.data()->own->device != old.data()->own->device);
        const int reads = refreshed.count();
        QVERIFY(runMount({"umount", f.path("mount")}));
        mounted = false;
        QTRY_VERIFY(refreshed.count() > reads);
        QCOMPARE(f.model.get(0).toMap().value("entry").value<Entry>().data()->own->device,
                 old.data()->own->device);
        QTRY_COMPARE(f.services.reads->threads(), 0);
    }

    void namedUpdatesPreserveSelectionAndFailureStatus() {
        Fixture f;
        QVERIFY(put(f.path("kept")));
        QVERIFY(put(f.path("gone")));
        Sys::resetUiThreadCalls();
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QPersistentModelIndex selected(f.model.index(f.model.indexOf(f.path("kept"))));
        f.model.setPath(f.path("missing"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Error);
        const auto failed = f.model.error();
        const int full = f.full;
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        bool observed = false;
        connect(&f.model, &DirectoryModel::refreshed, this, [&] {
            observed = shown(f.model) == QStringList{"added", "kept"} &&
                       selected.data(DirectoryModel::SizeRole).toULongLong() == 7 &&
                       !f.model.refreshing();
        });
        QVERIFY(put(f.path("kept"), "changed"));
        QVERIFY(put(f.path("added")));
        QVERIFY(QFile::remove(f.path("gone")));
        f.drain();
        QTRY_COMPARE(refreshed.count(), 1);
        QVERIFY(observed);
        QCOMPARE(f.full.load(), full);
        QCOMPARE(f.named.load(), 1);
        QVERIFY(selected.isValid());
        QCOMPARE(f.model.status(), DirectoryModel::Error);
        QCOMPARE(f.model.error(), failed);
        QCOMPARE(f.model.loadedPath(), Location(f.path()));
        QCOMPARE(f.model.watching(), DirectoryModel::Live);
        QCOMPARE(Sys::uiThreadCalls(), quint64(0));
    }

    void scanJobReleasesCapturedInputs() {
        Fixture f;
        auto lifetime = std::make_shared<int>(1);
        const std::weak_ptr<int> observer(lifetime);
        f.services.scan = [lifetime](const auto &path, const auto &mounts, const auto &options) {
            return scanFolder(path, mounts, options);
        };
        lifetime.reset();
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        f.services.scan = scanFolder;
        QTRY_VERIFY(observer.expired());
        QTRY_COMPARE(f.services.reads->threads(), 0);
    }

    void eventBetweenWatchAndReadIsNotLost() {
        Fixture f;
        auto inserted = std::make_shared<std::atomic<bool>>(false);
        f.services.scan = [inserted, path = f.path("late")](const auto &folder, const auto &mounts,
                                                            const auto &options) {
            auto copy = options;
            if (options.names.isEmpty())
                copy.readNext = [inserted, path](DIR *directory) {
                    auto item = Sys::readDirectory(directory);
                    if (!item && !inserted->exchange(true))
                        if (!put(path))
                            errno = EIO;
                    return item;
                };
            return scanFolder(folder, mounts, copy);
        };
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QTRY_COMPARE(shown(f.model), QStringList{"late"});
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(f.model.watching(), DirectoryModel::Live);
    }

    void busyUiCollapsesFiveThousandNames() {
        Fixture f;
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        for (int i = 0; i < 5000; ++i)
            QVERIFY(put(f.path(QString::number(i))));
        f.drain();
        QTRY_COMPARE(f.model.count(), 5000);
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(f.full.load(), 2);
        QCOMPARE(f.named.load(), 0);
    }

    void realOverflowRescans() {
        QFile limit("/proc/sys/fs/inotify/max_queued_events");
        QVERIFY(limit.open(QIODevice::ReadOnly));
        const int count = limit.readAll().trimmed().toInt();
        QVERIFY(count > 0);
        Fixture f;
        f.model.setPath(f.path());
        QTRY_COMPARE_WITH_TIMEOUT(f.model.status(), DirectoryModel::Ready, 30000);
        f.services.hub->setPausedForTest(true);
        for (int i = 0; i <= count; ++i)
            QVERIFY(put(f.path(QString::number(i))));
        f.drain();
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        QTRY_COMPARE_WITH_TIMEOUT(f.model.count(), count + 1, 30000);
        QTRY_COMPARE_WITH_TIMEOUT(refreshed.count(), 1, 30000);
        QCOMPARE(f.full.load(), 2);
    }

    void replacedFolderParentAndRedirectedLink_data() {
        QTest::addColumn<int>("kind");
        QTest::newRow("folder-replaced") << 0;
        QTest::newRow("parent-away-and-back") << 1;
        QTest::newRow("link-redirected") << 2;
    }

    void replacedFolderParentAndRedirectedLink() {
        QFETCH(int, kind);
        Fixture f;
        QVERIFY(QDir().mkpath(f.path("parent/child")));
        QVERIFY(QDir().mkpath(f.path("other/child")));
        QVERIFY(put(f.path("parent/child/old")));
        QVERIFY(put(f.path("other/child/new")));
        QVERIFY(::symlink("parent", f.path("link").toUtf8().constData()) == 0);
        const auto path = f.path(kind == 2 ? "link/child" : "parent/child");
        f.model.setPath(path);
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(shown(f.model), QStringList{"old"});
        if (kind == 0) {
            QVERIFY(QDir().rename(f.path("parent/child"), f.path("parent/away")));
            QVERIFY(QDir().rename(f.path("other/child"), f.path("parent/child")));
        } else if (kind == 1) {
            QVERIFY(QDir().rename(f.path("parent"), f.path("away")));
            QVERIFY(QFile::remove(f.path("away/child/old")));
            QVERIFY(put(f.path("away/child/new")));
            QVERIFY(QDir().rename(f.path("away"), f.path("parent")));
        } else {
            QVERIFY(::symlink("other", f.path("next").toUtf8().constData()) == 0);
            QVERIFY(::rename(f.path("next").toUtf8().constData(),
                             f.path("link").toUtf8().constData()) == 0);
        }
        f.drain();
        QTRY_COMPARE(shown(f.model), QStringList{"new"});
        QCOMPARE(f.model.loadedPath(), Location(path));
        QCOMPARE(f.model.watching(), DirectoryModel::Live);
        QVERIFY(f.full.load() >= 2);
    }

    void namedRecheckDetectsReplacedFolder() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("folder")));
        QVERIFY(put(f.path("folder/old")));
        // Exercise the same scan contract without relying on a chain event:
        // an opened folder's identity changes before a named job can open it.
        auto first =
            std::async(std::launch::async, [&] {
                return scanFolder(Location(f.path("folder")), *f.services.mounts->snapshot());
            }).get();
        QVERIFY(first.folderFacts);
        QVERIFY(QDir().rename(f.path("folder"), f.path("away")));
        QVERIFY(QDir().mkdir(f.path("folder")));
        QVERIFY(put(f.path("folder/new")));
        ScanOptions options;
        options.names = {"old"};
        options.expectedFolder = first.folderFacts;
        const auto result = std::async(std::launch::async, [&] {
                                return scanFolder(Location(f.path("folder")), {}, options);
                            }).get();
        QVERIFY(result.rescan);
        QVERIFY(result.entries.isEmpty());
    }

    void namedIdentityMismatchRequestsFullRead() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("folder")));
        QVERIFY(put(f.path("folder/old")));
        auto swapped = std::make_shared<std::atomic<bool>>(false);
        auto mismatch = std::make_shared<std::atomic<bool>>(false);
        f.services.scan = [swapped, mismatch, path = f.path("folder"), away = f.path("away")](
                              const auto &folder, const auto &mounts, const auto &options) {
            if (!options.names.isEmpty() && !swapped->exchange(true)) {
                if (!QDir().rename(path, away) || !QDir().mkdir(path) || !put(path + "/new")) {
                    ScanResult failed;
                    failed.error = {"unavailable", folder, {}};
                    return failed;
                }
            }
            auto result = scanFolder(folder, mounts, options);
            if (result.rescan)
                *mismatch = true;
            return result;
        };
        f.model.setPath(f.path("folder"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QVERIFY(put(f.path("folder/old"), "trigger"));
        f.drain();
        QTRY_COMPARE(shown(f.model), QStringList{"new"});
        QVERIFY(mismatch->load());
        QCOMPARE(f.model.watching(), DirectoryModel::Live);
    }

    void steadyNamedChangesPublishEveryResult() {
        Fixture f;
        QVERIFY(put(f.path("item"), "0"));
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.scan = [gate](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            if (!options.names.isEmpty())
                gate->wait();
            return result;
        };
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        QVERIFY(put(f.path("item"), "xx"));
        for (int step = 1; step <= 20; ++step) {
            f.drain();
            QTRY_COMPARE(gate->entered.load(), step);
            // This event must queue behind this read, not discard its answer.
            QVERIFY(put(f.path("item"), QByteArray(step + 2, 'x')));
            f.drain();
            gate->allow(step);
            QTRY_COMPARE(refreshed.count(), step);
            QCOMPARE(f.model.get(0).toMap().value("size").toInt(), step + 1);
        }
        gate->release();
        QTRY_COMPARE(refreshed.count(), 21);
        QCOMPARE(f.model.get(0).toMap().value("size").toInt(), 22);
    }

    void cancelledSetupCannotRestoreWatching_data() {
        QTest::addColumn<bool>("beforeInstall");
        QTest::newRow("before-install") << true;
        QTest::newRow("after-install") << false;
    }

    void cancelledSetupCannotRestoreWatching() {
        QFETCH(bool, beforeInstall);
        Fixture f;
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.scan = [gate, beforeInstall](const auto &path, const auto &mounts,
                                                const auto &options) {
            if (beforeInstall)
                gate->wait();
            auto result = scanFolder(path, mounts, options);
            if (!beforeInstall)
                gate->wait();
            return result;
        };
        f.model.setPath(f.path());
        QTRY_COMPARE(gate->entered.load(), 1);
        QCOMPARE(f.services.hub->watches() > 0, !beforeInstall);
        f.model.setWatch(false);
        QCOMPARE(f.services.hub->watches(), 0);
        gate->allow(1);
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(f.model.watching(), DirectoryModel::Off);
        QCOMPARE(f.services.hub->watches(), 0);
        gate->release();
        f.model.setWatch(true);
        QTRY_COMPARE(f.model.watching(), DirectoryModel::Live);
    }

    void watchingTravelsWithProjectedRows() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/modelwatch-XXXXXX");
        QVERIFY(QDir().mkdir(folder.filePath("A")));
        QVERIFY(QDir().mkdir(folder.filePath("B")));
        QVERIFY(put(folder.filePath("A/local")));
        QVERIFY(put(folder.filePath("B/polled")));
        auto source = std::make_shared<MountSource>();
        source->text = "1 0 0:1 / / rw - ext4 disk rw\n2 1 0:2 / " + folder.filePath("B").toUtf8() +
                       " rw - mystery disk rw\n";
        auto gate = std::make_shared<Gate>();
        DirectoryServices services(nullptr, {}, {}, source, [gate](auto input) {
            gate->wait();
            return ProjectionWorker::calculateListing(std::move(input));
        });
        const auto release = qScopeGuard([&] { gate->release(); });
        services.pollInterval = 60000;
        DirectoryModel model(&services, nullptr);
        model.setPath(folder.filePath("A"));
        gate->allow(1);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(model.watching(), DirectoryModel::Live);
        model.setPath(folder.filePath("B"));
        QTRY_COMPARE(gate->entered.load(), 2);
        QCOMPARE(shown(model), QStringList{"local"});
        QCOMPARE(model.watching(), DirectoryModel::Live);
        QVERIFY(!pollTimer(model));
        bool observed = false;
        connect(&model, &DirectoryModel::modelReset, this, [&] {
            observed = shown(model) == QStringList{"polled"} &&
                       model.watching() == DirectoryModel::Polling;
        });
        gate->allow(2);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QVERIFY(observed);
        QVERIFY(pollTimer(model));
        gate->release();
        model.setPath(folder.filePath("A"));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(shown(model), QStringList{"local"});
        QCOMPARE(model.watching(), DirectoryModel::Live);
        QVERIFY(!pollTimer(model));
    }

    void queuedOldFolderEventsDoNotRefreshNewFolder() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("A")));
        QVERIFY(QDir().mkdir(f.path("B")));
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.scan = [gate, target = Location(f.path("B"))](
                              const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            if (path == target)
                gate->wait();
            return result;
        };
        f.model.setPath(f.path("A"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        f.model.setPath(f.path("B"));
        QTRY_COMPARE(gate->entered.load(), 1);
        QVERIFY(put(f.path("A/changed")));
        f.drain();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCoreApplication::processEvents();
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        gate->release();
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QTRY_COMPARE(f.services.reads->threads(), 0);
        QCoreApplication::processEvents();
        QCOMPARE(f.model.loadedPath(), Location(f.path("B")));
        QCOMPARE(f.model.count(), 0);
        QCOMPARE(refreshed.count(), 0);
        QCOMPARE(gate->entered.load(), 1);
    }

    void navigationDropsOutdatedSetupBeforeReadReturns() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("A")));
        QVERIFY(QDir().mkdir(f.path("B")));
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        std::shared_ptr<FolderWatch> candidate;
        f.services.scan = [gate, &candidate, target = Location(f.path("B"))](
                              const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            if (path == target) {
                candidate = result.watches;
                gate->wait();
            }
            return result;
        };
        f.model.setPath(f.path("A"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        f.model.setPath(f.path("B"));
        QTRY_COMPARE(gate->entered.load(), 1);
        QVERIFY(candidate);
        QVERIFY(candidate->complete());
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        f.model.setPath(f.path("A"));
        QVERIFY(!candidate->complete());
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(f.model.watching(), DirectoryModel::Live);
        gate->release();
        QTRY_COMPARE(f.services.reads->threads(), 0);
        QCOMPARE(f.model.loadedPath(), Location(f.path("A")));
        QCOMPARE(f.model.status(), DirectoryModel::Ready);
    }

    void namedResultCannotCrossNavigation() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("A")));
        QVERIFY(QDir().mkdir(f.path("B")));
        QVERIFY(put(f.path("A/item")));
        QVERIFY(put(f.path("B/other")));
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.scan = [gate](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            if (!options.names.isEmpty())
                gate->wait();
            return result;
        };
        f.model.setPath(f.path("A"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QVERIFY(put(f.path("A/item"), "new"));
        f.drain();
        QTRY_COMPARE(gate->entered.load(), 1);
        f.model.setPath(f.path("B"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        gate->release();
        QTRY_COMPARE(f.services.reads->threads(), 0);
        QCOMPARE(shown(f.model), QStringList{"other"});
        QVERIFY(!f.model.refreshing());
        QCOMPARE(f.model.loadedPath(), Location(f.path("B")));
    }

    void namedReadRespectsInterveningRename() {
        Fixture f;
        QVERIFY(put(f.path("old")));
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.scan = [gate](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            if (!options.names.isEmpty())
                gate->wait();
            return result;
        };
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        const auto before = f.model.get(0).toMap().value("entry").value<Entry>();
        QVERIFY(put(f.path("old"), "changed"));
        f.drain();
        QTRY_COMPARE(gate->entered.load(), 1);
        auto data = *before.data();
        data.name = "new";
        data.location = Location(f.path("new"));
        QVERIFY(QFile::rename(f.path("old"), f.path("new")));
        QSignalSpy renamed(&f.model, &DirectoryModel::entryRenamed);
        f.model.applyEntryRenamed(before, Entry::fromData(data));
        QTRY_COMPARE(renamed.count(), 1);
        bool oldReturned = false;
        connect(&f.model, &DirectoryModel::countsChanged, this,
                [&] { oldReturned |= shown(f.model).contains("old"); });
        f.drain();
        gate->release();
        QTRY_COMPARE(f.model.get(0).toMap().value("size").toInt(), 7);
        QTRY_VERIFY(!f.model.refreshing());
        QCOMPARE(shown(f.model), QStringList{"new"});
        QVERIFY(!oldReturned);
        QCOMPARE(renamed.count(), 1);
    }

    void namedDeferredFactsDoNotCancelOtherNames() {
        Fixture f;
        QVERIFY(put(f.path("a")));
        QVERIFY(put(f.path("b")));
        auto gateA = std::make_shared<Gate>();
        auto gateB = std::make_shared<Gate>();
        gateA->allow(1);
        const auto release = qScopeGuard([&] {
            gateA->release();
            gateB->release();
        });
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        services.gatherInterval = 0;
        services.scan = [](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            for (auto &entry : result.entries) {
                auto data = *entry.data();
                data.own->type = S_IFLNK;
                data.linkText = "/target";
                data.pending = true;
                data.target.reset();
                entry = Entry::fromData(data);
                result.deferred.append(
                    {"/facts-" + data.name, {{entry, Location("/target"), {}, true, 0}}});
            }
            return result;
        };
        services.deferred = [gateA, gateB](const auto &group, const auto &, const auto &) {
            (group.key == "/facts-a" ? gateA : gateB)->wait();
            auto data = *group.entries.first().entry.data();
            data.pending = false;
            data.target = EntryFacts{2, 3, S_IFREG, {}, 77, FileTime{88, 0}};
            ScanResult result;
            result.entries = {Entry::fromData(data)};
            return result;
        };
        DirectoryModel model(&services, nullptr);
        model.setPath(f.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        const auto row = [&](const QString &name) {
            return model.get(model.indexOf(f.path(name))).toMap();
        };
        QTRY_COMPARE(row("a").value("size").toInt(), 77);
        QTRY_COMPARE(gateB->entered.load(), 1);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        QVERIFY(put(f.path("a"), "changed"));
        services.hub->setPausedForTest(false);
        QTRY_COMPARE(refreshed.count(), 1);
        QTRY_COMPARE(gateA->entered.load(), 2);
        QCOMPARE(row("a").value("size").toInt(), 77);
        QVERIFY(row("a").value("entry").value<Entry>().data()->pending);
        gateB->release();
        QTRY_COMPARE(row("b").value("size").toInt(), 77);
        *now = 6000;
        services.reads->poll();
        QTRY_VERIFY(!row("a").value("entry").value<Entry>().data()->pending);
        QCOMPARE(row("a").value("size").toInt(), 77);
        QCOMPARE(row("b").value("size").toInt(), 77);
        gateA->release();
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void namedDeferredGroupsContinueAndDropSupersededName() {
        Fixture f;
        QVERIFY(put(f.path("item")));
        auto gate = std::make_shared<Gate>();
        auto calls = std::make_shared<std::atomic<int>>(0);
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.scan = [](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            for (auto &entry : result.entries) {
                auto data = *entry.data();
                data.own->type = S_IFLNK;
                data.linkText = "/target";
                data.pending = true;
                data.target.reset();
                entry = Entry::fromData(data);
                result.deferred.append({"/facts", {{entry, Location("/target"), {}, true, 0}}});
            }
            return result;
        };
        f.services.deferred = [gate, calls](const auto &group, const auto &, const auto &) {
            const int call = ++*calls;
            if (call == 1)
                gate->wait();
            ScanResult result;
            auto data = *group.entries.first().entry.data();
            if (call == 2) {
                result.deferred = {{"/next", group.entries}};
                result.entries = {Entry::fromData(data)};
            } else {
                data.pending = false;
                data.target = EntryFacts{2, 3, S_IFREG, {}, call == 1 ? 77u : 88u, FileTime{88, 0}};
                result.entries = {Entry::fromData(data)};
            }
            return result;
        };
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QTRY_COMPARE(gate->entered.load(), 1);
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        QVERIFY(put(f.path("item"), "new"));
        f.drain();
        QTRY_COMPARE(refreshed.count(), 1);
        bool sawOldFacts = false;
        connect(&f.model, &DirectoryModel::countsChanged, this,
                [&] { sawOldFacts |= f.model.get(0).toMap().value("size").toInt() == 77; });
        gate->release();
        QTRY_COMPARE(f.model.get(0).toMap().value("size").toInt(), 88);
        QCOMPARE(calls->load(), 3);
        QVERIFY(!sawOldFacts);
        QVERIFY(!f.model.get(0).toMap().value("entry").value<Entry>().data()->pending);
        QTRY_COMPARE(f.services.reads->threads(), 0);
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().contains("--watch-limit-child"))
        return watchLimitChild();
    ModelWatchTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_modelwatch.moc"
