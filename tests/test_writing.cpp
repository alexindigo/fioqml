// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/kio_stat.h"
#include "core/operationresult.h"
#include "core/reconcile.h"
#include "core/sys.h"
#include "directory/directoryservices.h"
#include "io/writing.h"
#include "operations/renamenoreplace.h"
#include "qml/files.h"
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>
#include <fcntl.h>
#include <csignal>
#include <atomic>
#include <linux/magic.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <thread>

using namespace Fio;

static bool put(const QByteArray &path, const QByteArray &bytes) {
    const int file = ::open(path.constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (file < 0)
        return false;
    qsizetype done = 0;
    while (done < bytes.size()) {
        const auto count = ::write(file, bytes.constData() + done, size_t(bytes.size() - done));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            ::close(file);
            return false;
        }
        done += count;
    }
    return ::close(file) == 0;
}
static QByteArray get(const QByteArray &path) {
    const int file = ::open(path.constData(), O_RDONLY | O_CLOEXEC);
    if (file < 0)
        return {};
    QByteArray result;
    char bytes[4096];
    for (;;) {
        const auto count = ::read(file, bytes, sizeof(bytes));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        result.append(bytes, count);
    }
    ::close(file);
    return result;
}
static Revision diskRevision(const QByteArray &path) {
    struct statx facts{};
    if (::statx(AT_FDCWD, path.constData(), 0, STATX_BASIC_STATS, &facts))
        return {};
    return Revision::fromStat(facts).value_or(Revision());
}
static std::shared_ptr<Task> startedChange() {
    auto task = std::make_shared<Task>(Task::Kind::Change);
    task->begin();
    return task;
}

struct WriteFixture {
    QTemporaryDir folder;
    QByteArray target = QFile::encodeName(folder.path()) + "/target";
    QByteArray path = target;
    QByteArray backup = QFile::encodeName(folder.path()) + "/rival-saved";
    QByteArray bytes = QByteArray("new\0bytes", 9);
    WriteRequest request;
    bool fallback = false;
    bool initiallyAbsent = false;
    explicit WriteFixture(int scenario) {
        initiallyAbsent =
            scenario == 1 || scenario == 4 || scenario == 5 || scenario == 6 || scenario == 8;
        fallback = scenario >= 5 && scenario <= 7;
        if (!initiallyAbsent)
            put(target, "old bytes");
        if (scenario == 2 || scenario == 7 || scenario == 8 || scenario == 10) {
            path = QFile::encodeName(folder.path()) + "/link";
            ::symlink("target", path.constData());
        }
        QVariantMap options;
        if (scenario == 3 || scenario == 7)
            options.insert("ifRevision", QVariant::fromValue(diskRevision(target)));
        if (scenario == 4 || scenario == 6)
            options.insert("ifRevision", QVariant::fromValue(Revision::absent()));
        if (scenario == 9 || scenario == 10)
            options.insert("lockFile",
                           QVariant::fromValue(Location(folder.path()).child(".bookmarks.lock")));
        request = writeRequest(QVariant::fromValue(Location::fromBytes(path)), bytes, options);
    }
    bool interfere() const {
        // A different writer preserves the old name elsewhere and publishes its own bytes.
        QProcess writer;
        writer.start("python3", {"-c",
                                 "import os,sys\n"
                                 "try: os.rename(sys.argv[1], sys.argv[2])\n"
                                 "except FileNotFoundError: pass\n"
                                 "with open(sys.argv[1], 'wb') as f: f.write(b'rival bytes')\n",
                                 QFile::decodeName(target), QFile::decodeName(backup)});
        return writer.waitForFinished(10000) && writer.exitStatus() == QProcess::NormalExit &&
               writer.exitCode() == 0;
    }
};

struct ObservedCall {
    Sys::CallKind kind;
    bool after = false;
};
struct WriteRun {
    QVariantMap result;
    QList<ObservedCall> calls;
    bool fired = false;
    bool mutationWorked = false;
    bool protectedAbsence = false;
};

static bool returnsDescriptor(Sys::CallKind kind) {
    return kind == Sys::CallKind::Open || kind == Sys::CallKind::OpenAt ||
           kind == Sys::CallKind::CreateAt || kind == Sys::CallKind::Duplicate;
}

