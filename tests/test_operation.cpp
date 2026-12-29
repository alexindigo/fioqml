// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/operationresult.h"
#include "core/sys.h"
#include "directory/directoryservices.h"
#include "directory/watchsupport.h"
#include "io/fileoperation.h"
#include "qml/files.h"
#include <QPointer>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

using namespace Fio;

struct OperationGate {
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> entered = false;
    bool released = false;
    ReadPool::Result wait() {
        std::unique_lock lock(mutex);
        entered = true;
        changed.wait(lock, [&] { return released; });
        return {};
    }
    void release() {
        std::lock_guard lock(mutex);
        released = true;
        changed.notify_all();
    }
};

static void block(DirectoryServices &services, const Location &folder, QObject *receiver,
                  const std::shared_ptr<OperationGate> &gate) {
    const auto route = readRoute(*services.mounts->snapshot(), folder);
    services.reads->submit(
        route.key, route.local, receiver, [gate](const auto &) { return gate->wait(); },
        [](auto) {});
}

static void blockChange(DirectoryServices &services, const Location &folder,
                        const std::shared_ptr<OperationGate> &gate) {
    services.changes->submit(folder.bytes(), std::make_shared<Task>(Task::Kind::Change),
                             [gate](const auto &) {
                                 gate->wait();
                                 return operationResult("done");
                             });
}

static Files *qmlFiles(QQmlEngine &engine, const Location &path) {
    QQmlComponent component(&engine);
    component.setData("import QtQml\nimport Fio\nQtObject {}", QUrl());
    std::unique_ptr<QObject> object(component.create());
    if (!object)
        return nullptr;
    const auto files = engine.singletonInstance<Files *>("Fio", "Files");
    engine.globalObject().setProperty("Files", engine.newQObject(files));
    engine.globalObject().setProperty("queryPath", engine.toScriptValue(path));
    return files;
}

