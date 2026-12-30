// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/kio_stat.h"
#include "core/operationresult.h"
#include "core/reconcile.h"
#include "core/sys.h"
#include "directory/directorymodel.h"
#include "directory/directoryservices.h"
#include "operations/remove.h"
#include "qml/files.h"
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QPointer>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <linux/magic.h>
#include <malloc.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

using namespace Fio;

static QByteArray fdPath(int fd) {
    QByteArray bytes(1024, Qt::Uninitialized);
    const auto path = "/proc/self/fd/" + QByteArray::number(fd);
    for (;;) {
        const auto count = ::readlink(path.constData(), bytes.data(), size_t(bytes.size()));
        if (count < 0)
            return {};
        if (count < bytes.size()) {
            bytes.resize(count);
            return bytes;
        }
        bytes.resize(bytes.size() * 2);
    }
}
static bool below(const QByteArray &path, const QByteArray &root) {
    return root.startsWith('/') && root != "/" && path.startsWith(root + "/");
}
static void workspacePath(const QByteArray &path) {
    const auto workspace = qgetenv("FIO_TEST_WORKSPACE");
    if (!below(path, workspace) || !below(qgetenv("HOME"), workspace) ||
        !below(qgetenv("XDG_DATA_HOME"), workspace) || !below(qgetenv("TMPDIR"), workspace))
        qFatal("Remove test paths must be below the assigned guest workspace");
}
static bool put(const QByteArray &path, const QByteArray &bytes = "original bytes") {
    workspacePath(path);
    const int fd = ::open(path.constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    qsizetype done = 0;
    while (done < bytes.size()) {
        const auto count = ::write(fd, bytes.constData() + done, size_t(bytes.size() - done));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            ::close(fd);
            return false;
        }
        done += count;
    }
    return ::close(fd) == 0;
}
static QByteArray get(const QByteArray &path) {
    QFile file(QFile::decodeName(path));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
static bool exists(const QByteArray &path) {
    struct stat facts{};
    return ::lstat(path.constData(), &facts) == 0;
}
// NFS keeps a removed file as .nfs... while this process holds it open by that name.
static bool heldByName(const QByteArray &path) {
    bool held = false;
    DIR *directory = ::opendir("/proc/self/fd");
    if (!directory)
        qFatal("Cannot list descriptors");
    while (const auto entry = ::readdir(directory)) {
        char target[4096];
        const auto count = ::readlink((QByteArray("/proc/self/fd/") + entry->d_name).constData(),
                                      target, sizeof(target));
        held |= count > 0 && QByteArray(target, count) == path;
    }
    ::closedir(directory);
    return held;
}
// Links are counted, never followed.
static int treeSize(const QByteArray &path) {
    struct stat facts{};
    if (::lstat(path.constData(), &facts))
        return 0;
    int size = 1;
    if (!S_ISDIR(facts.st_mode))
        return size;
    DIR *directory = ::opendir(path.constData());
    if (!directory)
        qFatal("Cannot count folder");
    while (const auto entry = ::readdir(directory)) {
        const QByteArray name(entry->d_name);
        if (name != "." && name != "..")
            size += treeSize(path + "/" + name);
    }
    ::closedir(directory);
    return size;
}
static Entry diskEntry(const QByteArray &path) {
    struct statx facts{};
    if (::statx(AT_FDCWD, path.constData(), AT_SYMLINK_NOFOLLOW | AT_STATX_FORCE_SYNC,
                Kio::statMask(), &facts))
        return {};
    EntryData data;
    data.location = Location::fromBytes(path);
    data.name = path.mid(path.lastIndexOf('/') + 1);
    data.own = Kio::entryFacts(facts);
    return Entry::fromData(std::move(data));
}
static bool laterChangeTime(const struct stat &left, const struct stat &right) {
    return left.st_ctim.tv_sec != right.st_ctim.tv_sec
               ? left.st_ctim.tv_sec > right.st_ctim.tv_sec
               : left.st_ctim.tv_nsec > right.st_ctim.tv_nsec;
}
// Older kernels stamp files once per clock tick: a write within the tick of the last
// change leaves the same change time. Afterwards a write to this item is visible.
static bool waitForNextChangeTime(const QByteArray &path) {
    workspacePath(path);
    struct stat item{}, scratch{};
    if (::lstat(path.constData(), &item))
        return false;
    const auto name = path.first(path.lastIndexOf('/')) + "/.clock";
    const int fd = ::open(name.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const QDeadlineTimer deadline(30000);
    bool later = false;
    while (!later && !deadline.hasExpired() && ::futimens(fd, nullptr) == 0 &&
           ::fstat(fd, &scratch) == 0) {
        later = laterChangeTime(scratch, item);
        std::this_thread::yield();
    }
    ::close(fd);
    return ::unlink(name.constData()) == 0 && later;
}
static std::shared_ptr<Task> changeTask() {
    auto task = std::make_shared<Task>(Task::Kind::Change);
    task->begin();
    return task;
}
static QVariantMap itemAt(const ChangeResult &change, int index = 0) {
    return change.result.value("items").toList().value(index).toMap();
}
static QList<Location> places(const QVariantMap &item) {
    QList<Location> paths;
    for (const auto &path : item.value("places").toList())
        paths.append(path.value<Location>());
    return paths;
}

// No link is followed when snapshotting a guard, including its links into the fixture.
static QMap<QByteArray, QByteArray> treeBytes(const QByteArray &root) {
    QMap<QByteArray, QByteArray> snapshot;
    QList<QByteArray> pending{QByteArray()};
    while (!pending.isEmpty()) {
        const auto relative = pending.takeLast();
        const auto path = root + relative;
        struct stat facts{};
        if (::lstat(path.constData(), &facts))
            qFatal("Cannot stat guard");
        QByteArray value = QByteArray::number(facts.st_mode) + ":";
        if (S_ISLNK(facts.st_mode)) {
            QByteArray text(4096, Qt::Uninitialized);
            const auto count = ::readlink(path.constData(), text.data(), size_t(text.size()));
            if (count < 0 || count == text.size())
                qFatal("Cannot read guard link");
            value += text.first(count);
        } else if (S_ISREG(facts.st_mode)) {
            value += get(path);
        } else if (S_ISDIR(facts.st_mode)) {
            DIR *directory = ::opendir(path.constData());
            if (!directory)
                qFatal("Cannot open guard folder");
            while (const auto name = ::readdir(directory)) {
                const QByteArray bytes(name->d_name);
                if (bytes != "." && bytes != "..")
                    pending.append(relative + "/" + bytes);
            }
            ::closedir(directory);
        }
        snapshot.insert(relative, value);
    }
    return snapshot;
}

struct RemoveFixture {
    QTemporaryDir temporary;
    QByteArray root = QFile::encodeName(temporary.path());
    QByteArray source = root + "/source";
    QByteArray saved = root + "/saved";
    QByteArray guard = root + "/guard";
    QByteArray oldGuardRoot = qgetenv("FIO_TEST_UNLINK_ROOT");
    QMap<QByteArray, QByteArray> guardBefore;
    QList<Entry> entries;
    int scenario;
    bool folder;
    explicit RemoveFixture(int scenario = 0, const QByteArray &parent = {}, bool links = true)
        : temporary(QFile::decodeName(parent.isEmpty() ? qgetenv("TMPDIR") : parent) +
                    "/remove-XXXXXX"),
          scenario(scenario),
          folder(scenario != 0 && scenario != 2 && scenario != 3 && scenario != 4) {
        if (!temporary.isValid())
            qFatal("Cannot create delete fixture");
        workspacePath(root);
        if (::mkdir(guard.constData(), 0700) || ::mkdir((guard + "/folder").constData(), 0700) ||
            !put(guard + "/bytes", QByteArray("guard\0bytes\n\xff", 13)) ||
            !put(guard + "/folder/inside", "inner guard") ||
            (links && (::symlink("../source", (guard + "/into-fixture").constData()) ||
                       ::symlink("folder", (guard + "/inside-link").constData()) ||
                       ::symlink("../absent", (guard + "/broken").constData()))))
            qFatal("Cannot create guard");
        if (folder) {
            if (::mkdir(source.constData(), 0700) ||
                ::mkdir((source + "/inner").constData(), 0700) || !put(source + "/first") ||
                !put(source + "/inner/deep") ||
                (links && ::symlink("../guard", (source + "/outside").constData())))
                qFatal("Cannot create folder fixture");
        } else if (!put(source))
            qFatal("Cannot create file fixture");
        if (scenario == 2 && ::link(source.constData(), (root + "/second").constData()))
            qFatal("Cannot create hard link");
        entries.append(diskEntry(source));
        if (scenario == 2)
            entries.append(diskEntry(root + "/second"));
        guardBefore = treeBytes(guard);
        qputenv("FIO_TEST_UNLINK_ROOT", root);
    }
    ~RemoveFixture() {
        if (guardBefore != treeBytes(guard))
            qFatal("Guard tree changed during delete test");
        qputenv("FIO_TEST_UNLINK_ROOT", oldGuardRoot);
    }
    void confirm() { entries = {diskEntry(source)}; }
    bool interfere() const {
        workspacePath(source);
        QProcess rival;
        rival.start("timeout", {"10", "python3", "-c",
                                "import os,sys\n"
                                "source,saved,kind=sys.argv[1:]\n"
                                "if os.path.lexists(source): os.rename(source,saved)\n"
                                "if kind=='folder':\n"
                                " os.mkdir(source)\n"
                                " source+='/rival'\n"
                                "with open(source,'wb') as f: f.write(b'rival bytes')\n",
                                QFile::decodeName(source), QFile::decodeName(saved),
                                folder ? "folder" : "file"});
        return rival.waitForFinished(15000) && rival.exitStatus() == QProcess::NormalExit &&
               rival.exitCode() == 0;
    }
};

struct ObservedCall {
    Sys::CallKind kind;
    QByteArray path;
    bool after = false;
};
struct RemoveRun {
    ChangeResult change;
    QList<ObservedCall> calls;
    bool fired = false;
    bool interfered = false;
};

static bool returnsDescriptor(Sys::CallKind kind) {
    return kind == Sys::CallKind::Open || kind == Sys::CallKind::OpenAt ||
           kind == Sys::CallKind::OpenFolderInside || kind == Sys::CallKind::Duplicate;
}

static RemoveRun runRemove(RemoveFixture &fixture, int selected = -1, bool after = false,
                           bool interference = false) {
    RemoveRun run;
    QList<int> unclosed;
    QList<DIR *> unclosedDirectories;
    int current = -1;
    bool unlinkFailed = false;
    std::thread worker([&] {
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before) {
                ++current;
                run.calls.append({call.kind, call.path, false});
            } else {
                run.calls[current].after = true;
            }
            if (current == selected && phase == (after ? Sys::Phase::After : Sys::Phase::Before)) {
                run.fired = true;
                if (interference)
                    run.interfered = fixture.interfere();
                else {
                    if (after && returnsDescriptor(call.kind) && call.result >= 0)
                        ::close(int(call.result));
                    if (after && call.kind == Sys::CallKind::OpenDirectory && call.result)
                        ::closedir(reinterpret_cast<DIR *>(call.result));
                    if (!after && call.kind == Sys::CallKind::Close)
                        unclosed.append(call.fd);
                    if (!after && call.kind == Sys::CallKind::CloseDirectory)
                        unclosedDirectories.append(static_cast<DIR *>(call.output));
                    return EIO;
                }
            }
            if (phase != Sys::Phase::Before)
                return 0;
            if ((fixture.scenario == 3 || fixture.scenario == 4) &&
                call.kind == Sys::CallKind::UnlinkAt) {
                unlinkFailed = true;
                return EIO;
            }
            if (fixture.scenario == 4 && unlinkFailed && call.kind == Sys::CallKind::StatAt)
                return EACCES;
            if (fixture.scenario == 5 && call.kind == Sys::CallKind::OpenFolderInside &&
                call.path == "inner")
                return EXDEV;
            if (fixture.scenario == 6 && call.kind == Sys::CallKind::ReadDirectory)
                return EIO;
            return 0;
        });
        run.change = removeEntries(fixture.entries, changeTask());
    });
    worker.join();
    for (auto directory : unclosedDirectories)
        ::closedir(directory);
    for (int fd : unclosed)
        ::close(fd);
    return run;
}

static ChangeResult removeOnWorker(const QList<Entry> &entries, Sys::Hook hook = {},
                                   std::shared_ptr<Task> task = {},
                                   const std::optional<RemoveOptions> &options = RemoveOptions{}) {
    if (!task)
        task = changeTask();
    ChangeResult result;
    std::thread worker([&] {
        Sys::ScopedHook scoped(hook ? hook : [](auto, auto) { return 0; });
        result = removeEntries(entries, task, {}, options);
    });
    worker.join();
    return result;
}

