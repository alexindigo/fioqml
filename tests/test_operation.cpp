// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/operationresult.h"
#include "core/reconcile.h"
#include "core/sys.h"
#include "directory/directoryservices.h"
#include "directory/directorymodel.h"
#include "directory/pathwatcher.h"
#include "directory/watchsupport.h"
#include "io/fileoperation.h"
#include "qml/files.h"
#include "operations/makefolder.h"
#include "operations/rename.h"
#include "io/writing.h"
#include "io/facts.h"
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
#include <fcntl.h>
#include <unistd.h>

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

// For waiting: the engine also scans the C++ stack, where an old pointer can keep a view a while.
static bool collected(QQmlEngine &engine, const QPointer<FileOperation> &view) {
    collect(engine);
    return view.isNull();
}

static FileOperation *qmlStat(QQmlEngine &engine) {
    auto value = engine.evaluate("Files.stat(queryPath)");
    return qobject_cast<FileOperation *>(value.toQObject());
}

static ChangeResult createDirect(const Location &path, Sys::Hook hook = {}) {
    ChangeResult result;
    if (!hook)
        hook = [](const auto &, auto) { return 0; };
    std::thread worker([&] {
        Sys::ScopedHook scoped(std::move(hook));
        auto task = std::make_shared<Task>(Task::Kind::Change);
        task->begin();
        result = makeFolder(path, {}, task);
    });
    worker.join();
    return result;
}

