// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys.h"
#include "directory/pathwatcher.h"
#include "directory/watchsupport.h"
#include <QProcess>
#include <QScopeGuard>
#include <QtTest>
#include <atomic>
#include <condition_variable>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace Fio;

static bool put(const QString &path, const QByteArray &bytes = "data") {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

static QTimer *timer(const QObject &owner, const char *name = "fioqml-poll") {
    for (auto candidate : owner.findChildren<QTimer *>(QString::fromLatin1(name)))
        if (candidate->isActive())
            return candidate;
    return nullptr;
}

static bool tick(QTimer *timer) {
    if (!timer)
        return false;
    timer->stop();
    return QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection);
}

struct Fixture {
    QTemporaryDir folder{qEnvironmentVariable("TMPDIR") + "/pathwatcher-XXXXXX"};
    DirectoryServices services;
    PathWatcher watcher{&services, nullptr};
    Fixture() {
        services.gatherInterval = 0;
        services.pollInterval = 60000;
    }
    QString path(const QString &name = "item") const { return folder.filePath(name); }
    void drain() { services.hub->setPausedForTest(false); }
};

// The first reading of the mount table is announced as well, and makes each path look again.
static bool lookedAgain(DirectoryServices &services, const PathWatcher &watcher,
                        const QSignalSpy &mountsChanged) {
    const auto quiet = [&] {
        return !timer(watcher, "fioqml-gather") && services.reads->threads() == 0;
    };
    return QTest::qWaitFor(
        [&] {
            if (mountsChanged.isEmpty() || !quiet())
                return false;
            // Answers are posted before their thread is gone.
            QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
            return quiet();
        },
        30000);
}

struct Gate {
    std::mutex mutex;
    std::condition_variable condition;
    std::atomic<int> entered = 0;
    bool released = false;
    void wait() {
        std::unique_lock lock(mutex);
        ++entered;
        condition.wait(lock, [&] { return released; });
    }
    void release() {
        std::lock_guard lock(mutex);
        released = true;
        condition.notify_all();
    }
};

class Source : public MountTable::Source {
public:
    std::mutex mutex;
    std::condition_variable condition;
    bool stopped = false;
    bool event = false;
    QByteArray text = "1 0 0:1 / / rw - mystery disk rw\n";
    std::optional<QByteArray> read() override {
        std::lock_guard lock(mutex);
        return text;
    }
    bool waitForChange() override {
        std::unique_lock lock(mutex);
        condition.wait(lock, [&] { return stopped || event; });
        return !stopped && std::exchange(event, false);
    }
    void interrupt() override {
        std::lock_guard lock(mutex);
        stopped = true;
        condition.notify_all();
    }
    void replace(QByteArray next) {
        std::lock_guard lock(mutex);
        text = std::move(next);
        event = true;
        condition.notify_all();
    }
};

static int limitChild() {
    QFile quota("/proc/sys/user/max_inotify_watches");
    if (!quota.open(QIODevice::WriteOnly) || quota.write("1\n") != 2)
        return 10;
    quota.close();
    Fixture f;
    QSignalSpy changed(&f.watcher, &PathWatcher::changed);
    f.watcher.setPaths({f.path()});
    if (!QTest::qWaitFor([&] { return f.watcher.ready(); }) ||
        f.watcher.watching() != PathWatcher::Polling ||
        !QTest::qWaitFor([&] { return timer(f.watcher); })) {
        fprintf(stdout, "limit setup: ready=%d watching=%d timer=%d watches=%d\n",
                f.watcher.ready(), int(f.watcher.watching()), bool(timer(f.watcher)),
                f.services.hub->watches());
        return 11;
    }
    if (!put(f.path()) || !tick(timer(f.watcher)) ||
        !QTest::qWaitFor([&] { return changed.count() == 1; }))
        return 12;
    f.watcher.setPaths({});
    return f.services.hub->watches() == 0 &&
                   QTest::qWaitFor([&] { return f.services.hub->threads() == 0; })
               ? 0
               : 13;
}

class PathWatcherTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { QVERIFY(!qEnvironmentVariable("TMPDIR").isEmpty()); }

    void sharedReadRouting() {
        const MountTable::Entries mounts{{1, "/", "ext4", true, false},
                                         {2, "/remote", "nfs", false, true}};
        auto local = readRoute(mounts, Location("/local/file"));
        QCOMPARE(local.key, "/local/file");
        QVERIFY(local.local);
        auto remote = readRoute(mounts, Location("/remote/file"));
        QCOMPARE(remote.key, "/remote");
        QVERIFY(!remote.local);
        // The table knows nothing about where these lead.
        for (const auto path : {"/local/../remote/file", "/local/./file", "/local/.."}) {
            const auto unresolved = readRoute(mounts, Location(path));
            QCOMPARE(unresolved.key, "/");
            QVERIFY(!unresolved.local);
        }
        QVERIFY(readRoute(mounts, Location("/local/.hidden/..name")).local);
        auto unknown = readRoute({}, Location("/file"));
        QCOMPARE(unknown.key, "/file");
        QVERIFY(!unknown.local);
    }

    void sharedGatherMerge() {
        WatchHub::Change pending;
        mergeWatchChanges(pending, {{"one"}, false, false});
        mergeWatchChanges(pending, {{"two"}, false, false});
        QCOMPARE(pending.names, (QSet<QByteArray>{"one", "two"}));
        for (int i = 0; i < 999; ++i)
            mergeWatchChanges(pending, {{QByteArray::number(i)}, false, false});
        QVERIFY(pending.everything);
        QVERIFY(pending.names.isEmpty());
        pending = {{"one"}, false, false};
        mergeWatchChanges(pending, {{}, false, true});
        QVERIFY(pending.itself);
        QVERIFY(pending.names.isEmpty());
    }

    void sharedTimerAndContextLifetime() {
        QObject owner;
        auto context = watchContext(&owner);
        QPointer<QObject> weak(context.get());
        context.reset();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(weak.isNull());
        auto parent = std::make_unique<QObject>();
        context = watchContext(parent.get());
        parent.reset();
        context.reset();
        QTimer *current = nullptr;
        int calls = 0;
        startWatchTimer(current, &owner, "test", 60000, [&] {
            ++calls;
            expireWatchTimer(current);
        });
        const auto id = current->timerId();
        startWatchTimer(current, &owner, "test", 1, [] {});
        QCOMPARE(current->timerId(), id);
        QCOMPARE(current->interval(), 60000);
        QVERIFY(tick(current));
        QCOMPARE(calls, 1);
        QVERIFY(!current);
        startWatchTimer(current, &owner, "test", 60000, [] {});
        stopWatchTimer(current);
        stopWatchTimer(current);
        QVERIFY(!current);
    }

    void contextReleasedWhileParentGoes() {
        for (int i = 0; i < 2000; ++i) {
            auto parent = std::make_unique<QObject>();
            auto context = watchContext(parent.get());
            std::atomic<bool> started = false;
            std::thread reader([&started, last = std::move(context)]() mutable {
                started = true;
                last.reset();
            });
            while (!started) {
            }
            parent.reset();
            reader.join();
        }
    }

    void foldersArePolled() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("folder")));
        f.watcher.setPaths({"/"});
        QTRY_VERIFY(f.watcher.ready());
        QCOMPARE(f.watcher.watching(), PathWatcher::Polling);
        f.watcher.setPaths({f.path("folder")});
        QTRY_VERIFY(f.watcher.ready());
        QCOMPARE(f.watcher.watching(), PathWatcher::Polling);
        QTRY_VERIFY(timer(f.watcher));
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        QVERIFY(put(f.path("folder/inside")));
        QVERIFY(tick(timer(f.watcher)));
        QTRY_COMPARE(changed.count(), 1);
    }

    void deniedFolderIsPolledAndKeepsStamp() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("closed")));
        QVERIFY(put(f.path("closed/item")));
        const auto folder = f.path("closed").toUtf8();
        const auto reopen = qScopeGuard([&] { ::chmod(folder.constData(), 0700); });
        auto reads = std::make_shared<std::atomic<int>>(0);
        f.services.stamp = [reads](const auto &path, const auto &mounts, auto &hub,
                                   const auto &watches, const auto &progress) {
            auto result = readPathStamp(path, mounts, hub, watches, progress);
            ++*reads;
            return result;
        };
        // The file can be read, but its folder can't be watched.
        QCOMPARE(::chmod(folder.constData(), 0100), 0);
        QSignalSpy mounts(f.services.mounts.get(), &MountTable::changed);
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        f.watcher.setPaths({f.path("closed/item")});
        QTRY_VERIFY(f.watcher.ready());
        QVERIFY(lookedAgain(f.services, f.watcher, mounts));
        QCOMPARE(f.watcher.watching(), PathWatcher::Polling);
        QVERIFY(put(f.path("closed/item"), "longer data"));
        QTRY_VERIFY(timer(f.watcher));
        QVERIFY(tick(timer(f.watcher)));
        QTRY_COMPARE(changed.count(), 1);
        // Not being allowed to look is not a disappearance.
        for (const auto mode : {0000, 0100}) {
            QTRY_VERIFY(!timer(f.watcher, "fioqml-gather") && timer(f.watcher));
            const int before = *reads;
            QCOMPARE(::chmod(folder.constData(), mode_t(mode)), 0);
            f.drain();
            QTRY_VERIFY(reads->load() > before);
            QTRY_VERIFY(!timer(f.watcher, "fioqml-gather") && timer(f.watcher));
            QCOMPARE(changed.count(), 1);
            QCOMPARE(f.watcher.watching(), PathWatcher::Polling);
        }
        QCOMPARE(::chmod(folder.constData(), 0700), 0);
        QVERIFY(QFile::remove(f.path("closed/item")));
        f.drain();
        QTRY_COMPARE(changed.count(), 2);
    }

    void idleValidityAndFirstStamp() {
        Fixture f;
        QSignalSpy mounts(f.services.mounts.get(), &MountTable::changed);
        QVERIFY(f.watcher.ready());
        QCOMPARE(f.watcher.watching(), PathWatcher::Off);
        QVERIFY(f.watcher.findChildren<QTimer *>().isEmpty());
        QCOMPARE(f.services.hub->threads(), 0);
        QVERIFY(put(f.path()));
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        QSignalSpy paths(&f.watcher, &PathWatcher::pathsChanged);
        QSignalSpy ready(&f.watcher, &PathWatcher::readyChanged);
        Sys::resetUiThreadCalls();
        f.watcher.setPaths({f.path(), "relative", 44, "", QVariant::fromValue(Location(f.path()))});
        QVERIFY(!f.watcher.ready());
        QTRY_VERIFY(f.watcher.ready());
        QVERIFY(lookedAgain(f.services, f.watcher, mounts));
        QCOMPARE(f.watcher.paths(), QVariantList{QVariant::fromValue(Location(f.path()))});
        QCOMPARE(paths.count(), 1);
        QCOMPARE(ready.count(), 2);
        QCOMPARE(changed.count(), 0);
        QCOMPARE(f.watcher.watching(), PathWatcher::Live);
        QVERIFY(!timer(f.watcher));
        f.watcher.setPaths({f.path()});
        QCOMPARE(paths.count(), 1);
        f.watcher.setPaths({});
        QVERIFY(f.watcher.ready());
        QCOMPARE(f.watcher.watching(), PathWatcher::Off);
        QCOMPARE(f.services.hub->watches(), 0);
        QTRY_COMPARE(f.services.hub->threads(), 0);
        QTRY_VERIFY(f.watcher.findChildren<QTimer *>().isEmpty());
        QCOMPARE(Sys::uiThreadCalls(), quint64(0));
    }

    void appearingFileAndParents() {
        Fixture f;
        const auto path = f.path("parent/later/item");
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        f.watcher.setPaths({path});
        QTRY_VERIFY(f.watcher.ready());
        QCOMPARE(f.watcher.watching(), PathWatcher::Live);
        auto reads = std::make_shared<std::atomic<int>>(0);
        f.services.stamp = [reads](const auto &path, const auto &mounts, auto &hub,
                                   const auto &watches, const auto &progress) {
            ++*reads;
            return readPathStamp(path, mounts, hub, watches, progress);
        };
        QVERIFY(QDir().mkdir(f.path("parent")));
        f.drain();
        QTRY_VERIFY(reads->load() >= 1);
        QTRY_COMPARE(f.services.reads->threads(), 0);
        QCOMPARE(changed.count(), 0);
        const int before = *reads;
        QVERIFY(QDir().mkdir(f.path("parent/later")));
        f.drain();
        QTRY_VERIFY(reads->load() > before);
        QTRY_COMPARE(f.services.reads->threads(), 0);
        QCOMPARE(changed.count(), 0);
        QVERIFY(put(path));
        f.drain();
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.first().first().value<Location>(), Location(path));
        QVERIFY(f.watcher.ready());
        QVERIFY(QFile::remove(path));
        f.drain();
        QTRY_COMPARE(changed.count(), 2);
    }

    void stampChanges_data() {
        QTest::addColumn<int>("kind");
        QTest::newRow("atomic-replacement") << 0;
        QTest::newRow("write-in-place") << 1;
        QTest::newRow("same-content-new-time") << 2;
        QTest::newRow("redirect-final-link") << 3;
        QTest::newRow("redirect-middle-link") << 4;
        QTest::newRow("replace-parent") << 5;
    }

    void stampChanges() {
        QFETCH(int, kind);
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("one")));
        QVERIFY(QDir().mkdir(f.path("two")));
        QVERIFY(put(f.path("one/item")));
        QVERIFY(put(f.path("two/item"), "other"));
        const auto watched = kind == 3   ? f.path("link")
                             : kind == 4 ? f.path("link/item")
                                         : f.path("one/item");
        if (kind == 3 || kind == 4)
            QCOMPARE(::symlink(kind == 3 ? "one/item" : "one", f.path("link").toUtf8().constData()),
                     0);
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        QSignalSpy readiness(&f.watcher, &PathWatcher::readyChanged);
        f.watcher.setPaths({watched});
        QTRY_VERIFY(f.watcher.ready());
        readiness.clear();
        if (kind == 0) {
            QCOMPARE(
                ::rename(f.path("two/item").toUtf8().constData(), watched.toUtf8().constData()), 0);
        } else if (kind == 1) {
            QVERIFY(put(watched, "edit"));
        } else if (kind == 2) {
            const timespec times[2]{{123, 456}, {789, 123}};
            QCOMPARE(::utimensat(AT_FDCWD, watched.toUtf8().constData(), times, 0), 0);
        } else if (kind == 3 || kind == 4) {
            QCOMPARE(::symlink(kind == 3 ? "two/item" : "two", f.path("next").toUtf8().constData()),
                     0);
            QCOMPARE(
                ::rename(f.path("next").toUtf8().constData(), f.path("link").toUtf8().constData()),
                0);
        } else {
            QVERIFY(QDir().rename(f.path("one"), f.path("away")));
            QVERIFY(QDir().rename(f.path("two"), f.path("one")));
        }
        f.drain();
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.first().first().value<Location>(), Location(watched));
        QVERIFY(f.watcher.ready());
        QCOMPARE(readiness.count(), 0);
        QCOMPARE(f.watcher.watching(), PathWatcher::Live);
        if (kind == 3 || kind == 4) {
            QVERIFY(put(f.path("two/item"), "later"));
            f.drain();
            QTRY_COMPARE(changed.count(), 2);
            QVERIFY(put(f.path("one/item"), "ignored"));
            f.drain();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
            QCOMPARE(changed.count(), 2);
        }
    }

    void noDifferenceAndFirstEventGathering() {
        Fixture f;
        f.services.gatherInterval = 60000;
        QVERIFY(put(f.path()));
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        f.watcher.setPaths({f.path()});
        QTRY_VERIFY(f.watcher.ready());
        QCOMPARE(::chmod(f.path().toUtf8().constData(), 0600), 0);
        f.drain();
        QTRY_VERIFY(timer(f.watcher, "fioqml-gather"));
        auto gather = timer(f.watcher, "fioqml-gather");
        const auto id = gather->timerId();
        QCOMPARE(gather->interval(), 60000);
        // A second event must not restart gathering.
        QCOMPARE(::chmod(f.path().toUtf8().constData(), 0600), 0);
        f.drain();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCOMPARE(gather->timerId(), id);
        // Restore exactly the original stamp through the injectable reader.
        auto first = std::make_shared<std::optional<PathStamp>>();
        f.services.stamp = [first](const auto &path, const auto &mounts, auto &hub,
                                   const auto &watches, const auto &progress) {
            auto stamp = readPathStamp(path, mounts, hub, watches, progress);
            if (!*first)
                *first = stamp;
            return **first;
        };
        QVERIFY(tick(gather));
        QTRY_COMPARE(f.services.reads->threads(), 0);
        // chmod changed ctime, so this first recheck is a difference.
        QTRY_COMPARE(changed.count(), 1);
        QVERIFY(put(f.path(), "new"));
        f.drain();
        QTRY_VERIFY(timer(f.watcher, "fioqml-gather"));
        QVERIFY(tick(timer(f.watcher, "fioqml-gather")));
        QTRY_COMPARE(f.services.reads->threads(), 0);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCOMPARE(changed.count(), 1);
    }

    void pollingOnlyAffectedPathsAndMountChanges() {
        Fixture f;
        auto source = std::make_shared<Source>();
        source->text = "1 0 0:1 / / rw - ext4 disk rw\n2 1 0:2 / " + f.path("remote").toUtf8() +
                       " rw - mystery disk rw\n";
        DirectoryServices services(nullptr, {}, {}, source);
        services.gatherInterval = 0;
        services.pollInterval = 60000;
        auto reads = std::make_shared<std::atomic<int>>(0);
        services.stamp = [reads](const auto &path, const auto &mounts, auto &hub,
                                 const auto &watches, const auto &progress) {
            ++*reads;
            return readPathStamp(path, mounts, hub, watches, progress);
        };
        QSignalSpy mountsChanged(services.mounts.get(), &MountTable::changed);
        PathWatcher watcher(&services, nullptr);
        watcher.setPaths({f.path(), f.path("remote")});
        QTRY_VERIFY(watcher.ready());
        QVERIFY(lookedAgain(services, watcher, mountsChanged));
        QCOMPARE(watcher.watching(), PathWatcher::Polling);
        QCOMPARE(watcher.findChildren<QTimer *>("fioqml-poll").size(), 1);
        const int before = *reads;
        QSignalSpy changed(&watcher, &PathWatcher::changed);
        QVERIFY(tick(timer(watcher)));
        QTRY_COMPARE(reads->load(), before + 1);
        QTRY_COMPARE(services.reads->threads(), 0);
        QCOMPARE(changed.count(), 0);
        QTRY_VERIFY(timer(watcher));
        source->replace("1 0 0:1 / / rw - ext4 disk rw\n");
        QTRY_COMPARE(watcher.watching(), PathWatcher::Live);
        QVERIFY(!timer(watcher));
    }

    void pathsReplacedWhileJobsRun_data() {
        QTest::addColumn<bool>("afterInstall");
        QTest::newRow("before-install") << false;
        QTest::newRow("after-install") << true;
    }

    void pathsReplacedWhileJobsRun() {
        QFETCH(bool, afterInstall);
        Fixture f;
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.stamp = [gate, afterInstall, first = Location(f.path())](
                               const auto &path, const auto &mounts, auto &hub, const auto &watches,
                               const auto &progress) {
            if (path == first && !afterInstall)
                gate->wait();
            auto result = readPathStamp(path, mounts, hub, watches, progress);
            if (path == first && afterInstall)
                gate->wait();
            return result;
        };
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        f.watcher.setPaths({f.path()});
        QTRY_COMPARE(gate->entered.load(), 1);
        QVERIFY(!f.watcher.ready());
        f.watcher.setPaths({f.path("next")});
        QTRY_VERIFY(f.watcher.ready());
        QVERIFY(put(f.path()));
        f.drain();
        gate->release();
        QTRY_COMPARE(f.services.reads->threads(), 0);
        QCOMPARE(changed.count(), 0);
        QVERIFY(put(f.path("next")));
        f.drain();
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.first().first().value<Location>(), Location(f.path("next")));
    }

    void reentrantChanges() {
        Fixture f;
        f.watcher.setPaths({f.path()});
        QTRY_VERIFY(f.watcher.ready());
        connect(&f.watcher, &PathWatcher::changed, this,
                [&] { f.watcher.setPaths({f.path("next")}); });
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        QVERIFY(put(f.path()));
        f.drain();
        QTRY_COMPARE(changed.count(), 1);
        QTRY_VERIFY(f.watcher.ready());
        QCOMPARE(f.watcher.paths(), QVariantList{QVariant::fromValue(Location(f.path("next")))});
        f.watcher.setPaths({});
        connect(&f.watcher, &PathWatcher::readyChanged, this, [&] {
            if (!f.watcher.ready())
                f.watcher.setPaths({});
        });
        f.watcher.setPaths({f.path()});
        QVERIFY(f.watcher.ready());
        QCOMPARE(f.watcher.watching(), PathWatcher::Off);
        QVERIFY(f.watcher.paths().isEmpty());
    }

    void destroyedWithWorkUnderway_data() {
        QTest::addColumn<bool>("afterInstall");
        QTest::newRow("before-install") << false;
        QTest::newRow("after-install") << true;
    }

    void destroyedWithWorkUnderway() {
        QFETCH(bool, afterInstall);
        Fixture f;
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.stamp = [gate, afterInstall](const auto &path, const auto &mounts, auto &hub,
                                                const auto &watches, const auto &progress) {
            if (!afterInstall)
                gate->wait();
            auto result = readPathStamp(path, mounts, hub, watches, progress);
            if (afterInstall)
                gate->wait();
            return result;
        };
        auto watcher = std::make_unique<PathWatcher>(&f.services, nullptr);
        watcher->setPaths({f.path()});
        QTRY_COMPARE(gate->entered.load(), 1);
        QCOMPARE(f.services.hub->watches() > 0, afterInstall);
        watcher.reset();
        QCOMPARE(f.services.hub->watches(), 0);
        QTRY_COMPARE(f.services.hub->threads(), 0);
        gate->release();
        QTRY_COMPARE(f.services.reads->threads(), 0);
        QCOMPARE(f.services.hub->watches(), 0);
    }

    void gatheredBusyPathDoesNotDelayAnother() {
        Fixture f;
        f.services.gatherInterval = 60000;
        QTRY_VERIFY(f.services.mounts->loaded());
        QCoreApplication::processEvents();
        QVERIFY(put(f.path()));
        QVERIFY(put(f.path("other")));
        f.watcher.setPaths({f.path(), f.path("other")});
        QTRY_VERIFY(f.watcher.ready());
        QTRY_COMPARE(f.services.reads->threads(), 0);
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.stamp = [gate, first = Location(f.path())](const auto &path, const auto &mounts,
                                                              auto &hub, const auto &watches,
                                                              const auto &progress) {
            const auto result = readPathStamp(path, mounts, hub, watches, progress);
            if (path == first)
                gate->wait();
            return result;
        };
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        QVERIFY(put(f.path(), "first"));
        f.drain();
        QTRY_VERIFY(timer(f.watcher, "fioqml-gather"));
        QVERIFY(tick(timer(f.watcher, "fioqml-gather")));
        QTRY_COMPARE(gate->entered.load(), 1);
        QVERIFY(put(f.path(), "second"));
        f.drain();
        QTRY_VERIFY(timer(f.watcher, "fioqml-gather"));
        QVERIFY(tick(timer(f.watcher, "fioqml-gather")));
        QVERIFY(put(f.path("other"), "independent"));
        f.drain();
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.first().first().value<Location>(), Location(f.path("other")));
        gate->release();
        QTRY_COMPARE(f.services.reads->threads(), 0);
        QTRY_COMPARE(changed.count(), 3);
    }

    void eventAfterStampBeforeResultIsNotLost() {
        Fixture f;
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        f.services.stamp = [gate](const auto &path, const auto &mounts, auto &hub,
                                  const auto &watches, const auto &progress) {
            auto result = readPathStamp(path, mounts, hub, watches, progress);
            if (gate->entered == 0)
                gate->wait();
            return result;
        };
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        f.watcher.setPaths({f.path()});
        QTRY_COMPARE(gate->entered.load(), 1);
        QVERIFY(put(f.path()));
        f.drain();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        gate->release();
        QTRY_VERIFY(f.watcher.ready());
        QTRY_COMPARE(changed.count(), 1);
    }

    void overflowChecksEveryPathButKeepsUnchangedQuiet() {
        Fixture f;
        QVERIFY(put(f.path()));
        QVERIFY(put(f.path("other")));
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        f.watcher.setPaths({f.path(), f.path("other")});
        QTRY_VERIFY(f.watcher.ready());
        QTRY_COMPARE(f.services.reads->threads(), 0);
        auto reads = std::make_shared<std::atomic<int>>(0);
        f.services.stamp = [reads](const auto &path, const auto &mounts, auto &hub,
                                   const auto &watches, const auto &progress) {
            ++*reads;
            return readPathStamp(path, mounts, hub, watches, progress);
        };
        QFile limit("/proc/sys/fs/inotify/max_queued_events");
        QVERIFY(limit.open(QIODevice::ReadOnly));
        const int count = limit.readAll().trimmed().toInt();
        QVERIFY(count > 0);
        f.services.hub->setPausedForTest(true);
        QVERIFY(put(f.path(), "changed"));
        for (int i = 0; i <= count; ++i)
            QVERIFY(put(f.path(QString::number(i))));
        f.drain();
        QTRY_COMPARE(changed.count(), 1);
        QTRY_COMPARE(reads->load(), 2);
        QCOMPARE(changed.first().first().value<Location>(), Location(f.path()));
    }

    void rawBytesPreserved() {
        Fixture f;
        const auto bytes = f.folder.path().toUtf8() + "/odd\xff%?#\n";
        const auto path = Location::fromBytes(bytes);
        QSignalSpy changed(&f.watcher, &PathWatcher::changed);
        f.watcher.setPaths({QVariant::fromValue(path)});
        QTRY_VERIFY(f.watcher.ready());
        const int fd = ::open(bytes.constData(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        QVERIFY(fd >= 0);
        QCOMPARE(::close(fd), 0);
        const auto cleanup = qScopeGuard([&] { ::unlink(bytes.constData()); });
        f.drain();
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.first().first().value<Location>().bytes(), bytes);
    }

    void watchLimit() {
        QProcess child;
        child.start("timeout", {"20", "unshare", "-Ur", QCoreApplication::applicationFilePath(),
                                "--limit-child"});
        QVERIFY(child.waitForFinished(25000));
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        QVERIFY2(child.exitCode() == 0, child.readAllStandardError().constData());
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().contains("--limit-child"))
        return limitChild();
    PathWatcherTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_pathwatcher.moc"