static WriteRun runWrite(WriteFixture &fixture, int selected = -1,
                         Sys::Phase phase = Sys::Phase::Before, bool mutation = false) {
    WriteRun result;
    // The hook accounts for descriptors deliberately hidden by an injected failure.
    QList<int> unclosed;
    int current = -1;
    int absentChecks = 0;
    std::thread worker([&] {
        Sys::ScopedHook hook([&](const auto &call, auto at) {
            if (at == Sys::Phase::Before) {
                ++current;
                result.calls.append({call.kind, false});
            } else {
                result.calls[current].after = true;
                if (call.kind == Sys::CallKind::StatAt && call.path == "target" &&
                    call.result < 0 && errno == ENOENT)
                    ++absentChecks;
            }
            if (current == selected && at == phase) {
                result.fired = true;
                if (mutation) {
                    result.protectedAbsence = absentChecks >= 2;
                    result.mutationWorked = fixture.interfere();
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
            return 0;
        });
        QList<FolderChange> touched;
        result.result = writeAtomic(fixture.request, startedChange(), {}, &touched);
    });
    worker.join();
    for (int fd : unclosed)
        ::close(fd);
    return result;
}

static QString scenarioName(int scenario) {
    const QStringList names{"existing",
                            "new",
                            "link",
                            "revision",
                            "absent",
                            "fallback-new",
                            "fallback-absent",
                            "fallback-link",
                            "missing-link",
                            "lock",
                            "locked-link"};
    return names[scenario];
}

class WritingTest : public QObject {
    Q_OBJECT
private slots:
    void faultMatrix_data() {
        QTest::addColumn<int>("scenario");
        QTest::addColumn<int>("selected");
        QTest::addColumn<bool>("after");
        QTest::addColumn<bool>("mutation");
        for (int scenario = 0; scenario < 11; ++scenario) {
            WriteFixture fixture(scenario);
            const auto baseline = runWrite(fixture);
            if (baseline.result.value("status").toString() != "done")
                qFatal("Baseline write failed");
            for (int index = 0; index < baseline.calls.size(); ++index) {
                for (bool after : {false, true}) {
                    if (after && !baseline.calls[index].after)
                        continue; // An injected unsupported call has no kernel After phase.
                    for (bool mutation : {false, true}) {
                        const auto name = scenarioName(scenario) + "-" + QString::number(index) +
                                          (after ? "-after" : "-before") +
                                          (mutation ? "-writer" : "-error");
                        QTest::newRow(qPrintable(name)) << scenario << index << after << mutation;
                    }
                }
            }
        }
    }
    void faultMatrix() {
        QFETCH(int, scenario);
        QFETCH(int, selected);
        QFETCH(bool, after);
        QFETCH(bool, mutation);
        WriteFixture fixture(scenario);
        const auto run =
            runWrite(fixture, selected, after ? Sys::Phase::After : Sys::Phase::Before, mutation);
        QVERIFY(run.fired);
        if (mutation)
            QVERIFY(run.mutationWorked);
        const auto status = run.result.value("status").toString();
        const auto code = run.result.value("code").toString();
        const auto bytes = get(fixture.target);
        const bool saved = bytes == fixture.bytes || get(fixture.backup) == fixture.bytes;
        if (status == "done") {
            QVERIFY2(saved, qPrintable(QString("Untrue done: %1").arg(QString::fromUtf8(bytes))));
        } else {
            QCOMPARE(status, "failed");
            QVERIFY(!code.isEmpty());
            if (bytes == fixture.bytes)
                QVERIFY(code == "unknown" || code == "unavailable");
        }
        if (!mutation && bytes != fixture.bytes)
            QCOMPARE(bytes, fixture.initiallyAbsent ? QByteArray() : QByteArray("old bytes"));
        if (mutation && fixture.initiallyAbsent && run.protectedAbsence)
            QCOMPARE(bytes,
                     QByteArray("rival bytes")); // Never-replace must never replace the rival.
        if (mutation && !fixture.initiallyAbsent && bytes != fixture.bytes)
            QCOMPARE(bytes, QByteArray("rival bytes"));
        if (scenario == 2 || scenario == 7 || scenario == 8 || scenario == 10) {
            char link[16]{};
            QCOMPARE(::readlink(fixture.path.constData(), link, sizeof(link)), 6);
            QCOMPARE(QByteArray(link, 6), QByteArray("target"));
        }
        const auto names = QDir(fixture.folder.path())
                               .entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot);
        const auto places = run.result.value("places").toList();
        for (const auto &name : names) {
            if (!name.startsWith(".fio-"))
                continue;
            const auto path = Location(fixture.folder.path()).child(name);
            QVERIFY2(places.contains(QVariant::fromValue(path)), qPrintable(name));
        }
        for (const auto &place : places)
            QVERIFY(QFile::exists(place.value<Location>().text()));
    }
    void normalRoundTripAndPermissions() {
        for (int scenario = 0; scenario < 11; ++scenario) {
            WriteFixture fixture(scenario);
            if (!fixture.initiallyAbsent)
                QCOMPARE(::chmod(fixture.target.constData(), 0640), 0);
            // Refresh the expected revision after chmod.
            if (fixture.request.revision && !fixture.initiallyAbsent)
                fixture.request.revision = diskRevision(fixture.target);
            const auto run = runWrite(fixture);
            QCOMPARE(run.result.value("status").toString(), "done");
            QCOMPARE(get(fixture.target), fixture.bytes);
            QVERIFY(run.result.value("durable").toBool());
            QCOMPARE(run.result.value("revision").value<Revision>(), diskRevision(fixture.target));
            struct stat facts{};
            QCOMPARE(::stat(fixture.target.constData(), &facts), 0);
            QCOMPARE(facts.st_mode & 0777, fixture.initiallyAbsent ? 0600 : 0640);
            QVERIFY(run.result.value("places").toList().isEmpty());
        }
        for (const auto &bytes : {QByteArray(), QByteArray(3 * 1024 * 1024 + 1, 'x')}) {
            WriteFixture fixture(0);
            fixture.request.data = bytes;
            const auto result = runWrite(fixture).result;
            QCOMPARE(result.value("status").toString(), "done");
            QCOMPARE(get(fixture.target), bytes);
            QCOMPARE(result.value("revision").value<Revision>(), diskRevision(fixture.target));
        }
    }
    void validation() {
        const auto path = QVariant::fromValue(Location("/valid"));
        QVERIFY(!writeRequest(path, 3, {}).valid);
        QVERIFY(!writeRequest("relative", "text", {}).valid);
        QVERIFY(writeRequest(path, QString::fromUtf8("text \xc3\xa9"), {}).valid);
        QCOMPARE(writeRequest(path, QString::fromUtf8("\xc3\xa9"), {}).data,
                 QByteArray("\xc3\xa9"));
        QVERIFY(!writeRequest(path, QString(QChar(0xd800)), {}).valid);
        QVERIFY(!writeRequest(path, QString(QChar(0xdc00)), {}).valid);
        for (const auto &mode : QVariantList{-1, 010000, 1.5, "600", true})
            QVERIFY(!writeRequest(path, "x", {{"mode", mode}}).valid);
        QVERIFY(writeRequest(path, "x", {{"mode", 0644}}).valid);
        QVERIFY(!writeRequest(path, "x", {{"lockFile", "relative"}}).valid);
        QVERIFY(!writeRequest(path, "x", {{"ifRevision", "absent"}}).valid);
        QVERIFY(!writeRequest(path, "x", {{"ifRevision", QVariant::fromValue(Revision())}}).valid);
        WriteRequest invalid;
        QCOMPARE(writeAtomic(invalid, startedChange()).value("code").toString(), "invalid");
    }
    void installedRevisionRetryAndFailure() {
        for (bool after : {false, true}) {
            for (int failures : {1, 2}) {
                for (bool durable : {false, true}) {
                    WriteFixture fixture(0);
                    bool swapped = false;
                    int looks = 0;
                    Sys::ScopedHook hook([&](const auto &call, auto phase) {
                        if (call.kind == Sys::CallKind::RenameAt && phase == Sys::Phase::After)
                            swapped = true;
                        if (!swapped)
                            return 0;
                        if (call.kind == Sys::CallKind::StatAt && (call.mask & STATX_SIZE) &&
                            call.path.isEmpty()) {
                            if (phase == Sys::Phase::Before)
                                ++looks;
                            if (looks <= failures &&
                                phase == (after ? Sys::Phase::After : Sys::Phase::Before))
                                return EACCES;
                        }
                        if (!durable && call.kind == Sys::CallKind::Sync &&
                            phase == Sys::Phase::Before)
                            return ENOSPC;
                        return 0;
                    });
                    const auto result = writeAtomic(fixture.request, startedChange());
                    QCOMPARE(result.value("status").toString(), "done");
                    QCOMPARE(result.value("durable").toBool(), durable);
                    QCOMPARE(looks, 2);
                    QCOMPARE(get(fixture.target), fixture.bytes);
                    if (failures == 2) {
                        QVERIFY(!result.contains("revision"));
                        QCOMPARE(result.value("code").toString(), "permission");
                        QCOMPARE(result.value("location").value<Location>(), fixture.request.path);
                        const auto unchecked =
                            writeRequest(QVariant::fromValue(fixture.request.path), "not written",
                                         {{"ifRevision", result.value("revision")}});
                        QVERIFY(!unchecked.valid);
                        QCOMPARE(writeAtomic(unchecked, startedChange()).value("code").toString(),
                                 "invalid");
                        QCOMPARE(get(fixture.target), fixture.bytes);
                    } else {
                        QCOMPARE(result.value("revision").value<Revision>(),
                                 diskRevision(fixture.target));
                        QCOMPARE(result.value("code").toString(),
                                 durable ? QString() : QString("no-space"));
                    }
                }
            }
        }
    }
    void missingRevisionFromJavaScriptIsInvalid() {
        WriteFixture fixture(0);
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import QtQml\nimport Fio\nQtObject {}", QUrl());
        std::unique_ptr<QObject> object(component.create());
        QVERIFY(object);
        auto files = engine.singletonInstance<Files *>("Fio", "Files");
        QVERIFY(files);
        engine.globalObject().setProperty("Files", engine.newQObject(files));
        engine.globalObject().setProperty("target", engine.toScriptValue(fixture.request.path));
        const auto setup = engine.evaluate(
            "var op = Files.writeAtomic(target, 'not written', {ifRevision: undefined});");
        QVERIFY2(!setup.isError(), qPrintable(setup.toString()));
        auto operation =
            qobject_cast<FileOperation *>(engine.globalObject().property("op").toQObject());
        QVERIFY(operation);
        QTRY_VERIFY(!operation->running());
        QCOMPARE(operation->result().value("code").toString(), "invalid");
        QCOMPARE(get(fixture.target), "old bytes");
        QTRY_COMPARE(DirectoryServices::instance()->changes->threads(), 0);
    }
    void permissionsMustSucceedWhenKept() {
        WriteFixture fixture(0);
        bool tried = false;
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (call.kind == Sys::CallKind::Permissions && phase == Sys::Phase::Before) {
                tried = true;
                return EPERM;
            }
            return 0;
        });
        const auto result = writeAtomic(fixture.request, startedChange());
        QVERIFY(tried);
        QCOMPARE(result.value("status").toString(), "failed");
        QCOMPARE(result.value("code").toString(), "permission");
        QCOMPARE(get(fixture.target), "old bytes");
        QVERIFY(result.value("places").toList().isEmpty());
    }
    void appearingTargetWithoutRevisionIsNotReplaced() {
        for (bool fallback : {false, true}) {
            WriteFixture fixture(fallback ? 5 : 1);
            bool published = false;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (fallback && call.kind == Sys::CallKind::RenameNoReplace &&
                    phase == Sys::Phase::Before)
                    return EINVAL;
                if (call.kind ==
                        (fallback ? Sys::CallKind::LinkAt : Sys::CallKind::RenameNoReplace) &&
                    phase == Sys::Phase::Before) {
                    published = fixture.interfere();
                }
                return 0;
            });
            const auto result = writeAtomic(fixture.request, startedChange());
            QVERIFY(published);
            QCOMPARE(result.value("status").toString(), "failed");
            QCOMPARE(result.value("code").toString(), "exists");
            QCOMPARE(get(fixture.target), "rival bytes");
            QVERIFY(result.value("places").toList().isEmpty());
        }
    }