struct RemoveGate {
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> entered = false;
    bool released = false;
    void wait() {
        std::unique_lock lock(mutex);
        entered = true;
        changed.wait(lock, [&] { return released; });
    }
    void release() {
        std::lock_guard lock(mutex);
        released = true;
        changed.notify_all();
    }
};
static std::shared_ptr<Task> blockFolder(DirectoryServices &services, const Location &folder,
                                         const std::shared_ptr<RemoveGate> &gate) {
    auto task = std::make_shared<Task>(Task::Kind::Change);
    services.changes->submit(folder.bytes(), task, [gate](auto) {
        gate->wait();
        return operationResult("done");
    });
    return task;
}
static Files *engineFiles(QQmlEngine &engine) {
    QQmlComponent component(&engine);
    component.setData("import QtQml\nimport Fio\nQtObject {}", QUrl());
    std::unique_ptr<QObject> object(component.create());
    return object ? engine.singletonInstance<Files *>("Fio", "Files") : nullptr;
}

#ifdef FIO_MOUNT_TESTS
static QByteArray realMount(const char *key) {
    const auto path = qgetenv(key);
    workspacePath(path);
    if (path.isEmpty())
        qFatal("Assigned real mount is required: %s", key);
    return path;
}
static bool guestCommand(const QString &command, const QStringList &arguments) {
    QProcess process;
    process.start("timeout", QStringList{"30", command} + arguments);
    return process.waitForFinished(35000) && process.exitStatus() == QProcess::NormalExit &&
           process.exitCode() == 0;
}
static QByteArray nfsServerPath(const QByteArray &path) {
    const auto client = realMount("FIO_TEST_NFS_ROOT");
    if (!below(path, client))
        qFatal("NFS path is outside its test mount");
    return realMount("FIO_TEST_NFS_EXPORT") + path.mid(client.size());
}
// A file just written is still delegated to the client, and its change time moves when that
// ends some milliseconds later. Opening it on the server ends it now.
static Entry settledEntry(const QByteArray &path) {
    if (below(path, realMount("FIO_TEST_NFS_ROOT"))) {
        const auto server = nfsServerPath(path);
        struct stat facts{};
        if (::lstat(server.constData(), &facts))
            qFatal("Cannot find NFS file on its server");
        Descriptor recalled(S_ISREG(facts.st_mode) ? ::open(server.constData(), O_RDWR | O_CLOEXEC)
                                                   : -1);
        if (S_ISREG(facts.st_mode) && recalled.get() < 0)
            qFatal("Cannot open NFS file on its server");
    }
    return diskEntry(path);
}
static QList<Entry> settledEntries(const QList<Entry> &entries) {
    QList<Entry> result;
    for (const auto &entry : entries)
        result.append(settledEntry(entry.location().bytes()));
    return result;
}
#endif

// Three links of one file: selected, inside a selected folder, selected.
static void verifyThreeLinks(RemoveFixture &fixture, Entry (*confirm)(const QByteArray &)) {
    const auto before = fixture.root + "/before", after = fixture.root + "/later";
    QCOMPARE(::link((fixture.source + "/first").constData(), before.constData()), 0);
    QCOMPARE(::link((fixture.source + "/first").constData(), after.constData()), 0);
    const QList<Entry> entries{confirm(before), confirm(fixture.source), confirm(after)};
    const auto result = removeOnWorker(entries);
    for (int i = 0; i < 3; ++i) {
        QCOMPARE(itemAt(result, i).value("code").toString(), "");
        QCOMPARE(itemAt(result, i).value("status").toString(), "done");
        QCOMPARE(itemAt(result, i).value("removed").toInt(), i == 1 ? 5 : 1);
    }
    QVERIFY(!exists(before) && !exists(fixture.source) && !exists(after));
}

class RemoveTest : public QObject {
    Q_OBJECT
private slots:
#ifdef FIO_MOUNT_TESTS
    void realFilesystems_data() {
        QTest::addColumn<QByteArray>("mount");
        QTest::addColumn<bool>("fat");
        QTest::addColumn<bool>("hardLinks");
        QTest::addColumn<int>("kind");
        for (const char *key : {"FIO_TEST_EXT4_ROOT", "FIO_TEST_BTRFS_ROOT", "FIO_TEST_FAT_ROOT",
                                "FIO_TEST_NFS_ROOT", "FIO_TEST_FUSE_ROOT"})
            for (int kind = 0; kind < 4; ++kind)
                QTest::newRow(QByteArray(key) + "-" + QByteArray::number(kind))
                    << realMount(key) << (QByteArray(key) == "FIO_TEST_FAT_ROOT")
                    << (QByteArray(key) != "FIO_TEST_FAT_ROOT" &&
                        QByteArray(key) != "FIO_TEST_FUSE_ROOT")
                    << kind;
    }
    void realFilesystems() {
        QFETCH(QByteArray, mount);
        QFETCH(bool, fat);
        QFETCH(bool, hardLinks);
        QFETCH(int, kind);
        RemoveFixture fixture(kind == 1 ? 1 : 0, mount, !fat);
        if (kind == 2) {
            QCOMPARE(::unlink(fixture.source.constData()), 0);
            const int linked = ::symlink("guard/bytes", fixture.source.constData());
            if (fat) {
                QCOMPARE(linked, -1);
                QVERIFY(errno == EPERM || errno == EOPNOTSUPP);
                QVERIFY(!exists(fixture.source));
                return; // Real capability refusal, not a skipped test.
            }
            QCOMPARE(linked, 0);
        } else if (kind == 3) {
            const int linked =
                ::link(fixture.source.constData(), (fixture.root + "/second").constData());
            if (!hardLinks) {
                QCOMPARE(linked, -1);
                QVERIFY(errno == EPERM || errno == EOPNOTSUPP);
                QCOMPARE(get(fixture.source), "original bytes");
                return;
            }
            QCOMPARE(linked, 0);
        }
        fixture.confirm();
        if (kind == 3)
            fixture.entries.append(diskEntry(fixture.root + "/second"));
        fixture.entries = settledEntries(fixture.entries);
        const auto result = removeOnWorker(fixture.entries);
        QCOMPARE(result.result.value("status").toString(), "done");
        QVERIFY(!exists(fixture.source));
        for (int i = 0; i < fixture.entries.size(); ++i) {
            const auto item = itemAt(result, i);
            QCOMPARE(item.value("status").toString(), "done");
            QCOMPARE(item.value("code").toString(), "");
            QCOMPARE(item.value("failed").toInt(), 0);
            QCOMPARE(item.value("removed").toInt(), kind == 1 ? (fat ? 4 : 5) : 1);
            QVERIFY(places(item).isEmpty());
        }
        if (kind == 3)
            QVERIFY(!exists(fixture.root + "/second"));
        QCOMPARE(treeBytes(fixture.guard), fixture.guardBefore);
    }
    void realMountBoundaries_data() {
        QTest::addColumn<QByteArray>("mount");
        QTest::addColumn<int>("mode");
        for (const char *key : {"FIO_TEST_EXT4_ROOT", "FIO_TEST_BTRFS_ROOT", "FIO_TEST_FAT_ROOT",
                                "FIO_TEST_NFS_ROOT", "FIO_TEST_FUSE_ROOT"})
            for (int mode = 0; mode < 3; ++mode)
                QTest::newRow(QByteArray(key) + "-" + QByteArray::number(mode))
                    << realMount(key) << mode;
        QTest::newRow("bind-guard") << realMount("FIO_TEST_EXT4_ROOT") << 3;
        QTest::newRow("file-bind") << realMount("FIO_TEST_EXT4_ROOT") << 4;
    }
    void realMountBoundaries() {
        QFETCH(QByteArray, mount);
        QFETCH(int, mode);
        RemoveFixture remote(0, mount, !mount.endsWith("/fat"));
        RemoveFixture fixture(1);
        const auto target = mode == 0   ? fixture.root + "/mounted"
                            : mode == 4 ? fixture.source + "/mounted-file"
                                        : fixture.source + "/inner";
        if (mode == 0)
            QCOMPARE(::mkdir(target.constData(), 0700), 0);
        if (mode == 4)
            QVERIFY(put(target, "covered file"));
        const auto bindSource = mode == 3   ? fixture.guard
                                : mode == 4 ? fixture.guard + "/bytes"
                                            : remote.root;
        const auto before = treeBytes(mode >= 3 ? fixture.guard : remote.root);
        bool mounted = false;
        const auto mountNow = [&] {
            return guestCommand("sudo", {"--non-interactive", "mount", "--bind",
                                         QFile::decodeName(bindSource), QFile::decodeName(target)});
        };
        const auto cleanup = qScopeGuard([&] {
            if (mounted)
                QVERIFY(guestCommand("sudo",
                                     {"--non-interactive", "umount", QFile::decodeName(target)}));
        });
        if (mode != 2) {
            mounted = mountNow();
            QVERIFY(mounted);
        }
        fixture.confirm();
        auto entries = fixture.entries;
        if (mode == 0)
            entries.append(diskEntry(target));
        int unlinks = 0;
        const auto result = removeOnWorker(entries, [&](const auto &call, auto phase) {
            if (mode == 2 && !mounted && phase == Sys::Phase::Before &&
                call.kind == Sys::CallKind::OpenFolderInside && call.path == "inner")
                mounted = mountNow();
            unlinks += phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt;
            return 0;
        });
        QVERIFY(mounted);
        if (mode == 0) {
            QCOMPARE(unlinks, 0);
            QCOMPARE(result.result.value("status").toString(), "failed");
            QCOMPARE(itemAt(result, 1).value("code").toString(), "mounted");
            QCOMPARE(get(fixture.source + "/first"), "original bytes");
        } else {
            QCOMPARE(itemAt(result).value("status").toString(), "partial");
            QCOMPARE(itemAt(result).value("code").toString(), "mounted");
            QCOMPARE(itemAt(result).value("removed").toInt(), mode == 4 ? 4 : 2);
            QCOMPARE(itemAt(result).value("failed").toInt(), 2);
            QCOMPARE(places(itemAt(result)), QList<Location>{entries[0].location()});
            QVERIFY(exists(fixture.source));
            QVERIFY(exists(target));
            QVERIFY(!exists(fixture.source + "/first"));
            QVERIFY(!exists(fixture.source + "/outside"));
            if (mode == 4)
                QVERIFY(!exists(fixture.source + "/inner"));
            bool reported = false;
            for (const auto &failure : itemAt(result).value("failures").toList())
                reported |= failure.toMap().value("location").value<Location>().bytes() == target &&
                            failure.toMap().value("code").toString() == "mounted";
            QVERIFY(reported);
        }
        QCOMPARE(treeBytes(mode >= 3 ? fixture.guard : remote.root), before);
        QCOMPARE(treeBytes(fixture.guard), fixture.guardBefore);
    }
    void nestedSubvolume_data() {
        QTest::addColumn<bool>("selected");
        QTest::newRow("selected") << true;
        QTest::newRow("inside-folder") << false;
    }
    void nestedSubvolume() {
        QFETCH(bool, selected);
        RemoveFixture fixture(1, realMount("FIO_TEST_BTRFS_ROOT"));
        const auto path = fixture.source + "/subvolume";
        QVERIFY(guestCommand("btrfs", {"subvolume", "create", QFile::decodeName(path)}));
        QVERIFY(put(path + "/payload"));
        const auto entry = diskEntry(selected ? path : fixture.source);
        const auto result = removeOnWorker({entry});
        QCOMPARE(result.result.value("status").toString(), "done");
        QCOMPARE(itemAt(result).value("removed").toInt(), selected ? 2 : 7);
        QVERIFY(!exists(entry.location().bytes()));
    }
    void nfsServerChangeStopsWholeBatch() {
        RemoveFixture fixture(0, realMount("FIO_TEST_NFS_ROOT"));
        QVERIFY(put(fixture.root + "/second"));
        const QList<Entry> entries{settledEntry(fixture.source),
                                   settledEntry(fixture.root + "/second")};
        QCOMPARE(get(fixture.source), "original bytes"); // Populate the client cache.
        QVERIFY(put(nfsServerPath(fixture.source), "server changed after client cached it"));
        int unlinks = 0;
        const auto result = removeOnWorker(entries, [&](const auto &call, auto phase) {
            unlinks += phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt;
            return 0;
        });
        QCOMPARE(unlinks, 0);
        QCOMPARE(result.result.value("status").toString(), "failed");
        QCOMPARE(itemAt(result).value("code").toString(), "changed");
        QCOMPARE(itemAt(result, 1).value("code").toString(), "");
        QCOMPARE(get(nfsServerPath(fixture.source)), "server changed after client cached it");
        QCOMPARE(get(nfsServerPath(fixture.root + "/second")), "original bytes");
    }
    void nfsServerAddsFileDuringWalk() {
        RemoveFixture fixture(1, realMount("FIO_TEST_NFS_ROOT"));
        fixture.entries = settledEntries(fixture.entries);
        bool rootListing = false, added = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (!added && phase == Sys::Phase::Before && call.kind == Sys::CallKind::OpenAt &&
                call.path == "." && fdPath(call.fd) == fixture.source)
                rootListing = true;
            if (!added && rootListing && phase == Sys::Phase::After &&
                call.kind == Sys::CallKind::CloseDirectory)
                added = put(nfsServerPath(fixture.source + "/server-added"), "added during walk");
            return 0;
        });
        QVERIFY(added);
        QCOMPARE(result.result.value("status").toString(), "done");
        QCOMPARE(itemAt(result).value("removed").toInt(), 6);
        QVERIFY(!exists(nfsServerPath(fixture.source)));
    }
    void nfsNeverLeavesOwnSillyNames_data() {
        QTest::addColumn<bool>("folder");
        QTest::newRow("files") << false;
        QTest::newRow("inside-folder") << true;
    }
    void nfsNeverLeavesOwnSillyNames() {
        QFETCH(bool, folder);
        RemoveFixture fixture(folder ? 1 : 2, realMount("FIO_TEST_NFS_ROOT"));
        QVERIFY(put(fixture.root + "/single"));
        fixture.entries.append(diskEntry(fixture.root + "/single"));
        fixture.entries = settledEntries(fixture.entries);
        int unlinks = 0, silly = 0;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::UnlinkAt) {
                ++unlinks;
                silly += !QDir(QFile::decodeName(nfsServerPath(fdPath(call.fd))))
                              .entryList({".nfs*"}, QDir::AllEntries | QDir::Hidden | QDir::System)
                              .isEmpty();
            }
            return 0;
        });
        for (int i = 0; i < fixture.entries.size(); ++i)
            QCOMPARE(itemAt(result, i).value("code").toString(), "");
        QCOMPARE(result.result.value("status").toString(), "done");
        QCOMPARE(unlinks, folder ? 6 : 3);
        QCOMPARE(silly, 0);
    }
    void nfsThreeLinksOneInsideFolder() {
        RemoveFixture fixture(1, realMount("FIO_TEST_NFS_ROOT"));
        verifyThreeLinks(fixture, settledEntry);
    }
    void nfsOpenFileReportsSillyRenameTruthfully() {
        RemoveFixture fixture(1, realMount("FIO_TEST_NFS_ROOT"));
        Descriptor held(::open((fixture.source + "/first").constData(), O_RDONLY | O_CLOEXEC));
        QVERIFY(held.get() >= 0);
        fixture.entries = settledEntries(fixture.entries);
        const auto result = removeOnWorker(fixture.entries);
        const auto item = itemAt(result);
        QCOMPARE(item.value("status").toString(), "partial");
        QCOMPARE(item.value("removed").toInt(), 4);
        QCOMPARE(item.value("failed").toInt(), 2);
        QCOMPARE(item.value("code").toString(), "mounted"); // NFS returns EBUSY for its .nfs name.
        QCOMPARE(places(item), QList<Location>{fixture.entries[0].location()});
        const auto names = QDir(QFile::decodeName(fixture.source))
                               .entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
        QCOMPARE(names.size(), 1);
        QVERIFY(names.first().startsWith(".nfs"));
        QCOMPARE(get(fixture.source + "/" + QFile::encodeName(names.first())), "original bytes");
        bool reported = false;
        for (const auto &failure : item.value("failures").toList())
            reported |= failure.toMap().value("location").value<Location>().bytes() ==
                        fixture.source + "/" + QFile::encodeName(names.first());
        QVERIFY(reported);
        held = Descriptor(); // The client now removes the silly-rename name, in its own time.
        QTRY_COMPARE(treeSize(nfsServerPath(fixture.source)), 1);
        // The server is final now; the client learns of its own late removal a little later.
        QTRY_VERIFY(diskEntry(fixture.source).data()->own->changed ==
                    diskEntry(nfsServerPath(fixture.source)).data()->own->changed);
        const auto cleanup = removeOnWorker({settledEntry(fixture.source)});
        QCOMPARE(cleanup.result.value("status").toString(), "done");
        QVERIFY(!exists(fixture.source));
    }
