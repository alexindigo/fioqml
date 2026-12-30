// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/kio_stat.h"
#include "core/operationresult.h"
#include "core/sys.h"
#include "directory/directorymodel.h"
#include "directory/directoryservices.h"
#include "operations/kio_trash.h"
#include "operations/trash.h"
#include "operations/trashfolders.h"
#include "operations/trashrecord.h"
#include "qml/files.h"
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>
#include <atomic>
#include <condition_variable>
#include <fcntl.h>
#include <linux/magic.h>
#include <thread>
#include <unistd.h>

using namespace Fio;

static bool put(const QByteArray &path, const QByteArray &bytes) {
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
    const int fd = ::open(path.constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return {};
    QByteArray result;
    char buffer[4096];
    for (;;) {
        const auto count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        result.append(buffer, count);
    }
    ::close(fd);
    return result;
}
static Entry diskEntry(const QByteArray &path) {
    struct statx facts{};
    if (::statx(AT_FDCWD, path.constData(), AT_SYMLINK_NOFOLLOW, Kio::statMask(), &facts))
        return {};
    EntryData data;
    data.location = Location::fromBytes(path);
    data.name = path.mid(path.lastIndexOf('/') + 1);
    data.own = Kio::entryFacts(facts);
    return Entry::fromData(std::move(data));
}
static std::shared_ptr<Task> changeTask() {
    auto task = std::make_shared<Task>(Task::Kind::Change);
    task->begin();
    return task;
}
static QVariantMap onlyItem(const ChangeResult &change) {
    return change.result.value("items").toList().value(0).toMap();
}
static QList<Location> itemPlaces(const QVariantMap &item) {
    QList<Location> result;
    for (const auto &value : item.value("places").toList())
        result.append(value.value<Location>());
    return result;
}
static bool exists(const QByteArray &path) {
    struct stat facts{};
    return ::lstat(path.constData(), &facts) == 0;
}
static bool completeRecord(const QByteArray &record, const Location &original) {
    const auto lines = record.split('\n');
    return lines.size() == 4 && lines[0] == "[Trash Info]" &&
           lines[1] == "Path=" + original.uri().toLatin1().mid(7) &&
           lines[2].startsWith("DeletionDate=") &&
           QDateTime::fromString(QString::fromLatin1(lines[2].mid(13)), "yyyy-MM-dd'T'HH:mm:ss")
               .isValid() &&
           lines[3].isEmpty();
}

struct TrashFixture {
    QTemporaryDir folder;
    QByteArray root = QFile::encodeName(folder.path());
    QByteArray old = root + "/source";
    QByteArray backup = root + "/saved";
    QByteArray home = root + "/home";
    QByteArray data = home + "/data";
    QByteArray trash = data + "/Trash";
    QByteArray files = trash + "/files";
    QByteArray info = trash + "/info";
    QByteArray beforeHome = qgetenv("HOME");
    QByteArray beforeData = qgetenv("XDG_DATA_HOME");
    bool directory = false;
    bool fallback = false;
    int scenario = 0;
    Entry entry;
    explicit TrashFixture(int scenario = 1) : scenario(scenario) {
        directory = scenario == 2 || scenario == 4 || scenario == 9;
        fallback = scenario == 3 || scenario == 4 || scenario == 9;
        if (!QDir().mkpath(QFile::decodeName(data)))
            qFatal("Cannot create fixture home");
        qputenv("HOME", home);
        qputenv("XDG_DATA_HOME", data);
        if (directory) {
            if (::mkdir(old.constData(), 0700) || !put(old + "/contents", "original bytes"))
                qFatal("Cannot create folder source");
        } else if (!put(old, "original bytes")) {
            qFatal("Cannot create source");
        }
        if (scenario) {
            if (!QDir().mkpath(QFile::decodeName(files)) ||
                !QDir().mkpath(QFile::decodeName(info)) || ::chmod(trash.constData(), 0700) ||
                ::chmod(files.constData(), 0700) || ::chmod(info.constData(), 0700) ||
                !put(files + "/guard", "guard bytes") ||
                !put(info + "/guard.trashinfo", "guard record"))
                qFatal("Cannot create guard trash");
        }
        if (scenario == 5 && !put(info + "/source.trashinfo", "pre-existing record"))
            qFatal("Cannot create record collision");
        if (scenario == 6 && (!put(files + "/source", "pre-existing file") ||
                              !put(info + "/source.trashinfo", "pre-existing record")))
            qFatal("Cannot create item collision");
        if (scenario == 7 && !put(files + "/source", "pre-existing file"))
            qFatal("Cannot create orphan collision");
        entry = diskEntry(old);
    }
    ~TrashFixture() {
        qputenv("HOME", beforeHome);
        qputenv("XDG_DATA_HOME", beforeData);
    }
    bool interfere() const {
        QProcess rival;
        rival.start("python3", {"-c",
                                "import os,sys\n"
                                "old,saved,kind=sys.argv[1:]\n"
                                "if os.path.lexists(old): os.rename(old,saved)\n"
                                "if kind=='folder':\n"
                                " os.mkdir(old)\n"
                                " with open(old+'/contents','wb') as f: f.write(b'rival bytes')\n"
                                "else:\n"
                                " with open(old,'wb') as f: f.write(b'rival bytes')\n",
                                QFile::decodeName(old), QFile::decodeName(backup),
                                directory ? "folder" : "file"});
        return rival.waitForFinished(10000) && rival.exitStatus() == QProcess::NormalExit &&
               rival.exitCode() == 0;
    }
    bool containsBytes(const QByteArray &bytes) const {
        QDirIterator it(folder.path(), QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot,
                        QDirIterator::Subdirectories);
        while (it.hasNext())
            if (get(QFile::encodeName(it.next())) == bytes)
                return true;
        return false;
    }
    bool recordsComplete() const {
        const auto names =
            QDir(QFile::decodeName(files))
                .entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        for (const auto &name : names) {
            if (scenario == 7 && name == "source")
                continue; // This scenario starts with an orphan owned by another tool.
            const auto path = info + "/" + QFile::encodeName(name) + ".trashinfo";
            if (!exists(path))
                return false;
            if (name == "guard" || (scenario == 6 && name == "source"))
                continue; // Pre-existing records are checked byte for byte by the caller.
            const auto original = name == "source" || name.startsWith("source.")
                                      ? entry.location()
                                      : Location::fromBytes(root + "/" + QFile::encodeName(name));
            if (!completeRecord(get(path), original))
                return false;
        }
        return true;
    }
};

struct ObservedCall {
    Sys::CallKind kind;
    bool after = false;
    int fd = -1;
    QByteArray path;
};
struct TrashRun {
    ChangeResult change;
    QList<ObservedCall> calls;
    bool fired = false;
    bool interfered = false;
};
static bool returnsDescriptor(Sys::CallKind kind) {
    return kind == Sys::CallKind::Open || kind == Sys::CallKind::OpenAt ||
           kind == Sys::CallKind::Duplicate || kind == Sys::CallKind::CreateAt;
}
static TrashRun runTrash(TrashFixture &fixture, int selected = -1,
                         Sys::Phase phase = Sys::Phase::Before, bool interference = false) {
    TrashRun run;
    QList<int> unclosed;
    int current = -1;
    bool installed = false, rollback = false;
    std::thread worker([&] {
        Sys::ScopedHook hook([&](const auto &call, auto at) {
            if (at == Sys::Phase::Before) {
                ++current;
                run.calls.append({call.kind, false, call.fd, call.path});
            } else {
                run.calls[current].after = true;
            }
            if (at == Sys::Phase::After && call.result == 0 &&
                (call.kind == Sys::CallKind::RenameNoReplace ||
                 call.kind == Sys::CallKind::RenameAt) &&
                call.otherPath.startsWith("source") && !installed) {
                installed = true;
                if (fixture.scenario == 8)
                    ::unlink((fixture.info + "/source.trashinfo").constData());
            }
            if (current == selected && at == phase) {
                run.fired = true;
                if (interference) {
                    run.interfered = fixture.interfere();
                } else {
                    if (at == Sys::Phase::After && returnsDescriptor(call.kind) && call.result >= 0)
                        ::close(int(call.result));
                    if (at == Sys::Phase::Before && call.kind == Sys::CallKind::Close)
                        unclosed.append(call.fd);
                    return EIO;
                }
            }
            if (fixture.fallback && at == Sys::Phase::Before &&
                call.kind == Sys::CallKind::RenameNoReplace)
                return EINVAL;
            if (fixture.scenario == 9 && installed && !rollback && at == Sys::Phase::Before &&
                call.kind == Sys::CallKind::Open && call.path == "/proc/self/mountinfo") {
                rollback = true;
                return EACCES;
            }
            if (at == Sys::Phase::Before && call.kind == Sys::CallKind::OpenAt &&
                (call.path == ".Trash" || call.path == ".Trash-" + QByteArray::number(::getuid())))
                return EACCES;
            if (at == Sys::Phase::Before && call.kind == Sys::CallKind::MakeDirectoryAt) {
                char buffer[4096]{};
                const auto fd = "/proc/self/fd/" + QByteArray::number(call.fd);
                const auto count = ::readlink(fd.constData(), buffer, sizeof(buffer));
                if (count < 0 || !QByteArray(buffer, count).startsWith(fixture.root))
                    return EACCES; // No mount-root fallback writes outside the fixture.
            }
            return 0;
        });
        run.change = trashEntries({fixture.entry}, changeTask());
    });
    worker.join();
    for (int fd : unclosed)
        ::close(fd);
    return run;
}

static bool acceptedFinalUnlinkRace(const TrashRun &run, const TrashFixture &fixture, int selected,
                                    bool after) {
    if (!fixture.fallback || fixture.directory)
        return false;
    const auto statIndex = after ? selected : selected - 1;
    if (statIndex < 0 || statIndex + 1 >= run.calls.size())
        return false;
    const auto &look = run.calls[statIndex];
    const auto &remove = run.calls[statIndex + 1];
    return look.kind == Sys::CallKind::StatAt && look.path == "source" &&
           remove.kind == Sys::CallKind::UnlinkAt && remove.path == "source" &&
           look.fd == remove.fd;
}

static ChangeResult trashOnWorker(const QList<Entry> &entries, Sys::Hook hook = {}) {
    ChangeResult result;
    std::thread worker([&] {
        Sys::ScopedHook scoped(hook ? hook : [](auto, auto) { return 0; });
        result = trashEntries(entries, changeTask());
    });
    worker.join();
    return result;
}

static QByteArray listedTrashUri(const QByteArray &listing, const QByteArray &source) {
    // gio-tool-trash.c prints an opaque URI, a tab, and the raw original path.
    // The path may contain newlines, so never split the output into lines.
    const auto end = listing.indexOf("\t" + source + "\n");
    if (end < 0)
        return {};
    const auto start = listing.lastIndexOf('\n', end) + 1;
    const auto uri = listing.mid(start, end - start);
    return uri.startsWith("trash:///") ? uri : QByteArray();
}

struct TrashGate {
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

static std::shared_ptr<Task> blockTrashFolder(DirectoryServices &services, const Location &folder,
                                              const std::shared_ptr<TrashGate> &gate) {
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
    if (path.isEmpty() || !path.startsWith(qgetenv("FIO_TEST_WORKSPACE") + "/"))
        qFatal("Assigned real mount is required: %s", key);
    return path;
}

static bool guestCommand(const QString &command, const QStringList &arguments) {
    QProcess process;
    process.start("timeout", QStringList{"30", command} + arguments);
    return process.waitForFinished(35000) && process.exitStatus() == QProcess::NormalExit &&
           process.exitCode() == 0;
}

static QByteArray recordFor(const QByteArray &place) {
    const auto slash = place.lastIndexOf('/');
    return place.first(slash - 6) + "/info/" + place.mid(slash + 1) + ".trashinfo";
}

static void removeTrashed(const QByteArray &place) {
    if (place.isEmpty())
        return;
    struct stat facts{};
    if (::lstat(place.constData(), &facts) == 0 && S_ISDIR(facts.st_mode))
        QDir(QFile::decodeName(place)).removeRecursively();
    else
        ::unlink(place.constData());
    ::unlink(recordFor(place).constData());
}

struct PrivateTrashBus {
    QProcess bus;
    QProcess daemon;
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    explicit PrivateTrashBus(const QByteArray &root) {
        const auto runtime = root + "/runtime";
        if (::mkdir(runtime.constData(), 0700))
            qFatal("Private trash runtime failed");
        environment.insert("XDG_RUNTIME_DIR", QFile::decodeName(runtime));
        environment.insert("GVFS_DISABLE_FUSE", "1");
        environment.insert("GIO_USE_VFS", "gvfs");
        bus.setProcessEnvironment(environment);
        bus.start("dbus-daemon", {"--session", "--nofork", "--nopidfile", "--print-address=1",
                                  "--address=unix:path=" + QFile::decodeName(root + "/bus")});
        if (!bus.waitForStarted() || !bus.waitForReadyRead())
            qFatal("Private trash bus failed");
        environment.insert("DBUS_SESSION_BUS_ADDRESS", QString::fromUtf8(bus.readLine()).trimmed());
        daemon.setProcessEnvironment(environment);
        daemon.start("/usr/lib/gvfsd", {"--no-fuse", "--replace"});
        if (!daemon.waitForStarted())
            qFatal("Private gvfs daemon failed");
    }
    ~PrivateTrashBus() {
        daemon.terminate();
        if (!daemon.waitForFinished(10000)) {
            daemon.kill();
            daemon.waitForFinished();
        }
        bus.terminate();
        if (!bus.waitForFinished(10000)) {
            bus.kill();
            bus.waitForFinished();
        }
    }
    QByteArray gio(const QStringList &arguments, int *code = nullptr) {
        QProcess process;
        process.setProcessEnvironment(environment);
        process.start("timeout", QStringList{"30", "gio", "trash"} + arguments);
        if (!process.waitForFinished(35000) || process.exitStatus() != QProcess::NormalExit)
            qFatal("gio did not finish");
        if (code)
            *code = process.exitCode();
        if (process.exitCode())
            qWarning().noquote() << process.readAllStandardError();
        return process.readAllStandardOutput();
    }
};
#endif

class TrashTest : public QObject {
    Q_OBJECT
private slots:
    void listedTrashUriUsesOriginalPathAndOpaqueUri() {
        const QByteArray path = "/original/#%\n";
        const QByteArray uri = "trash:///some-mount-special%23%25%0A";
        const QByteArray listing = "trash:///other\t/elsewhere\n" + uri + "\t" + path + "\n";
        QCOMPARE(listedTrashUri(listing, path), uri);
        QCOMPARE(listedTrashUri(listing, "/elsewhere"), "trash:///other");
        QVERIFY(listedTrashUri(listing, "/missing").isEmpty());
        QVERIFY(listedTrashUri("file:///bad\t/path\n", "/path").isEmpty());
    }
    void completeRecordChecksEveryField() {
        const Location original("/original/#%\n");
        const auto bytes = Kio::trashInfo(original, {}, ::time(nullptr));
        QVERIFY(completeRecord(bytes, original));
        QVERIFY(!completeRecord(bytes, Location("/other")));
        QVERIFY(!completeRecord(bytes + "extra\n", original));
        QVERIFY(!completeRecord("[Trash Info]\nPath=/original/%23%25%0A\nDeletionDate=bad\n",
                                original));
    }
    void trashAncestryChecksOpenedFoldersAndErrors() {
        TrashFixture fixture;
        auto source = Place::open(fixture.entry.location());
        const auto home = Location::fromBytes(fixture.trash);
        const auto top = Location::fromBytes(fixture.root);
        auto result = trashAncestry(source.folder.get(), home, top);
        QVERIFY(!result.inside);
        QCOMPARE(result.error, 0);
        Descriptor files(Sys::open(fixture.files, O_PATH | O_DIRECTORY | O_CLOEXEC));
        result = trashAncestry(files.get(), home, top);
        QVERIFY(result.inside);
        QCOMPARE(result.error, 0);
        result = trashAncestry(source.folder.get(), {}, {});
        QVERIFY(!result.inside);
        QCOMPARE(result.error, 0);
        for (const auto &name :
             {QByteArray(".Trash"), ".Trash-" + QByteArray::number(::getuid())}) {
            const auto path = fixture.root + "/" + name;
            QCOMPARE(::mkdir(path.constData(), 0700), 0);
            Descriptor root(Sys::open(path, O_PATH | O_DIRECTORY | O_CLOEXEC));
            result = trashAncestry(root.get(), {}, top);
            QVERIFY(result.inside);
            QCOMPARE(result.error, 0);
            QCOMPARE(::rmdir(path.constData()), 0);
        }
        for (const auto kind : {Sys::CallKind::Open, Sys::CallKind::OpenAt, Sys::CallKind::StatAt,
                                Sys::CallKind::Duplicate}) {
            bool fired = false;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (!fired && phase == Sys::Phase::Before && call.kind == kind) {
                    fired = true;
                    return EACCES;
                }
                return 0;
            });
            result = trashAncestry(source.folder.get(), home, top);
            QVERIFY(fired);
            QVERIFY(!result.inside);
            QCOMPARE(result.error, EACCES);
        }
    }
    void ambiguousForeignMoveKeepsRecord() {
        TrashFixture fixture;
        bool swapped = false, restored = false;
        const auto result = trashOnWorker({fixture.entry}, [&](const auto &call, auto phase) {
            if (call.kind == Sys::CallKind::RenameNoReplace && call.path == "source") {
                if (phase == Sys::Phase::Before)
                    swapped = fixture.interfere();
                else if (call.result == 0) {
                    restored = ::rename(fixture.backup.constData(), fixture.old.constData()) == 0;
                    return EIO;
                }
            }
            return 0;
        });
        QVERIFY(swapped && restored);
        QCOMPARE(get(fixture.old), "original bytes");
        QCOMPARE(get(fixture.files + "/source"), "rival bytes");
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), "unknown");
        QCOMPARE(item.value("code").toString(), "changed");
        QCOMPARE(itemPlaces(item), QList<Location>({Location::fromBytes(fixture.files + "/source"),
                                                    fixture.entry.location()}));
        QVERIFY(completeRecord(get(fixture.info + "/source.trashinfo"), fixture.entry.location()));
    }
    void collisionCleanupFailureStopsAtRecord() {
        TrashFixture fixture(7);
        bool failed = false;
        int moves = 0;
        const auto result = trashOnWorker({fixture.entry}, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::RenameNoReplace)
                ++moves;
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt &&
                call.path == "source.trashinfo") {
                failed = true;
                return EACCES;
            }
            return 0;
        });
        QVERIFY(failed);
        QCOMPARE(moves, 1);
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), "partial");
        QCOMPARE(item.value("code").toString(), "permission");
        QCOMPARE(result.result.value("code").toString(), "permission");
        QCOMPARE(itemPlaces(item),
                 QList<Location>({fixture.entry.location(),
                                  Location::fromBytes(fixture.info + "/source.trashinfo")}));
        QCOMPARE(get(fixture.old), "original bytes");
        QCOMPARE(get(fixture.files + "/source"), "pre-existing file");
        QVERIFY(completeRecord(get(fixture.info + "/source.trashinfo"), fixture.entry.location()));
        QVERIFY(!exists(fixture.files + "/source.2"));
        QVERIFY(!exists(fixture.info + "/source.2.trashinfo"));
    }
    void unattemptedMoveIgnoresForeignTrashName_data() {
        QTest::addColumn<bool>("changed");
        QTest::newRow("record-write-failed") << false;
        QTest::newRow("entry-changed-before-move") << true;
    }
    void unattemptedMoveIgnoresForeignTrashName() {
        QFETCH(bool, changed);
        TrashFixture fixture(7);
        bool reserved = false, fired = false;
        int moves = 0;
        const auto result = trashOnWorker({fixture.entry}, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::CreateAt &&
                call.path == "source.trashinfo" && call.result >= 0)
                reserved = true;
            if (phase != Sys::Phase::Before)
                return 0;
            if (call.kind == Sys::CallKind::RenameNoReplace || call.kind == Sys::CallKind::LinkAt ||
                call.kind == Sys::CallKind::RenameAt)
                ++moves;
            if (!changed && call.kind == Sys::CallKind::Write) {
                fired = true;
                return EIO;
            }
            if (changed && reserved && !fired && call.kind == Sys::CallKind::StatAt &&
                call.path == "source")
                fired = fixture.interfere();
            return 0;
        });
        QVERIFY(reserved && fired);
        QCOMPARE(moves, 0);
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), "untouched");
        QCOMPARE(item.value("code").toString(), changed ? "changed" : "unavailable");
        QCOMPARE(result.result.value("code").toString(), changed ? "changed" : "unavailable");
        QCOMPARE(itemPlaces(item), QList<Location>{fixture.entry.location()});
        QCOMPARE(get(changed ? fixture.backup : fixture.old), "original bytes");
        if (changed)
            QCOMPARE(get(fixture.old), "rival bytes");
        QCOMPARE(get(fixture.files + "/source"), "pre-existing file");
        QVERIFY(!exists(fixture.info + "/source.trashinfo"));
        QVERIFY(!exists(fixture.files + "/source.2"));
        QVERIFY(!exists(fixture.info + "/source.2.trashinfo"));
        QCOMPARE(get(fixture.files + "/guard"), "guard bytes");
        QCOMPARE(get(fixture.info + "/guard.trashinfo"), "guard record");
    }
    void ownReservationIsNotForeignTrash() {
        TrashFixture fixture(4);
        bool refusedRename = false, refusedCleanup = false;
        const auto result = trashOnWorker({fixture.entry}, [&](const auto &call, auto phase) {
            if (phase != Sys::Phase::Before)
                return 0;
            if (call.kind == Sys::CallKind::RenameNoReplace)
                return EINVAL;
            if (call.kind == Sys::CallKind::RenameAt) {
                refusedRename = true;
                return EIO;
            }
            if (call.kind == Sys::CallKind::UnlinkAt && (call.flags & AT_REMOVEDIR) &&
                call.path == "source") {
                refusedCleanup = true;
                return EACCES;
            }
            return 0;
        });
        QVERIFY(refusedRename && refusedCleanup);
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), "partial");
        QCOMPARE(item.value("code").toString(), "unavailable");
        QCOMPARE(itemPlaces(item),
                 QList<Location>(
                     {fixture.entry.location(), Location::fromBytes(fixture.files + "/source")}));
        QCOMPARE(get(fixture.old + "/contents"), "original bytes");
        QCOMPARE(QDir(QFile::decodeName(fixture.files + "/source"))
                     .entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot)
                     .size(),
                 0);
        QVERIFY(completeRecord(get(fixture.info + "/source.trashinfo"), fixture.entry.location()));
        QCOMPARE(get(fixture.files + "/guard"), "guard bytes");
        QCOMPARE(get(fixture.info + "/guard.trashinfo"), "guard record");
    }
    void recordCheckErrorIsPreserved() {
        TrashFixture fixture;
        bool installed = false, failed = false;
        const auto result = trashOnWorker({fixture.entry}, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::RenameNoReplace &&
                call.result == 0)
                installed = true;
            if (installed && !failed && phase == Sys::Phase::Before &&
                call.kind == Sys::CallKind::StatAt && call.path == "source.trashinfo") {
                failed = true;
                return EACCES;
            }
            return 0;
        });
        QVERIFY(installed && failed);
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), "partial");
        QCOMPARE(item.value("code").toString(), "permission");
        QCOMPARE(itemPlaces(item), QList<Location>{Location::fromBytes(fixture.files + "/source")});
        QVERIFY(completeRecord(get(fixture.info + "/source.trashinfo"), fixture.entry.location()));
    }
    void recordRepairOnForeignAndRollbackExits_data() {
        QTest::addColumn<bool>("rollback");
        QTest::newRow("foreign-success") << false;
        QTest::newRow("blocked-rollback") << true;
    }
    void recordRepairOnForeignAndRollbackExits() {
        QFETCH(bool, rollback);
        TrashFixture fixture(rollback ? 2 : 1);
        bool removed = false, installed = false, blocked = false, checked = false;
        const auto result = trashOnWorker({fixture.entry}, [&](const auto &call, auto phase) {
            if (call.kind == Sys::CallKind::RenameNoReplace && call.path == "source") {
                if (phase == Sys::Phase::Before && !installed) {
                    removed = ::unlink((fixture.info + "/source.trashinfo").constData()) == 0;
                    if (!rollback)
                        blocked = fixture.interfere();
                } else if (phase == Sys::Phase::After && call.result == 0) {
                    installed = true;
                    if (rollback)
                        blocked = ::mkdir(fixture.old.constData(), 0700) == 0 &&
                                  put(fixture.old + "/rival", "rival bytes");
                }
            }
            if (rollback && installed && !checked && phase == Sys::Phase::Before &&
                call.kind == Sys::CallKind::Open && call.path == "/proc/self/mountinfo") {
                checked = true;
                return EACCES;
            }
            return 0;
        });
        QVERIFY(removed && installed && blocked);
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), rollback ? "partial" : "unknown");
        QCOMPARE(item.value("code").toString(), rollback ? "unavailable" : "changed");
        QCOMPARE(get(fixture.files + "/source" + (rollback ? "/contents" : "")),
                 rollback ? "original bytes" : "rival bytes");
        if (rollback) {
            QVERIFY(checked);
            QCOMPARE(get(fixture.old + "/rival"), "rival bytes");
            QCOMPARE(itemPlaces(item),
                     QList<Location>{Location::fromBytes(fixture.files + "/source")});
        } else {
            QCOMPARE(get(fixture.backup), "original bytes");
            QCOMPARE(itemPlaces(item),
                     QList<Location>({Location::fromBytes(fixture.files + "/source"),
                                      fixture.entry.location()}));
        }
        QVERIFY(completeRecord(get(fixture.info + "/source.trashinfo"), fixture.entry.location()));
    }
    void rollbackReservationLeftoverIsReported() {
        TrashFixture fixture(4);
        bool installed = false, checked = false, failed = false;
        const auto result = trashOnWorker({fixture.entry}, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::RenameNoReplace)
                return EINVAL;
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::RenameAt &&
                call.result == 0 && !installed)
                installed = true;
            if (installed && !checked && phase == Sys::Phase::Before &&
                call.kind == Sys::CallKind::Open && call.path == "/proc/self/mountinfo") {
                checked = true;
                return EACCES;
            }
            if (checked && phase == Sys::Phase::Before && call.kind == Sys::CallKind::OpenAt &&
                call.path == "source" && (call.flags & O_DIRECTORY)) {
                failed = true;
                return EIO;
            }
            return 0;
        });
        QVERIFY(installed && checked && failed);
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), "partial");
        QCOMPARE(item.value("code").toString(), "unavailable");
        QCOMPARE(itemPlaces(item), QList<Location>({Location::fromBytes(fixture.files + "/source"),
                                                    fixture.entry.location()}));
        QCOMPARE(get(fixture.files + "/source/contents"), "original bytes");
        QCOMPARE(QDir(QFile::decodeName(fixture.old))
                     .entryList(QDir::NoDotAndDotDot | QDir::AllEntries)
                     .size(),
                 0);
        QVERIFY(completeRecord(get(fixture.info + "/source.trashinfo"), fixture.entry.location()));
    }
    void rollbackFinalObservationGuardsRecord_data() {
        QTest::addColumn<bool>("foreign");
        QTest::newRow("old-unreadable") << false;
        QTest::newRow("old-foreign") << true;
    }
    void rollbackFinalObservationGuardsRecord() {
        QFETCH(bool, foreign);
        TrashFixture fixture(2);
        struct stat sourceParent{};
        QCOMPARE(::stat(fixture.root.constData(), &sourceParent), 0);
        int moves = 0;
        bool installed = false, checked = false, restored = false, fired = false;
        const auto result = trashOnWorker({fixture.entry}, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::RenameNoReplace)
                ++moves;
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::RenameNoReplace &&
                call.result == 0) {
                if (moves == 1)
                    installed = true;
                else {
                    restored = true;
                    if (foreign)
                        fired = fixture.interfere();
                }
            }
            if (installed && !checked && phase == Sys::Phase::Before &&
                call.kind == Sys::CallKind::Open && call.path == "/proc/self/mountinfo") {
                checked = true;
                return EACCES;
            }
            if (restored && !foreign && phase == Sys::Phase::Before &&
                call.kind == Sys::CallKind::StatAt && call.path == "source") {
                struct stat parent{};
                if (::fstat(call.fd, &parent) == 0 && parent.st_dev == sourceParent.st_dev &&
                    parent.st_ino == sourceParent.st_ino) {
                    fired = true;
                    return EACCES;
                }
            }
            return 0;
        });
        QVERIFY(installed && checked && restored && fired);
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), foreign ? "unknown" : "partial");
        QCOMPARE(item.value("code").toString(), foreign ? "changed" : "unavailable");
        QCOMPARE(itemPlaces(item),
                 foreign
                     ? QList<Location>({Location::fromBytes(fixture.files + "/source"),
                                        fixture.entry.location()})
                     : QList<Location>({fixture.entry.location(),
                                        Location::fromBytes(fixture.info + "/source.trashinfo")}));
        QCOMPARE(get((foreign ? fixture.backup : fixture.old) + "/contents"), "original bytes");
        QVERIFY(completeRecord(get(fixture.info + "/source.trashinfo"), fixture.entry.location()));
    }
    void queuedTrashEndsWithoutStarting_data() {
        QTest::addColumn<QString>("ending");
        for (const auto &ending : {"cancel", "busy", "queued-busy", "destroy"})
            QTest::newRow(ending) << QString::fromLatin1(ending);
    }
    void queuedTrashEndsWithoutStarting() {
        QFETCH(QString, ending);
        TrashFixture fixture;
        const auto second = fixture.root + "/second";
        QVERIFY(put(second, "second bytes"));
        const QList<Entry> entries{fixture.entry, diskEntry(second)};
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services;
        delete services.changes;
        services.changes = new ChangePool([now] { return now->load(); }, {1, 2}, &services);
        Files files(&services, nullptr);
        auto gate = std::make_shared<TrashGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto first = blockTrashFolder(services, fixture.entry.location().parent(), gate);
        QTRY_VERIFY(gate->entered.load());
        std::shared_ptr<Task> other;
        if (ending == "busy") {
            *now = 5001;
            services.changes->poll();
            other = blockTrashFolder(services, Location::fromBytes(fixture.root + "/other"), gate);
            QTRY_COMPARE(services.changes->threads(), 2);
        }
        auto operation = std::unique_ptr<FileOperation>(files.trash(
            QVariantList{QVariant::fromValue(entries[0]), QVariant::fromValue(entries[1])}));
        QSignalSpy finished(operation.get(), &FileOperation::finished);
        if (ending == "cancel")
            operation->cancel();
        else if (ending == "queued-busy") {
            *now = 5001;
            other = blockTrashFolder(services, Location::fromBytes(fixture.root + "/other"), gate);
            services.changes->poll();
            QTRY_COMPARE(services.changes->threads(), 2);
        } else if (ending == "destroy") {
            delete services.changes;
            services.changes = nullptr;
        }
        QTRY_COMPARE(finished.size(), 1);
        const bool busy = ending.contains("busy");
        const auto result = operation->result();
        QCOMPARE(result.value("status").toString(), busy ? "failed" : "cancelled");
        QCOMPARE(result.value("code").toString(), busy ? "busy" : "");
        const auto items = result.value("items").toList();
        QCOMPARE(items.size(), 2);
        for (int i = 0; i < entries.size(); ++i)
            QCOMPARE(items[i].toMap(),
                     unstartedItemResult(entries[i].location(), busy ? "busy" : ""));
        QVERIFY(!operation->task()->state().started);
        QCOMPARE(get(fixture.old), "original bytes");
        QCOMPARE(get(second), "second bytes");
        QVERIFY(!exists(fixture.info + "/source.trashinfo"));
        gate->release();
        QTRY_VERIFY(!first->state().running);
        if (other)
            QTRY_VERIFY(!other->state().running);
        if (services.changes)
            QTRY_COMPARE(services.changes->threads(), 0);
    }

    void trashOutlivesItsViewAndOwner_data() {
        QTest::addColumn<QString>("ending");
        for (const auto &ending : {"cpp-view", "qml-owner", "qml-engine", "qml-gc"})
            QTest::newRow(ending) << QString::fromLatin1(ending);
    }
    void trashOutlivesItsViewAndOwner() {
        QFETCH(QString, ending);
        TrashFixture fixture;
        DirectoryServices local;
        auto engine = std::make_unique<QQmlEngine>();
        Files cpp(&local, nullptr);
        const bool qml = ending.startsWith("qml");
        auto services = qml ? DirectoryServices::instance() : &local;
        auto files = qml ? engineFiles(*engine) : &cpp;
        QVERIFY(files);
        auto gate = std::make_shared<TrashGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto blocker = blockTrashFolder(*services, fixture.entry.location().parent(), gate);
        QTRY_VERIFY(gate->entered.load());
        auto owner = std::make_unique<QObject>();
        auto view = files->trash(QVariant::fromValue(fixture.entry), owner.get());
        auto task = view->task();
        QPointer<FileOperation> alive(view);
        if (ending == "cpp-view")
            delete view;
        else if (ending == "qml-engine")
            engine.reset();
        else if (ending == "qml-owner")
            owner.reset();
        else {
            engine->collectGarbage();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            engine->collectGarbage();
            QVERIFY(alive);
        }
        gate->release();
        QTRY_VERIFY(!task->state().running);
        QCOMPARE(task->state().result.value("status").toString(), "done");
        QCOMPARE(get(fixture.files + "/source"), "original bytes");
        QVERIFY(get(fixture.info + "/source.trashinfo").contains("Path="));
        QVERIFY(!exists(fixture.old));
        QTRY_VERIFY(!blocker->state().running);
        QTRY_COMPARE(services->changes->threads(), 0);
        if (ending == "cpp-view" || ending == "qml-engine")
            QVERIFY(!alive);
    }

    void modelsReleaseTrashWait_data() {
        QTest::addColumn<int>("ending");
        QTest::newRow("navigate") << 0;
        QTest::newRow("destroy") << 1;
        QTest::newRow("timeout") << 2;
    }
    void modelsReleaseTrashWait() {
        QFETCH(int, ending);
        TrashFixture fixture;
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        Files files(&services, nullptr);
        auto model = std::make_unique<DirectoryModel>(&services, nullptr);
        model->setWatch(false);
        model->setPath(fixture.folder.path());
        QTRY_COMPARE(model->status(), DirectoryModel::Ready);
        auto gate = std::make_shared<TrashGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        services.scan = [gate](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            gate->wait();
            return result;
        };
        auto operation =
            std::unique_ptr<FileOperation>(files.trash(QVariant::fromValue(fixture.entry)));
        QSignalSpy finished(operation.get(), &FileOperation::finished);
        QTRY_VERIFY(gate->entered.load());
        QVERIFY(operation->running());
        QCOMPARE(get(fixture.files + "/source"), "original bytes");
        if (ending == 0)
            model->setPath("");
        else if (ending == 1)
            model.reset();
        else {
            *now = 5000;
            services.reads->poll();
        }
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(operation->result().value("status").toString(), "done");
        QCOMPARE(files.running(), 0);
        if (ending == 2) {
            QVERIFY(model->stale());
            QCOMPARE(model->refreshError().value("code").toString(), "not-responding");
        }
        gate->release();
        QTRY_COMPARE(services.reads->threads(), 0);
        QTRY_COMPARE(services.changes->threads(), 0);
        QCOMPARE(finished.size(), 1);
    }

