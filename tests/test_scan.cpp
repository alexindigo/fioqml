// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/kio_readlink.h"
#include "core/kio_stat.h"
#include "core/sys.h"
#include "directory/kio_names.h"
#include "directory/scan.h"
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <future>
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

static Location child(const QTemporaryDir &dir, const QByteArray &name) {
    return Location::fromBytes(dir.path().toUtf8() + "/" + name);
}

static bool writeFile(const Location &path, const QByteArray &content = "abc") {
    const int fd = ::open(path.bytes().constData(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const auto count = ::write(fd, content.constData(), size_t(content.size()));
    const int closed = ::close(fd);
    return count == content.size() && closed == 0;
}

static MountTable::Entries localMounts() { return {{1, "/", "ext4", true, false}}; }

static Entry byName(const ScanResult &result, const QByteArray &name) {
    for (const auto &entry : result.entries)
        if (entry.data()->name == name)
            return entry;
    return {};
}

static ScanResult scan(const Location &path, const MountTable::Entries &mounts = localMounts(),
                       const ScanOptions &options = {}) {
    return onWorker([&] { return scanFolder(path, mounts, options); });
}

static ScanResult finishDeferred(ScanResult result, const MountTable::Entries &mounts) {
    // Keep the newest ordinary update for each name, as the later model will.
    while (!result.deferred.isEmpty()) {
        const auto group = result.deferred.takeFirst();
        auto updates = onWorker([&] { return scanDeferred(group, mounts); });
        for (const auto &entry : updates.entries) {
            auto found =
                std::find_if(result.entries.begin(), result.entries.end(), [&](const auto &old) {
                    return old.data()->name == entry.data()->name;
                });
            if (found != result.entries.end())
                *found = entry;
        }
        result.deferred.append(updates.deferred);
    }
    return result;
}

static bool hasConstrainedOpen() {
    return onWorker([] {
        const int fd = Sys::openAtNoMount(AT_FDCWD, ".", O_PATH | O_CLOEXEC);
        const bool supported = fd >= 0 || errno != ENOSYS;
        if (fd >= 0)
            Sys::close(fd);
        return supported;
    });
}

class ScanTest : public QObject {
    Q_OBJECT
private slots:
    void defaultAndImmutableEntry() {
        const Entry empty;
        QVERIFY(!empty.data());
        QVERIFY(!empty.location().valid());
        QVERIFY(empty.name().isEmpty());
        QVERIFY(!empty.isFolder());
        QVERIFY(!empty.isLink());
        QVERIFY(!empty.isBroken());
        QVERIFY(!empty.isNetwork());
        QVERIFY(empty.kind().isEmpty());
        QVERIFY(empty.targetKind().isEmpty());
        QVERIFY(!empty.size().isValid());
        QVERIFY(!empty.modified().isValid());
        QCOMPARE(empty, Entry());
        EntryData data;
        data.location = Location("/file");
        data.name = "file";
        data.own = EntryFacts{1, 2, S_IFREG, {3, 4}, 5, FileTime{6, 7000000}};
        const auto first = Entry::fromData(data);
        const auto shared = first;
        QCOMPARE(first.data(), shared.data());
        QCOMPARE(first, Entry::fromData(data));
        QCOMPARE(first.location(), Location("/file"));
        QCOMPARE(first.name(), "file");
        QCOMPARE(first.size().toULongLong(), 5);
        QCOMPARE(first.modified().toMSecsSinceEpoch(), 6007);
        data.own->size = 9;
        QVERIFY(first != Entry::fromData(data));
        QCOMPARE(first.size().toULongLong(), 5);
        data.own->type = S_IFLNK;
        data.target = EntryFacts{7, 8, S_IFDIR, {}, 10, {}};
        const auto link = Entry::fromData(data);
        QVERIFY(link.isLink());
        QVERIFY(link.isFolder());
        QCOMPARE(link.size().toULongLong(), 10);
        QCOMPARE(link.data()->own->inode, 2);
    }

    void extractedHelpers() {
        QSet<QByteArray> seen;
        QVERIFY(!Kio::acceptName(".", seen));
        QVERIFY(!Kio::acceptName("..", seen));
        QVERIFY(Kio::acceptName("\xff", seen));
        QVERIFY(!Kio::acceptName("\xff", seen));
        QVERIFY(Kio::acceptName("\xfe", seen));
        struct statx facts{};
        facts.stx_mode = S_IFREG | 0600;
        facts.stx_ino = 17;
        facts.stx_dev_major = 8;
        facts.stx_dev_minor = 3;
        facts.stx_ctime = {12, 13, 0};
        auto value = Kio::entryFacts(facts);
        QCOMPARE(value.inode, 17);
        QCOMPARE(value.type, S_IFREG);
        QCOMPARE(value.changed, (FileTime{12, 13}));
        QVERIFY(!value.size);
        QVERIFY(!value.modified);
        facts.stx_mask = STATX_SIZE | STATX_MTIME;
        facts.stx_size = 123;
        facts.stx_mtime = {14, 15, 0};
        value = Kio::entryFacts(facts);
        QCOMPARE(*value.size, 123);
        QCOMPARE(*value.modified, (FileTime{14, 15}));
        QVERIFY((Kio::statMask() & (STATX_TYPE | STATX_INO | STATX_CTIME)) ==
                (STATX_TYPE | STATX_INO | STATX_CTIME));
    }

    void namesLinksAndPipe_data() {
        QTest::addColumn<bool>("oldKernel");
        QTest::newRow("this-kernel") << false;
        QTest::newRow("no-openat2") << true;
    }

    void namesLinksAndPipe() {
        QFETCH(bool, oldKernel);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QList<QByteArray> names{"a#?%\n", QByteArray(255, 'x'), "\xff", "\xfe", ".hidden"};
        for (const auto &name : names)
            QVERIFY(writeFile(child(dir, name)));
        QVERIFY(::mkdir(child(dir, "folder").bytes().constData(), 0700) == 0);
        QVERIFY(::mkfifo(child(dir, "pipe").bytes().constData(), 0600) == 0);
        QVERIFY(::symlink("folder", child(dir, "relative").bytes().constData()) == 0);
        QVERIFY(::symlink("absent", child(dir, "broken").bytes().constData()) == 0);
        QVERIFY(::symlink("loop", child(dir, "loop").bytes().constData()) == 0);
        QVERIFY(::symlink("a#?%\n", child(dir, "file-link").bytes().constData()) == 0);
        Sys::resetUiThreadCalls();
        ScanOptions options;
        if (oldKernel)
            options.openTarget = [](int, const QByteArray &, int) {
                errno = ENOSYS;
                return -1;
            };
        auto result = scan(Location(dir.path()), localMounts(), options);
        QVERIFY(result.error.code.isEmpty());
        QCOMPARE(result.entries.size(), names.size() + 6);
        QVERIFY(result.canWrite);
        QCOMPARE(result.deferred.isEmpty(), !oldKernel && hasConstrainedOpen());
        result = finishDeferred(std::move(result), localMounts());
        QCOMPARE(result.entries.size(), names.size() + 6);
        for (const auto &name : names) {
            const auto entry = byName(result, name);
            QVERIFY(entry.data());
            QCOMPARE(entry.location(), child(dir, name));
            QCOMPARE(entry.size().toULongLong(), 3);
            QVERIFY(entry.modified().isValid());
        }
        QCOMPARE(byName(result, "\xff").name(), byName(result, "\xfe").name());
        QVERIFY(byName(result, "\xff") != byName(result, "\xfe"));
        const auto relative = byName(result, "relative");
        QVERIFY(relative.isLink());
        QVERIFY(relative.isFolder());
        QVERIFY(!relative.isBroken());
        QCOMPARE(relative.data()->own->type, S_IFLNK);
        QCOMPARE(relative.data()->target->type, S_IFDIR);
        QVERIFY(byName(result, "broken").isBroken());
        QVERIFY(!byName(result, "broken").size().isValid());
        QVERIFY(!byName(result, "broken").modified().isValid());
        QVERIFY(byName(result, "loop").isBroken());
        QCOMPARE(byName(result, "file-link").size().toULongLong(), 3);
        QCOMPARE(byName(result, "pipe").data()->own->type, S_IFIFO);
        QCOMPARE(Sys::uiThreadCalls(), 0);
        // QTemporaryDir's text-based cleanup cannot name these two files.
        QVERIFY(::unlink(child(dir, "\xff").bytes().constData()) == 0);
        QVERIFY(::unlink(child(dir, "\xfe").bytes().constData()) == 0);
        QVERIFY(dir.remove());
    }

    void watchBeforeReadAndErrors() {
        QTemporaryDir dir;
        QVERIFY(writeFile(child(dir, "before")));
        QList<QByteArray> events;
        ScanOptions options;
        options.watch = true;
        options.addWatch = [&](int fd) {
            events.append("watch");
            struct statx facts{};
            if (Sys::statAt(fd, "", AT_EMPTY_PATH, STATX_TYPE, &facts) < 0 ||
                (facts.stx_mode & S_IFMT) != S_IFDIR)
                return false;
            return writeFile(child(dir, "created-at-watch"));
        };
        options.readNext = [&](DIR *directory) {
            events.append("read");
            return Sys::readDirectory(directory);
        };
        auto result = scan(Location(dir.path()), localMounts(), options);
        QVERIFY(result.watchAdded);
        QCOMPARE(events.first(), "watch");
        QVERIFY(byName(result, "created-at-watch").data());
        events.clear();
        options.watch = false;
        result = scan(Location(dir.path()), localMounts(), options);
        QVERIFY(!result.watchAdded);
        QVERIFY(!events.contains("watch"));
        options.watch = true;
        options.addWatch = [](int) { return false; };
        result = scan(Location(dir.path()), localMounts(), options);
        QVERIFY(!result.watchAdded);
        QVERIFY(result.error.code.isEmpty());
        int calls = 0;
        dirent item{};
        std::strcpy(item.d_name, "before");
        options.readNext = [&](DIR *) -> dirent * {
            if (++calls == 1)
                return &item;
            errno = EIO;
            return nullptr;
        };
        result = scan(Location(dir.path()), localMounts(), options);
        QCOMPARE(result.error.code, "unavailable");
        QVERIFY(result.entries.isEmpty());
        QVERIFY(result.deferred.isEmpty());
    }

    void duplicatesVanishedAndProgress() {
        QTemporaryDir dir;
        QVERIFY(writeFile(child(dir, "present")));
        QVERIFY(writeFile(child(dir, "gone")));
        const QList<QByteArray> names{".", "..", "present", "present", "gone", "absent"};
        qsizetype index = 0;
        int progress = 0;
        dirent item{};
        ScanOptions options;
        options.progress = [&] { ++progress; };
        options.readNext = [&](DIR *) -> dirent * {
            if (index == names.size()) {
                ::unlink(child(dir, "gone").bytes().constData());
                return nullptr;
            }
            std::strcpy(item.d_name, names[index++].constData());
            return &item;
        };
        const auto result = scan(Location(dir.path()), localMounts(), options);
        QVERIFY(result.error.code.isEmpty());
        QCOMPARE(result.entries.size(), 1);
        QCOMPARE(result.entries.first().data()->name, "present");
        QCOMPARE(progress, names.size() + 3);
    }

    void errorsAndNearestExisting() {
        QTemporaryDir dir;
        QVERIFY(writeFile(child(dir, "file")));
        QVERIFY(::mkdir(child(dir, "closed").bytes().constData(), 0000) == 0);
        QVERIFY(::symlink("loop", child(dir, "loop").bytes().constData()) == 0);
        QCOMPARE(scan(Location()).error.code, "invalid");
        const auto missing = scan(child(dir, "missing/deeper"));
        QCOMPARE(missing.error.code, "missing");
        QCOMPARE(missing.error.location, child(dir, "missing/deeper"));
        QCOMPARE(missing.error.nearestExisting, Location(dir.path()));
        QCOMPARE(scan(child(dir, "file/sub")).error.code, "not-a-folder");
        QCOMPARE(scan(child(dir, "file/sub")).error.nearestExisting, Location(dir.path()));
        QCOMPARE(scan(child(dir, "loop")).error.code, "link-loop");
        QCOMPARE(scan(child(dir, QByteArray(256, 'x'))).error.code, "name-too-long");
        const auto denied = scan(child(dir, "closed"));
        QCOMPARE(denied.error.code, "permission");
        QCOMPARE(denied.error.nearestExisting, Location(dir.path()));
        QVERIFY(::chmod(child(dir, "closed").bytes().constData(), 0700) == 0);
        QCOMPARE(scanErrorCode(EPERM), "permission");
        QCOMPARE(scanErrorCode(EINVAL), "invalid");
        QCOMPARE(scanErrorCode(ETIMEDOUT), "not-responding");
        QCOMPARE(scanErrorCode(EIO), "unavailable");
        QVERIFY(::chmod(dir.path().toUtf8().constData(), 0500) == 0);
        QVERIFY(!scan(Location(dir.path())).canWrite);
        QVERIFY(::chmod(dir.path().toUtf8().constData(), 0700) == 0);
    }

    void parentStepsAndPreservedLinks() {
        QTemporaryDir dir;
        QVERIFY(::mkdir(child(dir, "actual").bytes().constData(), 0700) == 0);
        QVERIFY(::mkdir(child(dir, "actual/deep").bytes().constData(), 0700) == 0);
        QVERIFY(writeFile(child(dir, "actual/marker")));
        QVERIFY(::symlink("actual/deep", child(dir, "link").bytes().constData()) == 0);
        QCOMPARE(scan(child(dir, "link")).folder, child(dir, "link"));
        const auto parent = scan(child(dir, "link/.."));
        QCOMPARE(parent.folder, child(dir, "actual"));
        QCOMPARE(byName(parent, "marker").location(), child(dir, "actual/marker"));
        QCOMPARE(scan(child(dir, "missing/../actual")).error.code, "missing");
        QVERIFY(writeFile(child(dir, "file")));
        QCOMPARE(scan(child(dir, "file/../actual")).error.code, "not-a-folder");
    }

    void deferredByMountAndFallback() {
        QTemporaryDir dir;
        QVERIFY(::mkdir(child(dir, "remote").bytes().constData(), 0700) == 0);
        QVERIFY(writeFile(child(dir, "remote/file"), "remote-data"));
        QVERIFY(::symlink("remote/file", child(dir, "a").bytes().constData()) == 0);
        QVERIFY(::symlink("remote/file", child(dir, "b").bytes().constData()) == 0);
        auto mounts = localMounts();
        mounts.append({2, child(dir, "remote").bytes(), "nfs4", false, true});
        // Force constrained-open failure without touching the foreign mount.
        ScanOptions options;
        options.openTarget = [](int, const QByteArray &, int) {
            errno = EXDEV;
            return -1;
        };
        auto result = scan(Location(dir.path()), mounts, options);
        QCOMPARE(result.entries.size(), 3);
        QCOMPARE(result.deferred.size(), 1);
        QCOMPARE(result.deferred.first().key, child(dir, "remote").bytes());
        QCOMPARE(result.deferred.first().entries.size(), 3);
        const auto placeholder = byName(result, "remote");
        QVERIFY(placeholder.isFolder());
        QVERIFY(placeholder.isNetwork());
        QVERIFY(!placeholder.data()->own);
        QCOMPARE(placeholder.kind(), "folder");
        QCOMPARE(byName(result, "a").kind(), "link");
        QVERIFY(byName(result, "a").targetKind().isEmpty());
        QVERIFY(!placeholder.size().isValid());
        QVERIFY(!placeholder.modified().isValid());
        const auto original = byName(result, "a").data()->own;
        QVERIFY(byName(result, "a").data()->pending);
        result = finishDeferred(std::move(result), mounts);
        QVERIFY(!byName(result, "a").data()->pending);
        QCOMPARE(byName(result, "a").size().toULongLong(), 11);
        QCOMPARE(byName(result, "a").data()->own, original);
        QVERIFY(byName(result, "remote").data()->own);
        options.openTarget = [](int, const QByteArray &, int) {
            errno = ENOSYS;
            return -1;
        };
        result = scan(Location(dir.path()), localMounts(), options);
        QCOMPARE(result.deferred.size(), 1);
        QVERIFY(byName(result, "a").data()->pending);
        result = finishDeferred(std::move(result), localMounts());
        QVERIFY(!byName(result, "a").isBroken());
        QCOMPARE(byName(result, "a").size().toULongLong(), 11);
    }

    void realCrossMountAndLongLinks() {
        QTemporaryDir dir;
        QVERIFY(::symlink("/proc/version", child(dir, "cross").bytes().constData()) == 0);
        auto source = MountTable::procSource();
        const auto contents = onWorker([&] { return source->read(); });
        QVERIFY(contents);
        const auto mounts = MountTable::parse(*contents);
        auto result = scan(Location(dir.path()), mounts);
        QVERIFY(result.error.code.isEmpty());
        QVERIFY(byName(result, "cross").data()->pending);
        QVERIFY(!byName(result, "cross").size().isValid());
        result = finishDeferred(std::move(result), mounts);
        QVERIFY(!byName(result, "cross").data()->pending);
        QVERIFY(!byName(result, "cross").isBroken());
        QCOMPARE(byName(result, "cross").data()->target->type, S_IFREG);
        const QByteArray longTarget = QByteArray("./").repeated(300) + "end";
        QVERIFY(::symlink(longTarget.constData(), child(dir, "long").bytes().constData()) == 0);
        const auto bytes =
            onWorker([&] { return Kio::readLink(AT_FDCWD, child(dir, "long").bytes()); });
        QVERIFY(bytes);
        QCOMPARE(*bytes, longTarget);
        QVERIFY(!onWorker([&] { return Kio::readLink(AT_FDCWD, child(dir, "absent").bytes()); }));
    }

    void everyStepOfDeferredTargetIsProgress() {
        QTemporaryDir dir;
        QVERIFY(writeFile(child(dir, "end")));
        EntryData data;
        data.name = "link";
        data.location = child(dir, "link");
        data.pending = true;
        const QByteArray steps = QByteArray("./").repeated(300);
        const DeferredScan group{
            "/", {{Entry::fromData(data), Location(dir.path()), steps + "end", true, 0}}};
        int progress = 0;
        const auto result =
            onWorker([&] { return scanDeferred(group, localMounts(), [&] { ++progress; }); });
        QVERIFY(!byName(result, "link").isBroken());
        QCOMPARE(progress, 302); // 300 dots, the file, and the entry itself.
    }

    void deferredChainsKeepKernelPathSemantics() {
        QTemporaryDir dir;
        QVERIFY(::mkdir(child(dir, "first").bytes().constData(), 0700) == 0);
        QVERIFY(::mkdir(child(dir, "second").bytes().constData(), 0700) == 0);
        QVERIFY(writeFile(child(dir, "second/file"), "target"));
        QVERIFY(::symlink("../second/file", child(dir, "first/hop").bytes().constData()) == 0);
        QVERIFY(::symlink("first/hop", child(dir, "chain").bytes().constData()) == 0);
        QVERIFY(::symlink("loop", child(dir, "loop").bytes().constData()) == 0);
        QVERIFY(::symlink("second/file/", child(dir, "slash").bytes().constData()) == 0);
        QVERIFY(::symlink("absent/../second/file", child(dir, "missing").bytes().constData()) == 0);
        QVERIFY(::symlink("second/file/../file", child(dir, "notdir").bytes().constData()) == 0);
        const auto absolute = child(dir, "second/file").bytes();
        QVERIFY(::symlink(absolute.constData(), child(dir, "absolute").bytes().constData()) == 0);
        auto mounts = localMounts();
        mounts.append({2, child(dir, "first").bytes(), "nfs", false, true});
        mounts.append({3, child(dir, "second").bytes(), "nfs", false, true});
        ScanOptions options;
        options.openTarget = [](int, const QByteArray &, int) {
            errno = ENOSYS;
            return -1;
        };
        const auto result = finishDeferred(scan(Location(dir.path()), mounts, options), mounts);
        QCOMPARE(byName(result, "chain").size().toULongLong(), 6);
        QCOMPARE(byName(result, "absolute").size().toULongLong(), 6);
        QVERIFY(byName(result, "chain").isNetwork());
        QVERIFY(byName(result, "loop").isBroken());
        QVERIFY(byName(result, "slash").isBroken());
        QVERIFY(byName(result, "missing").isBroken());
        QVERIFY(byName(result, "notdir").isBroken());
    }

    void unsearchableFolder_data() {
        QTest::addColumn<int>("error");
        QTest::addColumn<QByteArray>("code");
        QTest::newRow("mode") << 0 << QByteArray("permission");
        QTest::newRow("eacces") << EACCES << QByteArray("permission");
        QTest::newRow("eperm") << EPERM << QByteArray("permission");
        QTest::newRow("another-error") << EIO << QByteArray();
    }
    void unsearchableFolder() {
        QFETCH(int, error);
        QFETCH(QByteArray, code);
        QTemporaryDir dir;
        const auto folder = child(dir, "folder");
        QCOMPARE(::mkdir(folder.bytes().constData(), 0700), 0);
        QVERIFY(writeFile(child(dir, "folder/one")));
        const auto reopen = qScopeGuard([&] { ::chmod(folder.bytes().constData(), 0700); });
        if (!error)
            QCOMPARE(::chmod(folder.bytes().constData(), 0400), 0);
        bool watched = false;
        ScanOptions options;
        options.watch = true;
        options.addWatch = [&](int) { return watched = true; };
        const auto result = onWorker([&] {
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                return error && phase == Sys::Phase::Before &&
                               call.kind == Sys::CallKind::AccessAt && call.flags == X_OK
                           ? error
                           : 0;
            });
            return scanFolder(folder, localMounts(), options);
        });
        QCOMPARE(result.error.code, code);
        QCOMPARE(watched, code.isEmpty());
        QCOMPARE(result.entries.size(), code.isEmpty() ? 1 : 0);
        if (!code.isEmpty()) {
            QCOMPARE(result.error.location, folder);
            QCOMPARE(result.error.nearestExisting, Location(dir.path()));
        }
    }

    void twentyThousand() {
        QTemporaryDir dir;
        for (int i = 0; i < 20000; ++i)
            QVERIFY(writeFile(child(dir, QByteArray::number(i))));
        Sys::resetUiThreadCalls();
        const auto result = scan(Location(dir.path()));
        QCOMPARE(result.entries.size(), 20000);
        QSet<QByteArray> seen;
        for (const auto &entry : result.entries)
            seen.insert(entry.data()->name);
        QCOMPARE(seen.size(), 20000);
        QVERIFY(seen.contains("0"));
        QVERIFY(seen.contains("19999"));
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }
};

QTEST_GUILESS_MAIN(ScanTest)
#include "test_scan.moc"