#endif
    void threeLinksOneInsideFolder() {
        RemoveFixture fixture(1);
        verifyThreeLinks(fixture, diskEntry);
    }
    void removedFilesAreNotHeldByName_data() {
        QTest::addColumn<int>("scenario");
        QTest::newRow("single") << 0;
        QTest::newRow("folder") << 1;
        QTest::newRow("hard-links") << 2;
    }
    void removedFilesAreNotHeldByName() {
        QFETCH(int, scenario);
        RemoveFixture fixture(scenario);
        int unlinks = 0, held = 0;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt &&
                !(call.flags & AT_REMOVEDIR)) {
                ++unlinks;
                held += heldByName(fdPath(call.fd) + "/" + call.path);
            }
            return 0;
        });
        QCOMPARE(result.result.value("status").toString(), "done");
        QCOMPARE(unlinks, scenario == 1 ? 3 : scenario == 2 ? 2 : 1);
        QCOMPARE(held, 0);
    }
    void laterLinkChangesAroundItsPin_data() {
        QTest::addColumn<int>("point");
        QTest::addColumn<int>("change");
        const QByteArrayList points{"before-opened", "after-opened", "before-unlink"};
        const QByteArrayList changes{"written", "moved", "replaced"};
        for (int point = 0; point < 3; ++point)
            for (int change = 0; change < 3; ++change)
                QTest::newRow(points[point] + "-" + changes[change]) << point << change;
    }
    void laterLinkChangesAroundItsPin() {
        QFETCH(int, point);
        QFETCH(int, change);
        RemoveFixture fixture(2);
        const auto second = fixture.root + "/second", moved = fixture.root + "/moved";
        int opens = 0;
        bool fired = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            const bool opening = call.kind == Sys::CallKind::OpenAt && call.path == "second";
            opens += opening && phase == Sys::Phase::Before;
            // The first opening is the check of the whole batch.
            const bool now = point == 2
                                 ? call.kind == Sys::CallKind::UnlinkAt && call.path == "source" &&
                                       phase == Sys::Phase::Before
                                 : opening && opens == 2 &&
                                       phase == (point ? Sys::Phase::After : Sys::Phase::Before);
            if (fired || !now)
                return 0;
            fired = opens == 2 && exists(fixture.source) && waitForNextChangeTime(second) &&
                    (change == 0 ? put(second, "changed bytes")
                                 : ::rename(second.constData(), moved.constData()) == 0 &&
                                       (change == 1 || put(second, "foreign bytes")));
            return 0;
        });
        QVERIFY(fired);
        // Any of these changes the file both names share, so the present name notices it
        // as well, unless it happens after its last look.
        QCOMPARE(itemAt(result).value("status").toString(), point == 2 ? "done" : "untouched");
        QCOMPARE(itemAt(result).value("code").toString(), point == 2 ? "" : "changed");
        QCOMPARE(itemAt(result, 1).value("status").toString(), "untouched");
        QCOMPARE(itemAt(result, 1).value("code").toString(), change == 1 ? "missing" : "changed");
        QCOMPARE(get(change ? moved : second), change ? "original bytes" : "changed bytes");
        if (change == 2)
            QCOMPARE(get(second), "foreign bytes");
    }
    void unopenedLaterLinkStillRemovesThisOne() {
        RemoveFixture fixture(2);
        int opens = 0;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::OpenAt &&
                call.path == "second" && ++opens == 2)
                return EACCES;
            return 0;
        });
        QCOMPARE(opens, 2);
        QCOMPARE(itemAt(result).value("status").toString(), "done");
        QCOMPARE(itemAt(result, 1).value("status").toString(), "untouched");
        QCOMPARE(itemAt(result, 1).value("code").toString(), "changed");
        QCOMPARE(get(fixture.root + "/second"), "original bytes");
    }
    void dotNamesAreRefused_data() {
        QTest::addColumn<QByteArray>("name");
        QTest::newRow("self") << QByteArray(".");
        QTest::newRow("parent") << QByteArray("..");
    }
    void dotNamesAreRefused() {
        QFETCH(QByteArray, name);
        RemoveFixture fixture(1);
        // Both lead to the fixture's own folder, whatever a broken check does.
        const auto entry =
            diskEntry(name == "." ? fixture.source + "/." : fixture.source + "/inner/..");
        QVERIFY(entry.data());
        int calls = 0;
        const auto result = removeOnWorker({entry}, [&](auto, auto) {
            ++calls;
            return 0;
        });
        QCOMPARE(calls, 0);
        QCOMPARE(result.result.value("code").toString(), "invalid");
        QCOMPARE(get(fixture.source + "/first"), "original bytes");
        QCOMPARE(get(fixture.source + "/inner/deep"), "original bytes");
    }
    void renamedRootIsMissing_data() {
        QTest::addColumn<bool>("replaced");
        QTest::newRow("renamed") << false;
        QTest::newRow("replaced") << true;
    }
    void renamedRootIsMissing() {
        QFETCH(bool, replaced);
        RemoveFixture fixture(1);
        bool fired = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (!fired && phase == Sys::Phase::After && call.kind == Sys::CallKind::UnlinkAt &&
                call.result == 0)
                fired = ::rename(fixture.source.constData(), fixture.saved.constData()) == 0 &&
                        (!replaced || (::mkdir(fixture.source.constData(), 0700) == 0 &&
                                       put(fixture.source + "/rival", "rival bytes")));
            return 0;
        });
        QVERIFY(fired);
        const auto item = itemAt(result);
        QCOMPARE(item.value("status").toString(), "partial");
        QCOMPARE(item.value("code").toString(), replaced ? "changed" : "missing");
        QCOMPARE(result.result.value("code").toString(), replaced ? "changed" : "missing");
        QCOMPARE(item.value("failed").toInt(), 1);
        QVERIFY(places(item).isEmpty());
        QVERIFY(exists(fixture.saved));
        if (replaced)
            QCOMPARE(get(fixture.source + "/rival"), "rival bytes");
    }
    void deepFailuresKeepOnlyListedLocations() {
        RemoveFixture fixture(1);
        constexpr int depth = 2000;
        const QByteArray name(180, 'l');
        Descriptor current(::open(fixture.source.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC));
        for (int level = 0; level < depth; ++level) {
            QCOMPARE(::mkdirat(current.get(), name.constData(), 0700), 0);
            Descriptor next(
                ::openat(current.get(), name.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC));
            QVERIFY(next.get() >= 0);
            current = std::move(next);
        }
        Descriptor leaf(::openat(current.get(), "leaf", O_WRONLY | O_CREAT | O_EXCL, 0600));
        QVERIFY(leaf.get() >= 0);
        leaf = Descriptor();
        current = Descriptor();
        fixture.confirm();
        size_t most = 0;
        const auto start = ::mallinfo2().uordblks;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            const auto used = ::mallinfo2().uordblks;
            most = std::max(most, used > start ? used - start : 0);
            return phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt &&
                           call.path == "leaf"
                       ? EACCES
                       : 0;
        });
        QCOMPARE(itemAt(result).value("status").toString(), "partial");
        QCOMPARE(itemAt(result).value("failed").toInt(), depth + 2);
        QCOMPARE(itemAt(result).value("failures").toList().size(), 100);
        // A hundred listed locations, not one for every folder on the way up.
        QVERIFY2(most < size_t(150) * depth * (name.size() + 1), qPrintable(QString::number(most)));
        QCOMPARE(removeOnWorker({diskEntry(fixture.source)}).result.value("status").toString(),
                 "done");
    }
    void wholeFolderChangeIsSharedAndDeduplicated() {
        RemoveFixture fixture(1);
        const auto folder = fixture.entries[0].data()->own;
        QList<FolderChange> changes;
        recordWholeFolderChange(changes, {}, true);
        recordWholeFolderChange(changes, folder, false);
        recordWholeFolderChange(changes, diskEntry(fixture.source + "/first").data()->own);
        QVERIFY(changes.isEmpty());
        changes.append({*folder, {"stale"}, {}, {}});
        recordWholeFolderChange(changes, folder);
        recordWholeFolderChange(changes, folder);
        QCOMPARE(changes.size(), 1);
        QVERIFY(changes.first().whole);
        QVERIFY(changes.first().names.isEmpty());
        Descriptor fd(::open(fixture.source.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC));
        QVERIFY(recordChange(&changes, fd.get(), "ignored"));
        QVERIFY(changes.first().names.isEmpty());
        const auto parent = diskEntry(fixture.root).data()->own;
        recordWholeFolderChange(changes, parent);
        QCOMPARE(changes.size(), 2);
        QVERIFY(changes.last().whole);
    }
    void wholeRecheckWaitsAndReleases_data() {
        QTest::addColumn<int>("ending");
        for (int ending = 0; ending < 5; ++ending)
            QTest::newRow(QByteArray::number(ending)) << ending;
    }
    void wholeRecheckWaitsAndReleases() {
        QFETCH(int, ending);
        RemoveFixture fixture(1);
        DirectoryServices services;
        auto model = std::make_unique<DirectoryModel>(&services, nullptr);
        model->setWatch(false);
        model->setPath(QFile::decodeName(fixture.source));
        QTRY_COMPARE(model->status(), DirectoryModel::Ready);
        auto gate = std::make_shared<RemoveGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        std::atomic<int> reads = 0;
        services.scan = [&](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            ++reads;
            gate->wait();
            if (ending == 3)
                result.error = {"permission", path, {}};
            return result;
        };
        if (ending == 4) {
            model->refresh();
            QTRY_VERIFY(gate->entered.load());
            QVERIFY(put(fixture.source + "/new"));
        }
        int done = 0;
        QList<FolderChange> changes;
        recordWholeFolderChange(changes, fixture.entries[0].data()->own);
        services.models->recheck(changes, [&] { ++done; });
        QTRY_VERIFY(gate->entered.load());
        QCOMPARE(done, 0);
        if (ending == 1)
            model->setPath("");
        else if (ending == 2)
            model.reset();
        else
            gate->release();
        QTRY_COMPARE(done, 1);
        if (ending == 3) {
            QVERIFY(model->stale());
            QCOMPARE(model->refreshError().value("code").toString(), "permission");
        }
        if (ending == 4) {
            QCOMPARE(reads.load(), 2);
            QCOMPARE(model->count(), 4);
        }
        gate->release();
        QTRY_COMPARE(services.reads->threads(), 0);
        QCOMPARE(done, 1);
    }
    void removeLinkIndexGroupsOnlyMatchingInodes() {
        RemoveFixture fixture(2);
        QVERIFY(put(fixture.root + "/unrelated"));
        const QList<EntryFacts> facts{*fixture.entries[0].data()->own,
                                      *diskEntry(fixture.root + "/unrelated").data()->own,
                                      *fixture.entries[1].data()->own};
        const auto index = indexRemoveLinks(facts);
        QCOMPARE(index.size(), 2);
        QCOMPARE(index.value({facts[0].device, facts[0].inode}), QList<qsizetype>({0, 2}));
        QCOMPARE(index.value({facts[1].device, facts[1].inode}), QList<qsizetype>({1}));
    }
    void removeLocationBuildsExactNames() {
        const auto root = Location::fromBytes("/selected-\xff");
        QCOMPARE(removeLocation(root, {}).bytes(), root.bytes());
        QCOMPARE(removeLocation(root, {"long\nname", QByteArray(255, 'x')}, "child-\xff").bytes(),
                 root.bytes() + "/long\nname/" + QByteArray(255, 'x') + "/child-\xff");
        QCOMPARE(removeLocation(Location("/"), {"a"}, "b").bytes(), "/a/b");
    }
    void mixedLinkGroupsAndConcurrentChange() {
        RemoveFixture fixture(1);
        QList<Entry> entries;
        for (int group = 0; group < 200; ++group) {
            const auto name = QByteArray::number(group);
            const auto first = fixture.root + "/a-" + name;
            const auto second = fixture.root + "/b-" + name;
            QVERIFY(put(first));
            QCOMPARE(::link(first.constData(), second.constData()), 0);
            entries.append(diskEntry(first));
        }
        for (int group = 199; group >= 0; --group)
            entries.append(diskEntry(fixture.root + "/b-" + QByteArray::number(group)));
        bool edited = false;
        const auto result = removeOnWorker(entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::UnlinkAt &&
                call.path == "a-97")
                edited = put(fixture.root + "/b-97", "concurrent edit");
            return 0;
        });
        QVERIFY(edited);
        QCOMPARE(result.result.value("status").toString(), "partial");
        for (int i = 0; i < entries.size(); ++i) {
            const bool changed = entries[i].data()->name == "b-97";
            QCOMPARE(itemAt(result, i).value("status").toString(), changed ? "untouched" : "done");
            QCOMPARE(itemAt(result, i).value("code").toString(), changed ? "changed" : "");
        }
        QCOMPARE(get(fixture.root + "/b-97"), "concurrent edit");
        QVERIFY(result.touched.first().names.contains("b-97"));
    }
    void deepLongNamesKeepFailureLocation() {
        RemoveFixture fixture(1);
        QCOMPARE(::unlink((fixture.source + "/first").constData()), 0);
        QCOMPARE(::unlink((fixture.source + "/outside").constData()), 0);
        QCOMPARE(::unlink((fixture.source + "/inner/deep").constData()), 0);
        QCOMPARE(::rmdir((fixture.source + "/inner").constData()), 0);
        constexpr int depth = 3000;
        const QByteArray name(180, 'l');
        Descriptor current(::open(fixture.source.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC));
        QVERIFY(current.get() >= 0);
        for (int level = 0; level < depth; ++level) {
            QCOMPARE(::mkdirat(current.get(), name.constData(), 0700), 0);
            Descriptor next(
                ::openat(current.get(), name.constData(), O_PATH | O_DIRECTORY | O_CLOEXEC));
            QVERIFY(next.get() >= 0);
            current = std::move(next);
        }
        Descriptor leaf(::openat(current.get(), "leaf", O_WRONLY | O_CREAT | O_EXCL, 0600));
        QVERIFY(leaf.get() >= 0);
        leaf = Descriptor();
        current = Descriptor();
        fixture.confirm();
        bool failed = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt &&
                call.path == "leaf") {
                failed = true;
                return EACCES;
            }
            if (failed && phase == Sys::Phase::Before &&
                call.kind == Sys::CallKind::OpenFolderInside && call.path == "..")
                return EIO;
            return 0;
        });
        QVERIFY(failed);
        QCOMPARE(itemAt(result).value("status").toString(), "untouched");
        QCOMPARE(itemAt(result).value("failed").toInt(), 2);
        QByteArray path = fixture.source;
        for (int level = 0; level < depth; ++level)
            path += "/" + name;
        path += "/leaf";
        QCOMPARE(itemAt(result)
                     .value("failures")
                     .toList()
                     .first()
                     .toMap()
                     .value("location")
                     .value<Location>()
                     .bytes(),
                 path);
        const auto cleanup = removeOnWorker({diskEntry(fixture.source)});
        QCOMPARE(cleanup.result.value("status").toString(), "done");
        QCOMPARE(itemAt(cleanup).value("removed").toInt(), depth + 2);
        QVERIFY(!exists(fixture.source));
    }
    void safeWalkUsesPathDescriptors() {
        RemoveFixture fixture(1);
        bool pathOnly = true, madeUnreadable = false;
        const auto restore = qScopeGuard([&] { ::chmod(fixture.root.constData(), 0700); });
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::OpenFolderInside)
                pathOnly &= (call.flags & O_PATH) != 0;
            if (!madeUnreadable && phase == Sys::Phase::After &&
                call.kind == Sys::CallKind::OpenFolderInside && call.path == "source" &&
                call.result >= 0)
                madeUnreadable = ::chmod(fixture.root.constData(), 0300) == 0;
            return 0;
        });
        QVERIFY(madeUnreadable);
        QVERIFY(pathOnly);
        QCOMPARE(result.result.value("status").toString(), "done");
        QVERIFY(!exists(fixture.source));
    }
    void vanishedWalkNames_data() {
        QTest::addColumn<int>("point");
        for (int point = 0; point < 5; ++point)
            QTest::newRow(QByteArray::number(point)) << point;
    }
    void vanishedWalkNames() {
        QFETCH(int, point);
        RemoveFixture fixture(1);
        bool fired = false, listed = false, opened = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::CloseDirectory)
                listed = true;
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::OpenAt &&
                call.path == "first" && call.result >= 0)
                opened = true;
            if (!fired && listed && phase == Sys::Phase::Before &&
                ((point == 0 && call.kind == Sys::CallKind::StatAt && call.path == "first") ||
                 (point == 1 && call.kind == Sys::CallKind::OpenAt && call.path == "first") ||
                 (point == 2 && opened && call.kind == Sys::CallKind::StatAt &&
                  call.path == "first") ||
                 (point == 3 && call.kind == Sys::CallKind::OpenFolderInside &&
                  call.path == "inner") ||
                 (point == 4 && call.kind == Sys::CallKind::StatAt && call.path == "inner" &&
                  !exists(fixture.source + "/inner/deep")))) {
                const auto target = fixture.source + (point < 3 ? "/first" : "/inner");
                fired = point < 3 ? ::unlink(target.constData()) == 0
                                  : (point != 3 || ::unlink((target + "/deep").constData()) == 0) &&
                                        ::rmdir(target.constData()) == 0;
            }
            return 0;
        });
        QVERIFY(fired);
        QCOMPARE(itemAt(result).value("failed").toInt(), 0);
        QCOMPARE(result.result.value("status").toString(), "done");
        QCOMPARE(itemAt(result).value("removed").toInt(), point < 3 ? 4 : point == 3 ? 3 : 4);
        QVERIFY(!exists(fixture.source));
    }
    void doneFolderDiscardsResolvedFailures() {
        RemoveFixture fixture(1);
        bool failed = false, resolved = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt &&
                call.path == "first") {
                failed = true;
                return EACCES;
            }
            if (failed && phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt &&
                call.path == "source")
                resolved = ::unlink((fixture.source + "/first").constData()) == 0;
            return 0;
        });
        QVERIFY(failed && resolved);
        QCOMPARE(itemAt(result).value("status").toString(), "done");
        QCOMPARE(itemAt(result).value("code").toString(), "");
        QCOMPARE(itemAt(result).value("failed").toInt(), 0);
        QVERIFY(itemAt(result).value("failures").toList().isEmpty());
        QCOMPARE(result.result.value("code").toString(), "");
        QVERIFY(!result.result.value("location").value<Location>().valid());
    }
    void missingConfirmedEntryHasNoPlaces_data() {
        QTest::addColumn<bool>("later");
        QTest::newRow("preflight") << false;
        QTest::newRow("later-turn") << true;
    }
    void missingConfirmedEntryHasNoPlaces() {
        QFETCH(bool, later);
        RemoveFixture fixture;
        QVERIFY(put(fixture.root + "/second"));
        const QList<Entry> entries{fixture.entries[0], diskEntry(fixture.root + "/second")};
        bool fired = !later && ::unlink((fixture.root + "/second").constData()) == 0;
        const auto result = removeOnWorker(entries, [&](const auto &call, auto phase) {
            if (later && phase == Sys::Phase::After && call.kind == Sys::CallKind::UnlinkAt &&
                call.path == "source")
                fired = ::unlink((fixture.root + "/second").constData()) == 0;
            return 0;
        });
        QVERIFY(fired);
        QCOMPARE(itemAt(result, 1).value("code").toString(), "missing");
        QCOMPARE(itemAt(result, 1).value("status").toString(), "untouched");
        QVERIFY(places(itemAt(result, 1)).isEmpty());
        QCOMPARE(itemAt(result, 1).value("removed").toInt(), 0);
    }
    void touchedOnlyReportsSelectedParentAndWholeRoot_data() {
        QTest::addColumn<bool>("survives");
        QTest::newRow("gone") << false;
        QTest::newRow("surviving") << true;
    }
    void touchedOnlyReportsSelectedParentAndWholeRoot() {
        QFETCH(bool, survives);
        RemoveFixture fixture(1);
        const auto root = *fixture.entries[0].data()->own;
        const auto parent = *diskEntry(fixture.root).data()->own;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            return survives && phase == Sys::Phase::Before &&
                           call.kind == Sys::CallKind::UnlinkAt && call.path == "deep"
                       ? EACCES
                       : 0;
        });
        QCOMPARE(result.touched.size(), 2);
        for (const auto &change : result.touched) {
            if (sameFile(change.folder, parent))
                QCOMPARE(change.names, QSet<QByteArray>{"source"});
            else {
                QVERIFY(sameFile(change.folder, root));
                QVERIFY(change.whole);
                QVERIFY(change.names.isEmpty());
            }
        }
    }
    void changedFolderItselfIsAppliedBeforeFinished_data() {
        QTest::addColumn<int>("operation");
        QTest::addColumn<bool>("empty");
        for (int operation = 0; operation < 3; ++operation)
            for (bool empty : {false, true})
                QTest::newRow(QByteArray::number(operation) + (empty ? "-empty" : "-contents"))
                    << operation << empty;
    }
    void changedFolderItselfIsAppliedBeforeFinished() {
        QFETCH(int, operation);
        QFETCH(bool, empty);
        RemoveFixture fixture(1);
        if (empty) {
            QCOMPARE(::unlink((fixture.source + "/first").constData()), 0);
            QCOMPARE(::unlink((fixture.source + "/outside").constData()), 0);
            QCOMPARE(::unlink((fixture.source + "/inner/deep").constData()), 0);
            QCOMPARE(::rmdir((fixture.source + "/inner").constData()), 0);
        }
        fixture.confirm();
        const auto home = qgetenv("HOME"), data = qgetenv("XDG_DATA_HOME");
        qputenv("HOME", fixture.root + "/home");
        qputenv("XDG_DATA_HOME", fixture.root + "/home/data");
        const auto restore = qScopeGuard([&] {
            qputenv("HOME", home);
            qputenv("XDG_DATA_HOME", data);
        });
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel inside(&services, nullptr), other(&services, nullptr);
        inside.setWatch(false);
        other.setWatch(false);
        inside.setPath(QFile::decodeName(fixture.source));
        other.setPath(QFile::decodeName(fixture.guard));
        QTRY_COMPARE(inside.status(), DirectoryModel::Ready);
        QTRY_COMPARE(other.status(), DirectoryModel::Ready);
        QTRY_COMPARE(services.reads->threads(), 0);
        std::atomic<int> wholeReads = 0, otherReads = 0;
        services.scan = [&](const auto &path, const auto &mounts, const auto &options) {
            if (path.bytes() == fixture.source && options.names.isEmpty())
                ++wholeReads;
            if (path.bytes() == fixture.guard)
                ++otherReads;
            return scanFolder(path, mounts, options);
        };
        auto view = std::unique_ptr<FileOperation>(
            operation == 0   ? files.remove(QVariant::fromValue(fixture.entries[0]))
            : operation == 1 ? files.trash(QVariant::fromValue(fixture.entries[0]))
                             : files.rename(fixture.entries[0], "renamed"));
        bool observed = false;
        connect(view.get(), &FileOperation::finished, this, [&](const auto &) {
            observed = inside.count() == 0 && wholeReads == 1 &&
                       inside.refreshError().value("code").toString() == "missing" &&
                       !inside.loadedPath().valid() && otherReads == 0;
        });
        QSignalSpy finished(view.get(), &FileOperation::finished);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(observed);
        QCOMPARE(view->result().value("status").toString(), "done");
        QCOMPARE(otherReads.load(), 0);
        QTRY_COMPARE(services.reads->threads(), 0);
        QTRY_COMPARE(services.changes->threads(), 0);
    }
    void mountedErrorsAtEveryRemovalBoundary_data() {
        QTest::addColumn<bool>("folder");
        QTest::addColumn<bool>("inside");
        for (bool folder : {false, true})
            for (bool inside : {false, true})
                QTest::newRow(QByteArray::number(folder) + "-" + QByteArray::number(inside))
                    << folder << inside;
    }
    void mountedErrorsAtEveryRemovalBoundary() {
        QFETCH(bool, folder);
        QFETCH(bool, inside);
        RemoveFixture fixture(folder || inside ? 1 : 0);
        const QByteArray name = inside ? (folder ? "inner" : "first") : "source";
        bool fired = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.path == name &&
                call.kind == (folder ? Sys::CallKind::OpenFolderInside : Sys::CallKind::UnlinkAt)) {
                fired = true;
                return folder ? EXDEV : EBUSY;
            }
            return 0;
        });
        QVERIFY(fired);
        QCOMPARE(itemAt(result).value("code").toString(), "mounted");
        QVERIFY(exists(fixture.source + (inside ? "/" + name : QByteArray())));
    }
    void unlinkGuardRejectsEscape() {
        RemoveFixture fixture;
        const auto outside = fixture.root + "-outside";
        QVERIFY(put(outside, "outside bytes"));
        const auto cleanup = qScopeGuard([&] { ::unlink(outside.constData()); });
        Descriptor parent(
            ::open(QFile::encodeName(fixture.temporary.path()).constData(), O_PATH | O_DIRECTORY));
        QCOMPARE(Sys::unlinkAt(parent.get(), "../" + outside.mid(outside.lastIndexOf('/') + 1)),
                 -1);
        QCOMPARE(errno, EPERM);
        Descriptor above(
            ::open(QFile::encodeName(QFileInfo(fixture.temporary.path()).path()).constData(),
                   O_PATH | O_DIRECTORY));
        QCOMPARE(Sys::unlinkAt(above.get(), outside.mid(outside.lastIndexOf('/') + 1)), -1);
        QCOMPARE(errno, EPERM);
        QCOMPARE(get(outside), "outside bytes");
        QVERIFY(put(fixture.root + "/allowed", "allowed"));
        QCOMPARE(Sys::unlinkAt(parent.get(), "allowed"), 0);
        QVERIFY(!exists(fixture.root + "/allowed"));
    }
    void itemFinalizer_data() {
        QTest::addColumn<int>("presence");
        QTest::addColumn<qint64>("removed");
        QTest::addColumn<QString>("status");
        QTest::newRow("done") << int(RemovePresence::Gone) << qint64(2) << QString("done");
        QTest::newRow("untouched")
            << int(RemovePresence::Present) << qint64(0) << QString("untouched");
        QTest::newRow("partial") << int(RemovePresence::Present) << qint64(1) << QString("partial");
        QTest::newRow("unknown") << int(RemovePresence::Unknown) << qint64(0) << QString("unknown");
        QTest::newRow("foreign") << int(RemovePresence::Foreign) << qint64(0)
                                 << QString("untouched");
        QTest::newRow("foreign-partial")
            << int(RemovePresence::Foreign) << qint64(1) << QString("partial");
    }
    void itemFinalizer() {
        QFETCH(int, presence);
        QFETCH(qint64, removed);
        QFETCH(QString, status);
        RemoveEntryState state{Location("/example"),
                               RemovePresence(presence),
                               removed,
                               1,
                               {QVariantMap{{"code", "permission"}}},
                               "permission"};
        const auto result = finishRemoveEntry(state);
        QCOMPARE(result.value("status").toString(), status);
        QCOMPARE(result.value("removed").toLongLong(), removed);
        QCOMPARE(result.value("failed").toLongLong(), status == "done" ? qint64(0) : qint64(1));
        QCOMPARE(result.value("failures").toList(),
                 status == "done" ? QVariantList() : state.failures);
        QCOMPARE(result.value("code").toString(), status == "done" ? "" : "permission");
        QCOMPARE(places(result).isEmpty(), state.presence == RemovePresence::Gone ||
                                               state.presence == RemovePresence::Foreign);
    }
    void invalidBatchNeverCallsSys() {
        RemoveFixture fixture(1);
        const auto child = diskEntry(fixture.source + "/first");
        for (const auto &entries : {QList<Entry>{}, QList<Entry>{{}},
                                    QList<Entry>{fixture.entries[0], fixture.entries[0]},
                                    QList<Entry>{fixture.entries[0], child}}) {
            int calls = 0;
            const auto result = removeOnWorker(entries, [&](auto, auto) {
                ++calls;
                return 0;
            });
            QCOMPARE(calls, 0);
            QCOMPARE(result.result.value("code").toString(), "invalid");
            QVERIFY(exists(fixture.source + "/first"));
        }
    }
    void preflightIsAllOrNothing_data() {
        QTest::addColumn<bool>("missing");
        QTest::newRow("changed") << false;
        QTest::newRow("missing") << true;
    }
    void preflightIsAllOrNothing() {
        QFETCH(bool, missing);
        RemoveFixture fixture;
        QVERIFY(put(fixture.root + "/second"));
        const auto second = diskEntry(fixture.root + "/second");
        QVERIFY(waitForNextChangeTime(fixture.root + "/second"));
        if (missing)
            QCOMPARE(::rename((fixture.root + "/second").constData(), fixture.saved.constData()),
                     0);
        else
            QVERIFY(put(fixture.root + "/second", "edited after confirmation"));
        int unlinks = 0;
        const auto result =
            removeOnWorker({fixture.entries[0], second}, [&](const auto &call, auto phase) {
                unlinks += phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt;
                return 0;
            });
        QCOMPARE(unlinks, 0);
        QCOMPARE(result.result.value("status").toString(), "failed");
        QCOMPARE(itemAt(result).value("code").toString(), "");
        QCOMPARE(itemAt(result, 1).value("code").toString(), missing ? "missing" : "changed");
        QCOMPARE(itemAt(result, 1).value("status").toString(), "untouched");
        QCOMPARE(get(fixture.source), "original bytes");
    }
    void laterChangeSkipsOnlyThatEntry() {
        RemoveFixture fixture;
        QVERIFY(put(fixture.root + "/second"));
        QVERIFY(put(fixture.root + "/third"));
        QList<Entry> entries{fixture.entries[0], diskEntry(fixture.root + "/second"),
                             diskEntry(fixture.root + "/third")};
        bool edited = false;
        const auto result = removeOnWorker(entries, [&](const auto &call, auto phase) {
            if (!edited && phase == Sys::Phase::After && call.kind == Sys::CallKind::UnlinkAt &&
                call.path == "source")
                edited = waitForNextChangeTime(fixture.root + "/second") &&
                         put(fixture.root + "/second", "later edit");
            return 0;
        });
        QVERIFY(edited);
        QCOMPARE(result.result.value("status").toString(), "partial");
        QCOMPARE(itemAt(result).value("status").toString(), "done");
        QCOMPARE(itemAt(result, 1).value("code").toString(), "changed");
        QCOMPARE(itemAt(result, 2).value("status").toString(), "done");
        QCOMPARE(get(fixture.root + "/second"), "later edit");
        QCOMPARE(result.touched.size(), 1);
        QCOMPARE(result.touched.first().names, (QSet<QByteArray>{"source", "second", "third"}));
        QVERIFY(!exists(fixture.root + "/third"));
    }
    void selectedMountStopsWholeBatchBeforeUnlink() {
        RemoveFixture fixture;
        QVERIFY(put(fixture.root + "/second"));
        const QList<Entry> entries{fixture.entries[0], diskEntry(fixture.root + "/second")};
        int mounts = 0, unlinks = 0;
        const auto result = removeOnWorker(entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::StatAt &&
                call.mask == STATX_MNT_ID && call.result == 0 && ++mounts == 4)
                ++static_cast<struct statx *>(call.output)->stx_mnt_id;
            unlinks += phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt;
            return 0;
        });
        QCOMPARE(unlinks, 0);
        QCOMPARE(result.result.value("status").toString(), "failed");
        QCOMPARE(itemAt(result).value("code").toString(), "");
        QCOMPARE(itemAt(result, 1).value("code").toString(), "mounted");
        QCOMPARE(get(fixture.source), "original bytes");
        QCOMPARE(get(fixture.root + "/second"), "original bytes");
    }
    void refuseMounts_data() {
        QTest::addColumn<QByteArray>("target");
        QTest::addColumn<QByteArray>("when");
        QTest::addColumn<bool>("refuse");
        QTest::newRow("on entry") << QByteArray("source") << QByteArray("before") << true;
        QTest::newRow("inside") << QByteArray("source/inner") << QByteArray("before") << true;
        QTest::newRow("file inside") << QByteArray("source/first") << QByteArray("before") << true;
        QTest::newRow("through link") << QByteArray("source/inner") << QByteArray("link") << true;
        QTest::newRow("without option")
            << QByteArray("source/inner") << QByteArray("before") << false;
        QTest::newRow("before its turn")
            << QByteArray("source/inner") << QByteArray("turn") << true;
        QTest::newRow("during its turn")
            << QByteArray("source/inner") << QByteArray("walk") << true;
    }
    void refuseMounts() {
        if (!qEnvironmentVariableIsSet("FIO_TEST_PRIVATE_MOUNTS"))
            QSKIP("Runs in a private mount namespace as the remove_mounts test");
        QFETCH(QByteArray, target);
        QFETCH(QByteArray, when);
        QFETCH(bool, refuse);
        RemoveFixture fixture(1);
        const auto path = fixture.root + "/" + target;
        QVERIFY(put(fixture.root + "/second"));
        QCOMPARE(::mkdir((fixture.root + "/third").constData(), 0700), 0);
        QCOMPARE(::symlink(".", (fixture.root + "/alias").constData()), 0);
        const auto from = fixture.guard + (target == "source/first" ? "/bytes" : "");
        bool mounted = false;
        const auto mountNow = [&] {
            mounted = ::mount(from.constData(), path.constData(), nullptr, MS_BIND, nullptr) == 0;
        };
        const auto cleanup = qScopeGuard([&] {
            if (mounted)
                QCOMPARE(::umount(path.constData()), 0);
        });
        if (when == "before" || when == "link")
            mountNow();
        const auto base = fixture.root + (when == "link" ? "/alias" : "");
        const QList<Entry> entries{diskEntry(base + "/second"), diskEntry(base + "/source"),
                                   diskEntry(base + "/third")};
        const auto before = treeBytes(fixture.source);
        int unlinks = 0;
        const auto hook = [&](const auto &call, auto phase) {
            if (when == "turn" && !mounted && phase == Sys::Phase::After &&
                call.kind == Sys::CallKind::UnlinkAt && call.path == "second")
                mountNow();
            if (when == "walk" && !mounted && phase == Sys::Phase::Before &&
                call.kind == Sys::CallKind::OpenFolderInside && call.path == "inner")
                mountNow();
            unlinks += phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt;
            return 0;
        };
        const auto result = removeOnWorker(entries, hook, {}, RemoveOptions{refuse});
        QVERIFY(mounted);
        const auto source = itemAt(result, 1);
        QCOMPARE(source.value("code").toString(), "mounted");
        QCOMPARE(places(source), QList<Location>{entries[1].location()});
        const bool whole = refuse && (when == "before" || when == "link");
        QCOMPARE(result.result.value("status").toString(), whole ? "failed" : "partial");
        for (int other : {0, 2}) {
            QCOMPARE(itemAt(result, other).value("status").toString(),
                     whole ? "untouched" : "done");
            QCOMPARE(itemAt(result, other).value("code").toString(), "");
            QCOMPARE(exists(entries[other].location().bytes()), whole);
        }
        if (whole)
            QCOMPARE(unlinks, 0);
        if (whole || when == "turn") {
            QCOMPARE(source.value("status").toString(), "untouched");
            QCOMPARE(source.value("removed").toInt(), 0);
        } else {
            QCOMPARE(source.value("status").toString(), "partial");
            QCOMPARE(source.value("removed").toInt(), 2);
        }
        if (whole)
            QCOMPARE(treeBytes(fixture.source), before);
        QCOMPARE(exists(fixture.source + "/first"),
                 target != "source" && (whole || when == "turn"));
    }
    void unreadableMountsRefuse_data() {
        QTest::addColumn<int>("failing");
        QTest::newRow("first check") << 1;
        QTest::newRow("its turn") << 2;
    }
    void unreadableMountsRefuse() {
        QFETCH(int, failing);
        RemoveFixture fixture(1);
        QVERIFY(put(fixture.root + "/second"));
        const QList<Entry> entries{diskEntry(fixture.root + "/second"), fixture.entries[0]};
        const auto before = treeBytes(fixture.source);
        int looks = 0;
        const auto hook = [&](const auto &call, auto phase) {
            return phase == Sys::Phase::Before && call.kind == Sys::CallKind::Open &&
                           call.path == "/proc/self/mountinfo" && ++looks == failing
                       ? EACCES
                       : 0;
        };
        const auto result = removeOnWorker(entries, hook, {}, RemoveOptions{true});
        QCOMPARE(looks, failing);
        QCOMPARE(itemAt(result).value("status").toString(), failing == 1 ? "untouched" : "done");
        QCOMPARE(exists(fixture.root + "/second"), failing == 1);
        QCOMPARE(itemAt(result, 1).value("status").toString(), "untouched");
        QCOMPARE(itemAt(result, 1).value("code").toString(), "unavailable");
        QCOMPARE(treeBytes(fixture.source), before);
    }
    void nextChangeTimeIsLater() {
        RemoveFixture fixture;
        struct stat before{}, after{};
        for (int i = 0; i < 20; ++i) {
            QCOMPARE(::lstat(fixture.source.constData(), &before), 0);
            QVERIFY(waitForNextChangeTime(fixture.source));
            QVERIFY(put(fixture.source, "next bytes"));
            QCOMPARE(::lstat(fixture.source.constData(), &after), 0);
            QVERIFY(laterChangeTime(after, before));
        }
        QVERIFY(!exists(fixture.root + "/.clock"));
    }
    void removeOptionsNeedABoolean() {
        QVERIFY(!removeOptions({})->refuseMounts);
        QVERIFY(!removeOptions({{"refuseMounts", false}})->refuseMounts);
        QVERIFY(removeOptions({{"refuseMounts", true}})->refuseMounts);
        QVERIFY(
            removeOptions({{"refuseMounts", QVariant::fromValue(QJSValue(true))}})->refuseMounts);
        for (const auto &value :
             {QVariant(), QVariant(1), QVariant("true"), QVariant(QVariantList{})})
            QVERIFY(!removeOptions({{"refuseMounts", value}}));
    }
    void optionsFromJavaScript() {
        RemoveFixture fixture(1);
        QQmlEngine engine;
        const auto files = engineFiles(engine);
        QVERIFY(files);
        engine.globalObject().setProperty("Files", engine.newQObject(files));
        engine.globalObject().setProperty("entry", engine.toScriptValue(fixture.entries[0]));
        const auto run = [&](const QString &options) {
            auto operation = qobject_cast<FileOperation *>(
                engine.evaluate("Files.remove(entry, " + options + ")").toQObject());
            if (!operation || !QTest::qWaitFor([&] { return !operation->running(); }))
                return QStringList();
            const auto item = operation->result().value("items").toList().value(0).toMap();
            return QStringList{operation->result().value("code").toString(),
                               item.value("status").toString()};
        };
        const auto before = treeBytes(fixture.source);
        for (const auto &value : {"undefined", "null", "1", "'true'"})
            QCOMPARE(run(QString("{refuseMounts: %1}").arg(value)),
                     (QStringList{"invalid", "untouched"}));
        QCOMPARE(treeBytes(fixture.source), before);
        QCOMPARE(run("{refuseMounts: true}"), (QStringList{"", "done"}));
        QVERIFY(!exists(fixture.source));
        QTRY_COMPARE(DirectoryServices::instance()->changes->threads(), 0);
    }
    void deepContentsAreNotConfirmedButDirectNamesAre_data() {
        QTest::addColumn<bool>("direct");
        QTest::newRow("deeper-write-allowed") << false;
        QTest::newRow("direct-addition-refused") << true;
    }
    void deepContentsAreNotConfirmedButDirectNamesAre() {
        QFETCH(bool, direct);
        RemoveFixture fixture(1);
        QVERIFY(waitForNextChangeTime(fixture.source));
        QVERIFY(put(fixture.source + (direct ? "/new" : "/inner/deep"), "new contents"));
        const auto result = removeOnWorker(fixture.entries);
        QCOMPARE(result.result.value("status").toString(), direct ? "failed" : "done");
        if (direct) {
            QCOMPARE(result.result.value("code").toString(), "changed");
            QCOMPARE(get(fixture.source + "/new"), "new contents");
            QCOMPARE(itemAt(result).value("removed").toInt(), 0);
        } else {
            QVERIFY(!exists(fixture.source));
            QCOMPARE(itemAt(result).value("removed").toInt(), 5);
        }
    }
    void fileKinds_data() {
        QTest::addColumn<int>("kind");
        for (int kind = 0; kind < 12; ++kind)
            QTest::newRow(QByteArray::number(kind)) << kind;
    }
    void fileKinds() {
        QFETCH(int, kind);
        RemoveFixture fixture(1);
        const auto path = fixture.root + "/item";
        qint64 expected = 1;
        if (kind == 0 || kind == 9) {
            QVERIFY(put(path));
            if (kind == 9)
                QCOMPARE(::chmod(path.constData(), 0400), 0);
        } else if (kind == 1 || kind == 8 || kind == 10) {
            QCOMPARE(::mkdir(path.constData(), 0700), 0);
            if (kind != 8) {
                QVERIFY(put(path + "/inside"));
                ++expected;
            }
            if (kind == 10)
                QCOMPARE(::chmod(path.constData(), 0500), 0);
        } else if (kind >= 2 && kind <= 5) {
            const auto target = kind == 2   ? fixture.guard + "/bytes"
                                : kind == 3 ? fixture.guard + "/folder"
                                : kind == 4 ? fixture.guard
                                            : fixture.root + "/absent";
            QCOMPARE(::symlink(target.constData(), path.constData()), 0);
        } else if (kind == 6) {
            QCOMPARE(::mkfifo(path.constData(), 0600), 0);
        } else if (kind == 7) {
            Descriptor socket(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
            QVERIFY(socket.get() >= 0);
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            QVERIFY(path.size() < qsizetype(sizeof(address.sun_path)));
            std::memcpy(address.sun_path, path.constData(), size_t(path.size() + 1));
            QCOMPARE(::bind(socket.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)),
                     0);
        } else {
            QCOMPARE(::symlink(fixture.source.constData(), path.constData()), 0);
        }
        const auto result = removeOnWorker({diskEntry(path)});
        if (kind == 10) {
            QCOMPARE(itemAt(result).value("status").toString(), "untouched");
            QCOMPARE(result.result.value("code").toString(), "permission");
            QCOMPARE(get(path + "/inside"), "original bytes");
            struct stat facts{};
            QCOMPARE(::stat(path.constData(), &facts), 0);
            QCOMPARE(facts.st_mode & 0777, mode_t(0500));
            QCOMPARE(::chmod(path.constData(), 0700), 0);
        } else {
            QCOMPARE(result.result.value("status").toString(), "done");
            QCOMPARE(itemAt(result).value("removed").toLongLong(), expected);
            QVERIFY(!exists(path));
        }
    }
    void exactNames_data() {
        QTest::addColumn<QByteArray>("name");
        for (const auto &name :
             {QByteArray("#?%"), QByteArray("new\nline"), QByteArray("raw-\xff"),
              QByteArray(255, 'x'), QByteArray("same-\xc3\xa9"), QByteArray("same-e\xcc\x81")})
            QTest::newRow(name.toHex()) << name;
    }
    void exactNames() {
        QFETCH(QByteArray, name);
        RemoveFixture fixture;
        const auto folder = fixture.root + "/folder-\xff";
        QCOMPARE(::mkdir(folder.constData(), 0700), 0);
        QVERIFY(put(folder + "/" + name));
        const auto entry = diskEntry(folder + "/" + name);
        const auto result = removeOnWorker({entry});
        QCOMPARE(result.result.value("status").toString(), "done");
        QCOMPARE(itemAt(result).value("location").value<Location>().bytes(), folder + "/" + name);
        QVERIFY(!exists(folder + "/" + name));
        QCOMPARE(::rmdir(folder.constData()), 0);
    }
    void hardLinks_data() {
        QTest::addColumn<int>("edit");
        QTest::newRow("two-links") << 0;
        QTest::newRow("write-between-entries") << 1;
        QTest::newRow("write-during-unlink") << 2;
        QTest::newRow("outside-batch-link") << 3;
    }
    void hardLinks() {
        QFETCH(int, edit);
        RemoveFixture fixture(2);
        const auto second = fixture.root + "/second";
        const auto outside = fixture.root + "/outside-batch";
        if (edit == 3) {
            QCOMPARE(::link(fixture.source.constData(), outside.constData()), 0);
            fixture.entries = {diskEntry(fixture.source), diskEntry(second)};
        }
        bool fired = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::UnlinkAt &&
                call.path == "source" && edit == 2)
                fired = put(second, "concurrent edit");
            if (!fired && edit == 1 && phase == Sys::Phase::Before &&
                call.kind == Sys::CallKind::Open && call.path == fixture.root &&
                !exists(fixture.source))
                fired = waitForNextChangeTime(second) && put(second, "concurrent edit");
            return 0;
        });
        QCOMPARE(itemAt(result).value("status").toString(), "done");
        if (edit == 1 || edit == 2) {
            QVERIFY(fired);
            QCOMPARE(itemAt(result, 1).value("code").toString(), "changed");
            QCOMPARE(get(second), "concurrent edit");
        } else {
            QCOMPARE(result.result.value("status").toString(), "done");
            QVERIFY(!exists(second));
        }
        if (edit == 3)
            QCOMPARE(get(outside), "original bytes");
    }
    void onlyRemovedLinkChecksEveryAttribute() {
        RemoveFixture fixture(2);
        struct statx before{}, after{};
        QCOMPARE(::statx(AT_FDCWD, fixture.source.constData(), AT_SYMLINK_NOFOLLOW,
                         STATX_BASIC_STATS, &before),
                 0);
        after = before;
        --after.stx_nlink;
        ++after.stx_ctime.tv_nsec;
        const auto expected = *fixture.entries[0].data()->own;
        QVERIFY(onlyRemovedLink(before, after, expected));
        for (int field = 0; field < 10; ++field) {
            auto altered = after;
            switch (field) {
            case 0:
                ++altered.stx_size;
                break;
            case 1:
                ++altered.stx_mtime.tv_sec;
                break;
            case 2:
                ++altered.stx_mtime.tv_nsec;
                break;
            case 3:
                altered.stx_mode ^= 0400;
                break;
            case 4:
                ++altered.stx_uid;
                break;
            case 5:
                ++altered.stx_gid;
                break;
            case 6:
                ++altered.stx_nlink;
                break;
            case 7:
                ++altered.stx_ino;
                break;
            case 8:
                ++altered.stx_dev_minor;
                break;
            case 9:
                altered.stx_mode = S_IFDIR | 0700;
                break;
            }
            QVERIFY(!onlyRemovedLink(before, altered, expected));
        }
        auto stale = expected;
        ++stale.changed.seconds;
        QVERIFY(!onlyRemovedLink(before, after, stale));
        before.stx_nlink = 0;
        QVERIFY(!onlyRemovedLink(before, after, expected));
    }
    void linkRemovedInsideFolderUpdatesConfirmedSibling_data() {
        QTest::addColumn<bool>("edit");
        QTest::newRow("own-unlink") << false;
        QTest::newRow("concurrent-write") << true;
    }
    void linkRemovedInsideFolderUpdatesConfirmedSibling() {
        QFETCH(bool, edit);
        RemoveFixture fixture(1);
        const auto sibling = fixture.root + "/sibling";
        QCOMPARE(::link((fixture.source + "/first").constData(), sibling.constData()), 0);
        fixture.confirm();
        const QList<Entry> entries{fixture.entries[0], diskEntry(sibling)};
        bool fired = false;
        const auto result = removeOnWorker(entries, [&](const auto &call, auto phase) {
            if (edit && phase == Sys::Phase::After && call.kind == Sys::CallKind::UnlinkAt &&
                call.path == "first")
                fired = put(sibling, "concurrent edit");
            return 0;
        });
        QCOMPARE(itemAt(result).value("status").toString(), "done");
        if (edit) {
            QVERIFY(fired);
            QCOMPARE(itemAt(result, 1).value("code").toString(), "changed");
            QCOMPARE(get(sibling), "concurrent edit");
        } else {
            QCOMPARE(itemAt(result, 1).value("status").toString(), "done");
            QVERIFY(!exists(sibling));
        }
    }
    void openat2HasNoFallback_data() {
        QTest::addColumn<int>("error");
        QTest::addColumn<QString>("code");
        QTest::newRow("enosys") << ENOSYS << QString("unsupported");
        QTest::newRow("einval") << EINVAL << QString("unsupported");
        QTest::newRow("eperm") << EPERM << QString("permission");
        QTest::newRow("mount") << EXDEV << QString("mounted");
    }
    void openat2HasNoFallback() {
        QFETCH(int, error);
        QFETCH(QString, code);
        RemoveFixture fixture(1);
        int unlinks = 0;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::OpenFolderInside)
                return error;
            unlinks += phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt;
            return 0;
        });
        QCOMPARE(unlinks, 0);
        QCOMPARE(itemAt(result).value("status").toString(), "untouched");
        QCOMPARE(result.result.value("code").toString(), code);
        QCOMPARE(get(fixture.source + "/inner/deep"), "original bytes");
    }
    void unlinkErrors_data() {
        QTest::addColumn<bool>("effect");
        QTest::addColumn<int>("observation");
        for (bool effect : {false, true})
            for (int observation = 0; observation < 4; ++observation)
                QTest::newRow(QByteArray::number(effect) + "-" + QByteArray::number(observation))
                    << effect << observation;
    }
    void unlinkErrors() {
        QFETCH(bool, effect);
        QFETCH(int, observation);
        RemoveFixture fixture;
        // Made before the unlink, so it can't get the removed file's inode number.
        const auto rival = fixture.root + "/rival";
        QVERIFY(put(rival, "foreign bytes"));
        bool failed = false, foreign = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (call.kind == Sys::CallKind::UnlinkAt &&
                phase == (effect ? Sys::Phase::After : Sys::Phase::Before)) {
                failed = true;
                if (observation == 3) {
                    if (!effect && ::rename(fixture.source.constData(), fixture.saved.constData()))
                        return EIO;
                    foreign = ::rename(rival.constData(), fixture.source.constData()) == 0;
                }
                return EIO;
            }
            if (failed && observation == 1 && phase == Sys::Phase::Before &&
                call.kind == Sys::CallKind::StatAt)
                return EACCES;
            if (failed && observation == 2 && phase == Sys::Phase::After &&
                call.kind == Sys::CallKind::Filesystem && call.result == 0)
                static_cast<struct statfs *>(call.output)->f_type = FUSE_SUPER_MAGIC;
            return 0;
        });
        QVERIFY(failed);
        const bool unknown = observation == 1 || observation == 2;
        const bool removed = !unknown && (effect || foreign);
        QCOMPARE(itemAt(result).value("status").toString(), unknown   ? "unknown"
                                                            : removed ? "done"
                                                                      : "untouched");
        QCOMPARE(itemAt(result).value("removed").toInt(), removed ? 1 : 0);
        QCOMPARE(itemAt(result).value("failed").toInt(), removed ? 0 : 1);
        QCOMPARE(itemAt(result).value("code").toString(), unknown   ? "unknown"
                                                          : removed ? ""
                                                                    : "unavailable");
        if (foreign) {
            QCOMPARE(get(fixture.source), "foreign bytes");
            QVERIFY(places(itemAt(result)).isEmpty());
        }
    }
    void folderReplacement_data() {
        QTest::addColumn<int>("point");
        QTest::addColumn<bool>("link");
        for (int point = 0; point < 3; ++point)
            for (bool link : {false, true})
                QTest::newRow(QByteArray::number(point) + (link ? "-link" : "-folder"))
                    << point << link;
    }
    void folderReplacement() {
        QFETCH(int, point);
        QFETCH(bool, link);
        RemoveFixture fixture(1);
        bool fired = false, read = false, deep = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::ReadDirectory)
                read = true;
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::OpenFolderInside &&
                call.path == "inner" && call.result >= 0)
                deep = true;
            if (!fired && phase == Sys::Phase::Before &&
                ((point == 0 && call.kind == Sys::CallKind::OpenFolderInside &&
                  call.path == "source") ||
                 (point == 1 && read && call.kind == Sys::CallKind::StatAt &&
                  !call.path.isEmpty()) ||
                 (point == 2 && deep && call.kind == Sys::CallKind::ReadDirectory))) {
                if (::rename(fixture.source.constData(), fixture.saved.constData()))
                    return EIO;
                fired = link ? ::symlink(fixture.guard.constData(), fixture.source.constData()) == 0
                             : ::mkdir(fixture.source.constData(), 0700) == 0 &&
                                   put(fixture.source + "/rival", "rival bytes");
            }
            return 0;
        });
        QVERIFY(fired);
        QVERIFY(result.result.value("status").toString() != "done");
        QVERIFY(exists(fixture.source));
        if (!link)
            QCOMPARE(get(fixture.source + "/rival"), "rival bytes");
        QVERIFY(places(itemAt(result)).isEmpty() ||
                places(itemAt(result)) == QList<Location>{fixture.entries[0].location()});
    }
    void movedParentStopsAscent() {
        RemoveFixture fixture(1);
        QCOMPARE(::mkdir((fixture.root + "/elsewhere").constData(), 0700), 0);
        bool moved = false;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (!moved && phase == Sys::Phase::After && call.kind == Sys::CallKind::UnlinkAt &&
                call.path == "deep")
                moved = ::rename((fixture.source + "/inner").constData(),
                                 (fixture.root + "/elsewhere/inner").constData()) == 0;
            return 0;
        });
        QVERIFY(moved);
        QCOMPARE(result.result.value("code").toString(), "changed");
        QVERIFY(exists(fixture.root + "/elsewhere/inner"));
    }
    void cancellation_data() {
        QTest::addColumn<int>("point");
        for (int point = 0; point < 4; ++point)
            QTest::newRow(QByteArray::number(point)) << point;
    }
    void cancellation() {
        QFETCH(int, point);
        RemoveFixture fixture(point == 2 ? 1 : 0);
        QVERIFY(put(fixture.root + "/second"));
        const QList<Entry> entries{fixture.entries[0], diskEntry(fixture.root + "/second")};
        const auto task = changeTask();
        if (point == 0)
            task->cancel();
        bool fired = point == 0;
        const auto result = removeOnWorker(
            entries,
            [&](const auto &call, auto phase) {
                if (!fired && phase == Sys::Phase::After &&
                    ((point == 1 && call.kind == Sys::CallKind::StatAt && call.path == "source") ||
                     ((point == 2 || point == 3) && call.kind == Sys::CallKind::UnlinkAt &&
                      call.result == 0))) {
                    fired = true;
                    task->cancel();
                }
                return 0;
            },
            task);
        QVERIFY(fired);
        QCOMPARE(result.result.value("status").toString(), "cancelled");
        QCOMPARE(itemAt(result).value("code").toString(), "");
        QCOMPARE(itemAt(result, 1), unstartedItemResult(entries[1].location()));
        QCOMPARE(get(fixture.root + "/second"), "original bytes");
        QCOMPARE(itemAt(result).value("status").toString(), point == 2   ? "partial"
                                                            : point == 3 ? "done"
                                                                         : "untouched");
        QCOMPARE(task->state().done, qint64(point >= 2 ? 1 : 0));
        QCOMPARE(task->state().total, qint64(point == 2 ? -1 : 2));
    }
    void failureCountsAreBoundedAndSiblingsContinue() {
        RemoveFixture fixture(1);
        for (int i = 0; i < 150; ++i)
            QVERIFY(put(fixture.source + "/fail-" + QByteArray::number(i)));
        fixture.confirm();
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            return phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt &&
                           call.path.startsWith("fail-")
                       ? EACCES
                       : 0;
        });
        const auto item = itemAt(result);
        QCOMPARE(item.value("status").toString(), "partial");
        QCOMPARE(item.value("failed").toInt(), 151);
        QCOMPARE(item.value("failures").toList().size(), 100);
        QCOMPARE(item.value("removed").toInt(), 4);
        QCOMPARE(item.value("code").toString(), "permission");
        for (const auto &value : item.value("failures").toList())
            QVERIFY(value.toMap()
                        .value("location")
                        .value<Location>()
                        .bytes()
                        .startsWith(fixture.source + "/fail-"));
        QVERIFY(!exists(fixture.source + "/inner"));
        QVERIFY(!exists(fixture.source + "/outside"));
        QVERIFY(result.result.value("location")
                    .value<Location>()
                    .bytes()
                    .startsWith(fixture.source + "/fail-"));
    }
    void continuousWriterStopsAtNotEmpty() {
        RemoveFixture fixture(1);
        bool afterRemoval = false;
        int additions = 0;
        const auto result = removeOnWorker(fixture.entries, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::UnlinkAt &&
                call.result == 0)
                afterRemoval = true;
            if (afterRemoval && phase == Sys::Phase::Before && call.kind == Sys::CallKind::OpenAt &&
                call.path == "." && fdPath(call.fd) == fixture.source) {
                QProcess rival;
                rival.start("timeout",
                            {"10", "python3", "-c",
                             "import sys\nwith open(sys.argv[1],'wb') as f: f.write(b'writer')\n",
                             QFile::decodeName(fixture.source + "/writer-" +
                                               QByteArray::number(++additions))});
                if (rival.waitForFinished(15000) && rival.exitStatus() == QProcess::NormalExit &&
                    rival.exitCode() == 0)
                    afterRemoval = false;
            }
            return 0;
        });
        QCOMPARE(additions, 5);
        QCOMPARE(result.result.value("code").toString(), "not-empty");
        QCOMPARE(itemAt(result).value("status").toString(), "partial");
        QVERIFY(exists(fixture.source + "/writer-5"));
    }
    void twentyThousandChildren() {
        RemoveFixture fixture(1);
        for (int i = 0; i < 20000; ++i)
            QVERIFY(put(fixture.source + "/file-" + QByteArray::number(i), "x"));
        fixture.confirm();
        const auto task = changeTask();
        const auto result = removeOnWorker(fixture.entries, {}, task);
        QCOMPARE(result.result.value("status").toString(), "done");
        QCOMPARE(itemAt(result).value("removed").toInt(), 20005);
        QCOMPARE(task->state().done, qint64(20005));
        QCOMPARE(task->state().total, qint64(-1));
        QVERIFY(!exists(fixture.source));
    }
    void fiveThousandDeepWithLowDescriptorLimit() {
        RemoveFixture fixture(1);
        Descriptor current(::open(fixture.source.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        QVERIFY(current.get() >= 0);
        for (int depth = 0; depth < 5000; ++depth) {
            QCOMPARE(::mkdirat(current.get(), "d", 0700), 0);
            Descriptor next(::openat(current.get(), "d", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
            QVERIFY(next.get() >= 0);
            current = std::move(next);
        }
        // procfs refuses a descriptor's textual path beyond PATH_MAX. The test
        // unlink boundary must prove ancestry by descriptors in that case.
        Descriptor probe(::openat(current.get(), "guard-probe", O_WRONLY | O_CREAT | O_EXCL, 0600));
        QVERIFY(probe.get() >= 0);
        probe = Descriptor();
        QCOMPARE(Sys::unlinkAt(current.get(), "guard-probe"), 0);
        current = Descriptor();
        fixture.confirm();
        struct rlimit before{};
        QCOMPARE(::getrlimit(RLIMIT_NOFILE, &before), 0);
        auto low = before;
        low.rlim_cur = 48;
        QCOMPARE(::setrlimit(RLIMIT_NOFILE, &low), 0);
        const auto restore = qScopeGuard([&] { ::setrlimit(RLIMIT_NOFILE, &before); });
        const auto result = removeOnWorker(fixture.entries);
        QVERIFY2(result.result.value("status").toString() == "done",
                 qPrintable(QString("code=%1 failures=%2")
                                .arg(result.result.value("code").toString())
                                .arg(itemAt(result).value("failed").toLongLong())));
        QCOMPARE(itemAt(result).value("removed").toInt(), 5005);
        QVERIFY(!exists(fixture.source));
    }
    void faultMatrix_data() {
        QTest::addColumn<int>("scenario");
        QTest::addColumn<int>("selected");
        QTest::addColumn<bool>("after");
        QTest::addColumn<bool>("interference");
        for (int scenario = 0; scenario < 7; ++scenario) {
            RemoveFixture fixture(scenario);
            const auto baseline = runRemove(fixture);
            if (baseline.change.result.isEmpty())
                qFatal("Remove baseline has no result");
            for (int index = 0; index < baseline.calls.size(); ++index)
                for (bool after : {false, true})
                    if (!after || baseline.calls[index].after)
                        for (bool interference : {false, true})
                            QTest::newRow(QByteArray::number(scenario) + "-" +
                                          QByteArray::number(index) +
                                          (after ? "-after" : "-before") +
                                          (interference ? "-rival" : "-error"))
                                << scenario << index << after << interference;
        }
    }
    void faultMatrix() {
        QFETCH(int, scenario);
        QFETCH(int, selected);
        QFETCH(bool, after);
        QFETCH(bool, interference);
        RemoveFixture fixture(scenario);
        const auto size = [&] {
            return treeSize(fixture.source) + treeSize(fixture.root + "/second");
        };
        const int before = size();
        const auto run = runRemove(fixture, selected, after, interference);
        QVERIFY(run.fired);
        if (interference)
            QVERIFY(run.interfered);
        QVERIFY(fixture.guardBefore == treeBytes(fixture.guard));
        const auto item = itemAt(run.change);
        QVERIFY(!item.isEmpty());
        const auto status = item.value("status").toString();
        QVERIFY(status == "done" || status == "partial" || status == "untouched" ||
                status == "unknown");
        if (status == "done")
            QVERIFY(places(item).isEmpty());
        if (!interference) {
            // Every name that is gone was counted, unless the result says it can't know.
            int removed = 0;
            bool unknown = false;
            for (const auto &value : run.change.result.value("items").toList()) {
                removed += value.toMap().value("removed").toInt();
                for (const auto &failure : value.toMap().value("failures").toList())
                    unknown |= failure.toMap().value("code").toString() == "unknown";
            }
            if (!unknown)
                QCOMPARE(removed, before - size());
            QCOMPARE(status == "done", !unknown && !exists(fixture.source));
        }
        if (interference && fixture.folder)
            QCOMPARE(get(fixture.source + "/rival"), "rival bytes");
        if (interference && !fixture.folder && !exists(fixture.source)) {
            // The spec accepts only the final checked-name/unlink race.
            // Between the two, only our own descriptor of the file is closed.
            auto previous = after ? selected : selected - 1;
            QVERIFY(previous >= 0);
            if (run.calls[previous].kind == Sys::CallKind::Close)
                --previous;
            QVERIFY(previous >= 0 && previous + 2 < run.calls.size());
            QCOMPARE(run.calls[previous].kind, Sys::CallKind::StatAt);
            QCOMPARE(run.calls[previous].path, "source");
            QCOMPARE(run.calls[previous + 1].kind, Sys::CallKind::Close);
            QCOMPARE(run.calls[previous + 2].kind, Sys::CallKind::UnlinkAt);
            QCOMPARE(run.calls[previous + 2].path, "source");
        }
        for (const auto &touch : run.change.touched) {
            QVERIFY(touch.renames.isEmpty());
            QVERIFY(!touch.hold);
        }
    }
    void queuedCancelHasEveryItem() {
        RemoveFixture fixture;
        DirectoryServices services;
        Files files(&services, nullptr);
        auto gate = std::make_shared<RemoveGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto blocker = blockFolder(services, fixture.entries[0].location().parent(), gate);
        QTRY_VERIFY(gate->entered.load());
        const auto operation =
            std::unique_ptr<FileOperation>(files.remove(QVariant::fromValue(fixture.entries[0])));
        QSignalSpy finished(operation.get(), &FileOperation::finished);
        operation->cancel();
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(operation->result(),
                 unstartedItemsResult({fixture.entries[0].location()}, "cancelled", {}));
        QVERIFY(!operation->task()->state().started);
        QCOMPARE(get(fixture.source), "original bytes");
        gate->release();
        QTRY_VERIFY(!blocker->state().running);
        QTRY_COMPARE(services.changes->threads(), 0);
    }
    void ownerEngineAndGcDoNotStopRemove_data() {
        QTest::addColumn<int>("ending");
        for (int ending = 0; ending < 4; ++ending)
            QTest::newRow(QByteArray::number(ending)) << ending;
    }
    void ownerEngineAndGcDoNotStopRemove() {
        QFETCH(int, ending);
        RemoveFixture fixture(1);
        DirectoryServices local;
        Files cpp(&local, nullptr);
        auto engine = std::make_unique<QQmlEngine>();
        auto services = ending == 0 ? &local : DirectoryServices::instance();
        auto files = ending == 0 ? &cpp : engineFiles(*engine);
        QVERIFY(files);
        auto gate = std::make_shared<RemoveGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto blocker = blockFolder(*services, fixture.entries[0].location().parent(), gate);
        QTRY_VERIFY(gate->entered.load());
        auto owner = std::make_unique<QObject>();
        auto view = files->remove(QVariant::fromValue(fixture.entries[0]), {}, owner.get());
        auto task = view->task();
        QPointer<FileOperation> alive(view);
        if (ending == 0)
            delete view;
        else if (ending == 1)
            owner.reset();
        else if (ending == 2)
            engine.reset();
        else {
            engine->collectGarbage();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            engine->collectGarbage();
            QVERIFY(alive);
        }
        gate->release();
        QTRY_VERIFY(!task->state().running);
        QCOMPARE(task->state().result.value("status").toString(), "done");
        QVERIFY(!exists(fixture.source));
        QTRY_VERIFY(!blocker->state().running);
        QTRY_COMPARE(services->changes->threads(), 0);
        if (ending == 0 || ending == 2)
            QVERIFY(!alive);
    }
    void modelsAppliedBeforeFinished() {
        RemoveFixture fixture(1);
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel parent(&services, nullptr), inside(&services, nullptr);
        parent.setWatch(false);
        inside.setWatch(false);
        parent.setPath(QFile::decodeName(fixture.root));
        inside.setPath(QFile::decodeName(fixture.source));
        QTRY_COMPARE(parent.status(), DirectoryModel::Ready);
        QTRY_COMPARE(inside.status(), DirectoryModel::Ready);
        QSignalSpy renamed(&parent, &DirectoryModel::entryRenamed);
        int order = 0, ended = 0, global = 0;
        Sys::resetUiThreadCalls();
        auto operation = files.remove(QVariant::fromValue(fixture.entries[0]));
        connect(operation, &FileOperation::finished, this, [&](auto result) {
            QCOMPARE(result.value("status").toString(), "done");
            QCOMPARE(parent.indexOf(QVariant::fromValue(fixture.entries[0])), -1);
            QCOMPARE(inside.count(), 0);
            QCOMPARE(files.running(), 0);
            ended = ++order;
        });
        connect(&files, &Files::finished, this, [&](auto, auto) { global = ++order; });
        QCOMPARE(order, 0);
        QTRY_COMPARE(global, 2);
        QCOMPARE(ended, 1);
        QCOMPARE(renamed.size(), 0);
        QCOMPARE(Sys::uiThreadCalls(), quint64(0));
        QTRY_COMPARE(services.changes->threads(), 0);
        delete operation;
    }
    void refusedEntryShowsCurrentFacts_data() {
        QTest::addColumn<bool>("watched");
        QTest::addColumn<bool>("gone");
        for (bool watched : {true, false})
            for (bool gone : {false, true})
                QTest::addRow("%s-%s", watched ? "watched" : "unwatched", gone ? "gone" : "changed")
                    << watched << gone;
    }
    void refusedEntryShowsCurrentFacts() {
        QFETCH(bool, watched);
        QFETCH(bool, gone);
        RemoveFixture fixture(1);
        const auto second = fixture.root + "/second";
        QVERIFY(put(second));
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel model(&services, nullptr);
        model.setWatch(watched);
        model.setPath(QFile::decodeName(fixture.root));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(model.watching(), watched ? DirectoryModel::Live : DirectoryModel::Off);
        const auto listed = [&](const QByteArray &path) {
            const auto row = model.indexOf(QVariant::fromValue(Location::fromBytes(path)));
            return model.get(row).toMap().value("entry").value<Entry>();
        };
        const QVariantList offered{QVariant::fromValue(listed(fixture.source)),
                                   QVariant::fromValue(listed(second))};
        // Nothing tells the list about a change inside a folder it only shows.
        QVERIFY(waitForNextChangeTime(fixture.source));
        if (gone)
            QVERIFY(QDir(QFile::decodeName(fixture.source)).removeRecursively());
        else
            QVERIFY(put(fixture.source + "/added"));
        const auto before = treeBytes(fixture.root);
        const auto run = [&](const QVariantList &entries) {
            std::unique_ptr<FileOperation> operation(files.remove(entries));
            Entry shown;
            connect(operation.get(), &FileOperation::finished, this,
                    [&] { shown = listed(fixture.source); });
            return QTest::qWaitFor([&] { return !operation->running(); })
                       ? std::pair(operation->result(), shown)
                       : std::pair(QVariantMap(), Entry());
        };
        const auto [refused, shown] = run(offered);
        QCOMPARE(refused.value("status").toString(), "failed");
        QCOMPARE(refused.value("code").toString(), gone ? "missing" : "changed");
        for (const auto &item : refused.value("items").toList())
            QCOMPARE(item.toMap().value("removed").toInt(), 0);
        QCOMPARE(treeBytes(fixture.root), before);
        if (gone) {
            QVERIFY(!shown.data());
        } else {
            QVERIFY(shown.data() && shown.data()->own);
            QVERIFY(unchanged(*shown.data()->own, *diskEntry(fixture.source).data()->own));
        }
        QVariantList again{QVariant::fromValue(listed(second))};
        if (!gone)
            again.prepend(QVariant::fromValue(shown));
        QCOMPARE(run(again).first.value("status").toString(), "done");
        QVERIFY(!exists(fixture.source));
        QVERIFY(!exists(second));
        QTRY_COMPARE(services.changes->threads(), 0);
    }
    void survivingFolderModelAppliedBeforeFinished() {
        RemoveFixture fixture(1);
        QCOMPARE(::chmod((fixture.source + "/inner").constData(), 0500), 0);
        fixture.confirm();
        const auto restore =
            qScopeGuard([&] { ::chmod((fixture.source + "/inner").constData(), 0700); });
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel inside(&services, nullptr);
        inside.setWatch(false);
        inside.setPath(QFile::decodeName(fixture.source));
        QTRY_COMPARE(inside.status(), DirectoryModel::Ready);
        auto operation =
            std::unique_ptr<FileOperation>(files.remove(QVariant::fromValue(fixture.entries[0])));
        bool ended = false;
        connect(operation.get(), &FileOperation::finished, this, [&](auto result) {
            QCOMPARE(result.value("status").toString(), "partial");
            QCOMPARE(inside.count(), 1);
            QCOMPARE(inside.get(0).toMap().value("name").toString(), "inner");
            QCOMPARE(get(fixture.source + "/inner/deep"), "original bytes");
            ended = true;
        });
        QTRY_VERIFY(ended);
        QTRY_COMPARE(services.changes->threads(), 0);
    }
};

QTEST_GUILESS_MAIN(RemoveTest)
#include "test_remove.moc"