#ifdef FIO_MOUNT_TESTS
    void unsuitableHomeWithOrphanUsesMountTrash() {
        TrashFixture home;
        const auto mount = realMount("FIO_TEST_EXT4_ROOT");
        QTemporaryDir directory(QFile::decodeName(mount) + "/orphan-switch-XXXXXX");
        QVERIFY(directory.isValid());
        const auto root = QFile::encodeName(directory.path());
        const auto name = QFile::encodeName(QFileInfo(directory.path()).fileName()) + "-item";
        const auto source = root + "/" + name;
        const auto files = root + "/data/Trash/files";
        const auto info = root + "/data/Trash/info";
        QVERIFY(QDir().mkpath(QFile::decodeName(files)));
        QVERIFY(QDir().mkpath(QFile::decodeName(info)));
        QCOMPARE(::chmod(files.constData(), 0777), 0);
        QVERIFY(put(files + "/" + name, "pre-existing file"));
        QVERIFY(put(source, "original bytes"));
        qputenv("XDG_DATA_HOME", root + "/data");
        const auto entry = diskEntry(source);
        bool probe = false;
        QByteArray installed;
        const auto cleanup = qScopeGuard([&] { removeTrashed(installed); });
        const auto result = trashOnWorker({entry}, [&](const auto &call, auto phase) {
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::CreateAt &&
                call.path == name + ".trashinfo" && call.result >= 0)
                probe = true;
            return 0;
        });
        QVERIFY(probe);
        QCOMPARE(result.result.value("status").toString(), "done");
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), "done");
        QVERIFY(item.value("code").toString().isEmpty());
        installed = itemPlaces(item).first().bytes();
        QVERIFY(
            installed.startsWith(mount + "/.Trash-" + QByteArray::number(::getuid()) + "/files/"));
        QCOMPARE(get(installed), "original bytes");
        QVERIFY(sameFile(*entry.data()->own, *diskEntry(installed).data()->own));
        QVERIFY(!exists(source));
        QCOMPARE(get(files + "/" + name), "pre-existing file");
        QVERIFY(!exists(info + "/" + name + ".trashinfo"));
        const auto record = get(recordFor(installed));
        QVERIFY(record.contains("Path=" +
                                entry.location().uri().toLatin1().mid(
                                    Location::fromBytes(mount).uri().toLatin1().size() + 1) +
                                "\n"));
        QVERIFY(record.contains("\nDeletionDate="));
    }
    void bindAliasOfHomeTrashIsRefused() {
        TrashFixture fixture;
        const auto alias = fixture.root + "/alias";
        QCOMPARE(::mkdir(alias.constData(), 0700), 0);
        QVERIFY(put(fixture.files + "/already", "already trashed"));
        const Location original("/original/already");
        const auto record = Kio::trashInfo(original, {}, ::time(nullptr));
        QVERIFY(put(fixture.info + "/already.trashinfo", record));
        QVERIFY(guestCommand("sudo", {"--non-interactive", "mount", "--bind",
                                      QFile::decodeName(fixture.trash), QFile::decodeName(alias)}));
        const auto cleanup = qScopeGuard([&] {
            QVERIFY(
                guestCommand("sudo", {"--non-interactive", "umount", QFile::decodeName(alias)}));
        });
        const auto entry = diskEntry(alias + "/files/already");
        const auto result = trashOnWorker({entry});
        QCOMPARE(onlyItem(result).value("status").toString(), "untouched");
        QCOMPARE(result.result.value("code").toString(), "in-trash");
        QCOMPARE(itemPlaces(onlyItem(result)), QList<Location>{entry.location()});
        QCOMPARE(get(fixture.files + "/already"), "already trashed");
        QCOMPARE(get(fixture.info + "/already.trashinfo"), record);
        QVERIFY(!exists(alias + "/.Trash-" + QByteArray::number(::getuid())));
    }
    void exdevTriesMountTrashOnce_data() {
        QTest::addColumn<bool>("secondFails");
        QTest::newRow("other-kind") << false;
        QTest::newRow("both-refuse") << true;
    }
    void exdevTriesMountTrashOnce() {
        QFETCH(bool, secondFails);
        TrashFixture fixture;
        QTemporaryDir directory(QFile::decodeName(realMount("FIO_TEST_EXT4_ROOT")) +
                                "/exdev-XXXXXX");
        QVERIFY(directory.isValid());
        const auto root = QFile::encodeName(directory.path());
        const auto source = root + "/" + QFile::encodeName(QFileInfo(directory.path()).fileName());
        QVERIFY(put(source, "original bytes"));
        const auto entry = diskEntry(source);
        qputenv("XDG_DATA_HOME", root + "/data");
        int attempts = 0;
        QByteArray installed;
        const auto cleanup = qScopeGuard([&] { removeTrashed(installed); });
        const auto result = trashOnWorker({entry}, [&](const auto &call, auto phase) {
            if (call.kind == Sys::CallKind::RenameNoReplace && phase == Sys::Phase::Before) {
                ++attempts;
                if (attempts == 1 || secondFails)
                    return EXDEV;
            }
            return 0;
        });
        QCOMPARE(attempts, 2);
        QCOMPARE(onlyItem(result).value("status").toString(), secondFails ? "untouched" : "done");
        QCOMPARE(result.result.value("code").toString(), secondFails ? "no-trash" : "");
        QVERIFY(!exists(root + "/data/Trash/info/" + entry.data()->name + ".trashinfo"));
        if (secondFails) {
            QCOMPARE(get(source), "original bytes");
            QVERIFY(!exists(realMount("FIO_TEST_EXT4_ROOT") + "/.Trash-" +
                            QByteArray::number(::getuid()) + "/info/" + entry.data()->name +
                            ".trashinfo"));
        } else {
            installed = itemPlaces(onlyItem(result)).first().bytes();
            QVERIFY(installed.startsWith(realMount("FIO_TEST_EXT4_ROOT") + "/.Trash-"));
            QVERIFY(sameFile(*diskEntry(installed).data()->own, *entry.data()->own));
            QCOMPARE(get(installed), "original bytes");
            QVERIFY(!exists(source));
            QVERIFY(exists(recordFor(installed)));
        }
    }
    void realFilesystems_data() {
        QTest::addColumn<QByteArray>("mount");
        QTest::addColumn<int>("kind");
        QTest::addColumn<bool>("sticky");
        QTest::addColumn<bool>("orphan");
        for (const char *key : {"FIO_TEST_EXT4_ROOT", "FIO_TEST_FAT_ROOT", "FIO_TEST_FAT_OPEN_ROOT",
                                "FIO_TEST_BTRFS_ROOT", "FIO_TEST_SUBVOLUME_ROOT",
                                "FIO_TEST_BIND_ROOT", "FIO_TEST_NFS_ROOT", "FIO_TEST_FUSE_ROOT"})
            for (int kind = 0; kind < 3; ++kind)
                for (bool sticky : {false, true}) {
                    if (sticky && QByteArray(key) != "FIO_TEST_EXT4_ROOT")
                        continue;
                    for (bool orphan : {false, true})
                        QTest::newRow((QByteArray(key) + "-" + QByteArray::number(kind) + "-" +
                                       QByteArray::number(sticky) + "-" +
                                       QByteArray::number(orphan)))
                            << realMount(key) << kind << sticky << orphan;
                }
    }
    void realFilesystems() {
        QFETCH(QByteArray, mount);
        QFETCH(int, kind);
        QFETCH(bool, sticky);
        QFETCH(bool, orphan);
        TrashFixture home;
        QTemporaryDir directory(QFile::decodeName(mount) + "/trash-XXXXXX");
        QVERIFY(directory.isValid());
        const auto root = QFile::encodeName(directory.path());
        const auto name = QFile::encodeName(QFileInfo(directory.path()).fileName()) + "-item";
        const auto source = root + "/" + name;
        const bool fat = mount.contains("/fat");
        const auto top = mount.endsWith("/nested") ? mount.first(mount.lastIndexOf('/')) : mount;
        const auto shared = top + "/.Trash";
        const auto privateRoot = top + "/.Trash-" + QByteArray::number(::getuid());
        if (sticky) {
            QCOMPARE(::mkdir(shared.constData(), 01777), 0);
            QCOMPARE(::chmod(shared.constData(), 01777), 0);
        }
        const auto cleanupShared = qScopeGuard([&] {
            if (sticky)
                QDir(QFile::decodeName(shared)).removeRecursively();
        });
        if (kind == 2) {
            QVERIFY(put(root + "/target", "target bytes"));
            const int linked = ::symlink("target", source.constData());
            if (fat) {
                // FAT has no symbolic links; its capability refusal is itself real.
                QCOMPARE(linked, -1);
                QVERIFY(errno == EPERM || errno == EOPNOTSUPP);
                QCOMPARE(get(root + "/target"), "target bytes");
                QVERIFY(!exists(source));
                return;
            }
            QCOMPARE(linked, 0);
        } else if (kind == 1) {
            QCOMPARE(::mkdir(source.constData(), 0700), 0);
            QVERIFY(put(source + "/payload", "original bytes"));
        } else
            QVERIFY(put(source, "original bytes"));
        const auto entry = diskEntry(source);
        QVERIFY(entry.data());
        QByteArray trashRoot;
        {
            auto folders = openMountTrash(Location::fromBytes(top));
            QVERIFY(folders.valid());
            trashRoot = folders.location.bytes();
        }
        QCOMPARE(trashRoot, sticky ? shared + "/" + QByteArray::number(::getuid()) : privateRoot);
        QByteArray leftover = trashRoot + "/files/" + name;
        if (orphan)
            QVERIFY(put(leftover, "leftover bytes"));
        QByteArray place;
        const auto cleanup = qScopeGuard([&] {
            removeTrashed(place);
            if (orphan)
                ::unlink(leftover.constData());
        });
        const auto result = trashOnWorker({entry});
        const auto item = onlyItem(result);
        const auto status = item.value("status").toString();
        // A nested subvolume refuses the rename out of it, and the FUSE fixture has
        // neither hard links nor a never-replace rename for files.
        const bool refused = mount.endsWith("/nested") || (mount.endsWith("/nolinks") && kind != 1);
        QCOMPARE(item.value("code").toString(), refused ? "no-trash" : "");
        QCOMPARE(status, refused ? "untouched" : "done");
        if (mount == realMount("FIO_TEST_NFS_ROOT"))
            QVERIFY(
                QDir(QFile::decodeName(realMount("FIO_TEST_NFS_EXPORT") + root.mid(mount.size())))
                    .entryList({".nfs*"}, QDir::AllEntries | QDir::Hidden | QDir::System)
                    .isEmpty());
        if (status == "done") {
            place = itemPlaces(item).first().bytes();
            QVERIFY(place.startsWith(trashRoot + "/files/"));
            QVERIFY(!exists(source));
            const auto moved = diskEntry(place);
            QVERIFY(moved.data());
            // FAT synthesizes inode numbers from the directory entry's position.
            // Other filesystems must preserve the actual inode, not copy the item.
            if (!fat)
                QVERIFY(sameFile(*entry.data()->own, *moved.data()->own));
            const auto record = get(recordFor(place));
            QVERIFY(record.contains("Path=" +
                                    entry.location().uri().toLatin1().mid(
                                        Location::fromBytes(top).uri().toLatin1().size() + 1) +
                                    "\n"));
            if (orphan)
                QVERIFY(place != leftover);
        } else {
            QCOMPARE(itemPlaces(item), QList<Location>{entry.location()});
            place = source;
            if (kind != 2)
                QVERIFY(sameFile(*entry.data()->own, *diskEntry(source).data()->own));
        }
        if (kind == 2) {
            char bytes[64]{};
            const auto count = ::readlink(place.constData(), bytes, sizeof(bytes));
            QCOMPARE(QByteArray(bytes, count), "target");
            QCOMPARE(get(root + "/target"), "target bytes");
        } else
            QCOMPARE(get(place + (kind == 1 ? "/payload" : "")), "original bytes");
        if (status != "done")
            place.clear(); // The source is owned by QTemporaryDir, not the trash cleaner.
        if (orphan) {
            QCOMPARE(get(leftover), "leftover bytes");
            QVERIFY(!exists(recordFor(leftover)));
        }
        if (mount.endsWith("/fat-open")) {
            struct stat facts{};
            QCOMPARE(::stat(trashRoot.constData(), &facts), 0);
            QCOMPARE(facts.st_mode & 0777, mode_t(0777));
        }
    }

    void mountedFolderAndDescendantAreUntouched_data() {
        QTest::addColumn<QByteArray>("mount");
        for (const char *key : {"FIO_TEST_EXT4_ROOT", "FIO_TEST_FAT_ROOT", "FIO_TEST_FAT_OPEN_ROOT",
                                "FIO_TEST_BTRFS_ROOT", "FIO_TEST_BIND_ROOT", "FIO_TEST_NFS_ROOT",
                                "FIO_TEST_FUSE_ROOT"})
            QTest::newRow(key) << realMount(key);
    }
    void mountedFolderAndDescendantAreUntouched() {
        QFETCH(QByteArray, mount);
        TrashFixture fixture;
        QVERIFY(put(mount + "/mount-guard", "mounted bytes"));
        const auto cleanup = qScopeGuard([&] { ::unlink((mount + "/mount-guard").constData()); });
        const auto selected = diskEntry(mount);
        const auto result = trashOnWorker({selected});
        QCOMPARE(onlyItem(result).value("status").toString(), "untouched");
        QCOMPARE(result.result.value("code").toString(), "mounted");
        QCOMPARE(get(mount + "/mount-guard"), "mounted bytes");
        // The fixture root contains real mounts, not a simulated mountinfo row.
        const auto parent = diskEntry(qgetenv("FIO_TEST_WORKSPACE") + "/test-mounts");
        const auto container = trashOnWorker({parent});
        QCOMPARE(container.result.value("code").toString(), "mounted");
        QCOMPARE(onlyItem(container).value("status").toString(), "untouched");
        QCOMPARE(get(mount + "/mount-guard"), "mounted bytes");
    }

    void realMountTrashSecurity_data() {
        QTest::addColumn<int>("component");
        QTest::addColumn<bool>("foreign");
        for (int component = 0; component < 3; ++component)
            for (bool foreign : {false, true})
                QTest::newRow((QByteArray::number(component) + (foreign ? "-owner" : "-writable")))
                    << component << foreign;
    }
    void realMountTrashSecurity() {
        QFETCH(int, component);
        QFETCH(bool, foreign);
        TrashFixture home;
        const auto mount = realMount("FIO_TEST_EXT4_ROOT");
        QTemporaryDir directory(QFile::decodeName(mount) + "/security-XXXXXX");
        QVERIFY(directory.isValid());
        const auto source = QFile::encodeName(directory.path()) + "/item";
        QVERIFY(put(source, "untouched bytes"));
        const auto entry = diskEntry(source);
        QByteArray root;
        {
            auto folders = openMountTrash(Location::fromBytes(mount));
            QVERIFY(folders.valid());
            root = folders.location.bytes();
        }
        const auto path = component == 0 ? root : root + (component == 1 ? "/files" : "/info");
        const auto restore = qScopeGuard([&] {
            if (foreign)
                QVERIFY(
                    guestCommand("sudo", {"--non-interactive", "chown", QString::number(::getuid()),
                                          QFile::decodeName(path)}));
            QCOMPARE(::chmod(path.constData(), 0700), 0);
        });
        if (foreign)
            QVERIFY(
                guestCommand("sudo", {"--non-interactive", "chown", "0", QFile::decodeName(path)}));
        else
            QCOMPARE(::chmod(path.constData(), 0777), 0);
        const auto result = trashOnWorker({entry});
        QCOMPARE(result.result.value("code").toString(), "no-trash");
        QCOMPARE(onlyItem(result).value("status").toString(), "untouched");
        QCOMPARE(get(source), "untouched bytes");
        QVERIFY(!exists(root + "/files/item"));
        QVERIFY(!exists(root + "/info/item.trashinfo"));
    }

    void realSharedTrashMustBeStickyAndNotLinked_data() {
        QTest::addColumn<bool>("linked");
        QTest::newRow("not-sticky") << false;
        QTest::newRow("symlink") << true;
    }
    void realSharedTrashMustBeStickyAndNotLinked() {
        QFETCH(bool, linked);
        TrashFixture home;
        const auto mount = realMount("FIO_TEST_EXT4_ROOT");
        QTemporaryDir directory(QFile::decodeName(mount) + "/shared-XXXXXX");
        QVERIFY(directory.isValid());
        const auto root = QFile::encodeName(directory.path());
        const auto source = root + "/item";
        const auto shared = mount + "/.Trash";
        QVERIFY(put(source, "original bytes"));
        QVERIFY(QDir().mkdir(QFile::decodeName(root + "/rival")));
        QVERIFY(put(root + "/rival/guard", "rival bytes"));
        if (linked)
            QCOMPARE(::symlink((root + "/rival").constData(), shared.constData()), 0);
        else
            QCOMPARE(::mkdir(shared.constData(), 0777), 0);
        const auto restore = qScopeGuard([&] {
            if (linked)
                ::unlink(shared.constData());
            else
                ::rmdir(shared.constData());
        });
        const auto result = trashOnWorker({diskEntry(source)});
        QCOMPARE(result.result.value("status").toString(), "done");
        const auto place = itemPlaces(onlyItem(result)).first().bytes();
        const auto cleanup = qScopeGuard([&] { removeTrashed(place); });
        QVERIFY(place.startsWith(mount + "/.Trash-" + QByteArray::number(::getuid()) + "/files/"));
        QCOMPARE(get(place), "original bytes");
        QCOMPARE(get(root + "/rival/guard"), "rival bytes");
        QVERIFY(!exists(root + "/rival/" + QByteArray::number(::getuid())));
    }

    void mountAppearsBeforeMove_data() {
        QTest::addColumn<bool>("blocked");
        QTest::newRow("rollback") << false;
        QTest::newRow("old-name-taken") << true;
    }
    void mountAppearsBeforeMove() {
        QFETCH(bool, blocked);
        TrashFixture fixture(2);
        QCOMPARE(::mkdir((fixture.old + "/inner").constData(), 0700), 0);
        QCOMPARE(::mkdir((fixture.root + "/mount-source").constData(), 0700), 0);
        QVERIFY(put(fixture.root + "/mount-source/guard", "mounted bytes"));
        bool mounted = false, blockedOld = false;
        QByteArray current = fixture.old;
        const auto cleanup = qScopeGuard([&] {
            if (mounted)
                QVERIFY(guestCommand("sudo", {"--non-interactive", "umount",
                                              QFile::decodeName(current + "/inner")}));
        });
        const auto result = trashOnWorker({fixture.entry}, [&](const auto &call, auto phase) {
            if (call.kind == Sys::CallKind::RenameNoReplace && call.path == "source") {
                if (phase == Sys::Phase::Before && !mounted) {
                    mounted =
                        guestCommand("sudo", {"--non-interactive", "mount", "--bind",
                                              QFile::decodeName(fixture.root + "/mount-source"),
                                              QFile::decodeName(fixture.old + "/inner")});
                } else if (phase == Sys::Phase::After && call.result == 0) {
                    current = fixture.files + "/source";
                    if (blocked)
                        blockedOld = ::mkdir(fixture.old.constData(), 0700) == 0 &&
                                     put(fixture.old + "/rival", "rival bytes");
                }
            }
            return 0;
        });
        QVERIFY(mounted);
        QCOMPARE(result.result.value("code").toString(), "mounted");
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), blocked ? "partial" : "untouched");
        current = blocked ? fixture.files + "/source" : fixture.old;
        QCOMPARE(get(current + "/contents"), "original bytes");
        QCOMPARE(get(current + "/inner/guard"), "mounted bytes");
        QCOMPARE(exists(fixture.info + "/source.trashinfo"), blocked);
        QCOMPARE(itemPlaces(item), QList<Location>{Location::fromBytes(current)});
        if (blocked) {
            QVERIFY(blockedOld);
            QCOMPARE(get(fixture.old + "/rival"), "rival bytes");
        }
    }

    void gioInteroperability_data() {
        QTest::addColumn<bool>("onMount");
        QTest::addColumn<QByteArray>("name");
        for (bool onMount : {false, true})
            for (const auto &name :
                 {QByteArray("plain"), QByteArray("special#%\n"), QByteArray(255, 'l')})
                QTest::newRow((QByteArray(onMount ? "mount-" : "home-") + name.toHex()))
                    << onMount << name;
    }
    void gioInteroperability() {
        QFETCH(bool, onMount);
        QFETCH(QByteArray, name);
        TrashFixture home;
        const auto mount = onMount ? realMount("FIO_TEST_EXT4_ROOT") : home.root;
        QTemporaryDir directory(QFile::decodeName(mount) + "/gio-XXXXXX");
        QVERIFY(directory.isValid());
        const auto source = QFile::encodeName(directory.path()) + "/" + name;
        const auto contents = QByteArray("gio round trip\0bytes", 20);
        QVERIFY(put(source, contents));
        const auto result = trashOnWorker({diskEntry(source)});
        QCOMPARE(result.result.value("status").toString(), "done");
        const auto place = itemPlaces(onlyItem(result)).first().bytes();
        const auto cleanup = qScopeGuard([&] { removeTrashed(place); });
        PrivateTrashBus session(home.root);
        int code = -1;
        QByteArray listed;
        QByteArray uri;
        QTRY_VERIFY2_WITH_TIMEOUT(
            !(uri = listedTrashUri(listed = session.gio({"--list"}, &code), source)).isEmpty(),
            listed.constData(), 30000);
        QCOMPARE(code, 0);
        session.gio({"--restore", QString::fromUtf8(uri)}, &code);
        QCOMPARE(code, 0);
        QCOMPARE(get(source), contents);
        QVERIFY(!exists(place));
        QVERIFY(!exists(recordFor(place)));

        // The other tool's record and item are never ours to overwrite or clean up.
        session.gio({QFile::decodeName(source)}, &code);
        QCOMPARE(code, 0);
        QVERIFY(!exists(source));
        listed = session.gio({"--list"}, &code);
        QCOMPARE(code, 0);
        QVERIFY(!listed.isEmpty());
        const auto files = place.first(place.lastIndexOf('/'));
        const auto before = QDir(QFile::decodeName(files))
                                .entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot);
        QVERIFY(!before.isEmpty());
        QList<QByteArray> records, payloads;
        int gioItems = 0;
        for (const auto &base : before) {
            const auto path = files + "/" + QFile::encodeName(base);
            records.append(get(recordFor(path)));
            payloads.append(get(path));
            gioItems += payloads.last() == contents;
        }
        QCOMPARE(gioItems, 1);
        QVERIFY(put(source, "library bytes"));
        const auto second = trashOnWorker({diskEntry(source)});
        QCOMPARE(second.result.value("status").toString(), "done");
        const auto secondPlace = itemPlaces(onlyItem(second)).first().bytes();
        const auto cleanupSecond = qScopeGuard([&] { removeTrashed(secondPlace); });
        QCOMPARE(get(secondPlace), "library bytes");
        for (qsizetype i = 0; i < before.size(); ++i) {
            const auto path = files + "/" + QFile::encodeName(before[i]);
            QCOMPARE(get(path), payloads[i]);
            QCOMPARE(get(recordFor(path)), records[i]);
            if (payloads[i] == contents)
                removeTrashed(path);
        }
    }
