// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys.h"
#include "operations/renamenoreplace.h"
#include "operations/rename.h"
#include "io/facts.h"
#include "io/writing.h"
#include <QDir>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/vfs.h>
#include <thread>
#include <unistd.h>

using namespace Fio;

static bool put(const QByteArray &path, const QByteArray &bytes) {
    const int fd = ::open(path.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const auto count = ::write(fd, bytes.constData(), size_t(bytes.size()));
    const auto closed = ::close(fd);
    return count == bytes.size() && closed == 0;
}

static QByteArray get(const QByteArray &path) {
    const int fd = ::open(path.constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return {};
    char buffer[512];
    const auto count = ::read(fd, buffer, sizeof(buffer));
    ::close(fd);
    return count < 0 ? QByteArray() : QByteArray(buffer, count);
}

static bool exists(const QByteArray &path) {
    struct stat facts{};
    return ::lstat(path.constData(), &facts) == 0;
}

static bool same(const QByteArray &path, const struct stat &own) {
    struct stat facts{};
    return ::lstat(path.constData(), &facts) == 0 && facts.st_dev == own.st_dev &&
           facts.st_ino == own.st_ino && (facts.st_mode & S_IFMT) == (own.st_mode & S_IFMT);
}

static QByteArray linkText(const QByteArray &path) {
    char buffer[512];
    const auto count = ::readlink(path.constData(), buffer, sizeof(buffer));
    return count < 0 ? QByteArray() : QByteArray(buffer, count);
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

#ifdef FIO_MOUNT_TESTS
static bool hasSillyName(const QByteArray &folder) {
    return !QDir(QFile::decodeName(folder))
                .entryList({".nfs*"}, QDir::AllEntries | QDir::Hidden | QDir::System)
                .isEmpty();
}
#endif

static QString scenarioName(int scenario) {
    const QStringList names{"native-file",
                            "native-folder",
                            "native-link",
                            "native-folder-link",
                            "native-broken-link",
                            "fallback-file",
                            "fallback-folder",
                            "fallback-link",
                            "fallback-folder-link",
                            "fallback-broken-link",
                            "no-links-file",
                            "no-links-link",
                            "case-file",
                            "case-folder",
                            "case-link",
                            "case-fallback-file",
                            "case-fallback-folder",
                            "case-fallback-link",
                            "case-file-restore",
                            "case-folder-restore",
                            "case-file-stranded",
                            "case-folder-stranded",
                            "case-fallback-file-restore",
                            "case-fallback-folder-restore",
                            "case-fallback-file-stranded",
                            "case-fallback-folder-stranded"};
    return names[scenario];
}

struct RenameFixture {
    QTemporaryDir directory;
    QByteArray root = QFile::encodeName(directory.path());
    QByteArray oldName = "old";
    QByteArray newName = "new";
    bool folder = false;
    bool symbolic = false;
    bool folderLink = false;
    bool broken = false;
    bool fallback = false;
    bool noLinks = false;
    bool caseOnly = false;
    bool emulate = true;
    bool failSecond = false;
    bool failRestore = false;
    bool rival = false;
    struct stat own{};

    explicit RenameFixture(int scenario, const QString &mount = {}, bool emulated = true)
        : directory((mount.isEmpty() ? QDir::tempPath() : mount) + "/rename-XXXXXX"),
          emulate(emulated) {
        if (!directory.isValid())
            qFatal("Rename fixture directory failed");
        folder = scenario == 1 || scenario == 6 || scenario == 13 || scenario == 16 ||
                 scenario == 19 || scenario == 21 || scenario == 23 || scenario == 25;
        symbolic = scenario == 2 || scenario == 3 || scenario == 4 || scenario == 7 ||
                   scenario == 8 || scenario == 9 || scenario == 11 || scenario == 14 ||
                   scenario == 17;
        folderLink = scenario == 3 || scenario == 8;
        broken = scenario == 4 || scenario == 9;
        fallback = (scenario >= 5 && scenario <= 11) || (scenario >= 15 && scenario <= 17) ||
                   scenario >= 22;
        noLinks = scenario == 10 || scenario == 11;
        caseOnly = scenario >= 12;
        failSecond = scenario >= 18;
        failRestore = scenario == 20 || scenario == 21 || scenario == 24 || scenario == 25;
        if (caseOnly) {
            oldName = "case";
            newName = "CASE";
        }
        if (folder) {
            if (::mkdir(oldPath(), 0700) || !put(oldPath() + "/payload", "item bytes"))
                qFatal("Folder fixture failed");
        } else if (symbolic) {
            if (folderLink) {
                if (::mkdir((root + "/target").constData(), 0700) ||
                    !put(root + "/target/payload", "target bytes"))
                    qFatal("Link target fixture failed");
            } else if (!put(root + "/target", "target bytes")) {
                qFatal("Link target fixture failed");
            }
            if (::symlink(broken ? "missing-target" : "target", oldPath()))
                qFatal("Symlink fixture failed");
        } else if (!put(oldPath(), "item bytes")) {
            qFatal("File fixture failed");
        }
        if (::lstat(oldPath(), &own))
            qFatal("Fixture identity failed");
        if (caseOnly && emulate) {
            // Model only the case-insensitive name lookup/listing contract on ext4.
            // The second link is hidden from readdir and removed before the first
            // real leg. FAT later exercises that contract in the filesystem itself.
            if (folder)
                return;
            if (::link(oldPath(), newPath()))
                qFatal("Case alias fixture failed");
        }
    }

    QByteArray oldPath() const { return root + "/" + oldName; }
    QByteArray newPath() const { return root + "/" + newName; }
    bool interfere() {
        // A destination which appears before installation must never be replaced.
        // Once installation/reservation already occupies it, add a protected sibling.
        if (!exists(newPath())) {
            rival = put(newPath(), "foreign bytes");
            return rival;
        }
        return exists(root + "/rival") || put(root + "/rival", "foreign bytes");
    }
    QList<QByteArray> itemNames() const {
        QList<QByteArray> result;
        DIR *dir = ::opendir(root.constData());
        if (!dir)
            return result;
        while (const auto entry = ::readdir(dir)) {
            const QByteArray name(entry->d_name);
            if (name != "." && name != ".." && same(root + "/" + name, own))
                result.append(name);
        }
        ::closedir(dir);
        return result;
    }
};

struct CallRecord {
    Sys::CallKind kind;
    bool after = false;
};
struct RenameRun {
    RenameResult result;
    QList<CallRecord> calls;
    bool fired = false;
    bool mutated = false;
    bool slashNames = true;
};

static bool returnsDescriptor(Sys::CallKind kind) {
    return kind == Sys::CallKind::Open || kind == Sys::CallKind::OpenAt ||
           kind == Sys::CallKind::Duplicate;
}

static int emulateCase(RenameFixture &fixture, const Sys::Call &call, Sys::Phase phase) {
    if (!fixture.caseOnly || !fixture.emulate)
        return 0;
    if (fixture.folder && call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::After &&
        call.path == fixture.newName && call.result == 0 && same(fixture.oldPath(), fixture.own)) {
        const auto facts = static_cast<struct statx *>(call.output);
        struct statx original{};
        if (::statx(AT_FDCWD, fixture.oldPath(), AT_SYMLINK_NOFOLLOW, call.mask, &original))
            qFatal("Case directory alias stat failed");
        *facts = original;
    }
    if (call.kind == Sys::CallKind::ReadDirectory && phase == Sys::Phase::After && call.result) {
        auto entry = reinterpret_cast<dirent *>(call.result);
        if (QByteArray(entry->d_name) == fixture.newName)
            std::strcpy(entry->d_name, ".");
    }
    if (call.kind != Sys::CallKind::RenameNoReplace || phase != Sys::Phase::Before)
        return 0;
    const bool second = call.path.startsWith(".fio-") && call.otherPath == fixture.newName;
    const bool restore = call.path.startsWith(".fio-") && call.otherPath == fixture.oldName;
    if ((second && fixture.failSecond) || (restore && fixture.failRestore))
        return EIO;
    if (call.path == fixture.oldName && call.otherPath.startsWith(".fio-") &&
        exists(fixture.newPath())) {
        if (fixture.folder && linkText(fixture.newPath()) == fixture.oldName) {
            if (::unlink(fixture.newPath()))
                qFatal("Removing emulated directory alias failed");
        } else if (!fixture.folder && same(fixture.newPath(), fixture.own) &&
                   ::unlink(fixture.newPath())) {
            qFatal("Removing emulated case alias failed");
        }
    }
    return 0;
}

static RenameRun runRename(RenameFixture &fixture, int selected = -1,
                           Sys::Phase phase = Sys::Phase::Before, bool mutation = false,
                           Sys::Hook extra = {}, bool allowCaseChange = true) {
    RenameRun run;
    QList<int> unclosed;
    QList<DIR *> unclosedDirectories;
    int current = -1;
    if (fixture.caseOnly && fixture.emulate && fixture.folder &&
        ::symlink(fixture.oldName.constData(), fixture.newPath()))
        qFatal("Emulated folder case alias failed");
    std::thread worker([&] {
        Sys::ScopedHook hook([&](const auto &call, auto at) {
            if (at == Sys::Phase::Before) {
                ++current;
                run.calls.append({call.kind, false});
            } else {
                run.calls[current].after = true;
            }
            if (call.kind == Sys::CallKind::RenameAt)
                run.slashNames &= call.path.endsWith('/') && call.otherPath.endsWith('/');
            if (current == selected && at == phase) {
                run.fired = true;
                if (mutation) {
                    run.mutated = fixture.interfere();
                } else {
                    if (at == Sys::Phase::After && returnsDescriptor(call.kind) && call.result >= 0)
                        ::close(int(call.result));
                    if (at == Sys::Phase::Before && call.kind == Sys::CallKind::Close)
                        unclosed.append(call.fd);
                    if (at == Sys::Phase::After && call.kind == Sys::CallKind::OpenDirectory &&
                        call.result)
                        ::closedir(reinterpret_cast<DIR *>(call.result));
                    if (at == Sys::Phase::Before && call.kind == Sys::CallKind::CloseDirectory)
                        unclosedDirectories.append(static_cast<DIR *>(call.output));
                    return EIO;
                }
            }
            if (extra) {
                const int error = extra(call, at);
                if (error)
                    return error;
            }
            if (const auto error = emulateCase(fixture, call, at))
                return error;
            if (at == Sys::Phase::Before) {
                if (fixture.fallback && call.kind == Sys::CallKind::RenameNoReplace)
                    return EINVAL;
                if (fixture.noLinks && call.kind == Sys::CallKind::LinkAt)
                    return EOPNOTSUPP;
            }
            return 0;
        });
        auto old = Place::open(Location::fromBytes(fixture.oldPath()));
        auto next = namedPlace(old, fixture.newName);
        Descriptor item(
            old.valid() ? Sys::openAt(old.folder.get(), old.name, O_PATH | O_NOFOLLOW | O_CLOEXEC)
                        : -1);
        if (!old.valid() || !next.valid() || item.get() < 0)
            run.result = {Reconciled::Unknown, old.valid() ? errno : old.error};
        else
            run.result = renameNoReplace(item, old, next, allowCaseChange);
    });
    worker.join();
    for (auto directory : unclosedDirectories)
        ::closedir(directory);
    for (int fd : unclosed)
        ::close(fd);
    return run;
}

static void verifyPreserved(const RenameFixture &fixture, const RenameRun &run) {
    const auto names = fixture.itemNames();
    QVERIFY2(!names.isEmpty(), "No name preserves the pinned item");
    for (const auto &name : names) {
        const auto path = fixture.root + "/" + name;
        if (name.startsWith(".fio-"))
            QVERIFY(run.result.extraPlaces.contains(Location::fromBytes(path)));
        if (fixture.symbolic)
            QCOMPARE(linkText(path), fixture.broken ? "missing-target" : "target");
        else
            QCOMPARE(get(path + (fixture.folder ? "/payload" : "")), "item bytes");
    }
    if (fixture.symbolic)
        QCOMPARE(get(fixture.root + (fixture.folderLink ? "/target/payload" : "/target")),
                 "target bytes");
    if (fixture.rival)
        QCOMPARE(get(fixture.newPath()), "foreign bytes");
    if (exists(fixture.root + "/rival"))
        QCOMPARE(get(fixture.root + "/rival"), "foreign bytes");
    const bool atOld = same(fixture.oldPath(), fixture.own) &&
                       (fixture.emulate || names.contains(fixture.oldName));
    const bool atNew = same(fixture.newPath(), fixture.own) &&
                       (fixture.emulate || names.contains(fixture.newName));
    switch (run.result.places) {
    case Reconciled::Old:
        QVERIFY(atOld);
        // Only the no-op, which attempts nothing, may be at old without an error.
        QVERIFY(run.result.error || !run.result.attempted);
        QVERIFY(!atNew || fixture.caseOnly);
        break;
    case Reconciled::New:
        QVERIFY(atNew);
        QVERIFY(!atOld);
        break;
    case Reconciled::Both:
        QVERIFY(same(fixture.oldPath(), fixture.own));
        // The folder-alias hook returns the same identity, not a hard link.
        // On FAT both lookups also succeed with only one spelling listed.
        QVERIFY(same(fixture.newPath(), fixture.own) ||
                (fixture.caseOnly && fixture.folder && fixture.emulate));
        break;
    case Reconciled::Neither:
        QVERIFY(!atOld && !atNew);
        break;
    case Reconciled::Unknown:
        break;
    }
    for (const auto &place : run.result.extraPlaces)
        QCOMPARE(place.parent(), Location::fromBytes(fixture.root));
    QVERIFY(run.slashNames);
}

static int failFolderRename(const Sys::Call &call, Sys::Phase phase) {
    return call.kind == Sys::CallKind::RenameAt && phase == Sys::Phase::Before ? EIO : 0;
}

class RenameTest : public QObject {
    Q_OBJECT
private slots:
    void namespaceTrust_data() {
        QTest::addColumn<quint64>("magic");
        QTest::addColumn<int>("error");
        QTest::addColumn<bool>("trusted");
        const QList<quint64> untrusted{
            0,          FUSE_SUPER_MAGIC, SMB_SUPER_MAGIC, CIFS_SUPER_MAGIC, SMB2_SUPER_MAGIC,
            V9FS_MAGIC, CEPH_SUPER_MAGIC, AFS_SUPER_MAGIC, AFS_FS_MAGIC};
        const QList<int> refusals{0,      EEXIST,       ENOTEMPTY, EACCES,  EPERM,      EROFS,
                                  ENOSPC, EDQUOT,       EINVAL,    ENOSYS,  EOPNOTSUPP, EXDEV,
                                  EMLINK, ENAMETOOLONG, EBUSY,     ENOTDIR, EISDIR};
        auto magics = untrusted;
        magics.append({EXT4_SUPER_MAGIC, NFS_SUPER_MAGIC, MSDOS_SUPER_MAGIC, BTRFS_SUPER_MAGIC});
        auto errors = refusals;
        errors.append({EIO, ETIMEDOUT, EINTR, EAGAIN, ENOENT, ESTALE, ECANCELED, ENOLCK});
        for (auto magic : magics)
            for (int error : errors)
                QTest::newRow(qPrintable(QString::number(magic, 16) + "-" + QString::number(error)))
                    << magic << error << (refusals.contains(error) || !untrusted.contains(magic));
    }
    void namespaceTrust() {
        QFETCH(quint64, magic);
        QFETCH(int, error);
        QFETCH(bool, trusted);
        QCOMPARE(namespaceObservationTrusted(magic ? std::optional(magic) : std::nullopt, error),
                 trusted);
    }

    void reconciliationChecksBothFilesystems_data() {
        QTest::addColumn<bool>("oldFolder");
        QTest::addColumn<bool>("unreadable");
        QTest::addColumn<int>("error");
        QTest::addColumn<qint64>("magic");
        for (bool oldFolder : {false, true})
            for (bool unreadable : {false, true})
                for (int error : {EIO, EACCES})
                    for (qint64 magic :
                         {qint64(FUSE_SUPER_MAGIC), qint64(qint32(CIFS_SUPER_MAGIC))})
                        QTest::newRow(qPrintable(
                            QString::number(oldFolder) + "-" + QString::number(unreadable) + "-" +
                            QString::number(error) + "-" + QString::number(magic)))
                            << oldFolder << unreadable << error << magic;
    }
    void reconciliationChecksBothFilesystems() {
        QFETCH(bool, oldFolder);
        QFETCH(bool, unreadable);
        QFETCH(int, error);
        QFETCH(qint64, magic);
        RenameFixture fixture(0);
        Reconciled result = Reconciled::Neither;
        int checked = 0;
        std::thread worker([&] {
            auto old = Place::open(Location::fromBytes(fixture.oldPath()));
            auto next = namedPlace(old, fixture.newName);
            const auto own = identity(old);
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind != Sys::CallKind::Filesystem || phase != Sys::Phase::After)
                    return 0;
                ++checked;
                const bool selected = call.fd == (oldFolder ? old.folder.get() : next.folder.get());
                if (selected && unreadable)
                    return EIO;
                static_cast<struct statfs *>(call.output)->f_type =
                    selected ? magic : EXT4_SUPER_MAGIC;
                return 0;
            });
            result = reconcile(old, next, *own, error);
        });
        worker.join();
        QCOMPARE(result, error == EACCES ? Reconciled::Old : Reconciled::Unknown);
        QCOMPARE(checked, error == EACCES ? 0 : oldFolder ? 1 : 2);
        QCOMPARE(get(fixture.oldPath()), "item bytes");
    }

    void uncertainCaseLegReportsTemporaryCandidate() {
        RenameFixture fixture(12);
        bool moved = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (phase == Sys::Phase::After && call.kind == Sys::CallKind::Filesystem)
                    static_cast<struct statfs *>(call.output)->f_type = FUSE_SUPER_MAGIC;
                if (phase == Sys::Phase::After && call.kind == Sys::CallKind::RenameNoReplace &&
                    call.otherPath.startsWith(".fio-") && call.result == 0) {
                    moved = true;
                    return EIO;
                }
                return 0;
            });
        QVERIFY(moved);
        QCOMPARE(run.result.places, Reconciled::Unknown);
        QCOMPARE(run.result.extraPlaces.size(), 1);
        const auto temporary = run.result.extraPlaces.first();
        QVERIFY(temporary.bytes().mid(temporary.bytes().lastIndexOf('/') + 1).startsWith(".fio-"));
        QCOMPARE(get(temporary.bytes()), "item bytes");
        verifyPreserved(fixture, run);
    }

    void operationDetectsSourceSwapAtCall_data() {
        QTest::addColumn<bool>("folder");
        QTest::addColumn<bool>("lookupFails");
        for (bool folder : {false, true})
            for (bool lookupFails : {false, true})
                QTest::newRow((QByteArray(folder ? "folder-" : "native-") +
                               (lookupFails ? "lookup-fails" : "changed"))
                                  .constData())
                    << folder << lookupFails;
    }
    void operationDetectsSourceSwapAtCall() {
        QFETCH(bool, folder);
        QFETCH(bool, lookupFails);
        RenameFixture fixture(folder ? 6 : 0);
        ChangeResult result;
        bool swapped = false, moved = false, looked = false;
        std::thread worker([&] {
            const auto original =
                statItem(Location::fromBytes(fixture.oldPath()), {}).value("entry").value<Entry>();
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase == Sys::Phase::Before) {
                    if (folder && call.kind == Sys::CallKind::RenameNoReplace)
                        return EINVAL;
                    if (call.kind ==
                        (folder ? Sys::CallKind::RenameAt : Sys::CallKind::RenameNoReplace)) {
                        swapped =
                            ::rename(fixture.oldPath(), (fixture.root + "/saved").constData()) == 0;
                        if (folder)
                            swapped &= ::mkdir(fixture.oldPath(), 0700) == 0 &&
                                       put(fixture.oldPath() + "/payload", "foreign bytes");
                        else
                            swapped &= put(fixture.oldPath(), "foreign bytes");
                    }
                    if (moved && call.kind == Sys::CallKind::StatAt &&
                        call.path == fixture.newName) {
                        looked = true;
                        if (lookupFails)
                            return EIO;
                    }
                } else if (call.kind ==
                           (folder ? Sys::CallKind::RenameAt : Sys::CallKind::RenameNoReplace))
                    moved = call.result == 0;
                return 0;
            });
            auto task = std::make_shared<Task>(Task::Kind::Change);
            task->begin();
            result = renameEntry(original, Location::fromBytes(fixture.newPath()), task);
        });
        worker.join();
        QVERIFY(swapped && moved);
        QVERIFY(looked);
        QCOMPARE(get(fixture.newPath() + (folder ? "/payload" : "")), "foreign bytes");
        QCOMPARE(get(fixture.root + "/saved" + (folder ? "/payload" : "")), "item bytes");
        QVERIFY(!exists(fixture.oldPath()));
        const auto item = result.result.value("items").toList().first().toMap();
        QCOMPARE(result.result.value("status").toString(), lookupFails ? "done" : "failed");
        QCOMPARE(item.value("status").toString(), lookupFails ? "done" : "unknown");
        QCOMPARE(item.value("code").toString(), lookupFails ? "" : "changed");
        QCOMPARE(result.touched.first().names, (QSet<QByteArray>{"old", "new"}));
        QCOMPARE(result.touched.first().renames.size(), lookupFails ? 1 : 0);
        if (!lookupFails) {
            QVERIFY(!result.result.value("entry").value<Entry>().data());
            QCOMPARE(item.value("places").toList(),
                     (QVariantList{QVariant::fromValue(Location::fromBytes(fixture.newPath())),
                                   QVariant::fromValue(Location::fromBytes(fixture.oldPath()))}));
        }
    }

    void lostNewLinkIsNotARename_data() {
        QTest::addColumn<bool>("replaced");
        QTest::addColumn<bool>("afterUnlink");
        for (bool replaced : {false, true})
            for (bool afterUnlink : {false, true})
                QTest::newRow((QByteArray(replaced ? "replaced-" : "deleted-") +
                               (afterUnlink ? "and-moved-back" : "after-link"))
                                  .constData())
                    << replaced << afterUnlink;
    }
    void lostNewLinkIsNotARename() {
        QFETCH(bool, replaced);
        QFETCH(bool, afterUnlink);
        RenameFixture fixture(5);
        ChangeResult result;
        bool fired = false;
        std::thread worker([&] {
            const auto entry =
                statItem(Location::fromBytes(fixture.oldPath()), {}).value("entry").value<Entry>();
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::RenameNoReplace)
                    return EINVAL;
                if (phase == Sys::Phase::After && call.result == 0 &&
                    call.kind == (afterUnlink ? Sys::CallKind::UnlinkAt : Sys::CallKind::LinkAt)) {
                    fired = afterUnlink ? ::rename(fixture.newPath(), fixture.oldPath()) == 0
                                        : ::unlink(fixture.newPath()) == 0;
                    if (replaced)
                        fired &= put(fixture.newPath(), "foreign bytes");
                }
                return 0;
            });
            auto task = std::make_shared<Task>(Task::Kind::Change);
            task->begin();
            result = renameEntry(entry, Location::fromBytes(fixture.newPath()), task);
        });
        worker.join();
        QVERIFY(fired);
        const auto item = result.result.value("items").toList().first().toMap();
        QCOMPARE(result.result.value("status").toString(), "failed");
        QCOMPARE(item.value("status").toString(), "untouched");
        QCOMPARE(item.value("code").toString(), "changed");
        QCOMPARE(item.value("places").toList(),
                 QVariantList{QVariant::fromValue(Location::fromBytes(fixture.oldPath()))});
        QVERIFY(!result.result.value("entry").value<Entry>().data());
        QVERIFY(result.touched.first().renames.isEmpty());
        QCOMPARE(get(fixture.oldPath()), "item bytes");
        QCOMPARE(get(fixture.newPath()), replaced ? QByteArray("foreign bytes") : QByteArray());
    }

    void lostCaseLinkIsNotARename_data() {
        QTest::addColumn<bool>("second");
        QTest::newRow("first-leg") << false;
        QTest::newRow("second-leg") << true;
    }
    void lostCaseLinkIsNotARename() {
        QFETCH(bool, second);
        RenameFixture fixture(15);
        bool fired = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (!fired && phase == Sys::Phase::After && call.kind == Sys::CallKind::LinkAt &&
                    call.result == 0 && call.otherPath.startsWith(".fio-") != second)
                    fired = ::unlink((fixture.root + "/" + call.otherPath).constData()) == 0;
                return 0;
            });
        QVERIFY(fired);
        QCOMPARE(run.result.places, Reconciled::Old);
        QCOMPARE(run.result.error, ESTALE);
        QVERIFY(run.result.extraPlaces.isEmpty());
        verifyPreserved(fixture, run);
    }

    void removedNameIsNotHeldOpen() {
        RenameFixture fixture(5);
        ChangeResult result;
        int unlinks = 0, held = 0;
        std::thread worker([&] {
            const auto entry =
                statItem(Location::fromBytes(fixture.oldPath()), {}).value("entry").value<Entry>();
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::RenameNoReplace)
                    return EINVAL;
                if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt) {
                    ++unlinks;
                    held += heldByName(fixture.oldPath());
                }
                return 0;
            });
            auto task = std::make_shared<Task>(Task::Kind::Change);
            task->begin();
            result = renameEntry(entry, Location::fromBytes(fixture.newPath()), task);
        });
        worker.join();
        QCOMPARE(unlinks, 1);
        QCOMPARE(held, 0);
        QCOMPARE(result.result.value("status").toString(), "done");
        QCOMPARE(get(fixture.newPath()), "item bytes");
    }

    void unprovenNewLinkKeepsOldName_data() {
        QTest::addColumn<bool>("foreign");
        QTest::newRow("cannot-open") << false;
        QTest::newRow("foreign") << true;
    }
    void unprovenNewLinkKeepsOldName() {
        QFETCH(bool, foreign);
        RenameFixture fixture(5);
        bool fired = false, removed = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                removed |= call.kind == Sys::CallKind::UnlinkAt;
                if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::OpenAt &&
                    call.path == fixture.newName) {
                    fired = !foreign || (::unlink(fixture.newPath()) == 0 &&
                                         put(fixture.newPath(), "foreign bytes"));
                    return foreign ? 0 : EACCES;
                }
                return 0;
            });
        fixture.rival = foreign;
        QVERIFY(fired);
        QVERIFY(!removed);
        QVERIFY(run.result.linked);
        QCOMPARE(run.result.places, foreign ? Reconciled::Old : Reconciled::Both);
        QCOMPARE(run.result.error, foreign ? ESTALE : EACCES);
        verifyPreserved(fixture, run);
    }

    void dotNamesNameNoItem() {
        QVERIFY(namesItself(Location("/a/.b")));
        QVERIFY(namesItself(Location("/a/...")));
        for (const auto &path : {"/", "/..", "/a/.", "/a/.."})
            QVERIFY(!namesItself(Location(path)));
        QVERIFY(!namesItself({}));
    }

    void openedSourceSwapIsRejectedBeforeNativeCall() {
        RenameFixture fixture(0);
        bool swapped = false, called = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::OpenAt && call.path == fixture.oldName &&
                    phase == Sys::Phase::After)
                    swapped =
                        ::rename(fixture.oldPath(), (fixture.root + "/saved").constData()) == 0 &&
                        put(fixture.oldPath(), "foreign bytes");
                called |= call.kind == Sys::CallKind::RenameNoReplace;
                return 0;
            });
        QVERIFY(swapped);
        QVERIFY(!called);
        QCOMPARE(run.result.error, ESTALE);
        QVERIFY(!run.result.attempted);
        QCOMPARE(get(fixture.oldPath()), "foreign bytes");
        QCOMPARE(get(fixture.root + "/saved"), "item bytes");
        QVERIFY(!exists(fixture.newPath()));
    }