#ifdef FIO_MOUNT_TESTS
    void nfsRevisionAllowsNextSave_data() {
        QTest::addColumn<bool>("absent");
        QTest::newRow("new") << false;
        QTest::newRow("must-be-absent") << true;
    }
    void nfsRevisionAllowsNextSave() {
        QFETCH(bool, absent);
        const auto root = qgetenv("FIO_TEST_NFS_ROOT");
        QTemporaryDir folder(QFile::decodeName(root) + "/writing-XXXXXX");
        QVERIFY(folder.isValid());
        const auto server =
            qEnvironmentVariable("FIO_TEST_NFS_EXPORT") + "/" + QFileInfo(folder.path()).fileName();
        const auto path = QVariant::fromValue(Location(folder.path()).child("target"));
        QVariantMap options;
        if (absent)
            options.insert("ifRevision", QVariant::fromValue(Revision::absent()));
        for (const auto &bytes : {QByteArray("first"), QByteArray("second"), QByteArray("third")}) {
            const auto result = writeAtomic(writeRequest(path, bytes, options), startedChange());
            QCOMPARE(result.value("code").toString(), "");
            QCOMPARE(result.value("status").toString(), "done");
            QCOMPARE(get(QFile::encodeName(server) + "/target"), bytes);
            QCOMPARE(QDir(server).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot),
                     QStringList{"target"});
            options.insert("ifRevision", result.value("revision"));
        }
    }
    void fatNewAndExisting() {
        const auto root = qgetenv("FIO_TEST_FAT_ROOT");
        QVERIFY(!root.isEmpty());
        const auto workspace = qgetenv("FIO_TEST_WORKSPACE");
        QVERIFY(!workspace.isEmpty() && root.startsWith(workspace + "/"));
        struct statfs filesystem{};
        QCOMPARE(::statfs(root.constData(), &filesystem), 0);
        QCOMPARE(filesystem.f_type, long(MSDOS_SUPER_MAGIC));
        for (bool existing : {false, true}) {
            QTemporaryDir folder(QFile::decodeName(root) + "/writing-XXXXXX");
            QVERIFY(folder.isValid());
            const auto target = QFile::encodeName(folder.path()) + "/target";
            if (existing)
                QVERIFY(put(target, "old bytes"));
            bool chmodCalled = false;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::Permissions && phase == Sys::Phase::Before) {
                    chmodCalled = true;
                    return EPERM;
                }
                return 0;
            });
            const auto request = writeRequest(QVariant::fromValue(Location::fromBytes(target)),
                                              QByteArray("FAT bytes"), {});
            const auto result = writeAtomic(request, startedChange());
            QCOMPARE(result.value("status").toString(), "done");
            QCOMPARE(get(target), "FAT bytes");
            QVERIFY(!chmodCalled);
            QCOMPARE(result.value("revision").value<Revision>(), diskRevision(target));
            struct stat facts{};
            QCOMPARE(::stat(target.constData(), &facts), 0);
            QCOMPARE(facts.st_mode & 07777, 0755);
            QVERIFY(result.value("places").toList().isEmpty());
        }
    }