#endif
    void faultMatrix_data() {
        QTest::addColumn<int>("scenario");
        QTest::addColumn<int>("selected");
        QTest::addColumn<bool>("after");
        QTest::addColumn<bool>("interference");
        for (int scenario = 0; scenario <= 9; ++scenario) {
            TrashFixture fixture(scenario);
            const auto baseline = runTrash(fixture);
            if (baseline.change.result.value("status").toString() !=
                (scenario == 9 ? "failed" : "done"))
                qFatal("Trash baseline %d failed", scenario);
            for (int i = 0; i < baseline.calls.size(); ++i)
                for (bool after : {false, true})
                    if (!after || baseline.calls[i].after)
                        for (bool interference : {false, true}) {
                            const auto row = QByteArray::number(scenario) + "-" +
                                             QByteArray::number(i) +
                                             (after ? "-after" : "-before") +
                                             (interference ? "-rival" : "-error");
                            QTest::newRow(row) << scenario << i << after << interference;
                        }
        }
    }
    void faultMatrix() {
        QFETCH(int, scenario);
        QFETCH(int, selected);
        QFETCH(bool, after);
        QFETCH(bool, interference);
        TrashFixture fixture(scenario);
        const auto run = runTrash(fixture, selected, after ? Sys::Phase::After : Sys::Phase::Before,
                                  interference);
        QVERIFY(run.fired);
        if (interference)
            QVERIFY(run.interfered);
        QVERIFY(fixture.containsBytes("original bytes"));
        if (interference) {
            if (acceptedFinalUnlinkRace(run, fixture, selected, after)) {
                // Row 18: only these two points have the spec's unavoidable name-removal limit.
                QCOMPARE(get(fixture.files + "/source"), "original bytes");
                QVERIFY(get(fixture.info + "/source.trashinfo").contains("Path="));
            } else {
                QVERIFY2(fixture.containsBytes("rival bytes"),
                         qPrintable(QString("Selected Sys CallKind=%1, phase=%2; original "
                                            "retained, replacement lost")
                                        .arg(int(run.calls[selected].kind))
                                        .arg(after ? "After" : "Before")));
            }
        }
        if (scenario) {
            QCOMPARE(get(fixture.files + "/guard"), "guard bytes");
            QCOMPARE(get(fixture.info + "/guard.trashinfo"), "guard record");
        }
        if (scenario == 5 || scenario == 6)
            QCOMPARE(get(fixture.info + "/source.trashinfo"), "pre-existing record");
        if (scenario == 6 || scenario == 7)
            QCOMPARE(get(fixture.files + "/source"), "pre-existing file");
        const auto item = onlyItem(run.change);
        const auto places = itemPlaces(item);
        QVERIFY(!places.isEmpty());
        const auto status = item.value("status").toString();
        // A failed record repair may itself leave no record or an incomplete one.
        // It must not be reported as success, and any known leftover must be named.
        if (scenario != 8 || status == "done")
            QVERIFY(fixture.recordsComplete());
        if (scenario == 8 && exists(fixture.files + "/source")) {
            if (status == "done")
                QVERIFY(completeRecord(get(fixture.info + "/source.trashinfo"),
                                       fixture.entry.location()));
            else {
                QVERIFY(places.contains(Location::fromBytes(fixture.files + "/source")));
                if (exists(fixture.info + "/source.trashinfo") &&
                    !completeRecord(get(fixture.info + "/source.trashinfo"),
                                    fixture.entry.location()))
                    QVERIFY(
                        places.contains(Location::fromBytes(fixture.info + "/source.trashinfo")));
            }
        }
        if (status == "done") {
            QCOMPARE(places.size(), 1);
            QVERIFY(places.first().bytes().startsWith(fixture.files + "/"));
            QCOMPARE(get(places.first().bytes() + (fixture.directory ? "/contents" : "")),
                     "original bytes");
        } else {
            QVERIFY(status == "untouched" || status == "partial" || status == "unknown");
            QVERIFY(!item.value("code").toString().isEmpty());
        }
        if (!interference && exists(fixture.old)) {
            if (scenario == 9 &&
                !sameFile(*diskEntry(fixture.old).data()->own, *fixture.entry.data()->own)) {
                // Rollback may leave its empty reservation at old while the item
                // stays at trash. Keep the original oracle for every other case.
                QCOMPARE(QDir(QFile::decodeName(fixture.old))
                             .entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot)
                             .size(),
                         0);
                QCOMPARE(get(fixture.files + "/source/contents"), "original bytes");
                QVERIFY(places.contains(fixture.entry.location()));
                QVERIFY(places.contains(Location::fromBytes(fixture.files + "/source")));
                QVERIFY(status == "partial" || status == "unknown");
            } else
                QCOMPARE(get(fixture.old + (fixture.directory ? "/contents" : "")),
                         "original bytes");
        }
        for (const auto &change : run.change.touched) {
            QVERIFY(change.renames.isEmpty());
            QVERIFY(!change.hold);
        }
    }
    void exactlyTwoFinalUnlinkLimits() {
        TrashFixture baselineFixture(3);
        const auto baseline = runTrash(baselineFixture);
        int limits = 0;
        for (qsizetype index = 0; index < baseline.calls.size(); ++index)
            for (bool after : {false, true}) {
                if (!acceptedFinalUnlinkRace(baseline, baselineFixture, int(index), after))
                    continue;
                ++limits;
                TrashFixture fixture(3);
                const auto run = runTrash(fixture, int(index),
                                          after ? Sys::Phase::After : Sys::Phase::Before, true);
                QVERIFY(run.interfered);
                QVERIFY(!fixture.containsBytes("rival bytes"));
                QCOMPARE(get(fixture.files + "/source"), "original bytes");
                QCOMPARE(get(fixture.backup), "original bytes");
                QVERIFY(get(fixture.info + "/source.trashinfo").contains("Path="));
                QCOMPARE(onlyItem(run.change).value("status").toString(), "done");
            }
        QCOMPARE(limits, 2);
    }
    void eexistAfterEffect_data() {
        QTest::addColumn<bool>("fallback");
        QTest::newRow("native-renamed-but-eexist") << false;
        QTest::newRow("linked-but-eexist") << true;
    }
    void eexistAfterEffect() {
        QFETCH(bool, fallback);
        TrashFixture fixture;
        bool effected = false;
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (fallback && call.kind == Sys::CallKind::RenameNoReplace &&
                phase == Sys::Phase::Before)
                return EINVAL;
            if (call.kind == (fallback ? Sys::CallKind::LinkAt : Sys::CallKind::RenameNoReplace) &&
                phase == Sys::Phase::After && call.result == 0) {
                effected = true;
                return EEXIST;
            }
            return 0;
        });
        const auto result = trashEntries({fixture.entry}, changeTask());
        QVERIFY(effected);
        const auto item = onlyItem(result);
        QCOMPARE(item.value("status").toString(), fallback ? "partial" : "done");
        QCOMPARE(itemPlaces(item),
                 fallback ? QList<Location>({Location::fromBytes(fixture.files + "/source"),
                                             fixture.entry.location()})
                          : QList<Location>{Location::fromBytes(fixture.files + "/source")});
        QCOMPARE(get(fixture.files + "/source"), "original bytes");
        QVERIFY(get(fixture.info + "/source.trashinfo").contains("Path="));
        QVERIFY(!exists(fixture.files + "/source.2"));
        QVERIFY(!exists(fixture.info + "/source.2.trashinfo"));
        QCOMPARE(exists(fixture.old), fallback);
    }
    void noAttemptMappingAndPreexistingLink() {
        const Location old("/old"), trash("/trash"), record("/record");
        for (const auto state : {Reconciled::Old, Reconciled::Neither, Reconciled::Unknown}) {
            const auto result =
                trashItemResult({state, ESTALE, false}, old, trash, record, true, true);
            QCOMPARE(result.item.value("status").toString(), "untouched");
            QCOMPARE(result.item.value("code").toString(), "changed");
            QCOMPARE(itemPlaces(result.item), QList<Location>{old});
            QVERIFY(!result.nextName);
        }
        const auto both = trashItemResult({Reconciled::Both, EEXIST, true, {}, false}, old, trash,
                                          record, true, false);
        QCOMPARE(both.item.value("status").toString(), "partial");
        QCOMPARE(itemPlaces(both.item), QList<Location>({trash, old}));
        QVERIFY(!both.nextName);
    }

    void itemMapping_data() {
        QTest::addColumn<int>("row");
        QTest::addColumn<QString>("status");
        QTest::addColumn<QStringList>("places");
        const QStringList statuses{"done",    "partial", "unknown", "",       "untouched",
                                   "partial", "partial", "partial", "unknown"};
        const QList<QStringList> places{
            {"trash"},        {"trash"},        {"trash", "old"}, {}, {"old"}, {"old", "record"},
            {"old", "trash"}, {"trash", "old"}, {"trash", "old"}};
        for (int row = 1; row <= 9; ++row)
            QTest::newRow(qPrintable(QString::number(row)))
                << row << statuses[row - 1] << places[row - 1];
    }
    void itemMapping() {
        QFETCH(int, row);
        QFETCH(QString, status);
        QFETCH(QStringList, places);
        const Location old("/old"), trash("/trash"), record("/record");
        RenameResult move{Reconciled::New, 0, true};
        if (row == 4)
            move = {Reconciled::Old, EEXIST, true};
        if (row >= 5 && row <= 7)
            move = {Reconciled::Old, EACCES, true};
        if (row == 7)
            move.extraPlaces = {trash};
        if (row == 8)
            move = {Reconciled::Both, EIO, true, {}, true};
        if (row == 9)
            move = {Reconciled::Unknown, EIO, true};
        const auto mapped =
            trashItemResult(move, old, trash, record, row != 2, row == 4 || row == 5, row == 3);
        QCOMPARE(mapped.nextName, row == 4);
        if (row == 4)
            return;
        QCOMPARE(mapped.item.value("status").toString(), status);
        QStringList actual;
        for (const auto &place : itemPlaces(mapped.item))
            actual.append(place.name());
        QCOMPARE(actual, places);
        QCOMPARE(mapped.item.value("code").toString(), row == 1   ? QString()
                                                       : row == 3 ? "changed"
                                                       : row == 5 || row == 6 || row == 7
                                                           ? "permission"
                                                       : row == 2 ? "unknown"
                                                                  : "unavailable");
        QCOMPARE(mapped.item.value("failed").toInt(), row == 1 ? 0 : 1);
        QCOMPARE(mapped.item.value("failures").toList().size(), row == 1 ? 0 : 1);
        QCOMPARE(mapped.item.value("removed").toInt(), 0);
    }
    void overallStatus_data() {
        QTest::addColumn<QStringList>("items");
        QTest::addColumn<bool>("cancelled");
        QTest::addColumn<QString>("status");
        QTest::newRow("all-done") << QStringList{"done", "done"} << false << QString("done");
        QTest::newRow("untouched")
            << QStringList{"untouched", "unknown"} << false << QString("failed");
        QTest::newRow("mixed") << QStringList{"done", "untouched", "done"} << false
                               << QString("partial");
        QTest::newRow("item-partial") << QStringList{"partial"} << false << QString("partial");
        QTest::newRow("cancelled")
            << QStringList{"done", "untouched"} << true << QString("cancelled");
    }
    void overallStatus() {
        QFETCH(QStringList, items);
        QFETCH(bool, cancelled);
        QFETCH(QString, status);
        QVariantList values;
        for (qsizetype i = 0; i < items.size(); ++i) {
            const auto path = Location("/" + QString::number(i));
            values.append(
                changedItemResult(path, items[i], items[i] == "done" ? "" : "permission", {path}));
        }
        const auto result = batchResult(values, cancelled);
        QCOMPARE(result.value("status").toString(), status);
        const auto first = items.indexOf(QRegularExpression("^(?!done$).+"));
        QCOMPARE(result.value("code").toString(), first < 0 ? "" : "permission");
        QCOMPARE(result.value("location").value<Location>(),
                 first < 0 ? Location() : Location("/" + QString::number(first)));
        QCOMPARE(result.value("items").toList(), values);
    }
    void batchValidation() {
        TrashFixture fixture;
        const auto entry = fixture.entry;
        QVERIFY(validEntryBatch({entry}));
        QVERIFY(!validEntryBatch({}));
        QVERIFY(!validEntryBatch({entry, {}}));
        QVERIFY(!validEntryBatch({entry, entry}));
        auto inside = *entry.data();
        inside.location = appendName(entry.location(), "child");
        const auto child = Entry::fromData(inside);
        QVERIFY(!validEntryBatch({entry, child}));
        QVERIFY(!validEntryBatch({child, entry}));
        auto root = *entry.data();
        root.location = Location("/");
        QVERIFY(!validEntryBatch({Entry::fromData(root)}));
        for (const auto &name : {QByteArray("."), QByteArray("..")}) {
            root.location = Location::fromBytes(entry.location().bytes() + "/" + name);
            QVERIFY(!validEntryBatch({Entry::fromData(root)}));
        }
        inside.location = Location::fromBytes(fixture.old + "-other/child");
        QVERIFY(validEntryBatch({entry, Entry::fromData(inside)}));
        QCOMPARE(batchLocations({entry, child}),
                 QList<Location>({entry.location(), child.location()}));
        QCOMPARE(batchFolders({entry, entry, child}),
                 QList<QByteArray>({entry.location().parent().bytes(), entry.location().bytes()}));
        QCOMPARE(entryBatch(QVariant::fromValue(entry)), QList<Entry>{entry});
        QCOMPARE(entryBatch(QVariantList{QVariant::fromValue(entry), "not an entry"}).size(), 2);
        QVERIFY(!entryBatch(QVariant("path"))[0].data());
        for (const auto &entries : {QList<Entry>{}, QList<Entry>{entry, entry},
                                    QList<Entry>{entry, child}, QList<Entry>{{}, entry}}) {
            int calls = 0;
            Sys::ScopedHook hook([&](auto, auto) {
                ++calls;
                return 0;
            });
            const auto result = trashEntries(entries, changeTask());
            QCOMPARE(result.result.value("code").toString(), "invalid");
            QCOMPARE(calls, 0);
            QVERIFY(result.touched.isEmpty());
            QCOMPARE(get(fixture.old), "original bytes");
        }
    }
    void twentyThousandEntriesUseSetAndParents() {
        TrashFixture fixture;
        QList<Entry> entries;
        entries.reserve(20001);
        for (int i = 0; i < 20000; ++i) {
            auto data = *fixture.entry.data();
            data.location = Location("/batch").child(QString::number(i));
            entries.append(Entry::fromData(std::move(data)));
        }
        QVERIFY(validEntryBatch(entries));
        entries.append(entries[17000]);
        QVERIFY(!validEntryBatch(entries));
        entries.removeLast();
        auto child = *entries[17000].data();
        child.location = appendName(child.location, "inner/child");
        entries.append(Entry::fromData(child));
        QVERIFY(!validEntryBatch(entries));
        entries.move(entries.size() - 1, 0);
        QVERIFY(!validEntryBatch(entries));
    }
    void names_data() {
        QTest::addColumn<QByteArray>("name");
        for (const auto &name :
             {QByteArray("#"), QByteArray("?"), QByteArray("%"), QByteArray("line\nbreak"),
              QByteArray(255, 'x'), QByteArray(243, 'x') + "\xc3\xa9" + QByteArray(10, 'y'),
              QByteArray("raw-\xff"), QByteArray("name.tar.gz"), QByteArray(".dot"),
              QByteArray("same-\xc3\xa9"), QByteArray("same-e\xcc\x81")})
            QTest::newRow(name.toHex()) << name;
    }
    void names() {
        QFETCH(QByteArray, name);
        TrashFixture fixture;
        const auto folder = fixture.root + "/folder-\xff";
        QCOMPARE(::mkdir(folder.constData(), 0700), 0);
        const auto path = folder + "/" + name;
        QVERIFY(put(path, "name bytes"));
        const auto entry = diskEntry(path);
        const auto result = trashEntries({entry}, changeTask());
        QCOMPARE(result.result.value("status").toString(), "done");
        const auto target = itemPlaces(onlyItem(result)).first().bytes();
        QCOMPARE(get(target), "name bytes");
        const auto base = target.mid(target.lastIndexOf('/') + 1);
        QVERIFY(base.size() <= 245);
        if (QString::fromUtf8(name).toUtf8() == name)
            QCOMPARE(QString::fromUtf8(base).toUtf8(), base);
        const auto record = get(fixture.info + "/" + base + ".trashinfo");
        QVERIFY(record.contains("Path=" + entry.location().uri().toLatin1().mid(7) + "\n"));
        const auto date = QDateTime::fromString(
            QString::fromLatin1(record.split('\n').value(2).mid(13)), "yyyy-MM-dd'T'HH:mm:ss");
        QVERIFY(date.isValid());
        QCOMPARE(::unlink(target.constData()), 0);
        QCOMPARE(::unlink((fixture.info + "/" + base + ".trashinfo").constData()), 0);
        QCOMPARE(::rmdir(folder.constData()), 0);
    }
    void nameAndRecordHelpers() {
        QCOMPARE(trashName("name.tar.gz", 2), "name.tar.2.gz");
        QCOMPARE(trashName(".dot", 2), ".dot.2");
        QCOMPARE(trashName("file.ext", 1), "file.ext");
        QCOMPARE(trashName(QByteArray(255, 'x'), 1).size(), 245);
        QCOMPARE(trashName(QByteArray(244, 'x') + "\xc3\xa9", 1).size(), 244);
        QVERIFY(trashName("x." + QByteArray(253, 'e'), 2).size() <= 245);
        const auto date = QDateTime::fromString("2026-12-29T12:34:56", "yyyy-MM-dd'T'HH:mm:ss")
                              .toSecsSinceEpoch();
        QCOMPARE(Kio::trashInfo(Location("/a/#%\n"), {}, date),
                 "[Trash Info]\nPath=/a/%23%25%0A\nDeletionDate=2026-12-29T12:34:56\n");
        QCOMPARE(Kio::trashInfo(Location("/mount/a"), Location("/mount"), date),
                 "[Trash Info]\nPath=a\nDeletionDate=2026-12-29T12:34:56\n");
        QCOMPARE(Kio::trashInfo(Location("/a"), Location("/"), date),
                 "[Trash Info]\nPath=a\nDeletionDate=2026-12-29T12:34:56\n");
        QVERIFY(pathInside(Location("/a/b"), Location("/a")));
        QVERIFY(pathInside(Location("/a"), Location("/a")));
        QVERIFY(pathInside(Location("/a"), Location("/")));
        QVERIFY(!pathInside(Location("/ab"), Location("/a")));
        QVERIFY(!pathInside({}, Location("/")));
        const MountTable::Entries mounts{{9, "/mount", "ext4", true, false},
                                         {10, "/mount/inner", "ext4", true, false}};
        QCOMPARE(mountById(mounts, 10)->path, "/mount/inner");
        QVERIFY(!mountById(mounts, 11));
        QVERIFY(hasMountInside(mounts, Location("/mount")));
        QVERIFY(!hasMountInside(mounts, Location("/mount/other")));
        QVERIFY(insideTrash(Location("/home/Trash/files/a"), Location("/home/Trash"),
                            Location("/mount")));
        QVERIFY(insideTrash(Location("/mount/.Trash/1000/a"), {}, Location("/mount")));
        QVERIFY(insideTrash(
            appendName(appendName(Location("/mount"), ".Trash-" + QByteArray::number(::getuid())),
                       "a"),
            {}, Location("/mount")));
        QVERIFY(!insideTrash(Location("/mount/ordinary/.Trash/a"), {}, Location("/mount")));
        const auto data = qgetenv("XDG_DATA_HOME");
        const auto restore = qScopeGuard([&] { qputenv("XDG_DATA_HOME", data); });
        qputenv("XDG_DATA_HOME", "relative");
        const auto home = qgetenv("HOME");
        QCOMPARE(homeTrashLocation().bytes(), home + "/.local/share/Trash");
    }
    void readonlyLinksFoldersAndPermissions() {
        for (int kind = 0; kind < 5; ++kind) {
            TrashFixture fixture;
            const auto source = fixture.root + "/item";
            const auto target = fixture.root + "/link-target";
            QVERIFY(put(target, "target bytes"));
            if (kind == 0) {
                QVERIFY(put(source, "readonly bytes"));
                QCOMPARE(::chmod(source.constData(), 0400), 0);
            } else if (kind == 1 || kind == 2) {
                QCOMPARE(::symlink(kind == 1 ? "link-target" : "missing", source.constData()), 0);
            } else {
                QCOMPARE(::mkdir(source.constData(), kind == 4 ? 0500 : 0700), 0);
                if (kind == 3)
                    QVERIFY(put(source + "/inside", "inside bytes"));
            }
            const auto entry = diskEntry(source);
            const auto result = trashEntries({entry}, changeTask());
            if (kind == 4) {
                // Cross-parent directory rename needs write access to update its "..".
                QCOMPARE(result.result.value("code").toString(), "permission");
                QCOMPARE(onlyItem(result).value("status").toString(), "untouched");
                QCOMPARE(itemPlaces(onlyItem(result)), QList<Location>{entry.location()});
                QVERIFY(exists(source));
                QVERIFY(!exists(fixture.files + "/item"));
                QVERIFY(!exists(fixture.info + "/item.trashinfo"));
                QCOMPARE(get(target), "target bytes");
                QCOMPARE(::chmod(source.constData(), 0700), 0);
                continue;
            }
            QVERIFY2(result.result.value("status").toString() == "done",
                     qPrintable(QString("kind=%1, code=%2, item=%3")
                                    .arg(kind)
                                    .arg(result.result.value("code").toString())
                                    .arg(onlyItem(result).value("status").toString())));
            const auto place = itemPlaces(onlyItem(result)).first();
            QVERIFY(!exists(source));
            if (kind == 1 || kind == 2) {
                char bytes[64]{};
                const auto count = ::readlink(place.bytes().constData(), bytes, sizeof(bytes));
                QCOMPARE(QByteArray(bytes, count), kind == 1 ? "link-target" : "missing");
            }
            if (kind == 0)
                QCOMPARE(get(place.bytes()), "readonly bytes");
            if (kind == 3)
                QCOMPARE(get(place.bytes() + "/inside"), "inside bytes");
            QCOMPARE(get(target), "target bytes");
            if (kind == 0 || kind >= 3)
                QCOMPARE(::chmod(place.bytes().constData(), 0700), 0);
        }
        TrashFixture fixture;
        const auto parent = fixture.root + "/no-write";
        QCOMPARE(::mkdir(parent.constData(), 0700), 0);
        QVERIFY(put(parent + "/item", "guarded"));
        const auto entry = diskEntry(parent + "/item");
        QCOMPARE(::chmod(parent.constData(), 0500), 0);
        const auto restore = qScopeGuard([&] { ::chmod(parent.constData(), 0700); });
        const auto result = trashEntries({entry}, changeTask());
        QCOMPARE(result.result.value("code").toString(), "permission");
        QCOMPARE(onlyItem(result).value("status").toString(), "untouched");
        QCOMPARE(get(parent + "/item"), "guarded");
        QVERIFY(fixture.recordsComplete());
    }
    void homeLinkAndInTrash() {
        TrashFixture fixture;
        const auto linked = fixture.root + "/linked-data";
        QCOMPARE(::symlink("home/data", linked.constData()), 0);
        qputenv("XDG_DATA_HOME", linked);
        const auto result = runTrash(fixture).change;
        QCOMPARE(result.result.value("status").toString(), "done");
        const auto place = itemPlaces(onlyItem(result)).first();
        QVERIFY(place.bytes().startsWith(fixture.files + "/"));
        const auto again = trashEntries({diskEntry(place.bytes())}, changeTask());
        QCOMPARE(again.result.value("code").toString(), "in-trash");
        QCOMPARE(get(place.bytes()), "original bytes");
    }
    void refusesContainerOfHomeTrashBeforeRecord() {
        TrashFixture fixture;
        const auto parent = diskEntry(fixture.home);
        bool created = false;
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && (call.kind == Sys::CallKind::CreateAt ||
                                                call.kind == Sys::CallKind::MakeDirectoryAt))
                created = true;
            return 0;
        });
        const auto result = trashEntries({parent}, changeTask());
        QCOMPARE(result.result.value("code").toString(), "in-trash");
        QCOMPARE(onlyItem(result).value("status").toString(), "untouched");
        QCOMPARE(itemPlaces(onlyItem(result)), QList<Location>{parent.location()});
        QVERIFY(!created);
        QCOMPARE(get(fixture.files + "/guard"), "guard bytes");
        QCOMPARE(get(fixture.info + "/guard.trashinfo"), "guard record");
    }
    void realHomeTrashResolvesWhatExists() {
        TrashFixture fixture(0);
        const auto linked = fixture.root + "/linked";
        QCOMPARE(::symlink("home", linked.constData()), 0);
        for (const auto &rest : {QByteArray(""), QByteArray("/data"), QByteArray("/data/Trash"),
                                 QByteArray("/missing/share/Trash")})
            QCOMPARE(realHomeTrash(Location::fromBytes(linked + rest)).bytes(),
                     fixture.home + rest);
        QCOMPARE(realHomeTrash(Location("/fioqml-missing/Trash")),
                 Location("/fioqml-missing/Trash"));
        QVERIFY(!realHomeTrash({}).valid());
        Sys::ScopedHook hook([](const auto &call, auto phase) {
            return call.kind == Sys::CallKind::Open && phase == Sys::Phase::Before ? EACCES : 0;
        });
        QCOMPARE(realHomeTrash(Location::fromBytes(linked)).bytes(), linked);
    }
    void refusesContainerOfMissingHomeTrashThroughLink() {
        TrashFixture fixture(0);
        const auto linked = fixture.root + "/linked-home";
        QCOMPARE(::symlink("home", linked.constData()), 0);
        qputenv("HOME", linked);
        qputenv("XDG_DATA_HOME", linked + "/data");
        const auto entry = diskEntry(fixture.home);
        QVERIFY(!exists(fixture.trash));
        const auto result = trashEntries({entry}, changeTask());
        QCOMPARE(result.result.value("code").toString(), "in-trash");
        QCOMPARE(onlyItem(result).value("status").toString(), "untouched");
        QCOMPARE(itemPlaces(onlyItem(result)), QList<Location>{entry.location()});
        QVERIFY(!exists(fixture.trash));
    }
    void recordDateOutlivesQtStatics() {
        QProcess child;
        child.start(QCoreApplication::applicationFilePath(), {"--late-record"});
        QVERIFY(child.waitForFinished(10000));
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        QCOMPARE(child.exitCode(), 0);
        QVERIFY(completeRecord(child.readAllStandardOutput(), Location("/late")));
    }
    void noHomeWithoutAbsoluteHome() {
        TrashFixture fixture;
        for (const auto &home : {QByteArray(), QByteArray("relative")}) {
            qputenv("HOME", home);
            QVERIFY(!homeTrashLocation().valid());
            int calls = 0;
            Sys::ScopedHook hook([&](auto, auto) {
                ++calls;
                return 0;
            });
            QVERIFY(!openHomeTrash(homeTrashLocation()).valid());
            QCOMPARE(calls, 0);
        }
    }
    void unsuitableHomeTriesMountTrashThenNoTrash() {
        TrashFixture fixture;
        QCOMPARE(::chmod(fixture.files.constData(), 0777), 0);
        bool triedOther = false;
        bool probeMade = false;
        int moves = 0;
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::RenameNoReplace)
                ++moves;
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::CreateAt &&
                call.result >= 0 && call.path == "source.trashinfo")
                probeMade = true;
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::OpenAt &&
                call.path == ".Trash") {
                triedOther = true;
                return EACCES;
            }
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::OpenAt &&
                call.path == ".Trash-" + QByteArray::number(::getuid()))
                return EACCES;
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::MakeDirectoryAt &&
                call.path == ".Trash-" + QByteArray::number(::getuid()))
                return EACCES; // Keep every test mutation inside the workspace.
            return 0;
        });
        const auto result = trashEntries({fixture.entry}, changeTask());
        QVERIFY(probeMade);
        QVERIFY(triedOther);
        QCOMPARE(moves, 0);
        QCOMPARE(result.result.value("code").toString(), "no-trash");
        QCOMPARE(onlyItem(result).value("status").toString(), "untouched");
        QCOMPARE(get(fixture.old), "original bytes");
        QVERIFY(!exists(fixture.info + "/source.trashinfo"));
    }
    void recordOwnershipAndFailures() {
        for (int mode = 0; mode < 6; ++mode) {
            TrashFixture fixture;
            bool failed = false;
            bool reused = false;
            int writing = -1;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::CreateAt && phase == Sys::Phase::After &&
                    call.result >= 0)
                    writing = int(call.result);
                if (phase != Sys::Phase::Before)
                    return 0;
                if (mode == 0 && call.kind == Sys::CallKind::StatAt && call.fd == writing &&
                    call.path.isEmpty())
                    return EIO;
                if (mode != 0 && call.kind == Sys::CallKind::Write) {
                    failed = true;
                    return EIO;
                }
                if (failed && mode == 1 && call.kind == Sys::CallKind::UnlinkAt)
                    return EACCES;
                if (failed && mode == 2 && call.kind == Sys::CallKind::StatAt &&
                    call.path == "source.trashinfo")
                    return EIO;
                if (failed && mode == 3 && call.kind == Sys::CallKind::StatAt &&
                    call.path == "source.trashinfo" && !reused) {
                    ::unlink((fixture.info + "/source.trashinfo").constData());
                    reused = put(fixture.info + "/source.trashinfo", "rival record");
                }
                if (failed && mode == 4 && call.kind == Sys::CallKind::StatAt &&
                    call.path == "source.trashinfo" && !reused) {
                    reused = ::unlink((fixture.info + "/source.trashinfo").constData()) == 0;
                }
                if (failed && mode == 5 && call.kind == Sys::CallKind::UnlinkAt) {
                    ::unlinkat(call.fd, call.path.constData(), 0);
                    return EIO;
                }
                return 0;
            });
            const auto result = trashEntries({fixture.entry}, changeTask());
            const auto item = onlyItem(result);
            QCOMPARE(get(fixture.old), "original bytes");
            if (mode <= 3) {
                QCOMPARE(item.value("status").toString(), "partial");
                QCOMPARE(
                    itemPlaces(item),
                    QList<Location>({fixture.entry.location(),
                                     Location::fromBytes(fixture.info + "/source.trashinfo")}));
            } else {
                QCOMPARE(item.value("status").toString(), "untouched");
                QCOMPARE(itemPlaces(item), QList<Location>{fixture.entry.location()});
            }
            if (mode == 3)
                QCOMPARE(get(fixture.info + "/source.trashinfo"), "rival record");
        }
    }
    void disappearedRecordRecreatedOrPartial_data() {
        QTest::addColumn<int>("mode");
        for (int mode = 0; mode < 5; ++mode)
            QTest::newRow(qPrintable(QString::number(mode))) << mode;
    }
    void disappearedRecordRecreatedOrPartial() {
        QFETCH(int, mode);
        TrashFixture fixture;
        bool moved = false;
        bool failed = false;
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (call.kind == Sys::CallKind::RenameNoReplace && phase == Sys::Phase::After &&
                call.result == 0) {
                moved = true;
                ::unlink((fixture.info + "/source.trashinfo").constData());
                if (mode == 4)
                    put(fixture.info + "/source.trashinfo", "rival record");
            }
            if (moved && phase == Sys::Phase::Before &&
                ((mode == 1 && call.kind == Sys::CallKind::CreateAt) ||
                 (mode == 2 && call.kind == Sys::CallKind::Write) ||
                 (mode == 3 && call.kind == Sys::CallKind::Sync))) {
                failed = true;
                return EACCES;
            }
            return 0;
        });
        const auto result = trashEntries({fixture.entry}, changeTask());
        QVERIFY(moved);
        QCOMPARE(get(fixture.files + "/source"), "original bytes");
        QCOMPARE(onlyItem(result).value("status").toString(), mode ? "partial" : "done");
        QCOMPARE(itemPlaces(onlyItem(result)),
                 mode == 2 || mode == 3
                     ? QList<Location>({Location::fromBytes(fixture.files + "/source"),
                                        Location::fromBytes(fixture.info + "/source.trashinfo")})
                     : QList<Location>{Location::fromBytes(fixture.files + "/source")});
        if (mode >= 1 && mode <= 3)
            QVERIFY(failed);
        if (mode >= 1 && mode <= 3) {
            QCOMPARE(onlyItem(result).value("code").toString(), "permission");
            QCOMPARE(result.result.value("code").toString(), "permission");
        }
        if (mode == 4)
            QCOMPARE(get(fixture.info + "/source.trashinfo"), "rival record");
        if (!mode)
            QVERIFY(get(fixture.info + "/source.trashinfo").contains("Path="));
    }
    void writableAndForeignTrashFolders() {
        for (int component = 0; component < 3; ++component) {
            for (bool permissionless : {false, true}) {
                TrashFixture fixture;
                const auto path = component == 0   ? fixture.trash
                                  : component == 1 ? fixture.files
                                                   : fixture.info;
                QCOMPARE(::chmod(path.constData(), 0777), 0);
                Sys::ScopedHook hook([&](const auto &call, auto phase) {
                    if (permissionless && phase == Sys::Phase::After &&
                        call.kind == Sys::CallKind::StatAt && (call.mask & STATX_MODE) &&
                        call.path.isEmpty() && call.result == 0) {
                        auto facts = static_cast<struct statx *>(call.output);
                        if ((facts->stx_mode & S_IFMT) == S_IFREG)
                            facts->stx_mode = S_IFREG | 0777;
                    }
                    return 0;
                });
                auto folders = openHomeTrash(Location::fromBytes(fixture.trash));
                QVERIFY(folders.valid());
                QVERIFY(folders.otherWritable);
                auto record = writeTrashRecord(folders, "probe", "probe bytes");
                QCOMPARE(record.ready, permissionless);
                QCOMPARE(record.error, permissionless ? 0 : EACCES);
                // Removal eligibility now belongs to finishTrashAttempt; this checks
                // its pinned-record removal primitive without dropping the old oracle.
                QCOMPARE(removeTrashRecord(record), 0);
                QCOMPARE(get(fixture.old), "original bytes");
                QVERIFY(!exists(fixture.info + "/probe.trashinfo"));
            }
            TrashFixture fixture;
            int tested = 0;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase == Sys::Phase::After && call.kind == Sys::CallKind::StatAt &&
                    (call.mask & STATX_UID) && call.result == 0 && tested++ == component)
                    static_cast<struct statx *>(call.output)->stx_uid = ::getuid() + 1;
                return 0;
            });
            QVERIFY(!openHomeTrash(Location::fromBytes(fixture.trash)).valid());
            QCOMPARE(get(fixture.old), "original bytes");
        }
    }
    void sourceChangedBeforeCheckOrAtRename() {
        for (bool lastInstant : {false, true}) {
            TrashFixture fixture;
            bool changed = false;
            bool renamed = false;
            int sourceLooks = 0;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase != Sys::Phase::Before)
                    return 0;
                if (!lastInstant && call.kind == Sys::CallKind::StatAt && call.path == "source" &&
                    ++sourceLooks == 1)
                    changed = fixture.interfere();
                if (call.kind == Sys::CallKind::RenameNoReplace) {
                    renamed = true;
                    if (lastInstant)
                        changed = fixture.interfere();
                }
                return 0;
            });
            const auto result = trashEntries({fixture.entry}, changeTask());
            QVERIFY(changed);
            QCOMPARE(result.result.value("code").toString(), "changed");
            QCOMPARE(renamed, lastInstant);
            QCOMPARE(get(fixture.backup), "original bytes");
            QCOMPARE(onlyItem(result).value("status").toString(),
                     lastInstant ? "unknown" : "untouched");
            if (lastInstant) {
                QCOMPARE(get(fixture.files + "/source"), "rival bytes");
                QCOMPARE(itemPlaces(onlyItem(result)),
                         QList<Location>({Location::fromBytes(fixture.files + "/source"),
                                          fixture.entry.location()}));
                QVERIFY(exists(fixture.info + "/source.trashinfo"));
            } else {
                QCOMPARE(itemPlaces(onlyItem(result)), QList<Location>{fixture.entry.location()});
                QVERIFY(!exists(fixture.info + "/source.trashinfo"));
            }
        }
    }
    void failedMutationUntrustedNamesKeepRecord() {
        for (bool effect : {false, true}) {
            TrashFixture fixture;
            bool failed = false;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::RenameNoReplace &&
                    phase == (effect ? Sys::Phase::After : Sys::Phase::Before)) {
                    failed = true;
                    return EIO;
                }
                if (failed && call.kind == Sys::CallKind::Filesystem &&
                    phase == Sys::Phase::After && call.result == 0)
                    static_cast<struct statfs *>(call.output)->f_type = FUSE_SUPER_MAGIC;
                return 0;
            });
            const auto result = trashEntries({fixture.entry}, changeTask());
            QCOMPARE(onlyItem(result).value("status").toString(), "unknown");
            QVERIFY(exists(fixture.info + "/source.trashinfo"));
            QCOMPARE(get(effect ? fixture.files + "/source" : fixture.old), "original bytes");
            QCOMPARE(itemPlaces(onlyItem(result)),
                     QList<Location>({Location::fromBytes(fixture.files + "/source"),
                                      fixture.entry.location()}));
        }
    }
    void batchContinuesAndCancelsBetweenItems() {
        for (bool cancel : {false, true}) {
            TrashFixture fixture;
            const auto middle = fixture.root + "/middle";
            const auto last = fixture.root + "/last";
            QVERIFY(put(middle, "middle bytes"));
            QVERIFY(put(last, "last bytes"));
            const QList<Entry> entries{fixture.entry, diskEntry(middle), diskEntry(last)};
            const auto task = changeTask();
            if (!cancel) {
                QCOMPARE(::rename(middle.constData(), (middle + "-saved").constData()), 0);
                QVERIFY(put(middle, "changed middle"));
            }
            bool cancelled = false;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (cancel && call.kind == Sys::CallKind::RenameNoReplace &&
                    phase == Sys::Phase::After && call.result == 0) {
                    cancelled = true;
                    task->cancel();
                }
                return 0;
            });
            const auto result = trashEntries(entries, task);
            const auto items = result.result.value("items").toList();
            QCOMPARE(items.size(), 3);
            QCOMPARE(items[0].toMap().value("status").toString(), "done");
            QCOMPARE(items[1].toMap().value("status").toString(), "untouched");
            QCOMPARE(items[2].toMap().value("status").toString(), cancel ? "untouched" : "done");
            QCOMPARE(result.result.value("status").toString(), cancel ? "cancelled" : "partial");
            QCOMPARE(result.result.value("code").toString(), cancel ? "" : "changed");
            QCOMPARE(result.result.value("location").value<Location>(),
                     cancel ? Location() : entries[1].location());
            QCOMPARE(cancelled, cancel);
            QCOMPARE(task->state().done, cancel ? 1 : 2);
            QCOMPARE(task->state().total, 3);
            QVERIFY(fixture.containsBytes("original bytes"));
            QVERIFY(fixture.containsBytes("middle bytes"));
            QVERIFY(fixture.containsBytes("last bytes"));
            QVERIFY(fixture.recordsComplete());
        }
    }
    void unstartedAndCancelledItemsShareBuilder() {
        const Location path("/one");
        for (const auto &code : {QByteArray(), QByteArray("busy"), QByteArray("invalid")}) {
            const auto item = unstartedItemResult(path, code);
            QCOMPARE(item, unstartedItemsResult({path}, "cancelled", code)
                               .value("items")
                               .toList()
                               .first()
                               .toMap());
            QCOMPARE(item.value("status").toString(), "untouched");
            QCOMPARE(itemPlaces(item), QList<Location>{path});
            QCOMPARE(item.value("code").toString().toLatin1(), code);
        }
        TrashFixture fixture;
        const auto task = changeTask();
        task->cancel();
        const auto result = trashEntries({fixture.entry}, task);
        QCOMPARE(onlyItem(result), unstartedItemResult(fixture.entry.location()));
        QCOMPARE(result.result.value("status").toString(), "cancelled");
        QCOMPARE(result.result.value("code").toString(), "");
        QVERIFY(!result.result.value("location").value<Location>().valid());
        QCOMPARE(get(fixture.old), "original bytes");
    }
    void modelsAppliedBeforeFinishedWithoutRename() {
        TrashFixture fixture;
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel source(&services, nullptr), trashFiles(&services, nullptr),
            trashInfo(&services, nullptr);
        source.setWatch(false);
        trashFiles.setWatch(false);
        trashInfo.setWatch(false);
        source.setPath(fixture.folder.path());
        trashFiles.setPath(QFile::decodeName(fixture.files));
        trashInfo.setPath(QFile::decodeName(fixture.info));
        QTRY_COMPARE(source.status(), DirectoryModel::Ready);
        QTRY_COMPARE(trashFiles.status(), DirectoryModel::Ready);
        QTRY_COMPARE(trashInfo.status(), DirectoryModel::Ready);
        QTRY_VERIFY(source.indexOf(QVariant::fromValue(fixture.entry)) >= 0);
        QSignalSpy renames(&source, &DirectoryModel::entryRenamed);
        int order = 0, operationOrder = 0, filesOrder = 0;
        Sys::resetUiThreadCalls();
        auto operation = files.trash(QVariantList{QVariant::fromValue(fixture.entry)});
        connect(operation, &FileOperation::finished, this, [&](const auto &result) {
            QCOMPARE(result.value("status").toString(), "done");
            QCOMPARE(source.indexOf(QVariant::fromValue(fixture.entry)), -1);
            QVERIFY(trashFiles.indexOf(
                        QVariant::fromValue(Location::fromBytes(fixture.files + "/source"))) >= 0);
            QVERIFY(trashInfo.indexOf(QVariant::fromValue(
                        Location::fromBytes(fixture.info + "/source.trashinfo"))) >= 0);
            QCOMPARE(files.running(), 0);
            operationOrder = ++order;
        });
        connect(&files, &Files::finished, this, [&](auto, auto) { filesOrder = ++order; });
        QCOMPARE(order, 0);
        QTRY_VERIFY(filesOrder != 0);
        QCOMPARE(operationOrder, 1);
        QCOMPARE(filesOrder, 2);
        QCOMPARE(renames.size(), 0);
        QCOMPARE(Sys::uiThreadCalls(), quint64(0));
        QTRY_COMPARE(services.changes->threads(), 0);
        delete operation;
    }
};

// Runs after the statics Qt made during main are gone, as a detached worker may.
static void printLateRecord() {
    const auto record = Kio::trashInfo(Location("/late"), {}, ::time(nullptr));
    if (::write(STDOUT_FILENO, record.constData(), size_t(record.size())) != record.size())
        ::_exit(1);
}
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().contains("--late-record")) {
        if (std::atexit(printLateRecord))
            return 1;
        return QDateTime::currentDateTime().toString("yyyy").isEmpty();
    }
    TrashTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_trash.moc"