#ifdef FIO_MOUNT_TESTS
    void cachedFuseFailedChangesStayUnknown_data() {
        QTest::addColumn<bool>("writing");
        QTest::newRow("rename-folder") << false;
        QTest::newRow("replace-file") << true;
    }
    void cachedFuseFailedChangesStayUnknown() {
        QFETCH(bool, writing);
        const auto mount = qEnvironmentVariable("FIO_TEST_FUSE_ROOT");
        QTemporaryDir directory(mount + "/cached-XXXXXX");
        QVERIFY(directory.isValid());
        const auto root = QFile::encodeName(directory.path());
        const auto backing = QFile::encodeName(QFileInfo(mount).dir().filePath("backing")) + "/" +
                             QFile::encodeName(QFileInfo(directory.path()).fileName());
        const auto old = root + "/old", next = writing ? old : root + "/new";
        if (writing)
            QVERIFY(put(old, "old bytes"));
        else {
            QCOMPARE(::mkdir(old, 0700), 0);
            QVERIFY(put(old + "/payload", "old bytes"));
        }
        QVERIFY(put(backing + "/.rename-eio", ""));
        // Prime the positive and negative kernel name caches before the failed call.
        QVERIFY(exists(old));
        if (!writing)
            QVERIFY(!exists(next));
        QVariantMap result;
        QList<FolderChange> touched;
        std::thread worker([&] {
            auto task = std::make_shared<Task>(Task::Kind::Change);
            task->begin();
            if (writing) {
                const auto request = writeRequest(QVariant::fromValue(Location::fromBytes(old)),
                                                  QString("new bytes"), {});
                result = writeAtomic(request, task, {}, &touched);
            } else {
                const auto entry =
                    statItem(Location::fromBytes(old), {}).value("entry").value<Entry>();
                auto change = renameEntry(entry, Location::fromBytes(next), task);
                result = change.result;
                touched = change.touched;
            }
        });
        worker.join();
        QCOMPARE(result.value("status").toString(), "failed");
        QVERIFY(!result.value("entry").value<Entry>().data());
        if (writing) {
            QCOMPARE(result.value("code").toString(), "unknown");
            const auto places = result.value("places").toList();
            QCOMPARE(places.size(), 1);
            QVERIFY(places.first().value<Location>().bytes().contains("/.fio-"));
            QCOMPARE(get(backing + "/old"), "new bytes");
        } else {
            const auto item = result.value("items").toList().first().toMap();
            QCOMPARE(item.value("status").toString(), "unknown");
            QCOMPARE(item.value("places").toList(),
                     (QVariantList{QVariant::fromValue(Location::fromBytes(old)),
                                   QVariant::fromValue(Location::fromBytes(next))}));
            QVERIFY(touched.first().renames.isEmpty());
            QCOMPARE(get(backing + "/new/payload"), "old bytes");
            QVERIFY(!exists(backing + "/old"));
        }
    }

    void realFatStrandedTemporary_data() {
        QTest::addColumn<int>("scenario");
        for (int scenario : {20, 21})
            QTest::newRow(qPrintable(scenarioName(scenario))) << scenario;
    }
    void realFatStrandedTemporary() {
        QFETCH(int, scenario);
        RenameFixture fixture(scenario, qEnvironmentVariable("FIO_TEST_FAT_ROOT"), false);
        ChangeResult result;
        int refused = 0;
        std::thread worker([&] {
            const auto entry =
                statItem(Location::fromBytes(fixture.oldPath()), {}).value("entry").value<Entry>();
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::RenameNoReplace &&
                    call.path.startsWith(".fio-")) {
                    ++refused;
                    return EIO;
                }
                return 0;
            });
            auto task = std::make_shared<Task>(Task::Kind::Change);
            task->begin();
            result = renameEntry(entry, Location::fromBytes(fixture.newPath()), task);
        });
        worker.join();
        QCOMPARE(refused, 2);
        const auto item = result.result.value("items").toList().first().toMap();
        QCOMPARE(result.result.value("status").toString(), "partial");
        QCOMPARE(item.value("status").toString(), "partial");
        const auto place = item.value("places").toList().first().value<Location>();
        QVERIFY(place.bytes().mid(place.bytes().lastIndexOf('/') + 1).startsWith(".fio-"));
        QCOMPARE(get(place.bytes() + (fixture.folder ? "/payload" : "")), "item bytes");
        QVERIFY(!exists(fixture.oldPath()));
        QVERIFY(!exists(fixture.newPath()));
        QVERIFY(!result.result.value("entry").value<Entry>().data());
        QVERIFY(result.touched.first().renames.isEmpty());
    }

    void realFilesystems_data() {
        QTest::addColumn<QString>("mount");
        QTest::addColumn<int>("scenario");
        QTest::addColumn<int>("target");
        const QStringList keys{"FIO_TEST_FAT_ROOT", "FIO_TEST_NFS_ROOT", "FIO_TEST_FUSE_ROOT"};
        for (const auto &key : keys) {
            const auto mount = QString::fromUtf8(qgetenv(key.toLatin1()));
            if (mount.isEmpty())
                qFatal("Real rename mount is required");
            QList<int> scenarios{0, 1, 5, 6};
            if (!key.contains("FAT"))
                scenarios.append({2, 7});
            for (int scenario : scenarios)
                for (int target = 0; target < 4; ++target)
                    QTest::newRow(qPrintable(key + "-" + scenarioName(scenario) + "-" +
                                             QString::number(target)))
                        << mount << scenario << target;
            if (key.contains("FAT"))
                for (int scenario : {12, 13, 16})
                    QTest::newRow(qPrintable(key + "-" + scenarioName(scenario)))
                        << mount << scenario << 0;
        }
    }

    void realFilesystems() {
        QFETCH(QString, mount);
        QFETCH(int, scenario);
        QFETCH(int, target);
        auto prepare = [target](RenameFixture &fixture) {
            if (target == 1) {
                QVERIFY(put(fixture.newPath(), "foreign bytes"));
                fixture.rival = true;
            } else if (target >= 2) {
                QCOMPARE(::mkdir(fixture.newPath(), 0700), 0);
                if (target == 3)
                    QVERIFY(put(fixture.newPath() + "/foreign", "foreign bytes"));
            }
        };
        auto verify = [target](const RenameFixture &fixture, const RenameRun &run) {
            verifyPreserved(fixture, run);
            if (target >= 2) {
                struct stat facts{};
                QCOMPARE(::lstat(fixture.newPath(), &facts), 0);
                QVERIFY(S_ISDIR(facts.st_mode));
                if (target == 3)
                    QCOMPARE(get(fixture.newPath() + "/foreign"), "foreign bytes");
            }
        };
        RenameFixture baseline(scenario, mount, false);
        prepare(baseline);
        const auto normal = runRename(baseline);
        verify(baseline, normal);
        if (target)
            QCOMPARE(normal.result.error, EEXIST);
        else if (mount.contains("nolinks") && !baseline.folder) {
            QCOMPARE(normal.result.places, Reconciled::Old);
            QCOMPARE(normal.result.error, EOPNOTSUPP);
        } else if (mount.contains("fat") && baseline.fallback && !baseline.folder) {
            QCOMPARE(normal.result.places, Reconciled::Old);
            QCOMPARE(normal.result.error, EOPNOTSUPP);
        } else {
            QCOMPARE(normal.result.places, Reconciled::New);
            QCOMPARE(normal.result.error, 0);
        }
        // Every real baseline call is repeated with errors and interference at
        // both boundaries, not replaced by an emulation of the filesystem.
        for (int selected = 0; selected < normal.calls.size(); ++selected)
            for (bool after : {false, true}) {
                if (after && !normal.calls[selected].after)
                    continue;
                for (bool mutation : {false, true}) {
                    RenameFixture fixture(scenario, mount, false);
                    prepare(fixture);
                    const auto run =
                        runRename(fixture, selected, after ? Sys::Phase::After : Sys::Phase::Before,
                                  mutation);
                    QVERIFY(run.fired);
                    verify(fixture, run);
                }
            }
    }

    void nfsRenamedEntryStaysCurrent() {
        RenameFixture fixture(0, qEnvironmentVariable("FIO_TEST_NFS_ROOT"), false);
        const auto server = qgetenv("FIO_TEST_NFS_EXPORT") + "/" +
                            QFile::encodeName(QFileInfo(fixture.directory.path()).fileName());
        ChangeResult result;
        std::thread worker([&] {
            const auto entry =
                statItem(Location::fromBytes(fixture.oldPath()), {}).value("entry").value<Entry>();
            auto task = std::make_shared<Task>(Task::Kind::Change);
            task->begin();
            result = renameEntry(entry, Location::fromBytes(fixture.newPath()), task);
        });
        worker.join();
        QCOMPARE(result.result.value("status").toString(), "done");
        QVERIFY(!hasSillyName(server));
        const auto renamed = result.result.value("entry").value<Entry>();
        QVERIFY(renamed.data());
        Entry fresh;
        std::thread reader([&] {
            fresh =
                statItem(Location::fromBytes(fixture.newPath()), {}).value("entry").value<Entry>();
        });
        reader.join();
        QVERIFY(fresh.data());
        QVERIFY(unchanged(*renamed.data()->own, *fresh.data()->own));
        struct stat facts{};
        QCOMPARE(::lstat((server + "/new").constData(), &facts), 0);
        QCOMPARE(facts.st_nlink, nlink_t(1));
    }

    void realFilesystemCapabilitiesAndServerSideChange() {
        const auto fat = QString::fromUtf8(qgetenv("FIO_TEST_FAT_ROOT"));
        QTemporaryDir fatDirectory(fat + "/capability-XXXXXX");
        QVERIFY(fatDirectory.isValid());
        const auto fatRoot = QFile::encodeName(fatDirectory.path());
        QVERIFY(put(fatRoot + "/file", "kept"));
        QCOMPARE(::symlink("file", (fatRoot + "/link").constData()), -1);
        QVERIFY(errno == EPERM || errno == EOPNOTSUPP);
        QCOMPARE(::link((fatRoot + "/file").constData(), (fatRoot + "/hard").constData()), -1);
        QVERIFY(errno == EPERM || errno == EOPNOTSUPP);
        QCOMPARE(get(fatRoot + "/file"), "kept");
        for (const char *key : {"FIO_TEST_NFS_ROOT"}) {
            const auto mount = QString::fromUtf8(qgetenv(key));
            RenameFixture fixture(0, mount, false);
            fixture.newName = "OLD";
            QCOMPARE(::link(fixture.oldPath(), fixture.newPath()), 0);
            const auto run = runRename(fixture);
            QCOMPARE(run.result.error, EEXIST);
            QCOMPARE(run.result.places, Reconciled::Both);
            QVERIFY(!run.result.linked);
            verifyPreserved(fixture, run);
        }
        const auto mount = QString::fromUtf8(qgetenv("FIO_TEST_NFS_ROOT"));
        const auto exported = qgetenv("FIO_TEST_NFS_EXPORT");
        RenameFixture fixture(0, mount, false);
        QVERIFY(exists(fixture.oldPath())); // Populate the client name cache.
        const auto server =
            exported + "/" + QFile::encodeName(QFileInfo(fixture.directory.path()).fileName());
        bool swapped = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (!swapped && call.kind == Sys::CallKind::OpenAt &&
                    call.path == fixture.oldName && phase == Sys::Phase::After) {
                    swapped = ::rename((server + "/old").constData(),
                                       (server + "/saved").constData()) == 0 &&
                              put(server + "/old", "foreign bytes") &&
                              put(server + "/new", "destination bytes");
                }
                return 0;
            });
        QVERIFY(swapped);
        QCOMPARE(get(server + "/saved"), "item bytes");
        QCOMPARE(get(server + "/old"), "foreign bytes");
        QCOMPARE(get(server + "/new"), "destination bytes");
        QVERIFY(run.result.error != 0);
        QVERIFY(run.result.places != Reconciled::New);
    }
