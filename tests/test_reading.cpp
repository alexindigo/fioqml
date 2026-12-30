// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/operationresult.h"
#include "core/place.h"
#include "core/revision.h"
#include "core/sys.h"
#include "directory/directoryservices.h"
#include "directory/watchsupport.h"
#include "io/reading.h"
#include "qml/files.h"
#include <QQmlComponent>
#include <QQmlEngine>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>
#include <atomic>
#include <condition_variable>
#include <fcntl.h>
#include <future>
#include <limits>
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

static bool writeBytes(const Location &path, const QByteArray &bytes) {
    Descriptor file(
        ::open(path.bytes().constData(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600));
    return file.get() >= 0 &&
           ::write(file.get(), bytes.constData(), size_t(bytes.size())) == bytes.size();
}

static QByteArray binaryBytes() {
    QByteArray bytes;
    for (int value = 0; value < 256; ++value)
        bytes.append(char(value));
    return bytes;
}

static QVariantMap read(const Location &path, quint64 offset = 0, int maximum = 4096,
                        bool text = false) {
    return worker([&] {
        return readFile(readRequest(QVariant::fromValue(path), offset, maximum, text),
                        std::make_shared<Task>());
    });
}

struct ReadingGate {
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

static Files *qmlFiles(QQmlEngine &engine) {
    QQmlComponent component(&engine);
    component.setData("import QtQml\nimport Fio\nQtObject {}", QUrl());
    std::unique_ptr<QObject> object(component.create());
    if (!object)
        return nullptr;
    auto files = engine.singletonInstance<Files *>("Fio", "Files");
    engine.globalObject().setProperty("Files", engine.newQObject(files));
    return files;
}

class ReadingTest : public QObject {
    Q_OBJECT
private slots:
    void arguments_data() {
        QTest::addColumn<QVariant>("offset");
        QTest::addColumn<QVariant>("maximum");
        QTest::addColumn<bool>("valid");
        QTest::newRow("zero") << QVariant(0) << QVariant(1) << true;
        QTest::newRow("largest") << QVariant::fromValue(quint64(1) << 53)
                                 << QVariant(64 * 1024 * 1024) << true;
        QTest::newRow("double") << QVariant(12.0) << QVariant(4.0) << true;
        QTest::newRow("float") << QVariant(12.0f) << QVariant(4.0f) << true;
        QTest::newRow("negative") << QVariant(-1) << QVariant(1) << false;
        QTest::newRow("fractional") << QVariant(0.5) << QVariant(1) << false;
        QTest::newRow("too-large-integer")
            << QVariant::fromValue((quint64(1) << 53) + 1) << QVariant(1) << false;
        QTest::newRow("too-large-double") << QVariant(9007199254740994.0) << QVariant(1) << false;
        QTest::newRow("infinity") << QVariant(std::numeric_limits<double>::infinity())
                                  << QVariant(1) << false;
        QTest::newRow("nan") << QVariant(std::numeric_limits<double>::quiet_NaN()) << QVariant(1)
                             << false;
        QTest::newRow("string") << QVariant("1") << QVariant(1) << false;
        QTest::newRow("bool") << QVariant(true) << QVariant(1) << false;
        QTest::newRow("null") << QVariant() << QVariant(1) << false;
        QTest::newRow("empty-limit") << QVariant(0) << QVariant(0) << false;
        QTest::newRow("negative-limit") << QVariant(0) << QVariant(-1) << false;
        QTest::newRow("fractional-limit") << QVariant(0) << QVariant(1.5) << false;
        QTest::newRow("large-limit") << QVariant(0) << QVariant(64 * 1024 * 1024 + 1) << false;
        QTest::newRow("string-limit") << QVariant(0) << QVariant("4") << false;
    }

    void arguments() {
        QFETCH(QVariant, offset);
        QFETCH(QVariant, maximum);
        QFETCH(bool, valid);
        const auto request = readRequest(QString("/file"), offset, maximum, false);
        QCOMPARE(request.valid, valid);
        if (valid) {
            QCOMPARE(request.offset, offset.toULongLong());
            QCOMPARE(request.maximum, maximum.toLongLong());
        } else {
            const auto result = worker([&] { return readFile(request, std::make_shared<Task>()); });
            QCOMPARE(result.value("code").toString(), "invalid");
        }
        QVERIFY(!readRequest(QString("relative"), 0, 1, false).valid);
    }

    void bytePieces_data() {
        QTest::addColumn<quint64>("offset");
        QTest::addColumn<int>("maximum");
        QTest::newRow("whole") << quint64(0) << 1024;
        QTest::newRow("prefix") << quint64(0) << 5;
        QTest::newRow("middle") << quint64(30) << 17;
        QTest::newRow("exact-end") << quint64(250) << 6;
        QTest::newRow("end") << quint64(256) << 1;
        QTest::newRow("past-end") << (quint64(1) << 53) << 64;
    }

    void bytePieces() {
        QFETCH(quint64, offset);
        QFETCH(int, maximum);
        QTemporaryDir folder;
        const Location path(folder.filePath("binary"));
        const auto bytes = binaryBytes();
        QVERIFY(writeBytes(path, bytes));
        const auto result = read(path, offset, maximum);
        QCOMPARE(result.value("status").toString(), "done");
        QCOMPARE(result.value("data").toByteArray(),
                 offset < 256 ? bytes.mid(qsizetype(offset), maximum) : QByteArray());
        QCOMPARE(result.value("atEnd").toBool(), offset + quint64(maximum) >= 256);
        QVERIFY(result.value("revision").value<Revision>().valid());
        QVERIFY(!result.value("location").value<Location>().valid());
    }

    void allocationEmptyAndLargeSparseFile() {
        QTemporaryDir folder;
        const Location path(folder.filePath("file"));
        QVERIFY(writeBytes(path, "tiny"));
        auto result = read(path, 0, 64 * 1024 * 1024);
        const auto bytes = result.value("data").toByteArray();
        QCOMPARE(bytes, "tiny");
        QVERIFY(bytes.capacity() <= 5);
        QVERIFY(writeBytes(path, {}));
        result = read(path);
        QVERIFY(result.value("data").toByteArray().isEmpty());
        QVERIFY(result.value("atEnd").toBool());
        result = read(path, 0, 10, true);
        QCOMPARE(result.value("status").toString(), "done");
        QCOMPARE(result.value("text").toString(), "");
        QVERIFY(!result.value("truncated").toBool());
        QVERIFY(worker([&] {
            Descriptor fd(::open(path.bytes().constData(), O_WRONLY));
            return ::ftruncate(fd.get(), off_t(1024) * 1024 * 1024) == 0;
        }));
        result = read(path, 0, 64 * 1024 * 1024);
        QCOMPARE(result.value("data").toByteArray().size(), 64 * 1024 * 1024);
        QVERIFY(!result.value("atEnd").toBool());
        QCOMPARE(result.value("status").toString(), "done");
    }

    void strictText_data() {
        QTest::addColumn<QByteArray>("bytes");
        QTest::addColumn<bool>("truncated");
        QTest::addColumn<bool>("valid");
        QTest::addColumn<QString>("text");
        QTest::newRow("empty") << QByteArray() << false << true << QString();
        QTest::newRow("ascii") << QByteArray("hi\n") << false << true << QString("hi\n");
        QTest::newRow("utf8") << QByteArray::fromHex("c2a2e282acf09f9880") << false << true
                              << QString::fromUcs4(U"\u00a2\u20ac\U0001f600");
        QTest::newRow("bom") << QByteArray::fromHex("efbbbf78") << false << true
                             << (QString(QChar::ByteOrderMark) + "x");
        QTest::newRow("nul") << QByteArray("a\0b", 3) << false << false << QString();
        QTest::newRow("nul-cut") << QByteArray("\0", 1) << true << false << QString();
        QTest::newRow("invalid") << QByteArray::fromHex("ff") << false << false << QString();
        QTest::newRow("overlong") << QByteArray::fromHex("c080") << true << false << QString();
        QTest::newRow("surrogate") << QByteArray::fromHex("eda080") << false << false << QString();
        QTest::newRow("above-unicode")
            << QByteArray::fromHex("f4908080") << true << false << QString();
        QTest::newRow("stray-continuation")
            << QByteArray::fromHex("80") << true << false << QString();
        QTest::newRow("invalid-before-tail")
            << QByteArray::fromHex("ff61e2") << true << false << QString();
        for (const auto &hex : {"61c2", "61e2", "61e282", "61f0", "61f09f", "61f09f98"}) {
            QTest::newRow(hex) << QByteArray::fromHex(hex) << true << true << QString("a");
            QTest::newRow((QByteArray(hex) + "-eof").constData())
                << QByteArray::fromHex(hex) << false << false << QString();
        }
        for (const auto &hex : {"e080", "eda0", "f080", "f490", "c0", "f5", "e241"}) {
            QTest::newRow(hex) << QByteArray::fromHex(hex) << true << false << QString();
        }
    }

    void strictText() {
        QFETCH(QByteArray, bytes);
        QFETCH(bool, truncated);
        QFETCH(bool, valid);
        QFETCH(QString, text);
        const auto answer = decodeText(bytes, truncated);
        QCOMPARE(answer.has_value(), valid);
        if (valid)
            QCOMPARE(*answer, text);
        if (bytes.isEmpty())
            return;
        QTemporaryDir folder;
        const Location path(folder.filePath("text"));
        QVERIFY(writeBytes(path, bytes + (truncated ? "Z" : "")));
        const auto result = read(path, 0, int(bytes.size()), true);
        QCOMPARE(result.value("status").toString(), valid ? "done" : "failed");
        if (valid) {
            QCOMPARE(result.value("text").toString(), text);
            QCOMPARE(result.value("truncated").toBool(), truncated);
        } else {
            QCOMPARE(result.value("code").toString(), "not-text");
        }
    }

    void linksNonFilesAndRawNames() {
        QTemporaryDir folder;
        const Location base(folder.path());
        const auto file = appendName(base, "\xff");
        const auto rawCleanup = qScopeGuard([&] { ::unlink(file.bytes().constData()); });
        const auto link = base.child("link");
        QVERIFY(worker([&] {
            Descriptor fd(::open(file.bytes().constData(), O_CREAT | O_WRONLY, 0600));
            return fd.get() >= 0 && ::write(fd.get(), "raw", 3) == 3 &&
                   ::symlink("\xff", link.bytes().constData()) == 0;
        }));
        const auto first = read(file);
        const auto via = read(link);
        QCOMPARE(via.value("data").toByteArray(), "raw");
        QCOMPARE(first.value("revision"), via.value("revision"));
        QVERIFY(::mkfifo(base.child("pipe").bytes().constData(), 0600) == 0);
        QCOMPARE(read(base.child("pipe")).value("code").toString(), "not-a-file");
        QCOMPARE(read(base).value("code").toString(), "not-a-file");
        QVERIFY(::symlink("missing", base.child("broken").bytes().constData()) == 0);
        QCOMPARE(read(base.child("broken")).value("code").toString(), "missing");
        QVERIFY(writeBytes(file, "revised target"));
        const auto changed = read(link);
        QVERIFY(changed.value("revision") != via.value("revision"));
        QCOMPARE(changed.value("data").toByteArray(), "revised target");
    }

    void onlyFilesAreOpenedForReading() {
        QTemporaryDir folder;
        const Location base(folder.path());
        const auto file = base.child("file"), link = base.child("link");
        QVERIFY(writeBytes(file, "bytes"));
        QCOMPARE(::symlink("/dev/null", link.bytes().constData()), 0);
        QCOMPARE(::mkfifo(base.child("pipe").bytes().constData(), 0600), 0);
        for (const auto &path : {Location("/dev/null"), link, base.child("pipe"), base, file}) {
            int opened = 0;
            const auto result = worker([&] {
                Sys::ScopedHook hook([&](const auto &call, auto phase) {
                    if (phase == Sys::Phase::Before && call.kind == Sys::CallKind::Open)
                        opened += !(call.flags & O_PATH);
                    return 0;
                });
                return readFile(readRequest(QVariant::fromValue(path), 0, 4096, false),
                                std::make_shared<Task>());
            });
            QCOMPARE(result.value("code").toString(), path == file ? "" : "not-a-file");
            QCOMPARE(opened, path == file ? 1 : 0);
        }
    }

    void filesThatSaySizeZero() {
        const Location path("/proc/self/mountinfo");
        QFile file(path.text());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto expected = file.readAll();
        QVERIFY(expected.size() > 200);
        auto result = read(path, 0, 1024 * 1024);
        QCOMPARE(result.value("status").toString(), "done");
        QCOMPARE(result.value("data").toByteArray(), expected);
        QVERIFY(result.value("atEnd").toBool());
        result = read(path, 0, 1024 * 1024, true);
        QCOMPARE(result.value("text").toString(), QString::fromUtf8(expected));
        QVERIFY(!result.value("truncated").toBool());
        QByteArray pieces;
        for (;;) {
            result = read(path, quint64(pieces.size()), 100);
            QCOMPARE(result.value("status").toString(), "done");
            const auto piece = result.value("data").toByteArray();
            pieces += piece;
            if (result.value("atEnd").toBool())
                break;
            QCOMPARE(piece.size(), 100);
        }
        QCOMPARE(pieces, expected);
    }

    void unknownSizeGrowsToTheLimit() {
        QTemporaryDir folder;
        const Location path(folder.filePath("file"));
        const QByteArray bytes(3 * 1024 * 1024 + 7, 'x');
        QVERIFY(writeBytes(path, bytes));
        for (const int maximum : {4 * 1024 * 1024, 2 * 1024 * 1024}) {
            qsizetype largest = 0, before = 0;
            const auto result = worker([&] {
                Sys::ScopedHook hook([&](const auto &call, auto phase) {
                    if (call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::After)
                        static_cast<struct statx *>(call.output)->stx_size = 0;
                    if (call.kind == Sys::CallKind::Read && phase == Sys::Phase::After) {
                        largest = std::max(largest, qsizetype(call.result));
                        before += call.result;
                    }
                    return 0;
                });
                return readFile(readRequest(QVariant::fromValue(path), 0, maximum, false),
                                std::make_shared<Task>());
            });
            QCOMPARE(result.value("status").toString(), "done");
            QCOMPARE(result.value("data").toByteArray(), bytes.first(qMin(bytes.size(), maximum)));
            QCOMPARE(result.value("atEnd").toBool(), maximum > bytes.size());
            QVERIFY(largest <= 1024 * 1024);
        }
        const auto end = worker([&] {
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::After)
                    static_cast<struct statx *>(call.output)->stx_size = 0;
                return 0;
            });
            return readFile(readRequest(QVariant::fromValue(path), quint64(1) << 53, 10, false),
                            std::make_shared<Task>());
        });
        QCOMPARE(end.value("status").toString(), "done");
        QVERIFY(end.value("data").toByteArray().isEmpty());
        QVERIFY(end.value("atEnd").toBool());
    }

    void retryRevision_data() {
        QTest::addColumn<bool>("twice");
        QTest::newRow("once") << false;
        QTest::newRow("twice") << true;
    }

    void retryRevision() {
        QFETCH(bool, twice);
        QTemporaryDir folder;
        const Location file(folder.filePath("file"));
        QVERIFY(writeBytes(file, "old"));
        int stats = 0;
        int opens = 0;
        const auto result = worker([&] {
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase != Sys::Phase::Before)
                    return 0;
                if (call.kind == Sys::CallKind::Open)
                    ++opens;
                if (call.kind == Sys::CallKind::StatAt && (++stats == 2 || (twice && stats == 4)))
                    return writeBytes(file, stats == 2 ? "second" : "third version") ? 0 : EIO;
                return 0;
            });
            return readFile(readRequest(QVariant::fromValue(file), 0, 4096, false),
                            std::make_shared<Task>());
        });
        QCOMPARE(opens, 4);
        QCOMPARE(stats, 4);
        QCOMPARE(result.value("status").toString(), twice ? "failed" : "done");
        if (twice)
            QCOMPARE(result.value("code").toString(), "changed");
        else
            QCOMPARE(result.value("data").toByteArray(), "second");
    }

    void replacementBetweenPieces() {
        QTemporaryDir folder;
        const Location path(folder.filePath("file"));
        const Location other(folder.filePath("other"));
        QVERIFY(writeBytes(path, "first bytes"));
        auto first = read(path, 0, 5);
        QVERIFY(writeBytes(other, "second bytes"));
        QVERIFY(::rename(other.bytes().constData(), path.bytes().constData()) == 0);
        auto second = read(path, 5, 4096);
        QCOMPARE(first.value("data").toByteArray(), "first");
        QCOMPARE(second.value("data").toByteArray(), "d bytes");
        QVERIFY(first.value("revision") != second.value("revision"));
    }

    void syscallErrorsAndInterruption() {
        QTemporaryDir folder;
        const Location path(folder.filePath("file"));
        QVERIFY(writeBytes(path, "bytes"));
        for (const auto kind : {Sys::CallKind::Open, Sys::CallKind::StatAt, Sys::CallKind::Seek,
                                Sys::CallKind::Read}) {
            const auto result = worker([&] {
                Sys::ScopedHook hook([&](const auto &call, auto phase) {
                    return phase == Sys::Phase::Before && call.kind == kind ? EACCES : 0;
                });
                return readFile(readRequest(QVariant::fromValue(path), 0, 100, false),
                                std::make_shared<Task>(), [] { errno = EIO; });
            });
            QCOMPARE(result.value("code").toString(), "permission");
        }
        const auto incomplete = worker([&] {
            Sys::ScopedHook hook([](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::After)
                    static_cast<struct statx *>(call.output)->stx_mask &= ~STATX_CTIME;
                return 0;
            });
            return readFile(readRequest(QVariant::fromValue(path), 0, 100, false),
                            std::make_shared<Task>());
        });
        QCOMPARE(incomplete.value("code").toString(), "unavailable");
        const auto interrupted = worker([&] {
            bool once = false;
            int reports = 0;
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::Read && phase == Sys::Phase::Before && !once) {
                    once = true;
                    return EINTR;
                }
                return 0;
            });
            auto result = readFile(readRequest(QVariant::fromValue(path), 0, 100, false),
                                   std::make_shared<Task>(), [&] {
                                       ++reports;
                                       errno = EIO;
                                   });
            result.insert("reports", reports);
            return result;
        });
        QCOMPARE(interrupted.value("data").toByteArray(), "bytes");
        QCOMPARE(interrupted.value("reports").toInt(), 6);
    }

    void cancelBetweenPieces() {
        QTemporaryDir folder;
        const Location path(folder.filePath("file"));
        QVERIFY(writeBytes(path, QByteArray(3 * 1024 * 1024, 'x')));
        auto task = std::make_shared<Task>();
        int reads = 0;
        const auto result = worker([&] {
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::Read && phase == Sys::Phase::After) {
                    ++reads;
                    task->cancel();
                }
                return 0;
            });
            return readFile(readRequest(QVariant::fromValue(path), 0, 4 * 1024 * 1024, false),
                            task);
        });
        QCOMPARE(result.value("status").toString(), "cancelled");
        QCOMPARE(reads, 1);
        QCOMPARE(task->state().result.value("status").toString(), "cancelled");
    }

    void progressKeepsWorkingReadAlive() {
        QTemporaryDir folder;
        const Location path(folder.filePath("file"));
        QVERIFY(writeBytes(path, QByteArray(3 * 1024 * 1024, 'x')));
        auto now = std::make_shared<std::atomic<qint64>>(0);
        auto gate = std::make_shared<ReadingGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        ReadPool pool([now] { return now->load(); }, {});
        const auto request = readRequest(QVariant::fromValue(path), 0, 4 * 1024 * 1024, false);
        bool finished = false;
        QVariantMap result;
        pool.submit(
            path.bytes(), true, this,
            [now, gate, request](const auto &progress) {
                int reads = 0;
                Sys::ScopedHook hook([&](const auto &call, auto phase) {
                    if (call.kind == Sys::CallKind::Read && phase == Sys::Phase::Before) {
                        if (++reads == 2) {
                            *now += 4000;
                            gate->wait();
                        }
                    }
                    if (call.kind == Sys::CallKind::Read && phase == Sys::Phase::After)
                        *now += 4000;
                    return 0;
                });
                return ReadPool::Result{readFile(request, std::make_shared<Task>(), progress), {}};
            },
            [&](auto answer) {
                finished = true;
                result = answer.value.toMap();
                QVERIFY(answer.error.isEmpty());
            });
        QTRY_VERIFY(gate->entered.load());
        pool.poll();
        bool drained = false;
        QMetaObject::invokeMethod(this, [&] { drained = true; }, Qt::QueuedConnection);
        QTRY_VERIFY(drained);
        QVERIFY(!finished);
        QVERIFY(!pool.stuck(path.bytes()));
        gate->release();
        QTRY_VERIFY(finished);
        QCOMPARE(result.value("status").toString(), "done");
        QCOMPARE(result.value("data").toByteArray().size(), 3 * 1024 * 1024);
        QTRY_COMPARE(pool.threads(), 0);
    }

    void cppDeliveryOwnersAndQueuedCancellation() {
        QTemporaryDir folder;
        const Location path(folder.filePath("file"));
        QVERIFY(writeBytes(path, "text"));
        DirectoryServices services(nullptr, [] { return 0; });
        QTRY_VERIFY(services.mounts->loaded());
        Files files(&services, nullptr);
        Sys::resetUiThreadCalls();
        bool returned = false;
        auto operation =
            std::unique_ptr<FileOperation>(files.read(QVariant::fromValue(path), 0, 10));
        QSignalSpy finished(operation.get(), &FileOperation::finished);
        QSignalSpy global(&files, &Files::finished);
        connect(operation.get(), &FileOperation::finished, this, [&](const auto &) {
            QVERIFY(returned);
            QCOMPARE(global.size(), 0);
        });
        returned = true;
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(global.size(), 1);
        QCOMPARE(operation->result().value("data").toByteArray(), "text");
        QCOMPARE(operation->progress().value("done").toInt(), 1);
        QCOMPARE(files.running(), 0);
        auto facts = std::unique_ptr<FileOperation>(files.stat(QVariant::fromValue(path)));
        QTRY_VERIFY(!facts->running());
        const auto entry = facts->result().value("items").toList().first().toMap().value("entry");
        auto text = std::unique_ptr<FileOperation>(files.readText(entry, 10));
        QTRY_VERIFY(!text->running());
        QCOMPARE(text->result().value("text").toString(), "text");
        auto gate = std::make_shared<ReadingGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        const auto route = readRoute(*services.mounts->snapshot(), path);
        services.reads->submit(
            route.key, route.local, this,
            [gate](const auto &) {
                gate->wait();
                return ReadPool::Result{};
            },
            [](auto) {});
        QTRY_VERIFY(gate->entered.load());
        auto invalid =
            std::unique_ptr<FileOperation>(files.read(QVariant::fromValue(path), 0.5, 10));
        QTRY_VERIFY(!invalid->running());
        QCOMPARE(invalid->result().value("code").toString(), "invalid");
        QVERIFY(!invalid->task()->state().started);
        auto owner = new QObject;
        auto dropped =
            std::unique_ptr<FileOperation>(files.readText(QVariant::fromValue(path), 10, owner));
        QSignalSpy silent(dropped.get(), &FileOperation::finished);
        delete owner;
        auto cancelled =
            std::unique_ptr<FileOperation>(files.read(QVariant::fromValue(path), 0, 10));
        cancelled->cancel();
        QTRY_VERIFY(!cancelled->running());
        QCOMPARE(cancelled->result().value("status").toString(), "cancelled");
        QVERIFY(!cancelled->task()->state().started);
        gate->release();
        QTRY_COMPARE(services.reads->threads(), 0);
        QCOMPARE(silent.size(), 0);
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }

    void javascriptArrayBufferTextAndLifetime() {
        QTemporaryDir folder;
        const Location binary(folder.filePath("binary"));
        const Location text(folder.filePath("text"));
        QVERIFY(writeBytes(binary, binaryBytes()));
        QVERIFY(writeBytes(text, "hello"));
        auto engine = std::make_unique<QQmlEngine>();
        QVERIFY(qmlFiles(*engine));
        engine->globalObject().setProperty("binaryPath", engine->toScriptValue(binary));
        engine->globalObject().setProperty("textPath", engine->toScriptValue(text));
        auto setup = engine->evaluate(
            "var bytes = null, text = null, revision = null;"
            "var operation = Files.read(binaryPath, 0, 256);"
            "operation.finished.connect(function(r) {"
            " bytes = r.data; revision = r.revision;"
            "});"
            "Files.readText(textPath, 20).finished.connect(function(r) { text = r.text; });");
        QVERIFY2(!setup.isError(), qPrintable(setup.toString()));
        QTRY_VERIFY(engine->globalObject().property("bytes").isObject());
        QTRY_COMPARE(engine->globalObject().property("text").toString(), "hello");
        const auto inspected = engine->evaluate(
            "bytes instanceof ArrayBuffer && bytes.byteLength === 256 &&"
            "new Uint8Array(bytes)[0] === 0 && new Uint8Array(bytes)[255] === 255");
        QVERIFY2(inspected.toBool(), qPrintable(inspected.toString()));
        QCOMPARE(engine->globalObject().property("revision").toVariant(),
                 read(binary).value("revision"));
        const auto services = DirectoryServices::instance();
        QTRY_VERIFY(services->mounts->loaded());
        auto gate = std::make_shared<ReadingGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        const auto route = readRoute(*services->mounts->snapshot(), binary);
        services->reads->submit(
            route.key, route.local, this,
            [gate](const auto &) {
                gate->wait();
                return ReadPool::Result{};
            },
            [](auto) {});
        QTRY_VERIFY(gate->entered.load());
        auto value = engine->evaluate("Files.read(binaryPath, 0, 20)");
        QPointer<FileOperation> pending = qobject_cast<FileOperation *>(value.toQObject());
        QVERIFY(pending);
        auto task = pending->task();
        value = QJSValue();
        engine->collectGarbage();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(pending);
        engine.reset();
        QVERIFY(pending.isNull());
        gate->release();
        QTRY_VERIFY(!task->state().running);
        QCOMPARE(task->state().result.value("data").toByteArray(), binaryBytes().first(20));
        QTRY_COMPARE(services->reads->threads(), 0);
    }
};

QTEST_GUILESS_MAIN(ReadingTest)
#include "test_reading.moc"