static void collect(QQmlEngine &engine) {
    engine.collectGarbage();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    engine.collectGarbage();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

static FileOperation *qmlStat(QQmlEngine &engine) {
    auto value = engine.evaluate("Files.stat(queryPath)");
    return qobject_cast<FileOperation *>(value.toQObject());
}

class OperationTest : public QObject {
    Q_OBJECT
private slots:
    void busyChangesNameTheirRequest() {
        QTemporaryDir folder;
        const Location base(folder.path());
        DirectoryServices services;
        delete services.changes;
        services.changes = new ChangePool([] { return qint64(0); }, {1, 1}, &services);
        Files files(&services, nullptr);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        blockChange(services, base, gate);
        QTRY_VERIFY(gate->entered.load());
        const auto target = base.child("saved");
        const auto directory = base.child("folder");
        auto write = std::unique_ptr<FileOperation>(
            files.writeAtomic(QVariant::fromValue(target), QString("not written")));
        auto path = std::unique_ptr<FileOperation>(files.makePath(QVariant::fromValue(directory)));
        QTRY_VERIFY(!write->running());
        QTRY_VERIFY(!path->running());
        QCOMPARE(write->result().value("code").toString(), "busy");
        QCOMPARE(write->result().value("location").value<Location>(), target);
        QCOMPARE(path->result().value("code").toString(), "busy");
        QCOMPARE(path->result().value("location").value<Location>(), directory);
        QVERIFY(!QFile::exists(target.text()));
        QVERIFY(!QDir(directory.text()).exists());
        QVERIFY(!write->task()->state().started);
        QVERIFY(!path->task()->state().started);
        gate->release();
        QTRY_COMPARE(services.changes->threads(), 0);
        QCOMPARE(files.running(), 0);
    }

    void twoWritersRespectRevision() {
        for (bool existing : {false, true}) {
            QTemporaryDir folder;
            const Location base(folder.path());
            const auto target = base.child("target");
            DirectoryServices services;
            Files files(&services, nullptr);
            auto revision = files.absent();
            if (existing) {
                QFile old(target.text());
                QVERIFY(old.open(QIODevice::WriteOnly));
                QCOMPARE(old.write("old"), 3);
                old.close();
                auto read =
                    std::unique_ptr<FileOperation>(files.readText(QVariant::fromValue(target), 32));
                QTRY_VERIFY(!read->running());
                QCOMPARE(read->result().value("status").toString(), "done");
                revision = read->result().value("revision").value<Revision>();
            }
            auto gate = std::make_shared<OperationGate>();
            const auto release = qScopeGuard([&] { gate->release(); });
            blockChange(services, base, gate);
            QTRY_VERIFY(gate->entered.load());
            const QVariantMap options{{"ifRevision", QVariant::fromValue(revision)}};
            auto first = std::unique_ptr<FileOperation>(
                files.writeAtomic(QVariant::fromValue(target), QString("first"), options));
            auto second = std::unique_ptr<FileOperation>(
                files.writeAtomic(QVariant::fromValue(target), QString("second"), options));
            QCOMPARE(files.running(), 3);
            QSignalSpy finished(&files, &Files::finished);
            gate->release();
            QTRY_VERIFY(!first->running());
            QTRY_VERIFY(!second->running());
            QCOMPARE(finished.size(), 2);
            QCOMPARE(first->result().value("status").toString(), "done");
            QCOMPARE(second->result().value("status").toString(), "failed");
            QCOMPARE(second->result().value("code").toString(), "changed");
            QCOMPARE(files.running(), 0);
            QFile saved(target.text());
            QVERIFY(saved.open(QIODevice::ReadOnly));
            QCOMPARE(saved.readAll(), "first");
            QTRY_COMPARE(services.changes->threads(), 0);
        }
    }

    void changeCountOwnerAndCollection() {
        QTemporaryDir folder;
        const Location base(folder.path());
        auto services = DirectoryServices::instance();
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        blockChange(*services, base, gate);
        QTRY_VERIFY(gate->entered.load());
        QQmlEngine engine;
        auto files = qmlFiles(engine, base);
        QVERIFY(files);
        auto owner = new QObject;
        engine.globalObject().setProperty("owner", engine.newQObject(owner));
        auto value = engine.evaluate(
            "Files.writeAtomic(queryPath.child('saved'), new Uint8Array([65,0,255]).buffer,"
            " {ifRevision: Files.absent}, owner)");
        QVERIFY2(!value.isError(), qPrintable(value.toString()));
        QPointer<FileOperation> operation = qobject_cast<FileOperation *>(value.toQObject());
        QVERIFY(operation);
        value = {};
        QCOMPARE(files->running(), 2);
        delete owner;
        collect(engine);
        QVERIFY(operation);
        QVERIFY(!operation->task()->cancelled());
        QSignalSpy finished(operation, &FileOperation::finished);
        QStringList order;
        connect(operation, &FileOperation::finished, this, [&](auto) {
            QCOMPARE(files->running(), 0);
            collect(engine);
            QVERIFY(operation);
            order.append("operation");
        });
        const auto global = connect(files, &Files::finished, this, [&](auto view, auto) {
            QCOMPARE(view, operation.data());
            order.append("files");
        });
        Sys::resetUiThreadCalls();
        gate->release();
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(operation->result().value("status").toString(), "done");
        QCOMPARE(order, (QStringList{"operation", "files"}));
        QCOMPARE(Sys::uiThreadCalls(), 0);
        QFile saved(base.child("saved").text());
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), QByteArray("A\0\xff", 3));
        disconnect(global);
        collect(engine);
        QTRY_VERIFY(operation.isNull());
        QTRY_COMPARE(services->changes->threads(), 0);
    }

    void changesSurviveEngineAndViewDestruction() {
        QTemporaryDir folder;
        const Location base(folder.path());
        auto services = DirectoryServices::instance();
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        blockChange(*services, base, gate);
        QTRY_VERIFY(gate->entered.load());
        auto first = std::make_unique<QQmlEngine>();
        QQmlEngine second;
        auto a = qmlFiles(*first, base);
        auto b = qmlFiles(second, base);
        QVERIFY(a && b);
        QPointer<FileOperation> detached = a->makePath(QVariant::fromValue(base.child("folder")));
        auto task = detached->task();
        QPointer<FileOperation> survivor =
            b->writeAtomic(QVariant::fromValue(base.child("saved")), QString("text"));
        QCOMPARE(a->running(), 3);
        QCOMPARE(b->running(), 3);
        first.reset();
        QVERIFY(detached.isNull());
        QVERIFY(task->state().running);
        collect(second);
        QVERIFY(survivor);
        gate->release();
        QTRY_VERIFY(!task->state().running);
        QTRY_VERIFY(!survivor->running());
        QCOMPARE(task->state().result.value("status").toString(), "done");
        QCOMPARE(survivor->result().value("status").toString(), "done");
        QCOMPARE(b->running(), 0);
        collect(second);
        QTRY_VERIFY(survivor.isNull());
        QTRY_COMPARE(services->changes->threads(), 0);
        QVERIFY(QDir(base.child("folder").text()).exists());
        Files cpp(services, nullptr);
        auto view = cpp.writeAtomic(QVariant::fromValue(base.child("cpp")), QString("kept"));
        auto cppTask = view->task();
        delete view;
        QTRY_VERIFY(!cppTask->state().running);
        QCOMPARE(cppTask->state().result.value("status").toString(), "done");
        QTRY_COMPARE(services->changes->threads(), 0);
    }

    void taskSingleFinishAndProgress() {
        auto task = std::make_shared<Task>();
        QCOMPARE(task->kind(), Task::Kind::Read);
        QVERIFY(task->state().running);
        QCOMPARE(task->state().total, -1);
        std::atomic<int> notices = 0;
        task->observe([&] { ++notices; });
        QVERIFY(task->begin());
        task->progress(2, 7);
        QCOMPARE(task->state().done, 2);
        QCOMPARE(task->state().total, 7);
        QCOMPARE(notices.load(), 1);
        std::atomic<int> winners = 0;
        // std::vector supports move-only threads on Qt 6.8 too.
        std::vector<std::thread> workers;
        for (int i = 0; i < 8; ++i)
            workers.emplace_back([task, &winners] {
                if (task->finish(operationResult("done")))
                    ++winners;
            });
        for (auto &thread : workers)
            thread.join();
        QCOMPARE(winners.load(), 1);
        QCOMPARE(notices.load(), 2);
        QVERIFY(!task->state().running);
        QCOMPARE(task->state().result.value("status").toString(), "done");
        task->progress(9, 9);
        task->cancel();
        QVERIFY(!task->begin());
        QCOMPARE(task->state().done, 2);
        QCOMPARE(notices.load(), 2);
        task->observe({});
    }

    void cancellationOfReadsAndChanges() {
        Task queued(Task::Kind::Change);
        queued.cancel();
        QVERIFY(!queued.state().running);
        QVERIFY(queued.state().cancelling);
        QVERIFY(!queued.begin());
        QCOMPARE(queued.state().result.value("status").toString(), "cancelled");
        Task change(Task::Kind::Change);
        QVERIFY(change.begin());
        int notices = 0;
        change.observe([&] { ++notices; });
        change.cancel();
        change.cancel();
        QVERIFY(change.state().running);
        QVERIFY(change.cancelled());
        QCOMPARE(notices, 1);
        QVERIFY(change.finish(operationResult("partial", "unavailable", Location("/example"))));
        QCOMPARE(notices, 2);
        Task read;
        QVERIFY(read.begin());
        read.onCancellation(
            [] { return operationResult("cancelled", "unknown", {}, {{"answer", 42}}); });
        read.cancel();
        QCOMPARE(read.state().result.value("status").toString(), "cancelled");
        QCOMPARE(read.state().result.value("answer").toInt(), 42);
        read.onCancellation([] { return operationResult("cancelled", "changed"); });
        QCOMPARE(read.state().result.value("code").toString(), "unknown");
        QVERIFY(!read.finish(operationResult("done")));
    }

    void queuedDeliveryAndDetachment() {
        const auto task = std::make_shared<Task>(Task::Kind::Change);
        auto view = std::make_unique<FileOperation>(task);
        QCOMPARE(view->progress().value("done").toInt(), 0);
        QCOMPARE(view->progress().value("total").toInt(), -1);
        QVERIFY(view->result().isEmpty());
        QSignalSpy finished(view.get(), &FileOperation::finished);
        QStringList order;
        connect(view.get(), &FileOperation::stateChanged, this, [&] {
            QCOMPARE(QThread::currentThread(), thread());
            order.append("state");
        });
        connect(view.get(), &FileOperation::finished, this, [&](const auto &result) {
            QVERIFY(!view->running());
            QCOMPARE(view->result(), result);
            order.append("operation");
        });
        view->afterFinished([&](auto pointer, const auto &) {
            QCOMPARE(pointer, view.get());
            order.append("after");
        });
        std::thread producer([task] {
            task->begin();
            task->progress(3, 3);
            task->finish(operationResult("done"));
            task->finish(operationResult("failed", "unavailable"));
        });
        producer.join();
        QVERIFY(view->running());
        QCOMPARE(finished.size(), 0);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(order, (QStringList{"state", "operation", "after"}));
        QCOMPARE(view->progress().value("done").toInt(), 3);
        view.reset();
        task->progress(4, 4);
        QVERIFY(!task->finish(operationResult("done")));

        const auto detached = std::make_shared<Task>(Task::Kind::Change);
        auto gone = new FileOperation(detached);
        delete gone;
        QVERIFY(detached->begin());
        QVERIFY(detached->finish(operationResult("done")));
        QCoreApplication::processEvents();
    }

    void viewCancellationAndAbandon() {
        const auto task = std::make_shared<Task>(Task::Kind::Change);
        FileOperation view(task);
        QSignalSpy finished(&view, &FileOperation::finished);
        QVERIFY(task->begin());
        view.abandon();
        QVERIFY(!task->cancelled());
        view.cancel();
        QTRY_VERIFY(view.cancelling());
        QVERIFY(view.running());
        task->progress(1, 2);
        QTRY_COMPARE(view.progress().value("done").toInt(), 1);
        task->finish(operationResult("partial"));
        QTRY_COMPARE(finished.size(), 1);
        view.cancel();
        QCoreApplication::processEvents();
        QCOMPARE(finished.size(), 1);
        const auto read = std::make_shared<Task>();
        FileOperation silent(read);
        QSignalSpy dropped(&silent, &FileOperation::finished);
        silent.abandon();
        QVERIFY(read->cancelled());
        QCoreApplication::processEvents();
        QCOMPARE(dropped.size(), 0);
    }

    void cppQueriesAndOrder() {
        QTemporaryDir folder;
        DirectoryServices services;
        Files files(&services, nullptr);
        Sys::resetUiThreadCalls();
        const Location base(folder.path());
        bool returned = false;
        QStringList order;
        QSignalSpy global(&files, &Files::finished);
        auto operation = std::unique_ptr<FileOperation>(files.stat(
            QVariantList{QVariant::fromValue(base), QVariant::fromValue(base.child("absent")),
                         QVariant::fromValue(base), QString("relative")}));
        QSignalSpy finished(operation.get(), &FileOperation::finished);
        connect(operation.get(), &FileOperation::finished, this, [&](const auto &) {
            QVERIFY(returned);
            QCOMPARE(files.running(), 0);
            order.append("operation");
        });
        const auto ordered =
            connect(&files, &Files::finished, this, [&](auto view, const auto &result) {
                QCOMPARE(view, operation.get());
                QCOMPARE(result, operation->result());
                order.append("files");
            });
        QVERIFY(operation->running());
        QCOMPARE(finished.size(), 0);
        returned = true;
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(order, (QStringList{"operation", "files"}));
        QCOMPARE(global.size(), 1);
        disconnect(ordered);
        const auto result = operation->result();
        QCOMPARE(result.value("status").toString(), "partial");
        QCOMPARE(result.value("code").toString(), "invalid");
        const auto items = result.value("items").toList();
        QCOMPARE(items.size(), 4);
        QVERIFY(items[0].toMap().value("exists").toBool());
        QVERIFY(!items[1].toMap().value("exists").toBool());
        QVERIFY(items[1].toMap().value("code").toString().isEmpty());
        QCOMPARE(items[0], items[2]);
        QCOMPARE(operation->progress().value("done").toInt(), 4);

        auto empty = std::unique_ptr<FileOperation>(files.stat(QVariantList{}));
        QTRY_VERIFY(!empty->running());
        QCOMPARE(empty->result().value("status").toString(), "done");
        QVERIFY(empty->result().value("items").toList().isEmpty());
        auto resolved = std::unique_ptr<FileOperation>(
            files.resolve(QVariant::fromValue(base.child("absent"))));
        QTRY_VERIFY(!resolved->running());
        QCOMPARE(resolved->result().value("real").value<Location>(), base.child("absent"));
        auto invalid = std::unique_ptr<FileOperation>(files.resolve(QString("invalid")));
        QTRY_VERIFY(!invalid->running());
        QCOMPARE(invalid->result().value("code").toString(), "invalid");
        QTRY_COMPARE(services.reads->threads(), 0);
        QTRY_VERIFY(!services.reads->findChild<QTimer *>()->isActive());
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }

    void cppViewOutlivesFilesAndOwner() {
        QTemporaryDir folder;
        DirectoryServices services;
        QTRY_VERIFY(services.mounts->loaded());
        const Location base(folder.path());
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        block(services, base, this, gate);
        QTRY_VERIFY(gate->entered.load());
        auto files = std::make_unique<Files>(&services, nullptr);
        auto operation = std::unique_ptr<FileOperation>(files->stat(QVariant::fromValue(base)));
        files.reset();
        gate->release();
        QTRY_VERIFY(!operation->running());
        QCOMPARE(operation->result().value("status").toString(), "done");

        gate = std::make_shared<OperationGate>();
        block(services, base, this, gate);
        QTRY_VERIFY(gate->entered.load());
        Files second(&services, nullptr);
        auto owner = new QObject;
        auto dropped =
            std::unique_ptr<FileOperation>(second.stat(QVariant::fromValue(base), owner));
        const auto task = dropped->task();
        QSignalSpy finished(dropped.get(), &FileOperation::finished);
        QSignalSpy global(&second, &Files::finished);
        delete owner;
        QVERIFY(task->cancelled());
        QVERIFY(!task->state().running);
        gate->release();
        QTRY_COMPARE(services.reads->threads(), 0);
        QCoreApplication::processEvents();
        QCOMPARE(finished.size(), 0);
        QCOMPARE(global.size(), 0);
    }

    void cancelledWhileQueued() {
        QTemporaryDir folder;
        DirectoryServices services;
        QTRY_VERIFY(services.mounts->loaded());
        const Location base(folder.path());
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        block(services, base, this, gate);
        QTRY_VERIFY(gate->entered.load());
        Files files(&services, nullptr);
        auto view = std::unique_ptr<FileOperation>(files.stat(QVariant::fromValue(base)));
        QSignalSpy finished(view.get(), &FileOperation::finished);
        QVERIFY(!view->task()->state().started);
        view->cancel();
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(view->result().value("status").toString(), "cancelled");
        const auto items = view->result().value("items").toList();
        QCOMPARE(items.size(), 1);
        QCOMPARE(items.first().toMap().value("code").toString(), "unknown");
        gate->release();
        QTRY_COMPARE(services.reads->threads(), 0);
        QVERIFY(!view->task()->state().started);
        QCoreApplication::processEvents();
        QCOMPARE(finished.size(), 1);
    }

    void timeoutAndLateAnswer() {
        QTemporaryDir folder;
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        QTRY_VERIFY(services.mounts->loaded());
        const Location base(folder.path());
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        block(services, base, this, gate);
        QTRY_VERIFY(gate->entered.load());
        Files files(&services, nullptr);
        auto view = std::unique_ptr<FileOperation>(files.stat(QVariant::fromValue(base)));
        auto resolved = std::unique_ptr<FileOperation>(files.resolve(QVariant::fromValue(base)));
        QSignalSpy finished(view.get(), &FileOperation::finished);
        QSignalSpy resolveFinished(resolved.get(), &FileOperation::finished);
        *now = 5000;
        services.reads->poll();
        QTRY_COMPARE(finished.size(), 1);
        QTRY_COMPARE(resolveFinished.size(), 1);
        QCOMPARE(view->result().value("code").toString(), "not-responding");
        QCOMPARE(view->result().value("items").toList().first().toMap().value("code").toString(),
                 "not-responding");
        QCOMPARE(resolved->result().value("code").toString(), "not-responding");
        gate->release();
        QTRY_COMPARE(services.reads->threads(), 0);
        QCoreApplication::processEvents();
        QCOMPARE(finished.size(), 1);
        QCOMPARE(resolveFinished.size(), 1);
    }

    void forcedCollectionBeforeAndAfterFinished() {
        QTemporaryDir folder;
        const Location base(folder.path());
        const auto services = DirectoryServices::instance();
        QTRY_VERIFY(services->mounts->loaded());
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        block(*services, base, this, gate);
        QTRY_VERIFY(gate->entered.load());
        QQmlEngine engine;
        const auto files = qmlFiles(engine, base);
        QVERIFY(files);
        QCOMPARE(qmlEngine(files), &engine);
        QPointer<FileOperation> view = qmlStat(engine);
        QVERIFY(view);
        QCOMPARE(QJSEngine::objectOwnership(view), QJSEngine::JavaScriptOwnership);
        QVERIFY(!view->parent());
        collect(engine);
        QVERIFY(view);
        QVERIFY(view->running());
        QStringList order;
        bool finished = false;
        connect(view, &FileOperation::finished, this, [&](const auto &) {
            collect(engine);
            QVERIFY(view);
            order.append("operation");
        });
        const auto ordered =
            connect(files, &Files::finished, this, [&](auto operation, const auto &) {
                QCOMPARE(operation, view.data());
                collect(engine);
                QVERIFY(view);
                order.append("files");
                finished = true;
            });
        gate->release();
        QTRY_VERIFY(finished);
        QCOMPARE(order, (QStringList{"operation", "files"}));
        disconnect(ordered);
        collect(engine);
        QTRY_VERIFY(view.isNull());
        QTRY_COMPARE(services->reads->threads(), 0);

        engine.evaluate("var retained = Files.stat(queryPath)");
        QPointer<FileOperation> retained =
            qobject_cast<FileOperation *>(engine.globalObject().property("retained").toQObject());
        QVERIFY(retained);
        QTRY_VERIFY(!retained->running());
        collect(engine);
        QVERIFY(retained);
        engine.evaluate("retained = null");
        collect(engine);
        QTRY_VERIFY(retained.isNull());
    }

    void javascriptSeesQueryResults() {
        QTemporaryDir folder;
        const Location base(folder.path());
        QQmlEngine engine;
        QVERIFY(qmlFiles(engine, base));
        const auto setup = engine.evaluate(
            "var answer = null; var returned = false; var returnedAtFinish = false;"
            "var order = [];"
            "var operation = Files.stat([queryPath, queryPath.child('missing')]);"
            "operation.finished.connect(function(result) {"
            "  returnedAtFinish = returned; answer = result; order.push('operation');"
            "});"
            "Files.finished.connect(function(view, result) {"
            "  if (view === operation) order.push('files');"
            "});"
            "returned = true;");
        QVERIFY2(!setup.isError(), qPrintable(setup.toString()));
        QTRY_VERIFY(!engine.globalObject().property("answer").isNull());
        const auto inspected = engine.evaluate(
            "returnedAtFinish && !operation.running && answer.status === 'done'"
            " && answer.items.length === 2 && answer.items[0].exists"
            " && answer.items[0].entry.path.uri === queryPath.uri"
            " && answer.items[0].kind === 'folder' && !answer.items[1].exists"
            " && answer.items[1].code === '' && order.join(',') === 'operation,files'"
            " && Files.running === 0");
        QVERIFY2(inspected.toBool(), qPrintable(inspected.toString()));
        const auto resolveSetup = engine.evaluate(
            "var resolved = null;"
            "Files.resolve(queryPath.child('missing')).finished.connect(function(result) {"
            "  resolved = result;"
            "});");
        QVERIFY2(!resolveSetup.isError(), qPrintable(resolveSetup.toString()));
        QTRY_VERIFY(!engine.globalObject().property("resolved").isNull());
        QVERIFY(
            engine
                .evaluate("resolved.status === 'done' && resolved.parentExists && !resolved.exists"
                          " && resolved.real.uri === queryPath.child('missing').uri"
                          " && resolved.nearestExisting.uri === queryPath.uri")
                .toBool());
        QTRY_COMPARE(DirectoryServices::instance()->reads->threads(), 0);
    }

    void twoEnginesAndEngineDestroyedWhileRunning() {
        QTemporaryDir folder;
        const Location base(folder.path());
        const auto services = DirectoryServices::instance();
        QTRY_VERIFY(services->mounts->loaded());
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        block(*services, base, this, gate);
        QTRY_VERIFY(gate->entered.load());
        auto first = std::make_unique<QQmlEngine>();
        QQmlEngine second;
        QPointer<Files> firstFiles = qmlFiles(*first, base);
        const auto secondFiles = qmlFiles(second, base);
        QVERIFY(firstFiles && secondFiles && firstFiles != secondFiles);
        QPointer<FileOperation> a = qmlStat(*first);
        QPointer<FileOperation> b = qmlStat(second);
        QVERIFY(a && b && a != b);
        const auto detachedTask = a->task();
        collect(*first);
        collect(second);
        QVERIFY(a && b);
        first.reset();
        QVERIFY(firstFiles.isNull());
        QVERIFY(a.isNull());
        QVERIFY(b);
        QVERIFY(detachedTask->state().running);
        QSignalSpy finished(secondFiles, &Files::finished);
        gate->release();
        QTRY_COMPARE(finished.size(), 1);
        QTRY_VERIFY(!detachedTask->state().running);
        QCOMPARE(detachedTask->state().result.value("status").toString(), "done");
        collect(second);
        QTRY_VERIFY(b.isNull());
        QTRY_COMPARE(services->reads->threads(), 0);
    }

    void ownerGoneReleasesRootWithoutDelivery() {
        QTemporaryDir folder;
        const Location base(folder.path());
        const auto services = DirectoryServices::instance();
        QTRY_VERIFY(services->mounts->loaded());
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        block(*services, base, this, gate);
        QTRY_VERIFY(gate->entered.load());
        QQmlEngine engine;
        const auto files = qmlFiles(engine, base);
        QVERIFY(files);
        auto owner = new QObject;
        engine.globalObject().setProperty("owner", engine.newQObject(owner));
        auto value = engine.evaluate("Files.stat(queryPath, owner)");
        QPointer<FileOperation> operation = qobject_cast<FileOperation *>(value.toQObject());
        QVERIFY(operation);
        const auto task = operation->task();
        value = QJSValue();
        QSignalSpy finished(files, &Files::finished);
        delete owner;
        collect(engine);
        QTRY_VERIFY(operation.isNull());
        QVERIFY(task->cancelled());
        gate->release();
        QTRY_COMPARE(services->reads->threads(), 0);
        QCOMPARE(finished.size(), 0);
    }

    void deletionDuringSignals() {
        const auto task = std::make_shared<Task>();
        QPointer<FileOperation> operation = new FileOperation(task);
        connect(operation, &FileOperation::stateChanged, this, [&] { delete operation.data(); });
        task->finish(operationResult("done"));
        QTRY_VERIFY(operation.isNull());
        const auto other = std::make_shared<Task>();
        operation = new FileOperation(other);
        bool after = false;
        operation->afterFinished([&](auto, const auto &) { after = true; });
        connect(operation, &FileOperation::finished, this, [&] { delete operation.data(); });
        other->finish(operationResult("done"));
        QTRY_VERIFY(operation.isNull());
        QVERIFY(!after);
    }
};

QTEST_GUILESS_MAIN(OperationTest)
#include "test_operation.moc"
