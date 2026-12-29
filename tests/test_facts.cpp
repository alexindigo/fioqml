// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/operationresult.h"
#include "core/place.h"
#include "core/revision.h"
#include "core/sys.h"
#include "io/facts.h"
#include "qml/files.h"
#include <QtTest>
#include <QJSValue>
#include <QJSEngine>
#include <QTemporaryDir>
#include <cerrno>
#include <fcntl.h>
#include <future>
#include <thread>
#include <unistd.h>

using namespace Fio;

template <typename Work> static auto worker(Work work) {
    std::packaged_task task(std::move(work));
    auto answer = task.get_future();
    std::thread thread(std::move(task));
    thread.join();
    return answer.get();
}
static bool writeBytes(const Location &path, const QByteArray &bytes = "abc") {
    const int fd = ::open(path.bytes().constData(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const auto count = ::write(fd, bytes.constData(), size_t(bytes.size()));
    const auto closed = ::close(fd);
    return count == bytes.size() && closed == 0;
}
static QVariantMap facts(const Location &path, const MountTable::Entries &mounts = {}) {
    return worker([&] { return statItem(path, mounts); });
}
static QVariantMap resolve(const Location &path) {
    return worker([&] { return resolvePath(path); });
}

// Each exercise owns its fixtures, including descriptors hidden by an injected
// post-call error. Nothing from an exercise escapes into another test case.
static bool hookExercise(Sys::CallKind kind, bool after, const Location &file) {
    const int fd = ::open(file.bytes().constData(), O_RDONLY | O_CLOEXEC);
    const int parent =
        ::open(file.parent().bytes().constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *directory = ::fdopendir(::dup(parent));
    if (fd < 0 || parent < 0 || !directory)
        return false;
    bool realCall = false;
    int before = 0;
    int afterwards = 0;
    qintptr actual = -1;
    qintptr reported = 0;
    bool observedEffect = false;
    {
        Sys::ScopedHook hook([&](const Sys::Call &call, Sys::Phase phase) {
            if (call.kind != kind)
                return 0;
            if (phase == Sys::Phase::Before) {
                ++before;
                return after ? 0 : EIO;
            }
            ++afterwards;
            realCall = true;
            actual = call.result;
            return EIO;
        });
        char buffer[256]{};
        struct statx status{};
        pollfd poller{fd, POLLIN, 0};
        switch (kind) {
        case Sys::CallKind::Open:
            reported = Sys::open(file.bytes(), O_RDONLY | O_CLOEXEC);
            break;
        case Sys::CallKind::Read:
            reported = Sys::read(fd, buffer, 1);
            break;
        case Sys::CallKind::Seek:
            reported = Sys::seek(fd, 1, SEEK_SET);
            break;
        case Sys::CallKind::Close:
            reported = Sys::close(fd);
            break;
        case Sys::CallKind::Poll:
            reported = Sys::poll(&poller, 1, 0);
            break;
        case Sys::CallKind::OpenAt:
            reported = Sys::openAt(parent, "file", O_RDONLY | O_CLOEXEC);
            break;
        case Sys::CallKind::OpenAtNoMount:
            reported = Sys::openAtNoMount(parent, "file", O_PATH | O_CLOEXEC);
            break;
        case Sys::CallKind::StatAt:
            reported = Sys::statAt(parent, "file", 0, STATX_TYPE, &status);
            break;
        case Sys::CallKind::ReadLinkAt:
            reported = Sys::readLinkAt(parent, "link", buffer, sizeof(buffer));
            break;
        case Sys::CallKind::OpenDirectory: {
            const int duplicate = ::dup(parent);
            reported = reinterpret_cast<qintptr>(Sys::openDirectory(duplicate));
            if (after && actual)
                ::closedir(reinterpret_cast<DIR *>(actual));
            else
                ::close(duplicate);
            break;
        }
        case Sys::CallKind::ReadDirectory:
            reported = reinterpret_cast<qintptr>(Sys::readDirectory(directory));
            break;
        case Sys::CallKind::CloseDirectory:
            reported = Sys::closeDirectory(directory);
            break;
        case Sys::CallKind::AccessAt:
            reported = Sys::accessAt(parent, "file", R_OK);
            break;
        case Sys::CallKind::Duplicate:
            reported = Sys::duplicate(fd);
            break;
        default:
            // Mutating calls are exercised by writing's before/after fault matrix.
            break;
        }
        const int error = errno;
        if (kind == Sys::CallKind::Read || kind == Sys::CallKind::Seek)
            observedEffect = ::lseek(fd, 0, SEEK_CUR) == (after ? 1 : 0);
        else if (kind == Sys::CallKind::Close)
            observedEffect = (::fcntl(fd, F_GETFD) < 0) == after;
        else if (kind == Sys::CallKind::StatAt)
            observedEffect = bool(status.stx_mask & STATX_TYPE) == after;
        else if (kind == Sys::CallKind::ReadLinkAt)
            observedEffect = (buffer[0] == 'f') == after;
        else if (kind == Sys::CallKind::Poll)
            observedEffect = bool(poller.revents & POLLIN) == after;
        else
            observedEffect = !after || actual >= 0;
        if (error != EIO)
            observedEffect = false;
    }
    const bool pointer =
        kind == Sys::CallKind::OpenDirectory || kind == Sys::CallKind::ReadDirectory;
    if (after && (kind == Sys::CallKind::Open || kind == Sys::CallKind::OpenAt ||
                  kind == Sys::CallKind::OpenAtNoMount || kind == Sys::CallKind::Duplicate))
        ::close(int(actual));
    if (!(after && kind == Sys::CallKind::Close))
        ::close(fd);
    if (!(after && kind == Sys::CallKind::CloseDirectory))
        ::closedir(directory);
    ::close(parent);
    return before == 1 && afterwards == int(after) && realCall == after &&
           reported == (pointer ? 0 : -1) && observedEffect;
}

class FactsTest : public QObject {
    Q_OBJECT
private slots:
    void syscallHooks() {
        QTemporaryDir folder;
        const Location base(folder.path());
        const auto file = base.child("file");
        QVERIFY(writeBytes(file));
        QVERIFY(::symlink("file", base.child("link").bytes().constData()) == 0);
        for (int value = int(Sys::CallKind::Open); value <= int(Sys::CallKind::Duplicate);
             ++value) {
            const auto kind = static_cast<Sys::CallKind>(value);
            QVERIFY2(worker([&] { return hookExercise(kind, false, file); }),
                     qPrintable(QString::number(value)));
            QVERIFY2(worker([&] { return hookExercise(kind, true, file); }),
                     qPrintable(QString::number(value)));
        }
        QVERIFY(worker([&] {
            int outer = 0;
            int inner = 0;
            Sys::ScopedHook first([&](auto &, auto phase) {
                if (phase == Sys::Phase::Before)
                    ++outer;
                return EACCES;
            });
            {
                Sys::ScopedHook second([&](auto &, auto) {
                    ++inner;
                    return EROFS;
                });
                if (Sys::open(file.bytes(), O_RDONLY) != -1 || errno != EROFS)
                    return false;
            }
            return Sys::open(file.bytes(), O_RDONLY) == -1 && errno == EACCES && inner == 1 &&
                   outer == 1;
        }));
    }

    void placesAndFreshIdentity() {
        QTemporaryDir folder;
        const Location base(folder.path());
        const auto file = base.child("file");
        QVERIFY(writeBytes(file));
        QVERIFY(worker([&] {
            auto place = Place::open(file);
            if (!place.valid() || place.name != "file" || place.location != file || place.error)
                return false;
            const auto first = identity(place);
            if (!first || first->type != S_IFREG)
                return false;
            QList<QByteArray> calls;
            bool force = true;
            {
                Sys::ScopedHook hook([&](const auto &call, auto phase) {
                    if (call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::Before) {
                        calls.append(call.path);
                        force &= bool(call.flags & AT_STATX_FORCE_SYNC);
                    }
                    return 0;
                });
                if (!identity(place))
                    return false;
            }
            if (calls != QList<QByteArray>{"", "file"} || !force)
                return false;
            auto changed = *first;
            ++changed.changed.nanoseconds;
            if (!sameFile(*first, changed) || unchanged(*first, changed))
                return false;
            ++changed.inode;
            if (sameFile(*first, changed))
                return false;
            changed = *first;
            ++changed.device;
            if (sameFile(*first, changed))
                return false;
            changed = *first;
            changed.type = S_IFDIR;
            if (sameFile(*first, changed) || !unchanged(*first, *first))
                return false;
            {
                Sys::ScopedHook hook([](const auto &call, auto phase) {
                    if (call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::After)
                        static_cast<struct statx *>(call.output)->stx_mask &= ~STATX_CTIME;
                    return 0;
                });
                if (identity(place) || errno != EIO)
                    return false;
            }
            const auto oldFolder = base.parent().child(base.name() + "-moved");
            if (::rename(base.bytes().constData(), oldFolder.bytes().constData()) != 0)
                return false;
            const auto pinned = identity(place);
            const auto real = descriptorLocation(place.folder.get());
            const bool restored =
                ::rename(oldFolder.bytes().constData(), base.bytes().constData()) == 0;
            return pinned && unchanged(*first, *pinned) && real == oldFolder && restored;
        }));
        QVERIFY(worker([&] {
            auto invalid = Place::open(Location());
            if (invalid.valid() || invalid.error != EINVAL || identity(invalid))
                return false;
            auto missing = Place::open(base.child("missing").child("file"));
            if (missing.valid() || missing.error != ENOENT)
                return false;
            {
                Sys::ScopedHook hook([](const auto &call, auto phase) {
                    return call.kind == Sys::CallKind::Open && phase == Sys::Phase::Before ? EACCES
                                                                                           : 0;
                });
                auto root = Place::open(Location("/"));
                if (root.valid() || root.name != "." || root.error != EACCES)
                    return false;
            }
            Descriptor a(::open(file.bytes().constData(), O_RDONLY));
            const auto fd = a.get();
            Descriptor b(std::move(a));
            Descriptor c;
            c = std::move(b);
            auto &alias = c;
            c = std::move(alias);
            if (a.get() != -1 || b.get() != -1 || c.get() != fd)
                return false;
            return ::close(c.release()) == 0 && c.get() == -1 &&
                   appendName(Location("/"), "x") == Location("/x");
        }));
    }

    void revisions() {
        struct statx facts{};
        QVERIFY(!Revision::fromStat(facts));
        facts.stx_mask = STATX_INO | STATX_SIZE | STATX_MTIME | STATX_CTIME;
        facts.stx_ino = (quint64(1) << 60) + 1;
        facts.stx_size = (quint64(1) << 59) + 3;
        facts.stx_dev_major = 8;
        facts.stx_dev_minor = 7;
        facts.stx_mtime = {12, 34, 0};
        facts.stx_ctime = {56, 78, 0};
        const auto revision = *Revision::fromStat(facts);
        QVERIFY(revision.valid());
        QVERIFY(!Revision().valid());
        QVERIFY(Revision::absent().valid());
        QVERIFY(revision != Revision::absent());
        QCOMPARE(Revision::absent(), Revision::absent());
        QCOMPARE(revision, *Revision::fromStat(facts));
        ++facts.stx_ino;
        QVERIFY(revision != *Revision::fromStat(facts));
        --facts.stx_ino;
        ++facts.stx_size;
        QVERIFY(revision != *Revision::fromStat(facts));
        --facts.stx_size;
        ++facts.stx_mtime.tv_nsec;
        QVERIFY(revision != *Revision::fromStat(facts));
        --facts.stx_mtime.tv_nsec;
        ++facts.stx_ctime.tv_nsec;
        QVERIFY(revision != *Revision::fromStat(facts));
        --facts.stx_ctime.tv_nsec;
        ++facts.stx_dev_minor;
        QVERIFY(revision != *Revision::fromStat(facts));
        Files files;
        QCOMPARE(files.absent(), Revision::absent());
    }

    void statNamesLinksAndAccess() {
        QTemporaryDir folder;
        const Location base(folder.path());
        const QList<QByteArray> names{"file", "a#?%\n", QByteArray(255, 'x'), "\xff", "\xfe"};
        for (const auto &name : names)
            QVERIFY(writeBytes(appendName(base, name)));
        QVERIFY(::mkdir(base.child("folder").bytes().constData(), 0700) == 0);
        QVERIFY(::mkfifo(base.child("pipe").bytes().constData(), 0600) == 0);
        QVERIFY(::symlink("file", base.child("link").bytes().constData()) == 0);
        QVERIFY(::symlink("folder", base.child("folder-link").bytes().constData()) == 0);
        QVERIFY(::symlink("absent", base.child("broken").bytes().constData()) == 0);
        QVERIFY(::symlink("loop", base.child("loop").bytes().constData()) == 0);
        Sys::resetUiThreadCalls();
        for (const auto &name : names) {
            const auto path = appendName(base, name);
            const auto result = facts(path);
            QVERIFY(result.value("exists").toBool());
            QCOMPARE(result.value("location").value<Location>(), path);
            QCOMPARE(result.value("entry").value<Entry>().data()->name, name);
            QCOMPARE(result.value("kind").toString(), "file");
            QCOMPARE(result.value("size").toULongLong(), 3);
            QVERIFY(result.value("modified").toDateTime().isValid());
            QVERIFY(result.value("readable").toBool());
            QVERIFY(result.value("writable").toBool());
            QVERIFY(!result.value("searchable").toBool());
        }
        QCOMPARE(facts(base).value("kind").toString(), "folder");
        QVERIFY(facts(base).value("searchable").toBool());
        QCOMPARE(facts(base.child("pipe")).value("kind").toString(), "other");
        const auto link = facts(base.child("link"), {{1, "/", "nfs", false, true}});
        QCOMPARE(link.value("kind").toString(), "link");
        QCOMPARE(link.value("targetKind").toString(), "file");
        QVERIFY(link.value("isLink").toBool());
        QVERIFY(link.value("isNetwork").toBool());
        QCOMPARE(link.value("entry").value<Entry>().data()->own->type, S_IFLNK);
        QCOMPARE(link.value("size").toULongLong(), 3);
        QCOMPARE(facts(base.child("folder-link")).value("targetKind").toString(), "folder");
        const auto broken = facts(base.child("broken"));
        QVERIFY(broken.value("exists").toBool());
        QVERIFY(broken.value("isBroken").toBool());
        QVERIFY(broken.value("code").toString().isEmpty());
        QVERIFY(!broken.value("size").isValid());
        QVERIFY(!broken.value("modified").toDateTime().isValid());
        QVERIFY(!broken.value("readable").toBool());
        QCOMPARE(facts(base.child("loop")).value("code").toString(), "link-loop");
        QVERIFY(!facts(base.child("loop")).value("exists").toBool());
        const auto physical = base.child("physical");
        QVERIFY(::mkdir(physical.bytes().constData(), 0700) == 0);
        QVERIFY(::symlink("missing", physical.child("broken").bytes().constData()) == 0);
        QVERIFY(::symlink("physical", base.child("alias").bytes().constData()) == 0);
        const MountTable::Entries mounts{{1, "/", "ext4", true, false},
                                         {2, physical.bytes(), "nfs", false, true}};
        QVERIFY(facts(base.child("alias").child("broken"), mounts).value("isNetwork").toBool());
        QCOMPARE(Sys::uiThreadCalls(), 0);
        for (const auto &name : names)
            QVERIFY(::unlink(appendName(base, name).bytes().constData()) == 0);
    }

    void statAndResolveMissing() {
        QTemporaryDir folder;
        const Location base(folder.path());
        QVERIFY(writeBytes(base.child("file")));
        QVERIFY(::symlink("gone", base.child("broken").bytes().constData()) == 0);
        QVERIFY(::symlink("missing/gone", base.child("broken-parent").bytes().constData()) == 0);
        QVERIFY(::symlink(base.bytes().constData(), base.child("via").bytes().constData()) == 0);
        const auto missing = facts(base.child("gone"));
        QVERIFY(!missing.value("exists").toBool());
        QVERIFY(missing.value("code").toString().isEmpty());
        QCOMPARE(facts(base.child("missing").child("x")).value("code").toString(), "missing");
        QCOMPARE(facts(appendName(base, "file/../x")).value("code").toString(), "not-a-folder");
        QCOMPARE(facts(Location()).value("code").toString(), "invalid");
        for (const auto &path : {base, base.child("file"), base.child("via").child("file")}) {
            const auto result = resolve(path);
            QCOMPARE(result.value("status").toString(), "done");
            QVERIFY(result.value("exists").toBool());
            QVERIFY(result.value("parentExists").toBool());
        }
        QCOMPARE(resolve(base.child("via").child("file")).value("real").value<Location>(),
                 base.child("file"));
        for (const auto &path : {base.child("gone"), base.child("broken")}) {
            const auto result = resolve(path);
            QCOMPARE(result.value("status").toString(), "done");
            QVERIFY(result.value("code").toString().isEmpty());
            QVERIFY(!result.value("exists").toBool());
            QVERIFY(result.value("parentExists").toBool());
            QCOMPARE(result.value("real").value<Location>(), base.child("gone"));
            QCOMPARE(result.value("nearestExisting").value<Location>(), base);
        }
        for (const auto &path : {appendName(base, "missing/../x"), base.child("broken-parent"),
                                 appendName(base, "file/../x")}) {
            const auto result = resolve(path);
            QCOMPARE(result.value("status").toString(), "failed");
            QCOMPARE(result.value("code").toString(),
                     path.bytes().contains("file/") ? "not-a-folder" : "missing");
            QVERIFY(!result.value("real").value<Location>().valid());
            QVERIFY(!result.value("exists").toBool());
            QVERIFY(!result.value("parentExists").toBool());
            QCOMPARE(result.value("nearestExisting").value<Location>(), base);
        }
        QCOMPARE(resolve(Location()).value("code").toString(), "invalid");
        const auto raw = appendName(base, "\xff");
        QVERIFY(::mkdir(raw.bytes().constData(), 0700) == 0);
        QCOMPARE(resolve(appendName(raw, "\xfe")).value("real").value<Location>(),
                 appendName(raw, "\xfe"));
        QVERIFY(::rmdir(raw.bytes().constData()) == 0);
    }

    void injectedFactErrors() {
        QTemporaryDir folder;
        const Location base(folder.path());
        QVERIFY(writeBytes(base.child("file")));
        const auto denied = worker([&] {
            Sys::ScopedHook hook(
                [](auto &, auto phase) { return phase == Sys::Phase::Before ? EACCES : 0; });
            return statItem(base.child("file"), {});
        });
        QCOMPARE(denied.value("code").toString(), "permission");
        QVERIFY(!denied.value("exists").toBool());
        const auto incomplete = worker([&] {
            Sys::ScopedHook hook([](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::After)
                    static_cast<struct statx *>(call.output)->stx_mask = 0;
                return 0;
            });
            return statItem(base.child("file"), {});
        });
        QCOMPARE(incomplete.value("code").toString(), "unavailable");
        const auto noReal = worker([&] {
            Sys::ScopedHook hook([](const auto &call, auto phase) {
                return call.kind == Sys::CallKind::ReadLinkAt && phase == Sys::Phase::Before
                           ? EACCES
                           : 0;
            });
            return resolvePath(base.child("file"));
        });
        QCOMPARE(noReal.value("status").toString(), "failed");
        QCOMPARE(noReal.value("code").toString(), "unavailable");
    }

    void resultValuesAndItems() {
        const Location path("/example");
        const auto success = itemFailure(path, {});
        const auto failure = itemFailure(path, "permission");
        QCOMPARE(factsResult({}).value("status").toString(), "done");
        QCOMPARE(factsResult({success, success}).value("status").toString(), "done");
        QCOMPARE(factsResult({failure}).value("status").toString(), "failed");
        const auto mixed =
            factsResult({success, failure, itemFailure(Location("/later"), "missing")});
        QCOMPARE(mixed.value("status").toString(), "partial");
        QCOMPARE(mixed.value("code").toString(), "permission");
        QCOMPARE(mixed.value("location").value<Location>(), path);
        QCOMPARE(mixed.value("items").toList().size(), 3);
        for (const auto &[error, code] :
             QList<std::pair<int, QByteArray>>{{EEXIST, "exists"},
                                               {EROFS, "read-only"},
                                               {ENOSPC, "no-space"},
                                               {EDQUOT, "no-space"},
                                               {EXDEV, "mounted"},
                                               {EBUSY, "mounted"},
                                               {ENOSYS, "unsupported"},
                                               {EOPNOTSUPP, "unsupported"},
                                               {EACCES, "permission"}})
            QCOMPARE(fileErrorCode(error), code);
        for (const auto &[error, code] :
             QList<std::pair<int, QByteArray>>{{ENOENT, "missing"},
                                               {EACCES, "permission"},
                                               {EPERM, "permission"},
                                               {ENOTDIR, "not-a-folder"},
                                               {ELOOP, "link-loop"},
                                               {ENAMETOOLONG, "name-too-long"},
                                               {ETIMEDOUT, "not-responding"},
                                               {EINVAL, "invalid"},
                                               {EIO, "unavailable"}})
            QCOMPARE(pathErrorCode(error), code);
        EntryData data;
        data.location = path;
        const auto entry = Entry::fromData(data);
        QCOMPARE(itemLocation(QVariant::fromValue(entry)), path);
        QCOMPARE(itemLocation(QString("/example")), path);
        QCOMPARE(itemList(QVariantList{}).size(), 0);
        QCOMPARE(itemList(QString("/example")).size(), 1);
        QJSEngine engine;
        QCOMPARE(itemLocation(QVariant::fromValue(engine.toScriptValue(entry))), path);
        QCOMPARE(itemList(QVariant::fromValue(engine.evaluate("['/a', '/a']"))).size(), 2);
    }

    void progressBetweenLookupStepsKeepsErrno() {
        QTemporaryDir folder;
        const Location base(folder.path());
        QVERIFY(writeBytes(base.child("file")));
        QVERIFY(worker([&] {
            int reports = 0;
            int calls = 0;
            bool ordered = true;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase == Sys::Phase::Before && call.kind != Sys::CallKind::Close) {
                    ordered &= reports >= calls;
                    ++calls;
                }
                return 0;
            });
            const auto result = statItem(base.child("file"), {}, [&] {
                ++reports;
                errno = EIO;
            });
            return ordered && calls > 1 && reports >= calls &&
                   result.value("code").toString().isEmpty();
        }));
        QVERIFY(worker([&] {
            int reports = 0;
            Sys::ScopedHook hook([](const auto &call, auto phase) {
                return call.kind == Sys::CallKind::Open && phase == Sys::Phase::Before ? EACCES : 0;
            });
            const auto result = statItem(base.child("file"), {}, [&] {
                ++reports;
                errno = EIO;
            });
            const auto resolved = resolvePath(base.child("file"), [&] {
                ++reports;
                errno = EIO;
            });
            return reports > 1 && result.value("code").toString() == "permission" &&
                   resolved.value("code").toString() == "permission";
        }));
    }
};

QTEST_GUILESS_MAIN(FactsTest)
#include "test_facts.moc"