#endif
    void newFileIsNotHeldByRemovedTemporary() {
        WriteFixture fixture(5);
        int unlinks = 0, held = 0;
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (phase != Sys::Phase::Before)
                return 0;
            if (call.kind == Sys::CallKind::RenameNoReplace)
                return EINVAL;
            if (call.kind == Sys::CallKind::UnlinkAt) {
                ++unlinks;
                const auto names = QDir("/proc/self/fd").entryInfoList(QDir::AllEntries);
                for (const auto &name : names)
                    held += QFile::encodeName(name.symLinkTarget()).endsWith("/" + call.path);
            }
            return 0;
        });
        const auto result = writeAtomic(fixture.request, startedChange());
        QCOMPARE(result.value("status").toString(), "done");
        QCOMPARE(unlinks, 1);
        QCOMPARE(held, 0);
        QCOMPARE(result.value("revision").value<Revision>(), diskRevision(fixture.target));
    }
    void lostNewLinkReportsChanged() {
        WriteFixture fixture(5);
        bool lost = false;
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::RenameNoReplace)
                return EINVAL;
            if (phase == Sys::Phase::After && call.kind == Sys::CallKind::LinkAt &&
                call.result == 0)
                lost = ::unlink(fixture.target.constData()) == 0;
            return 0;
        });
        const auto result = writeAtomic(fixture.request, startedChange());
        QVERIFY(lost);
        QCOMPARE(result.value("status").toString(), "failed");
        QCOMPARE(result.value("code").toString(), "changed");
        QVERIFY(result.value("places").toList().isEmpty());
        QVERIFY(!QFile::exists(QFile::decodeName(fixture.target)));
    }
    void lockPrecedesFollowingTargetLink() {
        WriteFixture fixture(2);
        const auto other = QFile::encodeName(fixture.folder.path()) + "/other";
        QVERIFY(put(other, "other bytes"));
        fixture.request.lock = Location(fixture.folder.path()).child(".lock");
        QProcess holder;
        holder.start("python3", {"-c",
                                 "import fcntl,os,sys\n"
                                 "with open(sys.argv[1], 'a') as f:\n"
                                 " fcntl.flock(f, fcntl.LOCK_EX)\n"
                                 " print('locked', flush=True)\n"
                                 " sys.stdin.readline()\n"
                                 " os.unlink(sys.argv[2])\n"
                                 " os.symlink('other',sys.argv[2])\n",
                                 fixture.request.lock.text(), QFile::decodeName(fixture.path)});
        QVERIFY(holder.waitForReadyRead(10000));
        QCOMPARE(holder.readAllStandardOutput().trimmed(), "locked");
        auto task = startedChange();
        std::atomic<bool> waiting = false;
        std::atomic<bool> ended = false;
        bool lookedBeforeLock = false;
        QVariantMap result;
        std::thread worker([&] {
            bool locked = false;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::Lock && phase == Sys::Phase::After) {
                    if (call.result == 0)
                        locked = true;
                    else
                        waiting = true;
                }
                if (call.kind == Sys::CallKind::StatAt && call.path == "link" && !locked)
                    lookedBeforeLock = true;
                return 0;
            });
            result = writeAtomic(fixture.request, task);
            ended = true;
        });
        const auto stop = qScopeGuard([&] {
            task->cancel();
            if (holder.state() != QProcess::NotRunning) {
                holder.write("\n");
                holder.waitForFinished(10000);
            }
            if (worker.joinable())
                worker.join();
        });
        QTRY_VERIFY(waiting.load());
        holder.write("\n");
        QVERIFY(holder.waitForFinished(10000));
        QCOMPARE(holder.exitCode(), 0);
        QTRY_VERIFY(ended.load());
        worker.join();
        QVERIFY(!lookedBeforeLock);
        QCOMPARE(result.value("status").toString(), "done");
        QCOMPARE(get(fixture.target), "old bytes");
        QCOMPARE(get(other), fixture.bytes);
        char link[16]{};
        QCOMPARE(::readlink(fixture.path.constData(), link, sizeof(link)), 5);
        QCOMPARE(QByteArray(link, 5), QByteArray("other"));
    }
    void changedAndNonFiles() {
        WriteFixture fixture(3);
        QVERIFY(put(fixture.target, "changed"));
        QCOMPARE(runWrite(fixture).result.value("code").toString(), "changed");
        QCOMPARE(get(fixture.target), "changed");
        fixture.request.revision = Revision::absent();
        QCOMPARE(runWrite(fixture).result.value("code").toString(), "changed");
        fixture.request.revision.reset();
        QVERIFY(QFile::remove(QFile::decodeName(fixture.target)));
        QCOMPARE(::mkfifo(fixture.target.constData(), 0600), 0);
        QCOMPARE(runWrite(fixture).result.value("code").toString(), "not-a-file");
        QVERIFY(QFile::remove(QFile::decodeName(fixture.target)));
        QVERIFY(QDir().mkdir(QFile::decodeName(fixture.target)));
        QCOMPARE(runWrite(fixture).result.value("code").toString(), "not-a-file");
        QVERIFY(QDir().rmdir(QFile::decodeName(fixture.target)));
        QCOMPARE(::symlink("target", fixture.target.constData()), 0);
        QCOMPARE(runWrite(fixture).result.value("code").toString(), "link-loop");
    }
    void writeProgressAndCancellation() {
        WriteFixture fixture(0);
        fixture.request.data = QByteArray(3 * 1024 * 1024, 'x');
        int writes = 0;
        int progress = 0;
        const auto task = startedChange();
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (call.kind == Sys::CallKind::Write && phase == Sys::Phase::After) {
                ++writes;
                if (writes == 1)
                    task->cancel();
            }
            return 0;
        });
        const auto result = writeAtomic(fixture.request, task, [&] { ++progress; });
        QCOMPARE(result.value("status").toString(), "cancelled");
        QCOMPARE(writes, 1);
        QVERIFY(progress > 0);
        QCOMPARE(get(fixture.target), "old bytes");
        QVERIFY(result.value("places").toList().isEmpty());
        const auto queued = startedChange();
        queued->cancel();
        QCOMPARE(writeAtomic(fixture.request, queued).value("status").toString(), "cancelled");
    }
    void shortWriteKeepsOldBytes() {
        WriteFixture fixture(0);
        QProcess child;
        child.start(QCoreApplication::applicationFilePath(),
                    {"--short-write-child", QFile::decodeName(fixture.target)});
        QVERIFY(child.waitForFinished(10000));
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        QCOMPARE(child.exitCode(), 0);
        QCOMPARE(get(fixture.target), "old bytes");
        QVERIFY(child.readAllStandardOutput().contains("short-write-kept-old"));
        QCOMPARE(QDir(fixture.folder.path())
                     .entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot),
                 QStringList{"target"});
    }
    void temporaryIdentityAndCleanupFailures() {
        for (int mode = 0; mode < 4; ++mode) {
            WriteFixture fixture(0);
            int file = -1;
            bool failed = false;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase == Sys::Phase::After && call.kind == Sys::CallKind::CreateAt &&
                    call.result >= 0)
                    file = int(call.result);
                if (phase != Sys::Phase::Before)
                    return 0;
                if (mode == 0 && call.kind == Sys::CallKind::StatAt && call.fd == file &&
                    call.flags & AT_EMPTY_PATH)
                    return EIO; // Both initial identity attempts fail.
                if (mode > 0 && call.kind == Sys::CallKind::Write) {
                    failed = true;
                    return EIO;
                }
                if (failed && mode == 1 && call.kind == Sys::CallKind::UnlinkAt)
                    return EACCES;
                if (failed && mode == 2 && call.kind == Sys::CallKind::StatAt &&
                    call.path.startsWith(".fio-"))
                    return EIO;
                if (failed && mode == 3 && call.kind == Sys::CallKind::StatAt &&
                    call.path.startsWith(".fio-")) {
                    const auto name = QFile::encodeName(fixture.folder.path()) + "/" + call.path;
                    ::unlink(name.constData());
                    put(name, "someone else");
                    failed = false;
                }
                return 0;
            });
            const auto result = writeAtomic(fixture.request, startedChange());
            QCOMPARE(result.value("status").toString(), "failed");
            QCOMPARE(get(fixture.target), "old bytes");
            QCOMPARE(result.value("places").toList().size(), 1);
            if (mode == 3)
                QCOMPARE(get(result.value("places").toList().first().value<Location>().bytes()),
                         "someone else");
        }
    }
    void folderSyncFailureAndSwapError() {
        for (bool rename : {false, true}) {
            WriteFixture fixture(0);
            bool swapped = false;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::RenameAt && phase == Sys::Phase::After) {
                    swapped = true;
                    return rename ? EIO : 0;
                }
                if (!rename && swapped && call.kind == Sys::CallKind::Sync &&
                    phase == Sys::Phase::Before)
                    return EIO;
                return 0;
            });
            const auto result = writeAtomic(fixture.request, startedChange());
            QCOMPARE(result.value("status").toString(), "done");
            QCOMPARE(result.value("durable").toBool(), rename);
            QCOMPARE(result.value("code").toString(), rename ? QString() : QString("unavailable"));
            QCOMPARE(get(fixture.target), fixture.bytes);
        }
    }
    void reconciliationFailureNeverRollsBack() {
        for (bool effect : {false, true}) {
            for (int failedLookup = 0; failedLookup < 4; ++failedLookup) {
                WriteFixture fixture(0);
                bool swapError = false;
                int lookup = 0;
                bool injected = false;
                Sys::ScopedHook hook([&](const auto &call, auto phase) {
                    if (call.kind == Sys::CallKind::RenameAt &&
                        phase == (effect ? Sys::Phase::After : Sys::Phase::Before)) {
                        swapError = true;
                        return EIO;
                    }
                    if (swapError && call.kind == Sys::CallKind::StatAt &&
                        phase == Sys::Phase::Before && lookup++ == failedLookup) {
                        injected = true;
                        return EIO;
                    }
                    return 0;
                });
                const auto result = writeAtomic(fixture.request, startedChange());
                QVERIFY(injected);
                QCOMPARE(get(fixture.target), effect ? fixture.bytes : QByteArray("old bytes"));
                if (effect)
                    QCOMPARE(result.value("status").toString(), "done");
                if (result.value("status").toString() != "done")
                    QCOMPARE(result.value("code").toString(), "unknown");
                if (!effect) {
                    const auto names =
                        QDir(fixture.folder.path())
                            .entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot);
                    for (const auto &name : names)
                        if (name.startsWith(".fio-"))
                            QVERIFY(result.value("places").toList().contains(
                                QVariant::fromValue(Location(fixture.folder.path()).child(name))));
                }
            }
        }
    }
    void lockContentionIsNotProgress() {
        WriteFixture fixture(0);
        fixture.request.lock = Location(fixture.folder.path()).child(".lock");
        int progress = 0;
        int attempts = 0;
        int beforeFirst = -1;
        int beforeSecond = -1;
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (call.kind != Sys::CallKind::Lock || phase != Sys::Phase::Before)
                return 0;
            if (++attempts == 1) {
                beforeFirst = progress;
                return EAGAIN;
            }
            beforeSecond = progress;
            return EIO;
        });
        const auto result = writeAtomic(fixture.request, startedChange(), [&] { ++progress; });
        QCOMPARE(result.value("status").toString(), "failed");
        QCOMPARE(attempts, 2);
        QCOMPARE(beforeFirst, beforeSecond);
        QCOMPARE(get(fixture.target), "old bytes");
    }
    void unknownSwapLeavesEveryNameAlone() {
        for (bool fallback : {false, true}) {
            WriteFixture fixture(fallback ? 5 : 0);
            bool swapped = false;
            bool removed = false;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (fallback && call.kind == Sys::CallKind::RenameNoReplace &&
                    phase == Sys::Phase::Before)
                    return EINVAL;
                if (call.kind == (fallback ? Sys::CallKind::LinkAt : Sys::CallKind::RenameAt) &&
                    phase == Sys::Phase::After) {
                    swapped = true;
                    return EIO;
                }
                if (swapped && call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::Before)
                    return EIO;
                if (swapped && call.kind == Sys::CallKind::UnlinkAt)
                    removed = true;
                return 0;
            });
            const auto result = writeAtomic(fixture.request, startedChange());
            QCOMPARE(result.value("status").toString(), "failed");
            QCOMPARE(result.value("code").toString(), "unknown");
            QCOMPARE(get(fixture.target), fixture.bytes);
            QVERIFY(!removed);
        }
    }
    void flockMatchesPythonAndReleasesOnFailure() {
        WriteFixture fixture(0);
        const auto lock = QFile::encodeName(fixture.folder.path()) + "/.bookmarks.lock";
        fixture.request.lock = Location::fromBytes(lock);
        QProcess python;
        python.start("python3", {"-c",
                                 "import fcntl,sys\n"
                                 "with open(sys.argv[1], 'a') as f:\n"
                                 " fcntl.flock(f, fcntl.LOCK_EX)\n"
                                 " print('locked', flush=True)\n"
                                 " sys.stdin.readline()\n",
                                 QFile::decodeName(lock)});
        const auto stop = qScopeGuard([&] {
            python.write("\n");
            python.waitForBytesWritten(1000);
            python.waitForFinished(10000);
        });
        QVERIFY(python.waitForReadyRead(10000));
        QCOMPARE(python.readAllStandardOutput().trimmed(), "locked");
        const auto task = startedChange();
        bool blocked = false;
        {
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::Lock && phase == Sys::Phase::After &&
                    call.result < 0) {
                    blocked = true;
                    task->cancel();
                }
                return 0;
            });
            const auto result = writeAtomic(fixture.request, task);
            QCOMPARE(result.value("status").toString(), "cancelled");
        }
        QVERIFY(blocked);
        QCOMPARE(get(fixture.target), "old bytes");
        python.write("\n");
        QVERIFY(python.waitForFinished(10000));
        QCOMPARE(python.exitCode(), 0);
        const auto result = runWrite(fixture).result;
        QCOMPARE(result.value("status").toString(), "done");
        QVERIFY(QFile::exists(QFile::decodeName(lock)));
        for (bool after : {false, true}) {
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                return call.kind == Sys::CallKind::Lock &&
                               phase == (after ? Sys::Phase::After : Sys::Phase::Before)
                           ? EIO
                           : 0;
            });
            QCOMPARE(writeAtomic(fixture.request, startedChange()).value("status").toString(),
                     "failed");
            Descriptor check(::open(lock.constData(), O_RDWR | O_CLOEXEC));
            QVERIFY(check.get() >= 0);
            QCOMPARE(::flock(check.get(), LOCK_EX | LOCK_NB), 0);
        }
    }
    void makePathComponentsAndCancellation() {
        QTemporaryDir folder;
        const Location root(folder.path());
        const auto deep = root.child("one").child("two").child("three");
        const auto made = makePath(deep, startedChange());
        QCOMPARE(made.value("status").toString(), "done");
        QCOMPARE(made.value("real").value<Location>(), deep);
        QCOMPARE(makePath(deep, startedChange()).value("status").toString(), "done");
        QCOMPARE(::symlink("one", (root.bytes() + "/link").constData()), 0);
        QCOMPARE(makePath(root.child("link").child("four"), startedChange())
                     .value("real")
                     .value<Location>(),
                 root.child("one").child("four"));
        const auto task = startedChange();
        {
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::MakeDirectoryAt && phase == Sys::Phase::After)
                    task->cancel();
                return 0;
            });
            QCOMPARE(
                makePath(root.child("first").child("not-made"), task).value("status").toString(),
                "cancelled");
        }
        QVERIFY(QDir(root.child("first").text()).exists());
        QVERIFY(!QDir(root.child("first").child("not-made").text()).exists());
        QVERIFY(put(root.bytes() + "/file", "guard"));
        QCOMPARE(makePath(root.child("file").child("x"), startedChange()).value("code").toString(),
                 "not-a-folder");
        QCOMPARE(makePath({}, startedChange()).value("code").toString(), "invalid");
    }
    void makePathSystemFailures() {
        QList<ObservedCall> calls;
        {
            QTemporaryDir folder;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase == Sys::Phase::Before)
                    calls.append({call.kind, false});
                else
                    calls.last().after = true;
                return 0;
            });
            QCOMPARE(makePath(Location(folder.path()).child("a").child("b"), startedChange())
                         .value("status")
                         .toString(),
                     "done");
        }
        for (int selected = 0; selected < calls.size(); ++selected) {
            for (const auto phase : {Sys::Phase::Before, Sys::Phase::After}) {
                QTemporaryDir folder;
                const auto path = Location(folder.path()).child("a").child("b");
                int current = -1;
                bool fired = false;
                QList<int> unclosed;
                QVariantMap result;
                {
                    Sys::ScopedHook hook([&](const auto &call, auto at) {
                        if (at == Sys::Phase::Before)
                            ++current;
                        if (current != selected || phase != at)
                            return 0;
                        fired = true;
                        if (at == Sys::Phase::After && returnsDescriptor(call.kind) &&
                            call.result >= 0)
                            ::close(int(call.result));
                        if (at == Sys::Phase::Before && call.kind == Sys::CallKind::Close)
                            unclosed.append(call.fd);
                        return EIO;
                    });
                    result = makePath(path, startedChange());
                }
                for (int fd : unclosed)
                    ::close(fd);
                QVERIFY(fired);
                if (result.value("status").toString() == "done") {
                    QVERIFY(QDir(path.text()).exists());
                    QCOMPARE(result.value("real").value<Location>(), path);
                } else {
                    QCOMPARE(result.value("status").toString(), "failed");
                    QVERIFY(!result.value("code").toString().isEmpty());
                }
            }
        }
    }
    void reconcileStatesAndFreshness() {
        QTemporaryDir folder;
        const Location root(folder.path());
        QVERIFY(put(root.bytes() + "/old", "bytes"));
        auto old = Place::open(root.child("old"));
        auto next = Place::open(root.child("new"));
        Descriptor item(Sys::openAt(old.folder.get(), old.name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
        const auto own = openedIdentity(item.get());
        QVERIFY(own);
        QCOMPARE(reconcile(old, next, *own, 0), Reconciled::Old);
        QCOMPARE(::linkat(old.folder.get(), old.name.constData(), next.folder.get(),
                          next.name.constData(), 0),
                 0);
        QCOMPARE(reconcile(old, next, *own, 0), Reconciled::Both);
        QCOMPARE(::unlinkat(old.folder.get(), old.name.constData(), 0), 0);
        QCOMPARE(reconcile(old, next, *own, 0), Reconciled::New);
        QCOMPARE(::unlinkat(next.folder.get(), next.name.constData(), 0), 0);
        QCOMPARE(reconcile(old, next, *own, 0), Reconciled::Neither);
        bool forced = false;
        Sys::ScopedHook hook([&](const auto &call, auto phase) {
            if (call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::Before) {
                forced = bool(call.flags & AT_STATX_FORCE_SYNC);
                return EIO;
            }
            return 0;
        });
        QCOMPARE(reconcile(old, next, *own, 0), Reconciled::Unknown);
        QVERIFY(forced);
    }
    void fallbackPinsItemAndKeepsExistingHardLink() {
        for (bool preexisting : {false, true}) {
            QTemporaryDir folder;
            const Location root(folder.path());
            QVERIFY(put(root.bytes() + "/old", "original"));
            auto old = Place::open(root.child("old"));
            auto next = Place::open(root.child("new"));
            Descriptor item(
                Sys::openAt(old.folder.get(), old.name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
            if (preexisting)
                QCOMPARE(::linkat(old.folder.get(), "old", next.folder.get(), "new", 0), 0);
            bool replaced = false;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase != Sys::Phase::Before)
                    return 0;
                if (call.kind == Sys::CallKind::RenameNoReplace)
                    return EINVAL;
                if (!preexisting && call.kind == Sys::CallKind::LinkAt) {
                    replaced = true;
                    ::renameat(old.folder.get(), "old", old.folder.get(), "saved");
                    put(root.bytes() + "/old", "unrelated");
                }
                return 0;
            });
            const auto result = renameNoReplace(item, old, next);
            QCOMPARE(get(root.bytes() + "/new"), "original");
            if (preexisting) {
                QCOMPARE(result.error, EEXIST);
                QCOMPARE(result.places, Reconciled::Both);
                QCOMPARE(get(root.bytes() + "/old"), "original");
            } else {
                QVERIFY(replaced);
                QCOMPARE(result.error, 0);
                QCOMPARE(result.places, Reconciled::New);
                QCOMPARE(get(root.bytes() + "/old"), "unrelated");
                QCOMPARE(get(root.bytes() + "/saved"), "original");
            }
        }
    }
    void fallbackWithoutHardLinksIsUnsupported() {
        for (const int error : {EPERM, EOPNOTSUPP, EMLINK}) {
            WriteFixture fixture(5);
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase != Sys::Phase::Before)
                    return 0;
                if (call.kind == Sys::CallKind::RenameNoReplace)
                    return EINVAL;
                return call.kind == Sys::CallKind::LinkAt ? error : 0;
            });
            const auto result = writeAtomic(fixture.request, startedChange());
            QCOMPARE(result.value("status").toString(), "failed");
            QCOMPARE(result.value("code").toString(), "unsupported");
            QVERIFY(!QFile::exists(QFile::decodeName(fixture.target)));
            QVERIFY(result.value("places").toList().isEmpty());
        }
    }
    void linkTargetWithSlashIsNoFile() {
        for (const bool existing : {true, false}) {
            QTemporaryDir folder;
            const auto root = QFile::encodeName(folder.path());
            if (existing)
                QVERIFY(put(root + "/target", "old bytes"));
            QCOMPARE(::symlink("target/", (root + "/link").constData()), 0);
            const auto before = QDir(folder.path()).entryList(QDir::AllEntries | QDir::System);
            const auto request = writeRequest(
                QVariant::fromValue(Location::fromBytes(root + "/link")), QByteArray("new"), {});
            const auto result = writeAtomic(request, startedChange());
            QCOMPARE(result.value("status").toString(), "failed");
            QCOMPARE(result.value("code").toString(), "not-a-file");
            QCOMPARE(get(root + "/target"), QByteArray(existing ? "old bytes" : ""));
            QCOMPARE(QDir(folder.path()).entryList(QDir::AllEntries | QDir::System), before);
        }
    }
    void newModeRawNamesAndLinks() {
        QTemporaryDir folder;
        const auto root = QFile::encodeName(folder.path()) + "/raw-\xff";
        QCOMPARE(::mkdir(root.constData(), 0700), 0);
        const auto target = root + "/target";
        const auto link = root + "/link";
        QCOMPARE(::symlink("target", link.constData()), 0);
        const auto request = writeRequest(QVariant::fromValue(Location::fromBytes(link)),
                                          QString::fromUtf8("\xc3\xa9"), {{"mode", 0644}});
        const auto result = writeAtomic(request, startedChange());
        QCOMPARE(result.value("status").toString(), "done");
        QCOMPARE(get(target), QByteArray("\xc3\xa9"));
        struct stat facts{};
        QCOMPARE(::stat(target.constData(), &facts), 0);
        QCOMPARE(facts.st_mode & 0777, 0644);
        QVERIFY(result.value("revision").value<Revision>().valid());
        QCOMPARE(::unlink(link.constData()), 0);
        QCOMPARE(::unlink(target.constData()), 0);
        QCOMPARE(::rmdir(root.constData()), 0);
    }
};

static int shortWriteChild(const QString &path) {
    std::signal(SIGXFSZ, SIG_IGN);
    const rlimit limit{3, 3};
    if (::setrlimit(RLIMIT_FSIZE, &limit))
        return 1;
    bool shortWrite = false;
    bool failedWrite = false;
    Sys::ScopedHook hook([&](const auto &call, auto phase) {
        if (call.kind == Sys::CallKind::Write && phase == Sys::Phase::After) {
            shortWrite |= call.result == 3;
            failedWrite |= call.result == -1;
        }
        return 0;
    });
    const auto request = writeRequest(path, QByteArray("longer"), {});
    const auto result = writeAtomic(request, startedChange());
    if (!shortWrite || !failedWrite || result.value("status").toString() != "failed")
        return 2;
    puts("short-write-kept-old");
    return 0;
}
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().contains("--short-write-child"))
        return shortWriteChild(app.arguments().last());
    WritingTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_writing.moc"