#endif

    void resultMapping_data() {
        QTest::addColumn<int>("state");
        QTest::addColumn<int>("error");
        QTest::addColumn<bool>("attempted");
        QTest::addColumn<bool>("linked");
        QTest::addColumn<bool>("extra");
        QTest::addColumn<bool>("temporary");
        QTest::addColumn<QString>("status");
        QTest::addColumn<QString>("first");
        QTest::newRow("1-new") << int(Reconciled::New) << EIO << true << false << false << false
                               << "done" << "new";
        QTest::newRow("2-new-leftover")
            << int(Reconciled::New) << EIO << true << false << true << false << "partial" << "new";
        QTest::newRow("3-both-preexisting") << int(Reconciled::Both) << EEXIST << true << false
                                            << false << false << "untouched" << "old";
        QTest::newRow("4-both-linked")
            << int(Reconciled::Both) << EIO << true << true << false << false << "partial" << "new";
        QTest::newRow("5-same-name")
            << int(Reconciled::Old) << 0 << false << false << false << false << "done" << "old";
        QTest::newRow("6-old") << int(Reconciled::Old) << EACCES << true << false << false << false
                               << "untouched" << "old";
        QTest::newRow("7-old-leftover")
            << int(Reconciled::Old) << EIO << true << false << true << false << "partial" << "old";
        QTest::newRow("8-not-attempted") << int(Reconciled::Unknown) << ESTALE << false << false
                                         << false << false << "untouched" << "old";
        QTest::newRow("9-stranded") << int(Reconciled::Neither) << EIO << true << false << true
                                    << true << "partial" << ".fio-temp";
        QTest::newRow("10-unknown") << int(Reconciled::Unknown) << EIO << true << false << true
                                    << false << "unknown" << "old";
    }
    void resultMapping() {
        QFETCH(int, state);
        QFETCH(int, error);
        QFETCH(bool, attempted);
        QFETCH(bool, linked);
        QFETCH(bool, extra);
        QFETCH(bool, temporary);
        QFETCH(QString, status);
        QFETCH(QString, first);
        const Location parent("/fixture"), old = parent.child("old"), next = parent.child("new"),
                                           temp = parent.child(".fio-temp");
        RenameResult core{Reconciled(state), error, attempted,
                          extra ? QList<Location>{temp} : QList<Location>{}, linked};
        const auto result = renameItemResult(core, old, next, temporary ? temp : Location());
        QCOMPARE(result.value("status").toString(), status);
        QCOMPARE(result.value("location").value<Location>(), old);
        const auto places = result.value("places").toList();
        QCOMPARE(places.first().value<Location>(), parent.child(first));
        QCOMPARE(result.value("code").toString().isEmpty(), status == "done");
        if (state == int(Reconciled::Both)) {
            QCOMPARE(places.size(), 2);
            QCOMPARE(places[1].value<Location>(), linked ? old : next);
        }
        if (extra)
            QVERIFY(places.contains(QVariant::fromValue(temp)));
        if (status == "unknown")
            QCOMPARE(places[1].value<Location>(), next);
    }

    void operationEntryUsesPinnedFactsOrOldFacts() {
        for (bool fail : {false, true}) {
            RenameFixture fixture(0);
            Entry original, renamed;
            ChangeResult result;
            std::thread worker([&] {
                original = statItem(Location::fromBytes(fixture.oldPath()), {})
                               .value("entry")
                               .value<Entry>();
                bool moved = false;
                Sys::ScopedHook hook([&](const auto &call, auto phase) {
                    if (call.kind == Sys::CallKind::RenameNoReplace && phase == Sys::Phase::After)
                        moved = true;
                    return moved && fail && call.kind == Sys::CallKind::StatAt &&
                                   call.path.isEmpty() && phase == Sys::Phase::Before
                               ? EIO
                               : 0;
                });
                auto task = std::make_shared<Task>(Task::Kind::Change);
                task->begin();
                result = renameEntry(original, Location::fromBytes(fixture.newPath()), task);
                renamed = result.result.value("entry").value<Entry>();
            });
            worker.join();
            QCOMPARE(result.result.value("status").toString(), "done");
            QCOMPARE(renamed.location(), Location::fromBytes(fixture.newPath()));
            QVERIFY(renamed.data()->own);
            QVERIFY(sameFile(*renamed.data()->own, *original.data()->own));
            if (fail)
                QCOMPARE(*renamed.data()->own, *original.data()->own);
            QCOMPARE(result.touched.first().renames.size(), 1);
            QCOMPARE(result.touched.first().names, (QSet<QByteArray>{"old", "new"}));
            QCOMPARE(get(fixture.newPath()), "item bytes");
        }
    }

    void operationRejectsInvalidAndChangedEntriesAndKeepsNoOp() {
        RenameFixture fixture(0);
        Entry original;
        std::thread reader([&] {
            original =
                statItem(Location::fromBytes(fixture.oldPath()), {}).value("entry").value<Entry>();
        });
        reader.join();
        ChangeResult unchanged, replaced;
        QList<ChangeResult> invalid;
        bool mutated = false;
        std::thread worker([&] {
            auto task = std::make_shared<Task>(Task::Kind::Change);
            task->begin();
            Sys::ScopedHook hook([&](const auto &call, auto) {
                mutated |= call.kind == Sys::CallKind::RenameNoReplace ||
                           call.kind == Sys::CallKind::LinkAt ||
                           call.kind == Sys::CallKind::UnlinkAt;
                return 0;
            });
            invalid.append(renameEntry({}, Location::fromBytes(fixture.newPath()), task));
            invalid.append(renameEntry(original, {}, task));
            // "." and ".." name a folder which the path's text does not.
            for (const QByteArray name : {"/.", "/.."}) {
                auto dotted = *original.data();
                dotted.location = Location::fromBytes(fixture.root + name);
                const auto next = appendName(dotted.location.parent(), "new");
                invalid.append(renameEntry(Entry::fromData(dotted), next, task));
            }
            invalid.append(renameEntry(
                original, original.location().parent().child("other").child("new"), task));
            unchanged = renameEntry(original, original.location(), task);
            if (::rename(fixture.oldPath(), (fixture.root + "/saved").constData()) ||
                !put(fixture.oldPath(), "foreign bytes"))
                qFatal("Changed-entry fixture failed");
            replaced = renameEntry(original, Location::fromBytes(fixture.newPath()), task);
        });
        worker.join();
        QVERIFY(!mutated);
        for (const auto &change : invalid) {
            QCOMPARE(change.result.value("status").toString(), "failed");
            QCOMPARE(change.result.value("code").toString(), "invalid");
        }
        QCOMPARE(unchanged.result.value("status").toString(), "done");
        QCOMPARE(unchanged.result.value("entry").value<Entry>().location(), original.location());
        QCOMPARE(replaced.result.value("status").toString(), "failed");
        QCOMPARE(replaced.result.value("code").toString(), "changed");
        QCOMPARE(replaced.result.value("items").toList().first().toMap().value("status").toString(),
                 "untouched");
        QCOMPARE(get(fixture.oldPath()), "foreign bytes");
        QCOMPARE(get(fixture.root + "/saved"), "item bytes");
        QVERIFY(!exists(fixture.newPath()));
    }

    void nameAbsentErrors_data() {
        QTest::addColumn<int>("error");
        QTest::addColumn<bool>("absent");
        for (int error : {ENOENT, ENAMETOOLONG})
            QTest::newRow(std::strerror(error)) << error << true;
        for (int error : {0, ENOTDIR, EACCES, EPERM, ELOOP, EIO, ESTALE, EINVAL, ETIMEDOUT})
            QTest::newRow(std::strerror(error)) << error << false;
    }
    void nameAbsentErrors() {
        QFETCH(int, error);
        QFETCH(bool, absent);
        QCOMPARE(nameAbsent(error), absent);
    }

    void tooLongNameLeavesItemUntouched_data() {
        QTest::addColumn<int>("scenario");
        QTest::addColumn<int>("size");
        for (int scenario : {0, 1, 5, 6})
            for (int size : {255, 256})
                QTest::addRow("%s-%d", qPrintable(scenarioName(scenario)), size)
                    << scenario << size;
    }
    void tooLongNameLeavesItemUntouched() {
        QFETCH(int, scenario);
        QFETCH(int, size);
        RenameFixture fixture(scenario);
        fixture.newName = QByteArray(size, 'n');
        int fallbacks = 0;
        ChangeResult change;
        std::thread worker([&] {
            const auto entry =
                statItem(Location::fromBytes(fixture.oldPath()), {}).value("entry").value<Entry>();
            auto task = std::make_shared<Task>(Task::Kind::Change);
            task->begin();
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase != Sys::Phase::Before)
                    return 0;
                fallbacks += call.kind == (fixture.folder ? Sys::CallKind::MakeDirectoryAt
                                                          : Sys::CallKind::LinkAt);
                return fixture.fallback && call.kind == Sys::CallKind::RenameNoReplace ? EINVAL : 0;
            });
            change = renameEntry(entry, Location::fromBytes(fixture.newPath()), task);
        });
        worker.join();
        const bool fits = size == 255;
        const auto item = change.result.value("items").toList().value(0).toMap();
        QCOMPARE(fallbacks, fixture.fallback ? 1 : 0);
        QCOMPARE(change.result.value("status").toString(), fits ? "done" : "failed");
        QCOMPARE(change.result.value("code").toString(), fits ? "" : "name-too-long");
        QCOMPARE(item.value("status").toString(), fits ? "done" : "untouched");
        QCOMPARE(item.value("code").toString(), fits ? "" : "name-too-long");
        const auto kept = fits ? fixture.newPath() : fixture.oldPath();
        QCOMPARE(item.value("places").toList(),
                 QVariantList{QVariant::fromValue(Location::fromBytes(kept))});
        QVERIFY(same(kept, fixture.own));
        QCOMPARE(get(fixture.folder ? kept + "/payload" : kept), "item bytes");
        QCOMPARE(
            QDir(fixture.directory.path())
                .entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)
                .size(),
            1);
    }

    void operationReportsBothLinksOrStrandedTemporary_data() {
        QTest::addColumn<bool>("temporary");
        QTest::newRow("both-links") << false;
        QTest::newRow("temporary") << true;
    }
    void operationReportsBothLinksOrStrandedTemporary() {
        QFETCH(bool, temporary);
        RenameFixture fixture(temporary ? 20 : 5);
        ChangeResult result;
        std::thread worker([&] {
            const auto entry =
                statItem(Location::fromBytes(fixture.oldPath()), {}).value("entry").value<Entry>();
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (temporary)
                    return emulateCase(fixture, call, phase);
                if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::RenameNoReplace)
                    return EINVAL;
                return phase == Sys::Phase::Before && call.kind == Sys::CallKind::UnlinkAt ? EIO
                                                                                           : 0;
            });
            auto task = std::make_shared<Task>(Task::Kind::Change);
            task->begin();
            result = renameEntry(entry, Location::fromBytes(fixture.newPath()), task);
        });
        worker.join();
        QCOMPARE(result.result.value("status").toString(), "partial");
        const auto item = result.result.value("items").toList().first().toMap();
        QCOMPARE(item.value("status").toString(), "partial");
        const auto places = item.value("places").toList();
        const auto first = places.first().value<Location>();
        QCOMPARE(get(first.bytes()), "item bytes");
        if (temporary) {
            QVERIFY(first.name().startsWith(".fio-"));
            QVERIFY(result.touched.first().names.contains(
                first.bytes().mid(first.bytes().lastIndexOf('/') + 1)));
            QVERIFY(!exists(fixture.oldPath()) && !exists(fixture.newPath()));
        } else {
            QCOMPARE(first, Location::fromBytes(fixture.newPath()));
            QCOMPARE(places[1].value<Location>(), Location::fromBytes(fixture.oldPath()));
            QCOMPARE(result.result.value("entry").value<Entry>().location(), first);
            QCOMPARE(result.touched.first().renames.size(), 1);
            QCOMPARE(get(fixture.oldPath()), "item bytes");
        }
    }

    void initTestCase() {
        struct statfs facts{};
        QCOMPARE(::statfs(qgetenv("TMPDIR").constData(), &facts), 0);
        QCOMPARE(facts.f_type, long(EXT4_SUPER_MAGIC));
    }

    void faultMatrix_data() {
        QTest::addColumn<int>("scenario");
        QTest::addColumn<int>("selected");
        QTest::addColumn<bool>("after");
        QTest::addColumn<bool>("mutation");
        for (int scenario = 0; scenario < 26; ++scenario) {
            RenameFixture fixture(scenario);
            const auto normal = runRename(fixture);
            if (normal.calls.isEmpty())
                qFatal("Rename baseline made no calls");
            for (int index = 0; index < normal.calls.size(); ++index)
                for (bool after : {false, true}) {
                    if (after && !normal.calls[index].after)
                        continue;
                    for (bool mutation : {false, true}) {
                        const auto name = scenarioName(scenario) + "-" + QString::number(index) +
                                          (after ? "-after" : "-before") +
                                          (mutation ? "-rival" : "-error");
                        QTest::newRow(qPrintable(name)) << scenario << index << after << mutation;
                    }
                }
        }
    }

    void faultMatrix() {
        QFETCH(int, scenario);
        QFETCH(int, selected);
        QFETCH(bool, after);
        QFETCH(bool, mutation);
        RenameFixture fixture(scenario);
        Sys::resetUiThreadCalls();
        const auto run =
            runRename(fixture, selected, after ? Sys::Phase::After : Sys::Phase::Before, mutation);
        QVERIFY(run.fired);
        if (mutation)
            QVERIFY(run.mutated);
        verifyPreserved(fixture, run);
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }

    void fiveCases_data() {
        QTest::addColumn<int>("scenario");
        for (int scenario = 0; scenario < 26; ++scenario)
            QTest::newRow(qPrintable(scenarioName(scenario))) << scenario;
    }

    void cleanupFaultMatrix_data() {
        QTest::addColumn<int>("selected");
        QTest::addColumn<bool>("after");
        QTest::addColumn<bool>("mutation");
        RenameFixture fixture(6);
        const auto normal = runRename(fixture, -1, Sys::Phase::Before, false, failFolderRename);
        for (int index = 0; index < normal.calls.size(); ++index)
            for (bool after : {false, true}) {
                if (after && !normal.calls[index].after)
                    continue;
                for (bool mutation : {false, true}) {
                    const auto name = QString::number(index) + (after ? "-after" : "-before") +
                                      (mutation ? "-rival" : "-error");
                    QTest::newRow(qPrintable(name)) << index << after << mutation;
                }
            }
    }

    void cleanupFaultMatrix() {
        QFETCH(int, selected);
        QFETCH(bool, after);
        QFETCH(bool, mutation);
        RenameFixture fixture(6);
        const auto run =
            runRename(fixture, selected, after ? Sys::Phase::After : Sys::Phase::Before, mutation,
                      failFolderRename);
        QVERIFY(run.fired);
        if (mutation)
            QVERIFY(run.mutated);
        verifyPreserved(fixture, run);
        if (exists(fixture.newPath()) && !fixture.rival)
            QVERIFY(run.result.extraPlaces.contains(Location::fromBytes(fixture.newPath())));
    }

    void fiveCases() {
        QFETCH(int, scenario);
        RenameFixture fixture(scenario);
        const auto run = runRename(fixture);
        verifyPreserved(fixture, run);
        if (fixture.noLinks) {
            QCOMPARE(run.result.error, EOPNOTSUPP);
            QCOMPARE(run.result.places, Reconciled::Old);
        } else if (fixture.failSecond) {
            QCOMPARE(run.result.error, EIO);
            QCOMPARE(run.result.places,
                     fixture.failRestore ? Reconciled::Neither : Reconciled::Old);
            QCOMPARE(run.result.extraPlaces.isEmpty(), !fixture.failRestore);
            if (fixture.failRestore) {
                QCOMPARE(run.result.extraPlaces.size(), 1);
                QVERIFY(same(run.result.extraPlaces.first().bytes(), fixture.own));
            }
        } else {
            QCOMPARE(run.result.error, 0);
            QCOMPARE(run.result.places, Reconciled::New);
            QVERIFY(run.result.extraPlaces.isEmpty());
        }
    }

    void noOpChecksIdentityWithoutMutating() {
        RenameFixture fixture(0);
        fixture.newName = fixture.oldName;
        const auto run = runRename(fixture);
        QCOMPARE(run.result.places, Reconciled::Old);
        QCOMPARE(run.result.error, 0);
        QVERIFY(!run.result.attempted);
        for (const auto &call : run.calls)
            QVERIFY(call.kind != Sys::CallKind::RenameNoReplace &&
                    call.kind != Sys::CallKind::LinkAt &&
                    call.kind != Sys::CallKind::MakeDirectoryAt);
    }

    void fileInstallDoesNotPerformCaseRecovery() {
        RenameFixture fixture(12);
        const auto run = runRename(fixture, -1, Sys::Phase::Before, false, {}, false);
        QCOMPARE(run.result.error, EEXIST);
        QCOMPARE(run.result.places, Reconciled::Both);
        for (const auto &call : run.calls)
            QVERIFY(call.kind != Sys::CallKind::ReadDirectory &&
                    call.kind != Sys::CallKind::Random);
        verifyPreserved(fixture, run);
    }

    void temporaryNameCollisionPreservesForeignBytes_data() {
        QTest::addColumn<bool>("folder");
        QTest::addColumn<bool>("fallback");
        QTest::newRow("native-file") << false << false;
        QTest::newRow("fallback-file") << false << true;
        QTest::newRow("native-folder") << true << false;
        QTest::newRow("fallback-folder") << true << true;
    }
    void temporaryNameCollisionPreservesForeignBytes() {
        QFETCH(bool, folder);
        QFETCH(bool, fallback);
        RenameFixture fixture(folder ? 13 : 12);
        fixture.fallback = fallback;
        QByteArray collision;
        bool created = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::Random && phase == Sys::Phase::After &&
                    call.result == 8) {
                    collision = fixture.root + "/.fio-" +
                                QByteArray(static_cast<const char *>(call.output), 8).toHex();
                    created = put(collision, "foreign bytes");
                }
                return 0;
            });
        QVERIFY(created);
        QCOMPARE(get(collision), "foreign bytes");
        QCOMPARE(run.result.error, EEXIST);
        QCOMPARE(run.result.places, Reconciled::Old);
        verifyPreserved(fixture, run);
    }

    void twoExistingCaseOnlyHardLinksStaySeparate() {
        RenameFixture fixture(0);
        fixture.oldName = "old";
        fixture.newName = "OLD";
        QCOMPARE(::link(fixture.oldPath(), fixture.newPath()), 0);
        for (bool fallback : {false, true}) {
            fixture.fallback = fallback;
            const auto run = runRename(fixture);
            QCOMPARE(run.result.error, EEXIST);
            QCOMPARE(run.result.places, Reconciled::Both);
            QVERIFY(!run.result.linked);
            verifyPreserved(fixture, run);
        }
    }

    void oldNameSwappedAwayAndBackAroundPinnedLink() {
        RenameFixture fixture(5);
        bool away = false, back = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (call.kind != Sys::CallKind::LinkAt)
                    return 0;
                if (phase == Sys::Phase::Before) {
                    away =
                        ::rename(fixture.oldPath(), (fixture.root + "/saved").constData()) == 0 &&
                        put(fixture.oldPath(), "other bytes");
                } else {
                    back =
                        ::rename(fixture.oldPath(), (fixture.root + "/other").constData()) == 0 &&
                        ::rename((fixture.root + "/saved").constData(), fixture.oldPath()) == 0;
                }
                return 0;
            });
        QVERIFY(away && back);
        QCOMPARE(run.result.places, Reconciled::New);
        QCOMPARE(get(fixture.root + "/other"), "other bytes");
        verifyPreserved(fixture, run);
    }

    void folderBecomesFileBeforeSlashedRename() {
        RenameFixture fixture(6);
        bool swapped = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::RenameAt && phase == Sys::Phase::Before) {
                    swapped =
                        ::rename(fixture.oldPath(), (fixture.root + "/saved").constData()) == 0 &&
                        put(fixture.oldPath(), "foreign file");
                }
                return 0;
            });
        QVERIFY(swapped);
        QVERIFY(run.slashNames);
        QCOMPARE(get(fixture.oldPath()), "foreign file");
        QCOMPARE(get(fixture.root + "/saved/payload"), "item bytes");
        QCOMPARE(run.result.places, Reconciled::Neither);
        QCOMPARE(run.result.extraPlaces, QList<Location>{Location::fromBytes(fixture.newPath())});
    }

    void reservedDirectoryIsPinnedAndCleanedAfterFailure() {
        RenameFixture fixture(6);
        const auto run = runRename(fixture, -1, Sys::Phase::Before, false, failFolderRename);
        QCOMPARE(run.result.places, Reconciled::Old);
        QVERIFY(!exists(fixture.newPath()));
        QVERIFY(run.result.extraPlaces.isEmpty());
        verifyPreserved(fixture, run);
    }

    void reportedMkdirErrorNeverCleansReservation() {
        RenameFixture fixture(6);
        bool removed = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                removed |= call.kind == Sys::CallKind::UnlinkAt;
                return call.kind == Sys::CallKind::MakeDirectoryAt && phase == Sys::Phase::After
                           ? EIO
                           : 0;
            });
        QVERIFY(!removed);
        QCOMPARE(run.result.places, Reconciled::Old);
        QCOMPARE(run.result.extraPlaces, QList<Location>{Location::fromBytes(fixture.newPath())});
        QVERIFY(exists(fixture.newPath()));
        verifyPreserved(fixture, run);
    }

    void reservationGuard_data() {
        QTest::addColumn<int>("guard");
        QTest::newRow("cannot-open") << 0;
        QTest::newRow("wrong-type") << 1;
        QTest::newRow("missing-type-mask") << 3;
        QTest::newRow("cannot-identify") << 4;
    }
    void reservationGuard() {
        QFETCH(int, guard);
        RenameFixture fixture(6);
        bool made = false, renamed = false;
        int reservation = -1;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::MakeDirectoryAt && phase == Sys::Phase::After)
                    made = true;
                renamed |= call.kind == Sys::CallKind::RenameAt;
                if (!made)
                    return 0;
                if (guard == 0 && call.kind == Sys::CallKind::OpenAt &&
                    phase == Sys::Phase::Before && call.path == fixture.newName)
                    return EACCES;
                if (call.kind == Sys::CallKind::OpenAt && call.path == fixture.newName &&
                    phase == Sys::Phase::After)
                    reservation = int(call.result);
                if (call.kind == Sys::CallKind::StatAt && call.fd == reservation &&
                    call.path.isEmpty() && (call.flags & AT_EMPTY_PATH) &&
                    phase == Sys::Phase::After) {
                    if (call.mask & STATX_TYPE) {
                        auto facts = static_cast<struct statx *>(call.output);
                        if (guard == 1)
                            facts->stx_mode = S_IFREG;
                        if (guard == 3)
                            facts->stx_mask &= ~STATX_TYPE;
                        if (guard == 4)
                            return EIO;
                    }
                }
                return 0;
            });
        QVERIFY(!renamed);
        QCOMPARE(run.result.places, Reconciled::Old);
        QVERIFY(exists(fixture.newPath()));
        QVERIFY(run.result.extraPlaces.contains(Location::fromBytes(fixture.newPath())));
        verifyPreserved(fixture, run);
    }

    void replacedReservationIsNotRemoved() {
        RenameFixture fixture(6);
        bool swapped = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::RenameAt && phase == Sys::Phase::Before) {
                    swapped = ::rename(fixture.newPath(),
                                       (fixture.root + "/reserved").constData()) == 0 &&
                              ::mkdir(fixture.newPath(), 0700) == 0 &&
                              put(fixture.newPath() + "/foreign", "foreign bytes");
                    return EIO;
                }
                return 0;
            });
        QVERIFY(swapped);
        QCOMPARE(get(fixture.newPath() + "/foreign"), "foreign bytes");
        QCOMPARE(run.result.places, Reconciled::Old);
        QVERIFY(run.result.extraPlaces.contains(Location::fromBytes(fixture.newPath())));
        verifyPreserved(fixture, run);
    }

    void emptyReservationSwappedBeforePinUsesAcceptedLimit() {
        RenameFixture fixture(6);
        bool swapped = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::MakeDirectoryAt && phase == Sys::Phase::After)
                    swapped = ::rename(fixture.newPath(),
                                       (fixture.root + "/reserved").constData()) == 0 &&
                              ::mkdir(fixture.newPath(), 0700) == 0;
                return failFolderRename(call, phase);
            });
        QVERIFY(swapped);
        QVERIFY(exists(fixture.root + "/reserved"));
        QVERIFY(!exists(fixture.newPath()));
        QVERIFY(run.result.extraPlaces.isEmpty());
        verifyPreserved(fixture, run);
    }

    void noLinkErrorsBeforeAndAfterEffect_data() {
        QTest::addColumn<int>("error");
        QTest::addColumn<bool>("after");
        for (int error : {EPERM, EOPNOTSUPP, EMLINK})
            for (bool after : {false, true}) {
                const auto name = QString::number(error) + (after ? "-after" : "-before");
                QTest::newRow(qPrintable(name)) << error << after;
            }
    }
    void noLinkErrorsBeforeAndAfterEffect() {
        QFETCH(int, error);
        QFETCH(bool, after);
        RenameFixture fixture(5);
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                return call.kind == Sys::CallKind::LinkAt &&
                               phase == (after ? Sys::Phase::After : Sys::Phase::Before)
                           ? error
                           : 0;
            });
        QCOMPARE(run.result.error, EOPNOTSUPP);
        QCOMPARE(run.result.places, after ? Reconciled::Both : Reconciled::Old);
        QVERIFY(run.result.linked);
        verifyPreserved(fixture, run);
    }

    void failedCaseListingStillReportsTaken_data() {
        QTest::addColumn<int>("kind");
        for (auto kind : {Sys::CallKind::OpenDirectory, Sys::CallKind::ReadDirectory,
                          Sys::CallKind::CloseDirectory})
            QTest::newRow(qPrintable(QString::number(int(kind)))) << int(kind);
    }
    void failedCaseListingStillReportsTaken() {
        QFETCH(int, kind);
        RenameFixture fixture(12);
        bool fired = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                if (int(call.kind) == kind && phase == Sys::Phase::After && !fired) {
                    fired = true;
                    if (call.kind == Sys::CallKind::OpenDirectory && call.result)
                        ::closedir(reinterpret_cast<DIR *>(call.result));
                    return EIO;
                }
                return 0;
            });
        QVERIFY(fired);
        QCOMPARE(run.result.error, EEXIST);
        QCOMPARE(run.result.places, Reconciled::Both);
        QVERIFY(!run.result.linked);
        verifyPreserved(fixture, run);
    }

    void unsupportedReportedAfterNativeEffectNeverFallsBack() {
        RenameFixture fixture(0);
        bool linked = false;
        const auto run =
            runRename(fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                linked |= call.kind == Sys::CallKind::LinkAt;
                return call.kind == Sys::CallKind::RenameNoReplace && phase == Sys::Phase::After
                           ? EINVAL
                           : 0;
            });
        QVERIFY(!linked);
        QCOMPARE(run.result.places, Reconciled::New);
        verifyPreserved(fixture, run);
    }

    void randomNameFailureAndInterruption() {
        for (int mode : {0, 1, 2}) {
            RenameFixture fixture(12);
            int randomCalls = 0;
            const auto run = runRename(
                fixture, -1, Sys::Phase::Before, false, [&](const auto &call, auto phase) {
                    if (call.kind != Sys::CallKind::Random)
                        return 0;
                    if (phase == Sys::Phase::Before && ++randomCalls == 1 && mode == 0)
                        return EINTR;
                    if (phase == Sys::Phase::After && randomCalls == 1 && mode == 1) {
                        return EIO;
                    }
                    return 0;
                });
            if (mode == 1) {
                QCOMPARE(run.result.places, Reconciled::Old);
                QCOMPARE(run.result.error, EIO);
            } else {
                QCOMPARE(run.result.places, Reconciled::New);
                QCOMPARE(run.result.error, 0);
            }
            verifyPreserved(fixture, run);
        }
    }

    void byteExactParentAndUnicodeCaseNames() {
        QTemporaryDir directory;
        const auto root = QFile::encodeName(directory.path()) + "/raw-\xff";
        QCOMPARE(::mkdir(root.constData(), 0700), 0);
        const auto cleanup = qScopeGuard([&] { ::rmdir(root.constData()); });
        const auto oldPath = root + "/#?%\n";
        const auto newPath = root + "/" + QByteArray(255, 'n');
        QVERIFY(put(oldPath, "item bytes"));
        RenameResult result;
        std::thread worker([&] {
            auto old = Place::open(Location::fromBytes(oldPath));
            auto next = namedPlace(old, QByteArray(255, 'n'));
            Descriptor item(Sys::openAt(old.folder.get(), old.name, O_PATH | O_NOFOLLOW));
            result = renameNoReplace(item, old, next);
        });
        worker.join();
        QCOMPARE(result.places, Reconciled::New);
        QCOMPARE(get(newPath), "item bytes");
        QVERIFY(Location::fromBytes(newPath).uri().contains("%FF"));
        QCOMPARE(::unlink(newPath.constData()), 0);
        RenameFixture fixture(12);
        QCOMPARE(::unlink(fixture.newPath()), 0);
        const auto previous = fixture.oldPath();
        fixture.oldName = "\xc3\xa4";
        fixture.newName = "\xc3\x84";
        QCOMPARE(::rename(previous.constData(), fixture.oldPath()), 0);
        QCOMPARE(::link(fixture.oldPath(), fixture.newPath()), 0);
        const auto run = runRename(fixture);
        QCOMPARE(run.result.places, Reconciled::New);
        verifyPreserved(fixture, run);
    }
};

QTEST_GUILESS_MAIN(RenameTest)
#include "test_rename.moc"