static bool putFile(const QString &path, const QByteArray &bytes = "data") {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

static void modelScanGate(DirectoryServices &services, const std::shared_ptr<OperationGate> &gate) {
    services.scan = [gate](const auto &path, const auto &mounts, const auto &options) {
        auto result = scanFolder(path, mounts, options);
        gate->wait();
        return result;
    };
}

static Entry readEntry(const Location &path) {
    Entry entry;
    std::thread worker([&] { entry = statItem(path, {}).value("entry").value<Entry>(); });
    worker.join();
    return entry;
}

static std::unique_ptr<FileOperation> delayedRename(DirectoryServices &services, const Entry &entry,
                                                    const QString &name,
                                                    const std::shared_ptr<OperationGate> &gate,
                                                    bool before = false) {
    const auto task = std::make_shared<Task>(Task::Kind::Change);
    const auto hold = services.models->holdRequest();
    auto view = std::make_unique<FileOperation>(task);
    services.changes->submit(entry.location().parent().bytes(), task,
                             [entry, name, task, hold, gate, before](const auto &progress) {
                                 Sys::ScopedHook hook([gate, before](const auto &call, auto phase) {
                                     if (call.kind == Sys::CallKind::RenameNoReplace &&
                                         phase == (before ? Sys::Phase::Before : Sys::Phase::After))
                                         gate->wait();
                                     return 0;
                                 });
                                 return renameEntry(entry, entry.location().parent().child(name),
                                                    task, progress, hold);
                             });
    return view;
}

class OperationTest : public QObject {
    Q_OBJECT
private slots:
    void unstartedItemResultsKeepRequestOrder_data() {
        QTest::addColumn<QString>("status");
        QTest::addColumn<QByteArray>("code");
        QTest::newRow("cancelled") << QString("cancelled") << QByteArray();
        QTest::newRow("busy") << QString("failed") << QByteArray("busy");
    }
    void unstartedItemResultsKeepRequestOrder() {
        QFETCH(QString, status);
        QFETCH(QByteArray, code);
        const QList<Location> paths{Location::fromBytes("/first-\xff"),
                                    Location::fromBytes("/second"),
                                    Location::fromBytes("/first-\xff")};
        const auto result = unstartedItemsResult(paths, status, code);
        QCOMPARE(result.value("status").toString(), status);
        QCOMPARE(result.value("code").toString().toLatin1(), code);
        QCOMPARE(result.value("location").value<Location>(), paths.first());
        const auto items = result.value("items").toList();
        QCOMPARE(items.size(), paths.size());
        for (int i = 0; i < paths.size(); ++i) {
            const auto item = items[i].toMap();
            QCOMPARE(item.value("location").value<Location>(), paths[i]);
            QCOMPARE(item.value("status").toString(), "untouched");
            QCOMPARE(item.value("places").toList(), QVariantList{QVariant::fromValue(paths[i])});
            QCOMPARE(item.value("removed").toInt(), 0);
            QCOMPARE(item.value("failed").toInt(), code.isEmpty() ? 0 : 1);
            QCOMPARE(item.value("failures").toList().size(), code.isEmpty() ? 0 : 1);
        }
        const auto empty = unstartedItemsResult({}, status, code);
        QVERIFY(empty.value("items").toList().isEmpty());
        QVERIFY(!empty.value("location").value<Location>().valid());
    }

    void unstartedChangesRetainItems_data() {
        QTest::addColumn<bool>("rename");
        QTest::addColumn<QString>("ending");
        for (bool rename : {false, true})
            for (const auto &ending : {"cancel", "busy", "queued-busy", "destroy"})
                QTest::newRow((QByteArray(rename ? "rename-" : "folder-") + ending).constData())
                    << rename << QString::fromLatin1(ending);
    }
    void unstartedChangesRetainItems() {
        QFETCH(bool, rename);
        QFETCH(QString, ending);
        QTemporaryDir folder;
        const Location base(folder.path()), old = base.child("old");
        QVERIFY(putFile(old.text(), "kept"));
        const auto entry = readEntry(old);
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services;
        delete services.changes;
        services.changes = new ChangePool([now] { return now->load(); }, {1, 2}, &services);
        Files files(&services, nullptr);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        blockChange(services, base, gate);
        QTRY_VERIFY(gate->entered.load());
        if (ending == "busy") {
            *now = 5001;
            services.changes->poll();
            blockChange(services, base.child("other"), gate);
            QTRY_COMPARE(services.changes->threads(), 2);
        }
        auto operation = std::unique_ptr<FileOperation>(
            rename ? files.rename(entry, "new")
                   : files.makeFolder(QVariant::fromValue(base), "new"));
        QSignalSpy finished(operation.get(), &FileOperation::finished);
        if (ending == "cancel")
            operation->cancel();
        else if (ending == "queued-busy") {
            *now = 5001;
            blockChange(services, base.child("other"), gate);
            services.changes->poll();
            QTRY_COMPARE(services.changes->threads(), 2);
        } else if (ending == "destroy") {
            delete services.changes;
            services.changes = nullptr;
        }
        QTRY_VERIFY(!operation->running());
        QCOMPARE(finished.size(), 1);
        const bool busy = ending.contains("busy");
        const auto result = operation->result();
        QCOMPARE(result.value("status").toString(), busy ? "failed" : "cancelled");
        QCOMPARE(result.value("code").toString(), busy ? "busy" : "");
        const auto requested = rename ? old : base.child("new");
        QCOMPARE(result.value("location").value<Location>(), requested);
        const auto items = result.value("items").toList();
        QCOMPARE(items.size(), 1);
        const auto item = items.first().toMap();
        QCOMPARE(item.value("location").value<Location>(), requested);
        QCOMPARE(item.value("status").toString(), "untouched");
        QCOMPARE(item.value("code").toString(), busy ? "busy" : "");
        QCOMPARE(item.value("places").toList(), QVariantList{QVariant::fromValue(requested)});
        QVERIFY(!operation->task()->state().started);
        QVERIFY(!QFile::exists(base.child("new").text()));
        gate->release();
        if (services.changes)
            QTRY_COMPARE(services.changes->threads(), 0);
    }

    void failedRenameAndFailedReconciliationStayUnknown() {
        QTemporaryDir folder;
        const Location base(folder.path()), old = base.child("old"), next = base.child("new");
        QVERIFY(putFile(old.text(), "kept"));
        DirectoryServices services;
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        const auto entry = readEntry(old);
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        auto task = std::make_shared<Task>(Task::Kind::Change);
        FileOperation operation(task);
        const auto hold = services.models->holdRequest();
        std::atomic<bool> moved = false, lookupFailed = false;
        services.changes->submit(base.bytes(), task, [&](const auto &progress) {
            Sys::ScopedHook hook([&](const auto &call, auto phase) {
                if (phase == Sys::Phase::After && call.kind == Sys::CallKind::RenameNoReplace &&
                    call.result == 0) {
                    moved = true;
                    return EIO;
                }
                if (moved && phase == Sys::Phase::Before && call.kind == Sys::CallKind::StatAt &&
                    call.path == "old") {
                    lookupFailed = true;
                    return EIO;
                }
                return 0;
            });
            return renameEntry(entry, next, task, progress, hold);
        });
        QTRY_VERIFY(!operation.running());
        QVERIFY(moved && lookupFailed);
        const auto result = operation.result();
        QCOMPARE(result.value("status").toString(), "failed");
        const auto item = result.value("items").toList().first().toMap();
        QCOMPARE(item.value("status").toString(), "unknown");
        QCOMPARE(item.value("places").toList(),
                 (QVariantList{QVariant::fromValue(old), QVariant::fromValue(next)}));
        QVERIFY(!result.value("entry").value<Entry>().data());
        QCOMPARE(renamed.size(), 0);
        QVERIFY(model.indexOf(QVariant::fromValue(next)) >= 0);
        QCOMPARE(model.indexOf(QVariant::fromValue(old)), -1);
        QTRY_COMPARE(services.reads->threads(), 0);
        QTRY_COMPARE(services.changes->threads(), 0);
    }

    void registryCanDieInsideRecheckSignal() {
        QTemporaryDir directory;
        const Location base(directory.path());
        DirectoryServices services;
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        auto registry = std::make_unique<ModelRegistry>();
        registry->add(&model);
        FolderChange change;
        change.names = {"new"};
        std::thread worker([&] {
            Descriptor folder(Sys::open(base.bytes(), O_PATH | O_DIRECTORY));
            change.folder = *openedIdentity(folder.get());
        });
        worker.join();
        int done = 0;
        connect(&model, &DirectoryModel::stateChanged, this, [&] {
            if (model.refreshing())
                registry.reset();
        });
        registry->recheck({change}, [&] { ++done; });
        QVERIFY(!registry);
        QCOMPARE(done, 1);
        QTRY_VERIFY(!model.refreshing());
        QTRY_COMPARE(services.reads->threads(), 0);
        QCOMPARE(done, 1);
    }

    void registryCanDieInsideHoldReleaseSignal() {
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(putFile(base.child("old").text()));
        DirectoryServices services;
        DirectoryModel first(&services, nullptr), second(&services, nullptr);
        for (auto model : {&first, &second}) {
            model->setWatch(false);
            model->setPath(QVariant::fromValue(base));
            QTRY_COMPARE(model->status(), DirectoryModel::Ready);
        }
        auto registry = std::make_unique<ModelRegistry>();
        registry->add(&first);
        registry->add(&second);
        FolderChange change;
        change.names = {"old", "new"};
        const auto request = registry->holdRequest();
        auto task = std::make_shared<Task>(Task::Kind::Change);
        task->begin();
        std::atomic<bool> acknowledged = false;
        std::thread worker([&] {
            Descriptor folder(Sys::open(base.bytes(), O_PATH | O_DIRECTORY));
            change.folder = *openedIdentity(folder.get());
            QList<FolderChange> changes{change};
            request(changes, task);
            acknowledged = true;
        });
        const auto release = qScopeGuard([&] {
            registry.reset();
            worker.join();
        });
        QTRY_VERIFY(acknowledged.load());
        for (auto model : {&first, &second}) {
            model->refresh();
            QTRY_VERIFY(!model->refreshing());
            connect(model, &DirectoryModel::stateChanged, this, [&, model] {
                if (model->refreshing())
                    registry.reset();
            });
        }
        task->inactive();
        QTRY_VERIFY(!registry);
        QTRY_VERIFY(!first.refreshing() && !second.refreshing());
        QVERIFY(QFile::rename(base.child("old").text(), base.child("new").text()));
        for (auto model : {&first, &second}) {
            model->refresh();
            QTRY_VERIFY(!model->refreshing());
            QVERIFY(model->indexOf(QVariant::fromValue(base.child("new"))) >= 0);
            QCOMPARE(model->indexOf(QVariant::fromValue(base.child("old"))), -1);
        }
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void changedRenameRechecksModelsWithoutAnnouncement_data() {
        QTest::addColumn<bool>("folder");
        QTest::newRow("native-source") << false;
        QTest::newRow("folder-source") << true;
    }
    void changedRenameRechecksModelsWithoutAnnouncement() {
        QFETCH(bool, folder);
        QTemporaryDir directory;
        const Location base(directory.path());
        const auto old = base.child("old"), next = base.child("new"), saved = base.child("saved");
        if (folder) {
            QVERIFY(QDir().mkdir(old.text()));
            QVERIFY(putFile(old.child("payload").text(), "requested"));
        } else
            QVERIFY(putFile(old.text(), "requested"));
        DirectoryServices services;
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        const auto entry = readEntry(old);
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        auto task = std::make_shared<Task>(Task::Kind::Change);
        FileOperation operation(task);
        const auto hold = services.models->holdRequest();
        auto swapped = std::make_shared<std::atomic<bool>>(false);
        services.changes->submit(base.bytes(), task, [=](const auto &progress) {
            Sys::ScopedHook hook([=](const auto &call, auto phase) {
                if (phase != Sys::Phase::Before)
                    return 0;
                if (folder && call.kind == Sys::CallKind::RenameNoReplace)
                    return EINVAL;
                if (call.kind ==
                    (folder ? Sys::CallKind::RenameAt : Sys::CallKind::RenameNoReplace)) {
                    const bool moved = ::rename(old.bytes(), saved.bytes()) == 0;
                    *swapped =
                        moved && (folder ? QDir().mkdir(old.text()) &&
                                               putFile(old.child("payload").text(), "foreign")
                                         : putFile(old.text(), "foreign"));
                }
                return 0;
            });
            return renameEntry(entry, next, task, progress, hold);
        });
        bool observed = false;
        connect(&operation, &FileOperation::finished, this, [&](const auto &) {
            const int row = model.indexOf(QVariant::fromValue(next));
            const auto current = model.get(row).toMap().value("entry").value<Entry>();
            observed = row >= 0 && current.data() && current.data()->own &&
                       !sameFile(*current.data()->own, *entry.data()->own) &&
                       model.indexOf(QVariant::fromValue(old)) == -1;
        });
        QTRY_VERIFY(!operation.running());
        QVERIFY(swapped->load());
        QVERIFY(observed);
        QCOMPARE(renamed.count(), 0);
        QCOMPARE(operation.result().value("status").toString(), "failed");
        QCOMPARE(operation.result().value("code").toString(), "changed");
        QVERIFY(!operation.result().value("entry").value<Entry>().data());
        QFile kept((folder ? saved.child("payload") : saved).text());
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), "requested");
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void holdWithoutApplicationAndApplicationGone_data() {
        QTest::addColumn<QString>("mode");
        QTest::newRow("without-application") << QString("--hold-no-app");
        QTest::newRow("application-gone") << QString("--hold-app-gone");
    }
    void holdWithoutApplicationAndApplicationGone() {
        QFETCH(QString, mode);
        QProcess process;
        process.start(QCoreApplication::applicationFilePath(), {mode});
        QVERIFY(process.waitForStarted());
        QVERIFY(process.waitForFinished(30000));
        QCOMPARE(process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(process.exitCode(), 0);
    }

    void inactiveNotificationIsOnceAndCanPrecedeRegistration() {
        for (bool earlier : {false, true}) {
            Task task(Task::Kind::Change);
            int calls = 0;
            if (earlier)
                task.inactive();
            task.onInactive([&] { ++calls; });
            task.inactive();
            task.inactive();
            QCOMPARE(calls, 1);
        }
        Task task(Task::Kind::Change);
        auto owner = std::make_shared<int>(1);
        std::weak_ptr<int> weak = owner;
        task.onInactive([owner] {});
        owner.reset();
        QVERIFY(!weak.expired());
        task.finish(operationResult("done"));
        QVERIFY(weak.expired());
        int late = 0;
        task.onInactive([&] { ++late; });
        task.inactive();
        QCOMPARE(late, 0);
    }

    void renameUpdatesAliasesUnwatchedAndFilteredModels_data() {
        QTest::addColumn<bool>("filtered");
        QTest::newRow("shown") << false;
        QTest::newRow("filtered") << true;
    }
    void renameUpdatesAliasesUnwatchedAndFilteredModels() {
        QFETCH(bool, filtered);
        QTemporaryDir directory;
        const auto raw = QFile::encodeName(directory.path()) + "/raw-\xff";
        QCOMPARE(::mkdir(raw, 0700), 0);
        const auto cleanup = qScopeGuard([&] {
            ::unlink((raw + "/.new").constData());
            ::unlink((raw + "/new").constData());
            ::unlink((raw + "/alias").constData());
            ::rmdir(raw);
        });
        const auto base = Location::fromBytes(raw);
        const int fd = ::open((raw + "/old").constData(), O_CREAT | O_EXCL | O_WRONLY, 0600);
        QVERIFY(fd >= 0);
        QCOMPARE(::write(fd, "data", 4), 4);
        ::close(fd);
        QCOMPARE(::symlink(".", (raw + "/alias").constData()), 0);
        const auto alias = base.child("alias");
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel direct(&services, nullptr), linked(&services, nullptr);
        direct.setWatch(false);
        linked.setWatch(false);
        direct.setPath(QVariant::fromValue(base));
        linked.setPath(QVariant::fromValue(alias));
        QTRY_COMPARE(direct.status(), DirectoryModel::Ready);
        QTRY_COMPARE(linked.status(), DirectoryModel::Ready);
        const auto old = readEntry(alias.child("old"));
        QVERIFY(old.data());
        QPersistentModelIndex selected(
            direct.index(direct.indexOf(QVariant::fromValue(base.child("old")))));
        QStringList order;
        const auto newName = filtered ? ".new" : "new";
        const auto next = alias.child(newName);
        connect(&direct, &DirectoryModel::entryRenamed, this, [&](auto before, auto after) {
            QCOMPARE(before.location(), base.child("old"));
            QCOMPARE(after.location(), base.child(newName));
            QCOMPARE(direct.indexOf(QVariant::fromValue(base.child("old"))), -1);
            QCOMPARE(direct.indexOf(QVariant::fromValue(base.child(newName))) >= 0, !filtered);
            order.append("direct");
        });
        QSignalSpy linkedRename(&linked, &DirectoryModel::entryRenamed);
        auto operation = std::unique_ptr<FileOperation>(files.rename(old, newName));
        QSignalSpy finished(operation.get(), &FileOperation::finished);
        connect(operation.get(), &FileOperation::finished, this, [&](const QVariantMap &result) {
            QCOMPARE(order, QStringList{"direct"});
            QCOMPARE(linkedRename.size(), 1);
            QCOMPARE(result.value("entry").value<Entry>().location(), next);
            QCOMPARE(linked.indexOf(result.value("entry")) >= 0, !filtered);
            QCOMPARE(files.running(), 0);
            order.append("finished");
        });
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(operation->result().value("status").toString(), "done");
        QCOMPARE(selected.isValid(), !filtered);
        if (!filtered)
            QCOMPARE(selected.data(DirectoryModel::NameRole).toString(), "new");
        QCOMPARE(order, (QStringList{"direct", "finished"}));
        QVERIFY(next.uri().contains("%FF"));
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void watcherBeforeRenameReportKeepsSelectionAndOtherNamesFlow() {
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(putFile(base.child("old").text()));
        DirectoryServices services;
        services.gatherInterval = 0;
        Files files(&services, nullptr);
        DirectoryModel model(&services, nullptr);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QTRY_COMPARE(model.watching(), DirectoryModel::Live);
        const auto old = readEntry(base.child("old"));
        QPersistentModelIndex selected(model.index(0));
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto operation = delayedRename(services, old, "new", gate);
        QTRY_VERIFY(gate->entered.load());
        QVERIFY(putFile(base.child("other").text()));
        QTRY_VERIFY(model.indexOf(QVariant::fromValue(base.child("other"))) >= 0);
        QCOMPARE(selected.data(DirectoryModel::NameRole).toString(), "old");
        QCOMPARE(removed.size(), 0);
        QCOMPARE(inserted.size(), 1); // Only the independent name was inserted.
        QVERIFY(operation->running());
        model.refresh();
        QTRY_VERIFY(!model.refreshing());
        QCOMPARE(selected.data(DirectoryModel::NameRole).toString(), "old");
        model.setDescending(true);
        QTRY_COMPARE(model.data(model.index(0), DirectoryModel::NameRole).toString(), "other");
        QCOMPARE(removed.size(), 0);
        gate->release();
        QTRY_VERIFY(!operation->running());
        QCOMPARE(renamed.size(), 1);
        QCOMPARE(removed.size(), 0);
        QCOMPARE(inserted.size(), 1);
        QVERIFY(selected.isValid());
        QCOMPARE(selected.data(DirectoryModel::NameRole).toString(), "new");
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void heldModelCanNavigateOrDie_data() {
        QTest::addColumn<bool>("destroy");
        QTest::newRow("navigate") << false;
        QTest::newRow("destroy") << true;
    }
    void heldModelCanNavigateOrDie() {
        QFETCH(bool, destroy);
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(putFile(base.child("old").text()));
        DirectoryServices services;
        auto model = std::make_unique<DirectoryModel>(&services, nullptr);
        model->setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model->status(), DirectoryModel::Ready);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto operation = delayedRename(services, readEntry(base.child("old")), "new", gate);
        QTRY_VERIFY(gate->entered.load());
        if (destroy)
            model.reset();
        else
            model->setPath("");
        gate->release();
        QTRY_VERIFY(!operation->running());
        QCOMPARE(operation->result().value("status").toString(), "done");
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void renameCannotRewritePendingNavigationSource() {
        QTemporaryDir directory;
        const Location base(directory.path());
        const auto other = base.child("other");
        QVERIFY(QDir().mkdir(other.text()));
        QVERIFY(putFile(base.child("old").text(), "A"));
        QVERIFY(putFile(other.child("old").text(), "B"));
        auto gate = std::make_shared<OperationGate>();
        DirectoryServices services(nullptr, {}, {}, {}, [gate, other](auto input) {
            const bool pending = input.context.folder == other;
            auto result = ProjectionWorker::calculateListing(std::move(input));
            if (pending)
                gate->wait();
            return result;
        });
        const auto release = qScopeGuard([&] { gate->release(); });
        Files files(&services, nullptr);
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        model.setPath(QVariant::fromValue(other));
        QTRY_VERIFY(gate->entered.load());
        bool rechecking = false;
        services.changes->setCompletion([&](const auto &changes, auto done) {
            services.models->recheck(changes, std::move(done));
            rechecking = true;
        });
        auto operation =
            std::unique_ptr<FileOperation>(files.rename(readEntry(base.child("old")), "new"));
        QTRY_VERIFY(rechecking);
        QVERIFY(operation->running());
        gate->release();
        QTRY_VERIFY(!operation->running());
        QCOMPARE(model.loadedPath(), other);
        QCOMPARE(model.count(), 1);
        QCOMPARE(model.data(model.index(0), DirectoryModel::NameRole).toString(), "old");
        QCOMPARE(model.data(model.index(0), DirectoryModel::EntryRole).value<Entry>().location(),
                 other.child("old"));
        QFile file(other.child("old").text());
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), "B");
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void readOrProjectionStartedBeforeHoldCannotPublishRename_data() {
        QTest::addColumn<bool>("projection");
        QTest::newRow("scan") << false;
        QTest::newRow("projection") << true;
    }
    void readOrProjectionStartedBeforeHoldCannotPublishRename() {
        QFETCH(bool, projection);
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(putFile(base.child("old").text()));
        auto readGate = std::make_shared<OperationGate>();
        auto changeGate = std::make_shared<OperationGate>();
        auto enabled = std::make_shared<std::atomic<bool>>(false);
        DirectoryServices services(
            nullptr, {}, {}, {}, [projection, enabled, readGate](auto input) {
                auto result = ProjectionWorker::calculateListing(std::move(input));
                if (projection && enabled->exchange(false))
                    readGate->wait();
                return result;
            });
        const auto release = qScopeGuard([&] {
            readGate->release();
            changeGate->release();
        });
        DirectoryModel model(&services, nullptr);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        if (projection)
            *enabled = true;
        else
            services.scan = [readGate, enabled](const auto &path, const auto &mounts,
                                                const auto &options) {
                auto result = scanFolder(path, mounts, options);
                if (!enabled->exchange(true))
                    readGate->wait();
                return result;
            };
        QPersistentModelIndex selected(model.index(0));
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        model.refresh();
        QTRY_VERIFY(readGate->entered.load());
        auto operation = delayedRename(services, readEntry(base.child("old")), "new", changeGate);
        QTRY_VERIFY(changeGate->entered.load());
        readGate->release();
        QTRY_VERIFY(!model.refreshing());
        QCOMPARE(removed.size(), 0);
        QCOMPARE(selected.data(DirectoryModel::NameRole).toString(), "old");
        changeGate->release();
        QTRY_VERIFY(!operation->running());
        QCOMPARE(removed.size(), 0);
        QCOMPARE(selected.data(DirectoryModel::NameRole).toString(), "new");
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void oneHoldCannotReleaseAnother() {
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(putFile(base.child("old").text()));
        DirectoryServices services;
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        model.holdNames(1, {"old", "new"});
        model.holdNames(2, {"old", "new"});
        QCOMPARE(::rename(base.child("old").bytes(), base.child("new").bytes()), 0);
        bool checked = false;
        model.recheck({"old", "new"}, [&] { checked = true; }, {1});
        QTRY_VERIFY(checked);
        QVERIFY(model.indexOf(QVariant::fromValue(base.child("old"))) >= 0);
        model.releaseNames(1);
        model.refresh();
        QTRY_VERIFY(!model.refreshing());
        QVERIFY(model.indexOf(QVariant::fromValue(base.child("old"))) >= 0);
        model.releaseNames(2);
        QTRY_VERIFY(model.indexOf(QVariant::fromValue(base.child("new"))) >= 0);
        QCOMPARE(model.indexOf(QVariant::fromValue(base.child("old"))), -1);
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void failedRecheckStillWaitsForRenameAnnouncement() {
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(putFile(base.child("old").text()));
        auto gate = std::make_shared<OperationGate>();
        auto blockProjection = std::make_shared<std::atomic<bool>>(false);
        DirectoryServices services(nullptr, {}, {}, {}, [gate, blockProjection](auto input) {
            auto result = ProjectionWorker::calculateListing(std::move(input));
            if (blockProjection->exchange(false))
                gate->wait();
            return result;
        });
        const auto release = qScopeGuard([&] { gate->release(); });
        Files files(&services, nullptr);
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        services.scan = [](const auto &path, const auto &, const auto &) {
            ScanResult result;
            result.error = {"permission", path, {}};
            return result;
        };
        *blockProjection = true;
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        auto operation =
            std::unique_ptr<FileOperation>(files.rename(readEntry(base.child("old")), "new"));
        QTRY_VERIFY(gate->entered.load());
        QTRY_VERIFY(model.stale());
        QCOMPARE(renamed.size(), 0);
        QVERIFY(operation->running());
        gate->release();
        QTRY_VERIFY(!operation->running());
        QCOMPARE(operation->result().value("status").toString(), "done");
        QCOMPARE(renamed.size(), 1);
        QVERIFY(model.indexOf(QVariant::fromValue(base.child("new"))) >= 0);
        QCOMPARE(model.indexOf(QVariant::fromValue(base.child("old"))), -1);
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void inactiveRenameReleasesNamesAndLaterAnnounces() {
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(putFile(base.child("old").text()));
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services;
        delete services.changes;
        services.changes = new ChangePool([now] { return now->load(); }, {}, &services);
        services.changes->setCompletion([&](const auto &changes, auto done) {
            services.models->recheck(changes, std::move(done));
        });
        services.gatherInterval = 0;
        DirectoryModel model(&services, nullptr);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto operation = delayedRename(services, readEntry(base.child("old")), "new", gate, true);
        QTRY_VERIFY(gate->entered.load());
        QCOMPARE(::rename(base.child("old").bytes(), base.child("saved").bytes()), 0);
        *now = 5001;
        services.changes->poll();
        QTRY_COMPARE(model.indexOf(QVariant::fromValue(base.child("old"))), -1);
        QTRY_VERIFY(model.indexOf(QVariant::fromValue(base.child("saved"))) >= 0);
        QCOMPARE(::rename(base.child("saved").bytes(), base.child("old").bytes()), 0);
        QTRY_VERIFY(model.indexOf(QVariant::fromValue(base.child("old"))) >= 0);
        QVERIFY(operation->running());
        gate->release();
        QTRY_VERIFY(!operation->running());
        QCOMPARE(renamed.size(), 1);
        QVERIFY(model.indexOf(QVariant::fromValue(base.child("new"))) >= 0);
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void modelsAndWatchersCanOutliveServices() {
        QTemporaryDir directory;
        auto services = std::make_unique<DirectoryServices>();
        auto model = std::make_unique<DirectoryModel>(services.get(), nullptr);
        auto watcher = std::make_unique<PathWatcher>(services.get(), nullptr);
        model->setPath(directory.path());
        watcher->setPaths({directory.filePath("missing")});
        QTRY_COMPARE(model->status(), DirectoryModel::Ready);
        QTRY_VERIFY(watcher->ready());
        QTRY_COMPARE(services->reads->threads(), 0);
        services.reset();
        model.reset();
        watcher.reset();
        QCoreApplication::processEvents();
    }

    void createFolderNamesAndExistingItems_data() {
        QTest::addColumn<QString>("name");
        for (const auto &name : QStringList{"#", "?", "%", "line\nbreak", QString(255, 'a'),
                                            ".hidden", "same", "Same"})
            QTest::newRow(qPrintable(name)) << name;
    }
    void createFolderNamesAndExistingItems() {
        QFETCH(QString, name);
        QTemporaryDir directory;
        const auto path = Location(directory.path()).child(name);
        Sys::resetUiThreadCalls();
        const auto result = createDirect(path);
        QCOMPARE(result.result.value("status").toString(), "done");
        const auto entry = result.result.value("entry").value<Entry>();
        QCOMPARE(entry.location(), path);
        QVERIFY(entry.isFolder());
        QVERIFY(entry.data()->own);
        QCOMPARE(result.touched.size(), 1);
        QVERIFY(result.touched.first().names.contains(name.toUtf8()));
        const auto existing = createDirect(path).result;
        QCOMPARE(existing.value("status").toString(), "failed");
        QCOMPARE(existing.value("code").toString(), "exists");
        QCOMPARE(existing.value("items").toList().first().toMap().value("status").toString(),
                 "untouched");
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }

    void tooLongNamesAreRefused_data() {
        QTest::addColumn<QString>("call");
        QTest::addColumn<int>("size");
        for (const auto &call : {"makeFolder", "rename-file", "rename-folder"})
            for (int size : {255, 256})
                QTest::addRow("%s-%d", call, size) << QString::fromLatin1(call) << size;
    }
    void tooLongNamesAreRefused() {
        QFETCH(QString, call);
        QFETCH(int, size);
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(call == "rename-folder" ? QDir().mkdir(base.child("old").text())
                                        : putFile(base.child("old").text()));
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        const auto old = model.get(0).toMap().value("entry").value<Entry>();
        const QString name(size, 'n');
        const std::unique_ptr<FileOperation> operation(
            call == "makeFolder" ? files.makeFolder(QVariant::fromValue(base), name)
                                 : files.rename(old, name));
        QTRY_VERIFY(!operation->running());
        const auto result = operation->result();
        const auto item = result.value("items").toList().value(0).toMap();
        const bool fits = size == 255;
        QCOMPARE(result.value("status").toString(), fits ? "done" : "failed");
        QCOMPARE(result.value("code").toString(), fits ? "" : "name-too-long");
        QCOMPARE(item.value("status").toString(), fits ? "done" : "untouched");
        QCOMPARE(item.value("code").toString(), fits ? "" : "name-too-long");
        QStringList expected{"old"};
        if (fits)
            expected = call == "makeFolder" ? QStringList{name, "old"} : QStringList{name};
        QCOMPARE(
            QDir(directory.path())
                .entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                           QDir::Name),
            expected);
        QCOMPARE(model.count(), expected.size());
        for (const auto &shown : expected)
            QVERIFY(model.indexOf(QVariant::fromValue(base.child(shown))) >= 0);
    }

    void createFolderNeverReplacesOrMakesParents() {
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(putFile(base.child("file").text(), "kept"));
        QVERIFY(::symlink("missing", QFile::encodeName(base.child("link").text())) == 0);
        for (const auto &name : {"file", "link"})
            QCOMPARE(createDirect(base.child(name)).result.value("code").toString(), "exists");
        QFile file(base.child("file").text());
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), "kept");
        const auto missing = createDirect(base.child("missing").child("child")).result;
        QCOMPARE(missing.value("code").toString(), "missing");
        QVERIFY(!QDir(base.child("missing").text()).exists());
        QCOMPARE(createDirect({}).result.value("code").toString(), "invalid");
        QCOMPARE(createDirect(Location("/")).result.value("code").toString(), "invalid");
        DirectoryServices services;
        Files files(&services, nullptr);
        for (const auto &name : QStringList{"", ".", "..", "/", QString(QChar::Null)}) {
            auto operation =
                std::unique_ptr<FileOperation>(files.makeFolder(QVariant::fromValue(base), name));
            QTRY_VERIFY(!operation->running());
            QCOMPARE(operation->result().value("code").toString(), "invalid");
        }
    }

    void createFolderWithByteExactParentAndUmask() {
        QTemporaryDir directory;
        const auto bytes = QFile::encodeName(directory.path()) + "/parent-\xff";
        QVERIFY(::mkdir(bytes.constData(), 0700) == 0);
        const auto path = Location::fromBytes(bytes).child("#?%\n");
        const auto cleanup = qScopeGuard([&] {
            ::rmdir(path.bytes().constData());
            ::rmdir(bytes.constData());
        });
        ChangeResult result;
        std::thread worker([&] {
            const auto previous = ::umask(0077);
            auto task = std::make_shared<Task>(Task::Kind::Change);
            task->begin();
            result = makeFolder(path, {}, task);
            ::umask(previous);
        });
        worker.join();
        QCOMPARE(result.result.value("status").toString(), "done");
        QCOMPARE(result.result.value("entry").value<Entry>().location(), path);
        struct stat facts{};
        QVERIFY(::lstat(path.bytes().constData(), &facts) == 0);
        QCOMPARE(facts.st_mode & 0777, mode_t(0700));
        QVERIFY(path.uri().contains("%FF"));
    }

    void createFolderErrorsBeforeAndAfterEffect_data() {
        QTest::addColumn<bool>("after");
        QTest::newRow("before") << false;
        QTest::newRow("after") << true;
    }
    void createFolderErrorsBeforeAndAfterEffect() {
        QFETCH(bool, after);
        QTemporaryDir directory;
        const auto path = Location(directory.path()).child("new");
        bool fired = false;
        const auto result = createDirect(path, [&](const auto &call, auto phase) {
                                if (call.kind == Sys::CallKind::MakeDirectoryAt &&
                                    phase == (after ? Sys::Phase::After : Sys::Phase::Before)) {
                                    fired = true;
                                    return EIO;
                                }
                                return 0;
                            }).result;
        QVERIFY(fired);
        QCOMPARE(QDir(path.text()).exists(), after);
        QCOMPARE(result.value("status").toString(), "failed");
        const auto item = result.value("items").toList().first().toMap();
        QCOMPARE(item.value("status").toString(), after ? "unknown" : "untouched");
        QCOMPARE(item.value("places").toList().size(), after ? 1 : 0);
    }

    void createFolderFailedFreshFactsLeaveUnknownPlace() {
        QTemporaryDir directory;
        const auto path = Location(directory.path()).child("new");
        bool made = false;
        const auto result =
            createDirect(path, [&](const auto &call, auto phase) {
                if (call.kind == Sys::CallKind::MakeDirectoryAt && phase == Sys::Phase::After)
                    made = true;
                return made && call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::Before
                           ? EIO
                           : 0;
            }).result;
        QCOMPARE(result.value("status").toString(), "failed");
        QCOMPARE(result.value("code").toString(), "unknown");
        QVERIFY(QDir(path.text()).exists());
        QCOMPARE(result.value("items").toList().first().toMap().value("places").toList(),
                 QVariantList{QVariant::fromValue(path)});
    }

    void changesWaitForAllModelsAndKeepCallerPath() {
        QTemporaryDir directory;
        const Location base(directory.path());
        const auto alias = base.child("alias");
        QVERIFY(::symlink(".", alias.bytes().constData()) == 0);
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel direct(&services, nullptr), linked(&services, nullptr);
        direct.setWatch(false);
        linked.setWatch(false);
        direct.setPath(QVariant::fromValue(base));
        linked.setPath(QVariant::fromValue(alias));
        QTRY_COMPARE(direct.status(), DirectoryModel::Ready);
        QTRY_COMPARE(linked.status(), DirectoryModel::Ready);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        modelScanGate(services, gate);
        QStringList order;
        auto operation =
            std::unique_ptr<FileOperation>(files.makeFolder(QVariant::fromValue(alias), "created"));
        QSignalSpy finished(operation.get(), &FileOperation::finished);
        const auto rootSignal =
            connect(&files, &Files::finished, this, [&](auto, auto) { order.append("files"); });
        connect(operation.get(), &FileOperation::finished, this, [&](auto result) {
            QVERIFY(direct.indexOf(QVariant::fromValue(base.child("created"))) >= 0);
            QVERIFY(linked.indexOf(result.value("entry")) >= 0);
            QCOMPARE(files.running(), 1); // The second change still awaits its later named read.
            order.append("operation");
        });
        QTRY_VERIFY(gate->entered.load());
        QTRY_COMPARE(services.changes->threads(), 0);
        QCOMPARE(files.running(), 1);
        QVERIFY(operation->running());
        QCOMPARE(finished.size(), 0);
        auto next =
            std::unique_ptr<FileOperation>(files.makeFolder(QVariant::fromValue(alias), "second"));
        QTRY_VERIFY(QDir(alias.child("second").text()).exists());
        QTRY_COMPARE(services.changes->threads(), 0);
        QVERIFY(next->running());
        QCOMPARE(files.running(), 2);
        Sys::resetUiThreadCalls();
        gate->release();
        QTRY_COMPARE(finished.size(), 1);
        QTRY_VERIFY(!next->running());
        QCOMPARE(files.running(), 0);
        QCOMPARE(operation->result().value("status").toString(), "done");
        QCOMPARE(order.first(), "operation");
        QCOMPARE(order[1], "files");
        disconnect(rootSignal);
        QCOMPARE(Sys::uiThreadCalls(), 0);
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void rechecksFollowReadsAlreadyInFlight() {
        QTemporaryDir directory;
        const Location base(directory.path());
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        modelScanGate(services, gate);
        model.refresh();
        QTRY_VERIFY(gate->entered.load());
        auto operation =
            std::unique_ptr<FileOperation>(files.makeFolder(QVariant::fromValue(base), "created"));
        QTRY_COMPARE(services.changes->threads(), 0);
        QVERIFY(operation->running());
        gate->release();
        QTRY_VERIFY(!operation->running());
        QVERIFY(model.indexOf(QVariant::fromValue(base.child("created"))) >= 0);
        QTRY_COMPARE(services.reads->threads(), 0);
        int calls = 0;
        model.recheck({}, [&] { ++calls; });
        QCOMPARE(calls, 1);
    }

    void modelWaitReleasedOnNavigationDestructionAndTimeout_data() {
        QTest::addColumn<int>("ending");
        QTest::newRow("navigate") << 0;
        QTest::newRow("destroy") << 1;
        QTest::newRow("timeout") << 2;
        QTest::newRow("read-error") << 3;
    }
    void modelWaitReleasedOnNavigationDestructionAndTimeout() {
        QFETCH(int, ending);
        QTemporaryDir directory;
        const Location base(directory.path());
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        Files files(&services, nullptr);
        auto model = std::make_unique<DirectoryModel>(&services, nullptr);
        model->setWatch(false);
        model->setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model->status(), DirectoryModel::Ready);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        services.scan = [gate, ending](const auto &path, const auto &mounts, const auto &options) {
            auto result = scanFolder(path, mounts, options);
            gate->wait();
            if (ending == 3)
                result.error = {"permission", path, {}};
            return result;
        };
        auto operation =
            std::unique_ptr<FileOperation>(files.makeFolder(QVariant::fromValue(base), "created"));
        QSignalSpy finished(operation.get(), &FileOperation::finished);
        QTRY_VERIFY(gate->entered.load());
        QVERIFY(operation->running());
        if (ending == 0)
            model->setPath("");
        else if (ending == 1)
            model.reset();
        else if (ending == 2) {
            *now = 5000;
            services.reads->poll();
        } else
            gate->release();
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(operation->result().value("status").toString(), "done");
        QCOMPARE(files.running(), 0);
        if (ending >= 2) {
            QVERIFY(model->stale());
            QCOMPARE(model->refreshError().value("code").toString(),
                     ending == 2 ? "not-responding" : "permission");
        }
        gate->release();
        QTRY_COMPARE(services.reads->threads(), 0);
        QCoreApplication::processEvents();
        QCOMPARE(finished.size(), 1);
    }

    void writesAndPathsUpdateUnwatchedModels() {
        QTemporaryDir directory;
        const Location base(directory.path());
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        auto saved = std::unique_ptr<FileOperation>(
            files.writeAtomic(QVariant::fromValue(base.child("saved")), QString("data")));
        QTRY_VERIFY(!saved->running());
        QCOMPARE(saved->result().value("status").toString(), "done");
        const auto row = model.indexOf(QVariant::fromValue(base.child("saved")));
        QVERIFY(row >= 0);
        QCOMPARE(model.data(model.index(row), DirectoryModel::SizeRole).toULongLong(), 4);
        auto path = std::unique_ptr<FileOperation>(
            files.makePath(QVariant::fromValue(base.child("parents").child("child"))));
        QTRY_VERIFY(!path->running());
        QCOMPARE(path->result().value("status").toString(), "done");
        QVERIFY(model.indexOf(QVariant::fromValue(base.child("parents"))) >= 0);
        auto existing = std::unique_ptr<FileOperation>(
            files.makePath(QVariant::fromValue(base.child("parents").child("child"))));
        QTRY_VERIFY(!existing->running());
        QCOMPARE(existing->result().value("status").toString(), "done");
        model.setShowHidden(true);
        auto locked = std::unique_ptr<FileOperation>(
            files.writeAtomic(QVariant::fromValue(base.child("saved")), QString("locked"),
                              {{"lockFile", QVariant::fromValue(base.child(".lock"))}}));
        QTRY_VERIFY(!locked->running());
        QCOMPARE(locked->result().value("status").toString(), "done");
        QVERIFY(model.indexOf(QVariant::fromValue(base.child(".lock"))) >= 0);
    }

    void recordedChangesMergeByIdentityAndRejectFailedFacts() {
        QTemporaryDir directory;
        QList<FolderChange> touched;
        bool recorded = false;
        bool rejected = false;
        std::thread worker([&] {
            Descriptor folder(Sys::open(QFile::encodeName(directory.path()), O_PATH | O_DIRECTORY));
            recorded = recordChange(&touched, folder.get(), "first") &&
                       recordChange(&touched, folder.get(), "second");
            Sys::ScopedHook hook([](const auto &call, auto phase) {
                return call.kind == Sys::CallKind::StatAt && phase == Sys::Phase::Before ? EIO : 0;
            });
            rejected = !recordChange(&touched, folder.get(), "failed");
        });
        worker.join();
        QVERIFY(recorded);
        QVERIFY(rejected);
        QCOMPARE(touched.size(), 1);
        QCOMPARE(touched.first().names, (QSet<QByteArray>{"first", "second"}));
    }

    void javascriptCreatesFolderAfterCallReturns() {
        QTemporaryDir directory;
        const Location base(directory.path());
        QQmlEngine engine;
        QVERIFY(qmlFiles(engine, base));
        DirectoryModel model;
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        engine.globalObject().setProperty("model", engine.newQObject(&model));
        const auto setup =
            engine.evaluate("var created = null; var returned = false; var shownAtFinish = false;"
                            "var create = Files.makeFolder(queryPath, 'created');"
                            "create.finished.connect(function(result) {"
                            "  shownAtFinish = returned && model.indexOf(result.entry) >= 0;"
                            "  created = result;"
                            "}); returned = true;");
        QVERIFY2(!setup.isError(), qPrintable(setup.toString()));
        QTRY_VERIFY(!engine.globalObject().property("created").isNull());
        QVERIFY(engine
                    .evaluate("shownAtFinish && created.status === 'done'"
                              " && created.entry.isFolder && created.items[0].status === 'done'"
                              " && Files.running === 0")
                    .toBool());
        engine.evaluate("create = null");
        collect(engine);
        model.setPath("");
        QTRY_COMPARE(DirectoryServices::instance()->reads->threads(), 0);
    }

    void javascriptRenameSurvivesOwnerAndCollection() {
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(putFile(base.child("old").text(), "kept"));
        QQmlEngine engine;
        auto files = qmlFiles(engine, base);
        QVERIFY(files);
        DirectoryModel model;
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        blockChange(*DirectoryServices::instance(), base, gate);
        QTRY_VERIFY(gate->entered.load());
        engine.globalObject().setProperty("model", engine.newQObject(&model));
        auto owner = std::make_unique<QObject>();
        engine.globalObject().setProperty("owner", engine.newQObject(owner.get()));
        const auto setup = engine.evaluate(
            "var answer = null; var returned = false; var order = [];"
            "model.entryRenamed.connect(function(before, after) {"
            " if (model.indexOf(after) >= 0 && model.indexOf(before) < 0) order.push('renamed');"
            "});"
            "var change = Files.rename(model.get(0).entry, 'new', owner);"
            "change.finished.connect(function(result) {"
            " if (returned && model.indexOf(result.entry) >= 0) order.push('operation');"
            " answer = result;"
            "});"
            "Files.finished.connect(function(view, result) {"
            " if (result.entry.name === 'new') order.push('files');"
            "}); returned = true;");
        QVERIFY2(!setup.isError(), qPrintable(setup.toString()));
        QPointer<FileOperation> view =
            qobject_cast<FileOperation *>(engine.globalObject().property("change").toQObject());
        QVERIFY(view);
        engine.evaluate("change = null");
        owner.reset();
        collect(engine);
        QVERIFY(view);
        gate->release();
        QTRY_VERIFY(!engine.globalObject().property("answer").isNull());
        QVERIFY(engine
                    .evaluate("answer.status === 'done' && answer.entry.name === 'new'"
                              " && order.join(',') === 'renamed,operation,files'"
                              " && Files.running === 0")
                    .toBool());
        QTRY_VERIFY(collected(engine, view));
        QFile saved(base.child("new").text());
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), "kept");
        QTRY_COMPARE(DirectoryServices::instance()->changes->threads(), 0);
        QTRY_COMPARE(DirectoryServices::instance()->reads->threads(), 0);
    }

    void navigatingModelReleasesOldFolderRecheckWhenNewRowsArrive() {
        QTemporaryDir directory;
        const Location base(directory.path());
        QVERIFY(QDir().mkdir(base.child("other").text()));
        DirectoryServices services;
        Files files(&services, nullptr);
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        modelScanGate(services, gate);
        model.setPath(QVariant::fromValue(base.child("other")));
        QTRY_VERIFY(gate->entered.load());
        auto operation =
            std::unique_ptr<FileOperation>(files.makeFolder(QVariant::fromValue(base), "created"));
        QTRY_COMPARE(services.changes->threads(), 0);
        QVERIFY(operation->running());
        gate->release();
        QTRY_VERIFY(!operation->running());
        QCOMPARE(model.loadedPath(), base.child("other"));
        QCOMPARE(model.count(), 0);
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void registryDestructionEndsPendingModelWait() {
        QTemporaryDir directory;
        const Location base(directory.path());
        DirectoryServices services;
        DirectoryModel model(&services, nullptr);
        model.setWatch(false);
        model.setPath(QVariant::fromValue(base));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        auto gate = std::make_shared<OperationGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        modelScanGate(services, gate);
        FolderChange change;
        change.names = {"name"};
        std::thread worker([&] {
            Descriptor folder(Sys::open(base.bytes(), O_PATH | O_DIRECTORY));
            change.folder = *openedIdentity(folder.get());
        });
        worker.join();
        int done = 0;
        auto registry = std::make_unique<ModelRegistry>();
        registry->add(&model);
        registry->recheck({change}, [&] { ++done; });
        QTRY_VERIFY(gate->entered.load());
        QCOMPARE(done, 0);
        registry.reset();
        QCOMPARE(done, 1);
        gate->release();
        QTRY_COMPARE(services.reads->threads(), 0);
        QTRY_VERIFY(!model.refreshing());
        QCOMPARE(done, 1);
        model.setPath("");
        model.recheck({"name"}, [&] { ++done; });
        QCOMPARE(done, 2);
    }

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
        QTRY_VERIFY(collected(engine, operation));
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
        QTRY_VERIFY(collected(engine, view));
        QTRY_COMPARE(services->reads->threads(), 0);

        engine.evaluate("var retained = Files.stat(queryPath)");
        QPointer<FileOperation> retained =
            qobject_cast<FileOperation *>(engine.globalObject().property("retained").toQObject());
        QVERIFY(retained);
        QTRY_VERIFY(!retained->running());
        collect(engine);
        QVERIFY(retained);
        engine.evaluate("retained = null");
        QTRY_VERIFY(collected(engine, retained));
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
        QTRY_VERIFY(collected(engine, operation));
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

static int holdChild(int argc, char **argv, bool withApp) {
    auto app = withApp ? std::make_unique<QCoreApplication>(argc, argv) : nullptr;
    auto registry = std::make_unique<ModelRegistry>(app.get());
    const auto request = registry->holdRequest();
    auto task = std::make_shared<Task>(Task::Kind::Change);
    QTemporaryDir directory;
    const Location base(directory.path());
    if (!directory.isValid() || !putFile(base.child("old").text(), "kept"))
        return 1;
    ChangeResult result;
    std::atomic<bool> returned = false;
    std::thread worker([&] {
        const auto entry = statItem(base.child("old"), {}).value("entry").value<Entry>();
        task->begin();
        result = renameEntry(entry, base.child("new"), task, {}, request);
        task->finish(result.result);
        returned = true;
    });
    if (withApp) {
        while (!registry->pendingHolds())
            std::this_thread::yield();
        if (returned)
            std::abort();
        // The app owns the registry; destroy it without running its queued hold.
        registry.release();
        app.reset();
    }
    worker.join();
    QFile file(base.child("new").text());
    return returned && result.result.value("status").toString() == "done" &&
                   file.open(QIODevice::ReadOnly) && file.readAll() == "kept" &&
                   !QFile::exists(base.child("old").text())
               ? 0
               : 1;
}

int main(int argc, char **argv) {
    if (argc == 2 && QByteArray(argv[1]) == "--hold-no-app")
        return holdChild(argc, argv, false);
    if (argc == 2 && QByteArray(argv[1]) == "--hold-app-gone")
        return holdChild(argc, argv, true);
    QCoreApplication app(argc, argv);
    OperationTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_operation.moc"
