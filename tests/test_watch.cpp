// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys.h"
#include "directory/pathchain.h"
#include "directory/scan.h"
#include "directory/watchhub.h"
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <future>
#include <sys/resource.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace Fio;

template <typename Function> static auto onWorker(Function work) {
    std::packaged_task task(std::move(work));
    auto result = task.get_future();
    std::thread thread(std::move(task));
    thread.join();
    return result.get();
}

static QByteArray child(const QTemporaryDir &dir, const QByteArray &name) {
    return dir.path().toUtf8() + "/" + name;
}

static bool makeDirectory(const QByteArray &path) { return ::mkdir(path.constData(), 0700) == 0; }

static bool writeFile(const QByteArray &path, const QByteArray &contents = "x") {
    const int fd = ::open(path.constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const auto written = ::write(fd, contents.constData(), size_t(contents.size()));
    return ::close(fd) == 0 && written == contents.size();
}

static WatchHub::Handle watchFolder(WatchHub &hub, const WatchHub::Subscriber &subscriber,
                                    const QByteArray &path,
                                    const WatchHub::Interest &interest = {}) {
    return onWorker([&] {
        const int fd = Sys::open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
        const auto handle = hub.watch(fd, subscriber, interest);
        if (fd >= 0)
            Sys::close(fd);
        return handle;
    });
}

static PathChain::Result installChain(const QByteArray &path, WatchHub &hub,
                                      const WatchHub::Subscriber &subscriber) {
    return onWorker(
        [&] { return PathChain::install(Location::fromBytes(path), {}, hub, subscriber); });
}

static QList<PathChain::Edge> edges(const QByteArray &path) {
    return onWorker([&] { return PathChain::edges(Location::fromBytes(path)); });
}

static QSet<QByteArray> edgeNames(const QList<PathChain::Edge> &chain, const QByteArray &path) {
    for (const auto &edge : chain)
        if (edge.folder.bytes() == path)
            return edge.names;
    return {};
}

static bool parentFirst(const QList<PathChain::Edge> &chain) {
    for (qsizetype index = 1; index < chain.size(); ++index) {
        const auto previous = chain[index - 1].folder.bytes().count('/');
        const auto current = chain[index].folder.bytes().count('/');
        if (previous > current)
            return false;
    }
    return true;
}

static int limitChild(bool noInstance) {
    QTemporaryDir fixture;
    if (!fixture.isValid())
        return 10;
    const auto one = child(fixture, "one");
    const auto two = child(fixture, "two");
    if (!makeDirectory(one) || !makeDirectory(two))
        return 11;
    WatchHub hub;
    QObject context;
    const auto subscriber = WatchHub::subscriber(&context, [](auto) {});
    if (noInstance) {
        const int fd = ::open(one.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0)
            return 12;
        rlimit previous{};
        if (::getrlimit(RLIMIT_NOFILE, &previous) != 0)
            return 13;
        const rlimit limit{0, previous.rlim_max};
        if (::setrlimit(RLIMIT_NOFILE, &limit) != 0)
            return 13;
        auto handle = onWorker([&] { return hub.watch(fd, subscriber); });
        const bool restored = ::setrlimit(RLIMIT_NOFILE, &previous) == 0;
        ::close(fd);
        return restored && !handle.active() && handle.error() == EMFILE && hub.threads() == 0 &&
                       fixture.remove()
                   ? 0
                   : 14;
    }
    QFile quota("/proc/sys/user/max_inotify_watches");
    if (!quota.open(QIODevice::WriteOnly) || quota.write("1\n") != 2)
        return 15;
    quota.close();
    auto first = watchFolder(hub, subscriber, one);
    if (!first.active())
        return 16;
    auto second = watchFolder(hub, subscriber, two);
    if (second.active() || second.error() != ENOSPC)
        return 17;
    // The chain keeps working interests but reports incomplete installation.
    auto chain = installChain(child(fixture, "missing"), hub, subscriber);
    if (chain.watched || chain.error != ENOSPC)
        return 18;
    first = {};
    hub.setPausedForTest(false);
    auto retry = watchFolder(hub, subscriber, two);
    return retry.active() ? 0 : 19;
}

class WatchTest : public QObject {
    Q_OBJECT
private slots:
    void idleAndFailures() {
        WatchHub hub;
        QCOMPARE(hub.watches(), 0);
        QCOMPARE(hub.threads(), 0);
        WatchHub::Handle empty;
        QVERIFY(!empty.active());
        QCOMPARE(empty.error(), 0);
        QObject context;
        auto subscriber = WatchHub::subscriber(&context, [](auto) {});
        auto invalid = onWorker([&] { return hub.watch(-1, subscriber); });
        QVERIFY(!invalid.active());
        QCOMPARE(invalid.error(), ENOENT);
        auto noSubscriber = onWorker([&] { return hub.watch(-1, {}); });
        QCOMPARE(noSubscriber.error(), EINVAL);
        QCOMPARE(hub.threads(), 0);
        hub.setPausedForTest(true);
        hub.setPausedForTest(false);
        QVERIFY(!WatchHub::deliveryPending(subscriber));
    }

    void sharedAndNamedInterests() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        WatchHub hub;
        QObject context;
        QList<WatchHub::Change> all;
        QList<WatchHub::Change> named;
        auto first = WatchHub::subscriber(&context, [&](auto change) { all.append(change); });
        auto second = WatchHub::subscriber(&context, [&](auto change) {
            QCOMPARE(QThread::currentThread(), context.thread());
            named.append(change);
        });
        Sys::resetUiThreadCalls();
        auto contents = watchFolder(hub, first, fixture.path().toUtf8());
        const QByteArray wanted("wanted\xff");
        auto chosen = watchFolder(hub, second, fixture.path().toUtf8(), {false, {wanted}});
        QVERIFY(contents.active());
        QVERIFY(chosen.active());
        QCOMPARE(hub.watches(), 1);
        QCOMPARE(hub.threads(), 1);
        QVERIFY(makeDirectory(child(fixture, wanted)));
        QVERIFY(makeDirectory(child(fixture, "other")));
        hub.setPausedForTest(false);
        QTRY_COMPARE(all.size(), 1);
        QTRY_COMPARE(named.size(), 1);
        QCOMPARE(all[0].names, (QSet<QByteArray>{wanted, "other"}));
        QCOMPARE(named[0].names, (QSet<QByteArray>{wanted}));
        QVERIFY(!all[0].everything);
        QVERIFY(!all[0].itself);
        contents = {};
        QCOMPARE(hub.watches(), 1);
        QVERIFY(makeDirectory(child(fixture, "ignored")));
        hub.setPausedForTest(false);
        QCoreApplication::sendPostedEvents();
        QCOMPARE(named.size(), 1);
        chosen = {};
        QTRY_COMPARE(hub.threads(), 0);
        QCOMPARE(Sys::uiThreadCalls(), 0);
        // Qt cannot remove a raw-byte name: remove our fixture before its owner.
        QCOMPARE(::rmdir(child(fixture, wanted).constData()), 0);
    }

    void kernelChanges_data() {
        QTest::addColumn<QByteArray>("operation");
        for (const auto &operation : {"create", "modify", "attributes", "delete", "move"})
            QTest::newRow(operation) << QByteArray(operation);
    }

    void kernelChanges() {
        QFETCH(QByteArray, operation);
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const auto file = child(fixture, "item");
        QVERIFY(writeFile(file));
        WatchHub hub;
        QObject context;
        QList<WatchHub::Change> changes;
        auto subscriber =
            WatchHub::subscriber(&context, [&](auto change) { changes.append(change); });
        auto handle = watchFolder(hub, subscriber, fixture.path().toUtf8());
        QVERIFY(handle.active());
        if (operation == "create")
            QVERIFY(writeFile(child(fixture, "new")));
        else if (operation == "modify")
            QVERIFY(writeFile(file, "changed"));
        else if (operation == "attributes")
            QCOMPARE(::chmod(file.constData(), 0400), 0);
        else if (operation == "delete")
            QCOMPARE(::unlink(file.constData()), 0);
        else
            QCOMPARE(::rename(file.constData(), child(fixture, "renamed").constData()), 0);
        hub.setPausedForTest(false);
        QTRY_COMPARE(changes.size(), 1);
        const QSet<QByteArray> expected = operation == "create" ? QSet<QByteArray>{"new"}
                                          : operation == "move"
                                              ? QSet<QByteArray>{"item", "renamed"}
                                              : QSet<QByteArray>{"item"};
        QCOMPARE(changes.first().names, expected);
        QVERIFY(!changes.first().itself);
    }

    void folderItself_data() {
        QTest::addColumn<QByteArray>("operation");
        QTest::newRow("attributes") << QByteArray("attributes");
        QTest::newRow("move") << QByteArray("move");
        QTest::newRow("delete") << QByteArray("delete");
    }

    void folderItself() {
        QFETCH(QByteArray, operation);
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const auto folder = child(fixture, "folder");
        QVERIFY(makeDirectory(folder));
        WatchHub hub;
        QObject context;
        QList<WatchHub::Change> changes;
        auto subscriber =
            WatchHub::subscriber(&context, [&](auto change) { changes.append(change); });
        // Self events are relevant even to an empty name set.
        auto handle = watchFolder(hub, subscriber, folder, {false, {}});
        QVERIFY(handle.active());
        if (operation == "attributes")
            QCOMPARE(::chmod(folder.constData(), 0500), 0);
        else if (operation == "move")
            QCOMPARE(::rename(folder.constData(), child(fixture, "moved").constData()), 0);
        else
            QCOMPARE(::rmdir(folder.constData()), 0);
        hub.setPausedForTest(false);
        QTRY_COMPARE(changes.size(), 1);
        QVERIFY(changes.first().itself);
        QVERIFY(changes.first().names.isEmpty());
        if (operation == "delete") {
            QVERIFY(!handle.active());
            QTRY_COMPARE(hub.threads(), 0);
        } else {
            QVERIFY(handle.active());
        }
    }

    void boundedDelivery_data() {
        QTest::addColumn<int>("count");
        QTest::newRow("1000-names") << 1000;
        QTest::newRow("1001-names") << 1001;
        QTest::newRow("5000-changes-busy-ui") << 5000;
    }

    void boundedDelivery() {
        QFETCH(int, count);
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        WatchHub hub;
        QObject context;
        QList<WatchHub::Change> changes;
        auto subscriber =
            WatchHub::subscriber(&context, [&](auto change) { changes.append(change); });
        auto handle = watchFolder(hub, subscriber, fixture.path().toUtf8());
        QVERIFY(handle.active());
        // This thread never processes a Qt event until all kernel events drain.
        for (int index = 0; index < count; ++index)
            QVERIFY(makeDirectory(child(fixture, QByteArray::number(index))));
        hub.setPausedForTest(false);
        QCOMPARE(changes.size(), 0);
        QVERIFY(WatchHub::deliveryPending(subscriber));
        QTRY_COMPARE(changes.size(), 1);
        QCOMPARE(changes.first().everything, count > 1000);
        QCOMPARE(changes.first().names.size(), count > 1000 ? 0 : count);
        QVERIFY(!changes.first().itself);
        QVERIFY(!WatchHub::deliveryPending(subscriber));
    }

    void realOverflow() {
        QFile limit("/proc/sys/fs/inotify/max_queued_events");
        QVERIFY(limit.open(QIODevice::ReadOnly));
        bool valid = false;
        const int count = limit.readAll().trimmed().toInt(&valid);
        QVERIFY(valid);
        QVERIFY(count > 0);
        QTemporaryDir fixture;
        QTemporaryDir untouched;
        QVERIFY(fixture.isValid());
        QVERIFY(untouched.isValid());
        WatchHub hub;
        QObject context;
        QList<WatchHub::Change> changes;
        QList<WatchHub::Change> other;
        auto first = WatchHub::subscriber(&context, [&](auto change) { changes.append(change); });
        auto second = WatchHub::subscriber(&context, [&](auto change) { other.append(change); });
        auto handle = watchFolder(hub, first, fixture.path().toUtf8());
        auto otherHandle = watchFolder(hub, second, untouched.path().toUtf8(), {false, {"absent"}});
        QVERIFY(handle.active());
        QVERIFY(otherHandle.active());
        hub.setPausedForTest(true);
        for (int index = 0; index < count + 1; ++index)
            QVERIFY(makeDirectory(child(fixture, QByteArray::number(index))));
        QCOMPARE(changes.size(), 0);
        hub.setPausedForTest(false);
        QTRY_COMPARE(changes.size(), 1);
        QTRY_COMPARE(other.size(), 1);
        QVERIFY(changes.first().everything && changes.first().itself);
        QVERIFY(other.first().everything && other.first().itself);
        QVERIFY(changes.first().names.isEmpty());
        QVERIFY(other.first().names.isEmpty());
    }

    void lastHandleOnWorkerAndRestart() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        WatchHub hub;
        QObject context;
        int calls = 0;
        auto subscriber = WatchHub::subscriber(&context, [&](auto) { ++calls; });
        auto handle = watchFolder(hub, subscriber, fixture.path().toUtf8());
        QVERIFY(handle.active());
        auto copy = handle;
        handle = {};
        QCOMPARE(hub.watches(), 1);
        onWorker([copy = std::move(copy)]() mutable { copy = {}; });
        QCOMPARE(hub.watches(), 0);
        QTRY_COMPARE(hub.threads(), 0);
        auto again = watchFolder(hub, subscriber, fixture.path().toUtf8());
        QVERIFY(again.active());
        QVERIFY(makeDirectory(child(fixture, "new")));
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 1);
        again = {};
        QTRY_COMPARE(hub.threads(), 0);
        QCOMPARE(Sys::lastPollTimeout(), -1);
    }

    void subscriberGone() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        WatchHub hub;
        auto context = std::make_unique<QObject>();
        int calls = 0;
        auto subscriber = WatchHub::subscriber(context.get(), [&](auto) { ++calls; });
        auto handle = watchFolder(hub, subscriber, fixture.path().toUtf8());
        QVERIFY(handle.active());
        QVERIFY(makeDirectory(child(fixture, "before")));
        hub.setPausedForTest(false);
        QVERIFY(WatchHub::deliveryPending(subscriber));
        context.reset();
        QVERIFY(!WatchHub::deliveryPending(subscriber));
        QCoreApplication::sendPostedEvents();
        QCOMPARE(calls, 0);
        auto cancelled = watchFolder(hub, subscriber, fixture.path().toUtf8());
        QVERIFY(!cancelled.active());
        QCOMPARE(cancelled.error(), ECANCELED);
        QVERIFY(makeDirectory(child(fixture, "after")));
        hub.setPausedForTest(false);
        QCoreApplication::sendPostedEvents();
        QCOMPARE(calls, 0);
    }

    void callbackDropsItsOwnContextAndHandle() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        WatchHub hub;
        auto context = std::make_unique<QObject>();
        WatchHub::Handle handle;
        int calls = 0;
        auto subscriber = WatchHub::subscriber(context.get(), [&](auto change) {
            QVERIFY(change.names.contains("new"));
            ++calls;
            handle = {};
            context.reset();
        });
        handle = watchFolder(hub, subscriber, fixture.path().toUtf8());
        QVERIFY(handle.active());
        QVERIFY(makeDirectory(child(fixture, "new")));
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 1);
        QTRY_COMPARE(hub.threads(), 0);
        QCOMPARE(hub.watches(), 0);
        QVERIFY(!WatchHub::deliveryPending(subscriber));
    }

    void hubGone() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        auto hub = std::make_unique<WatchHub>();
        QObject context;
        auto subscriber = WatchHub::subscriber(&context, [](auto) {});
        auto handle = watchFolder(*hub, subscriber, fixture.path().toUtf8());
        QVERIFY(handle.active());
        hub.reset();
        QVERIFY(!handle.active());
        onWorker([handle = std::move(handle)]() mutable { handle = {}; });
    }

    void noInotifyInstance() {
        QProcess child;
        child.start(QCoreApplication::applicationFilePath(), {"--no-instance-child"});
        QVERIFY(child.waitForFinished());
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        QCOMPARE(child.exitCode(), 0);
    }

    void namespacedWatchLimit() {
        QProcess child;
        child.start("unshare", {"-Ur", QCoreApplication::applicationFilePath(), "--limit-child"});
        QVERIFY2(child.waitForFinished(), qPrintable(child.errorString()));
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        QCOMPARE(child.exitCode(), 0);
    }

    void watchBeforeReading() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        WatchHub hub;
        QObject context;
        QList<WatchHub::Change> changes;
        auto subscriber =
            WatchHub::subscriber(&context, [&](auto change) { changes.append(change); });
        WatchHub::Handle handle;
        ScanOptions options;
        options.watch = true;
        options.addWatch = [&](int fd) {
            handle = hub.watch(fd, subscriber);
            return handle.active() && writeFile(child(fixture, "between"));
        };
        Sys::resetUiThreadCalls();
        auto result = onWorker([&] {
            return scanFolder(Location(fixture.path()), {{1, "/", "ext4", true, false}}, options);
        });
        QVERIFY(result.error.code.isEmpty());
        QVERIFY(result.watchAdded);
        QCOMPARE(result.entries.size(), 1);
        QCOMPARE(result.entries.first().data()->name, "between");
        hub.setPausedForTest(false);
        QTRY_COMPARE(changes.size(), 1);
        QVERIFY(changes.first().names.contains("between"));
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }

    void serverMountsAreNotWatched_data() {
        QTest::addColumn<QByteArray>("type");
        QTest::newRow("nfs") << QByteArray("nfs4");
        QTest::newRow("fuse") << QByteArray("fuse.custom");
        QTest::newRow("fuseblk") << QByteArray("fuseblk");
        QTest::newRow("fuseblk-subtype") << QByteArray("fuseblk.ntfs-3g");
        QTest::newRow("virtiofs") << QByteArray("virtiofs");
    }

    void serverMountsAreNotWatched() {
        QFETCH(QByteArray, type);
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const auto remote = child(fixture, "remote");
        const auto link = child(fixture, "link");
        QVERIFY(makeDirectory(remote));
        QVERIFY(makeDirectory(remote + "/folder"));
        QCOMPARE(::symlink("remote/folder", link.constData()), 0);
        const MountTable::Entries local{{1, "/", "ext4", true, false}};
        auto mounts = local;
        mounts.append({2, remote, type, false, MountTable::isNetwork(type)});
        const auto watchCount = [](const QByteArray &path, const MountTable::Entries &table,
                                   bool *complete) {
            QObject context;
            ScanOptions options;
            options.watch = true;
            options.hub = std::make_shared<WatchHub>();
            options.watches = std::make_shared<FolderWatch>();
            options.watches->chainSubscriber = WatchHub::subscriber(&context, [](auto) {});
            options.watches->contentsSubscriber = WatchHub::subscriber(&context, [](auto) {});
            const auto result =
                onWorker([&] { return scanFolder(Location::fromBytes(path), table, options); });
            *complete = result.error.code.isEmpty() && options.watches->complete();
            return options.hub->watches();
        };
        bool complete = false;
        const int parents = int(fixture.path().count('/')) + 1; // With the fixture itself.
        // Reached directly or through a local link: only local folders are watched.
        for (const auto &path : {remote + "/folder", link}) {
            QCOMPARE(watchCount(path, local, &complete), parents + 2);
            QVERIFY(complete);
            QCOMPARE(watchCount(path, mounts, &complete), parents);
            QVERIFY(!complete);
        }
    }

    void literalChainAndRoot() {
        const auto chain = edges("/parent/missing/file");
        QCOMPARE(chain.size(), 3);
        QCOMPARE(edgeNames(chain, "/"), (QSet<QByteArray>{"parent"}));
        QCOMPARE(edgeNames(chain, "/parent"), (QSet<QByteArray>{"missing"}));
        QCOMPARE(edgeNames(chain, "/parent/missing"), (QSet<QByteArray>{"file"}));
        QVERIFY(parentFirst(chain));
        QVERIFY(edges("/").isEmpty());
        QVERIFY(edges({}).isEmpty());
        WatchHub hub;
        QObject context;
        auto subscriber = WatchHub::subscriber(&context, [](auto) {});
        auto invalid = installChain({}, hub, subscriber);
        QVERIFY(!invalid.watched);
        QCOMPARE(invalid.error, EINVAL);
        auto root = installChain("/", hub, subscriber);
        QVERIFY(root.watched);
        QVERIFY(root.handles.isEmpty());
        QCOMPARE(hub.threads(), 0);
    }

    void linkChain() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const auto root = fixture.path().toUtf8();
        QVERIFY(makeDirectory(child(fixture, "source")));
        QVERIFY(makeDirectory(child(fixture, "destination")));
        QVERIFY(makeDirectory(child(fixture, "destination/nested")));
        QCOMPARE(::symlink("../destination", child(fixture, "source/link").constData()), 0);
        QCOMPARE(::symlink(child(fixture, "source/link").constData(),
                           child(fixture, "absolute").constData()),
                 0);
        const auto chain = edges(child(fixture, "absolute/nested/missing"));
        QVERIFY(parentFirst(chain));
        QVERIFY(edgeNames(chain, root).contains("absolute"));
        QVERIFY(edgeNames(chain, root).contains("source"));
        QVERIFY(edgeNames(chain, root).contains("destination"));
        QVERIFY(edgeNames(chain, child(fixture, "source")).contains("link"));
        QVERIFY(edgeNames(chain, child(fixture, "destination")).contains("nested"));
        QVERIFY(edgeNames(chain, child(fixture, "destination/nested")).contains("missing"));
        const auto up = edges(child(fixture, "source/link/nested/../other"));
        QVERIFY(edgeNames(up, child(fixture, "destination")).contains("other"));
        const auto dots = edges(child(fixture, "source/./link/nested/missing"));
        QVERIFY(edgeNames(dots, child(fixture, "destination/nested")).contains("missing"));
        QCOMPARE(::symlink("loop", child(fixture, "loop").constData()), 0);
        const auto loop = edges(child(fixture, "loop/child"));
        QVERIFY(edgeNames(loop, root).contains("loop"));
        QVERIFY(parentFirst(loop));
    }

    void rawByteChain() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const QByteArray name("odd\xff\n%#?");
        const auto path = child(fixture, name);
        QVERIFY(makeDirectory(path));
        const auto chain = edges(path + "/later");
        QVERIFY(edgeNames(chain, fixture.path().toUtf8()).contains(name));
        QVERIFY(edgeNames(chain, path).contains("later"));
        QCOMPARE(::rmdir(path.constData()), 0);
    }

    void missingAppears() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        WatchHub hub;
        QObject context;
        int calls = 0;
        auto subscriber = WatchHub::subscriber(&context, [&](auto) { ++calls; });
        Sys::resetUiThreadCalls();
        auto chain = installChain(child(fixture, "missing/later/file"), hub, subscriber);
        QVERIFY(chain.watched);
        QVERIFY(!chain.handles.isEmpty());
        QVERIFY(makeDirectory(child(fixture, "missing")));
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 1);
        chain = installChain(child(fixture, "missing/later/file"), hub, subscriber);
        QVERIFY(chain.watched);
        QVERIFY(makeDirectory(child(fixture, "missing/later")));
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 2);
        chain = installChain(child(fixture, "missing/later/file"), hub, subscriber);
        QVERIFY(writeFile(child(fixture, "missing/later/file")));
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 3);
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }

    void replacedParentAndRenameBack() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const auto parent = child(fixture, "parent");
        const auto moved = child(fixture, "moved");
        QVERIFY(makeDirectory(parent));
        QVERIFY(makeDirectory(parent + "/folder"));
        WatchHub hub;
        QObject context;
        int calls = 0;
        auto subscriber = WatchHub::subscriber(&context, [&](auto) { ++calls; });
        auto chain = installChain(parent + "/folder/file", hub, subscriber);
        QVERIFY(chain.watched);
        QCOMPARE(::rename(parent.constData(), moved.constData()), 0);
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 1);
        // Reinstall while the requested parent is absent, then notice its return.
        chain = installChain(parent + "/folder/file", hub, subscriber);
        QCOMPARE(::rename(moved.constData(), parent.constData()), 0);
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 2);
        chain = installChain(parent + "/folder/file", hub, subscriber);
        QCOMPARE(::rename(parent.constData(), moved.constData()), 0);
        QVERIFY(makeDirectory(parent));
        QVERIFY(makeDirectory(parent + "/folder"));
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 3);
        chain = installChain(parent + "/folder/file", hub, subscriber);
        QVERIFY(writeFile(parent + "/folder/file"));
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 4);
    }

    void redirectedLink() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        QVERIFY(makeDirectory(child(fixture, "one")));
        QVERIFY(makeDirectory(child(fixture, "two")));
        const auto link = child(fixture, "link");
        QCOMPARE(::symlink("one", link.constData()), 0);
        WatchHub hub;
        QObject context;
        int calls = 0;
        auto subscriber = WatchHub::subscriber(&context, [&](auto) { ++calls; });
        auto chain = installChain(link + "/file", hub, subscriber);
        QVERIFY(chain.watched);
        QCOMPARE(::symlink("two", child(fixture, "replacement").constData()), 0);
        QCOMPARE(::rename(child(fixture, "replacement").constData(), link.constData()), 0);
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 1);
        chain = installChain(link + "/file", hub, subscriber);
        QVERIFY(writeFile(child(fixture, "two/file")));
        hub.setPausedForTest(false);
        QTRY_COMPARE(calls, 2);
        QVERIFY(writeFile(child(fixture, "one/file")));
        hub.setPausedForTest(false);
        QCoreApplication::sendPostedEvents();
        QCOMPARE(calls, 2);
    }

    void permissionAndNonDirectoryParents() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        QVERIFY(writeFile(child(fixture, "file")));
        QVERIFY(makeDirectory(child(fixture, "closed")));
        QCOMPARE(::chmod(child(fixture, "closed").constData(), 0000), 0);
        WatchHub hub;
        QObject context;
        auto subscriber = WatchHub::subscriber(&context, [](auto) {});
        const auto closed = watchFolder(hub, subscriber, child(fixture, "closed"));
        QVERIFY(!closed.active());
        QCOMPARE(closed.error(), EACCES);
        auto denied = installChain(child(fixture, "closed/missing/file"), hub, subscriber);
        auto notDirectory = installChain(child(fixture, "file/missing/file"), hub, subscriber);
        QVERIFY(denied.watched);
        QVERIFY(denied.refused);
        QVERIFY(notDirectory.watched);
        QVERIFY(!notDirectory.refused);
        QVERIFY(!denied.handles.isEmpty());
        QVERIFY(!notDirectory.handles.isEmpty());
        QCOMPARE(::chmod(child(fixture, "closed").constData(), 0700), 0);
    }

    void reportsProgress() {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        WatchHub hub;
        QObject context;
        auto subscriber = WatchHub::subscriber(&context, [](auto) {});
        int progress = 0;
        auto chain = onWorker([&] {
            return PathChain::install(Location::fromBytes(child(fixture, "missing/file")), {}, hub,
                                      subscriber, [&] { ++progress; });
        });
        QVERIFY(chain.watched);
        QVERIFY(progress > 0);
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().contains("--limit-child"))
        return limitChild(false);
    if (app.arguments().contains("--no-instance-child"))
        return limitChild(true);
    WatchTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_watch.moc"
