// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys.h"
#include "directory/directorymodel.h"
#include "qml/files.h"
#include <QAbstractItemModelTester>
#include <QItemSelectionModel>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QtTest>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <future>
#include <limits>
#include <mutex>
#include <random>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

using namespace Fio;

class UnwatchedModel : public DirectoryModel {
public:
    UnwatchedModel(DirectoryServices *services, QObject *parent)
        : DirectoryModel(services, parent) {
        setWatch(false);
    }
};

static bool writeFile(const QString &path, const QByteArray &bytes = "data") {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

static QList<QString> names(const DirectoryModel &model) {
    QList<QString> result;
    for (int row = 0; row < model.count(); ++row)
        result.append(model.get(row).toMap().value("name").toString());
    return result;
}

struct Fixture {
    QTemporaryDir folder{qEnvironmentVariable("TMPDIR") + "/model-XXXXXX"};
    DirectoryServices services;
    DirectoryModel model{&services, nullptr};
    QAbstractItemModelTester tester{&model, QAbstractItemModelTester::FailureReportingMode::QtTest};
    Fixture() { model.setWatch(false); }
    QString path(const QString &name = {}) const {
        return name.isEmpty() ? folder.path() : folder.filePath(name);
    }
};

// Looks at a model whenever any of its signals arrives.
class SignalWatcher : public QObject {
    Q_OBJECT
public:
    SignalWatcher(QObject *model, std::function<void(const QByteArray &)> look)
        : m_look(std::move(look)) {
        const auto type = model->metaObject();
        const auto seen = metaObject()->method(metaObject()->indexOfSlot("seen()"));
        for (int i = QObject::staticMetaObject.methodCount(); i < type->methodCount(); ++i)
            if (type->method(i).methodType() == QMetaMethod::Signal)
                connect(model, type->method(i), this, seen);
    }
public slots:
    void seen() { m_look(sender()->metaObject()->method(senderSignalIndex()).name()); }

private:
    std::function<void(const QByteArray &)> m_look;
};

struct ProjectionGate {
    std::atomic<int> entered = 0;
    std::atomic<int> active = 0;
    std::atomic<int> maximum = 0;
    std::mutex mutex;
    std::condition_variable condition;
    bool released = false;
    ProjectionOutput calculate(ProjectionInput input) {
        ++entered;
        const int count = ++active;
        maximum = std::max(maximum.load(), count);
        {
            std::unique_lock lock(mutex);
            condition.wait(lock, [&] { return released; });
        }
        auto result = ProjectionWorker::calculateListing(std::move(input));
        --active;
        return result;
    }
    void release() {
        std::lock_guard lock(mutex);
        released = true;
        condition.notify_all();
    }
};

struct ReleaseGate {
    std::shared_ptr<ProjectionGate> gate;
    ~ReleaseGate() { gate->release(); }
};

struct StepGate {
    std::mutex mutex;
    std::condition_variable condition;
    std::atomic<int> entered = 0;
    int permits = 0;
    bool stopped = false;
    ProjectionOutput calculate(ProjectionInput input) {
        const int step = ++entered;
        {
            std::unique_lock lock(mutex);
            condition.wait(lock, [&] { return stopped || permits >= step; });
        }
        return ProjectionWorker::calculateListing(std::move(input));
    }
    void allow(int step) {
        std::lock_guard lock(mutex);
        permits = step;
        condition.notify_all();
    }
    void release() {
        std::lock_guard lock(mutex);
        stopped = true;
        condition.notify_all();
    }
};

struct ReleaseSteps {
    std::shared_ptr<StepGate> gate;
    ~ReleaseSteps() { gate->release(); }
};

static Entry modelEntry(const Location &folder, const QByteArray &name, quint64 size = 4,
                        quint64 inode = 1) {
    EntryData data;
    data.name = name;
    data.location = Location::fromBytes(folder.bytes() + "/" + name);
    data.own = EntryFacts{1, inode, S_IFREG, {1, 0}, size, FileTime{qint64(size), 0}};
    return Entry::fromData(std::move(data));
}

struct ScanFeed {
    std::mutex mutex;
    std::condition_variable condition;
    std::atomic<int> entered = 0;
    int allowed = std::numeric_limits<int>::max();
    bool stopped = false;
    ScanResult result;
    ScanResult read(const Location &, const MountTable::Entries &, const ScanOptions &) {
        std::unique_lock lock(mutex);
        auto captured = result;
        const int step = ++entered;
        condition.wait(lock, [&] { return stopped || allowed >= step; });
        return captured;
    }
    void set(ScanResult value, int permits = std::numeric_limits<int>::max()) {
        std::lock_guard lock(mutex);
        result = std::move(value);
        allowed = permits;
        condition.notify_all();
    }
    void release() {
        std::lock_guard lock(mutex);
        stopped = true;
        condition.notify_all();
    }
};

struct ReleaseScan {
    std::shared_ptr<ScanFeed> feed;
    ~ReleaseScan() { feed->release(); }
};

static void useScanFeed(DirectoryServices &services, const std::shared_ptr<ScanFeed> &feed) {
    services.scan = [feed](const auto &path, const auto &mounts, const auto &options) {
        return feed->read(path, mounts, options);
    };
}

class InitialMountSource final : public MountTable::Source {
public:
    std::atomic<int> attempts = 0;
    std::mutex mutex;
    std::condition_variable condition;
    bool released = false;
    bool stopped = false;
    bool fail = false;
    std::optional<QByteArray> read() override {
        ++attempts;
        std::unique_lock lock(mutex);
        condition.wait(lock, [&] { return released || stopped; });
        if (fail)
            return {};
        return QByteArray("1 0 0:1 / / rw - ext4 disk rw\n");
    }
    bool waitForChange() override {
        std::unique_lock lock(mutex);
        condition.wait(lock, [&] { return stopped; });
        return false;
    }
    void interrupt() override {
        std::lock_guard lock(mutex);
        stopped = true;
        condition.notify_all();
    }
    void release() {
        std::lock_guard lock(mutex);
        released = true;
        condition.notify_all();
    }
};

class ModelTest : public QObject {
    Q_OBJECT
private slots:
    void chainedHoldsPreserveUnpublishedRename() {
        QTemporaryDir folder;
        const Location path(folder.path());
        const auto a = modelEntry(path, "a"), b = modelEntry(path, "b"), c = modelEntry(path, "c");
        auto feed = std::make_shared<ScanFeed>();
        ScanResult source;
        source.folder = path;
        source.entries = {a};
        feed->set(source);
        auto gate = std::make_shared<StepGate>();
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        useScanFeed(services, feed);
        ReleaseSteps release{gate};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        gate->allow(1);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QItemSelectionModel selection(&model);
        selection.select(model.index(0), QItemSelectionModel::Select);
        QPersistentModelIndex selected(model.index(0));
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        model.holdNames(1, {"a", "b"});
        QTRY_COMPARE(gate->entered.load(), 2);
        model.applyEntryRenamed(a, b);
        model.holdNames(2, {"b", "c"});
        model.applyEntryRenamed(b, c);
        gate->release();
        QTRY_COMPARE(renamed.size(), 2);
        QCOMPARE(names(model), QList<QString>{"c"});
        QVERIFY(selected.isValid());
        QCOMPARE(selected.data(DirectoryModel::NameRole).toString(), "c");
        QCOMPARE(selection.selectedRows().size(), 1);
        QCOMPARE(removed.size(), 0);
        QCOMPARE(inserted.size(), 0);
        model.releaseNames(1, false);
        model.releaseNames(2, false);
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void clearedListingRejectsPendingProjection_data() {
        QTest::addColumn<bool>("rename");
        QTest::addColumn<QString>("ending");
        for (bool rename : {false, true})
            for (const auto &ending : {"missing", "not-a-folder", "empty", "navigate", "destroy"})
                QTest::newRow((QByteArray(rename ? "rename-" : "settings-") + ending).constData())
                    << rename << QString::fromLatin1(ending);
    }

    void clearedListingRejectsPendingProjection() {
        QFETCH(bool, rename);
        QFETCH(QString, ending);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path()), other(folder.filePath("B"));
        auto feed = std::make_shared<ScanFeed>();
        ScanResult source;
        source.folder = path;
        source.entries = {modelEntry(path, "old.txt")};
        feed->set(source);
        auto gate = std::make_shared<StepGate>();
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        useScanFeed(services, feed);
        ReleaseSteps release{gate};
        auto model = std::make_unique<UnwatchedModel>(&services, nullptr);
        model->setPath(folder.path());
        gate->allow(1);
        QTRY_COMPARE(model->status(), DirectoryModel::Ready);
        int announced = 0;
        connect(model.get(), &DirectoryModel::entryRenamed, this, [&] { ++announced; });
        if (rename)
            model->applyEntryRenamed(source.entries.first(), modelEntry(path, "new.txt"));
        else
            model->setDescending(true);
        QTRY_COMPARE(gate->entered.load(), 2);
        int checked = 0;
        if (ending == "missing" || ending == "not-a-folder") {
            ScanResult failed;
            failed.error = {ending.toLatin1(), path, path.parent()};
            feed->set(failed);
            model->recheck({"old.txt", "new.txt"}, [&] { ++checked; });
            QTRY_COMPARE(checked, 1);
            QVERIFY(!model->loadedPath().valid());
        } else if (ending == "destroy")
            model.reset();
        else if (ending == "empty")
            model->setPath("");
        else {
            source.folder = other;
            source.entries = {modelEntry(other, "destination.png")};
            feed->set(source);
            model->setPath(QVariant::fromValue(other));
        }
        gate->release();
        bool drained = false;
        services.projections->submit(this, {}, [&](auto) { drained = true; });
        QTRY_VERIFY(drained);
        if (model) {
            if (ending == "navigate") {
                QTRY_COMPARE(model->loadedPath(), other);
                QCOMPARE(names(*model), QList<QString>{"destination.png"});
                QCOMPARE(model->get(0).toMap().value("mimeType").toString(), "image/png");
            } else {
                QCOMPARE(model->count(), 0);
                QVERIFY(!model->loadedPath().valid());
                QCOMPARE(model->watching(), DirectoryModel::Off);
                QCOMPARE(model->hiddenCount(), 0);
                QCOMPARE(model->excludedCount(), 0);
                // Dropping an old output must free the worker slot for a new load.
                source.folder = path;
                source.entries = {modelEntry(path, "fresh.png")};
                feed->set(source);
                model->refresh();
                if (ending == "empty")
                    model->setPath(folder.path());
                QTRY_COMPARE(model->status(), DirectoryModel::Ready);
                QCOMPARE(names(*model), QList<QString>{"fresh.png"});
                QCOMPARE(model->get(0).toMap().value("mimeType").toString(), "image/png");
            }
        }
        QCOMPARE(announced, 0);
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void clearDuringProjectionStopsAnnouncements_data() {
        QTest::addColumn<QString>("signal");
        for (const auto &signal : {"countsChanged", "stateChanged", "entryRenamed"})
            QTest::newRow(signal) << QString::fromLatin1(signal);
    }
    void clearDuringProjectionStopsAnnouncements() {
        QFETCH(QString, signal);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        auto gate = std::make_shared<StepGate>();
        auto feed = std::make_shared<ScanFeed>();
        ScanResult source;
        source.folder = path;
        source.entries = {modelEntry(path, "one"), modelEntry(path, "two", 4, 2)};
        feed->set(source);
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        useScanFeed(services, feed);
        ReleaseSteps release{gate};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        gate->allow(1);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        model.setDescending(true);
        QTRY_COMPARE(gate->entered.load(), 2);
        for (const auto &entry : source.entries) {
            auto data = *entry.data();
            data.name += "-new";
            data.location = path.child(QString::fromUtf8(data.name));
            model.applyEntryRenamed(entry, Entry::fromData(std::move(data)));
        }
        ScanResult failed;
        failed.error = {"missing", path, path.parent()};
        feed->set(failed);
        bool cleared = false;
        const auto clear = [&] {
            if (std::exchange(cleared, true))
                return;
            model.refreshLoaded();
            QTRY_VERIFY(!model.loadedPath().valid());
        };
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        if (signal == "countsChanged")
            connect(&model, &DirectoryModel::countsChanged, this, clear);
        else if (signal == "stateChanged")
            connect(&model, &DirectoryModel::stateChanged, this, clear);
        else
            connect(&model, &DirectoryModel::entryRenamed, this, clear);
        gate->release();
        QTRY_VERIFY(cleared);
        bool drained = false;
        services.projections->submit(this, {}, [&](auto) { drained = true; });
        QTRY_VERIFY(drained);
        QCOMPARE(renamed.count(), signal == "entryRenamed" ? 1 : 0);
        QCOMPARE(model.count(), 0);
        QVERIFY(!model.loadedPath().valid());
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void lateReadCannotEnterReplacementListing_data() {
        QTest::addColumn<bool>("deferred");
        QTest::addColumn<QString>("ending");
        for (bool deferred : {false, true})
            for (const auto &ending : {"empty", "navigate", "destroy", "missing"})
                if (deferred || QByteArray(ending) != "missing")
                    QTest::newRow(
                        (QByteArray(deferred ? "deferred-" : "named-") + ending).constData())
                        << deferred << QString::fromLatin1(ending);
    }

    void lateReadCannotEnterReplacementListing() {
        QFETCH(bool, deferred);
        QFETCH(QString, ending);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path()), other(folder.filePath("B"));
        auto scan = std::make_shared<ScanFeed>();
        auto late = std::make_shared<ScanFeed>();
        ScanResult source;
        source.folder = path;
        auto pending = *modelEntry(path, "same.txt", 1).data();
        pending.pending = true;
        source.entries = {Entry::fromData(pending)};
        if (deferred)
            source.deferred = {{"/late-key", {{source.entries.first(), path, {}, false, 0}}}};
        scan->set(source);
        ScanResult old;
        old.folder = path;
        old.entries = {modelEntry(path, "same.txt", 999)};
        late->set(old, 0);
        DirectoryServices services;
        useScanFeed(services, scan);
        services.deferred = [late](const auto &, const auto &, const auto &) {
            return late->read({}, {}, {});
        };
        ReleaseScan release{late};
        auto model = std::make_unique<UnwatchedModel>(&services, nullptr);
        model->setPath(folder.path());
        QTRY_COMPARE(model->status(), DirectoryModel::Ready);
        int checked = 0;
        if (!deferred) {
            useScanFeed(services, late);
            model->recheck({"same.txt"}, [&] { ++checked; });
        }
        QTRY_COMPARE(late->entered.load(), 1);
        if (ending == "destroy")
            model.reset();
        else if (ending == "missing" && deferred) {
            ScanResult failed;
            failed.error = {"missing", path, path.parent()};
            scan->set(failed);
            model->refresh();
            QTRY_VERIFY(!model->loadedPath().valid());
        } else {
            model->setPath("");
        }
        if (model) {
            source.folder = ending == "navigate" ? other : path;
            source.entries = {modelEntry(source.folder, "same.txt", 7)};
            source.deferred.clear();
            scan->set(source);
            useScanFeed(services, scan);
            if (ending == "missing")
                model->refresh();
            else
                model->setPath(QVariant::fromValue(source.folder));
        }
        late->release();
        QTRY_COMPARE(services.reads->threads(), 0);
        if (model) {
            QTRY_COMPARE(model->status(), DirectoryModel::Ready);
            QCOMPARE(model->loadedPath(), source.folder);
            QCOMPARE(model->get(0).toMap().value("size").toULongLong(), 7);
            QCOMPARE(model->get(0).toMap().value("mimeType").toString(), "text/plain");
        }
        if (!deferred)
            QCOMPARE(checked, 1);
    }

    void lastReentrantPathWinsEvenWhenCurrent() {
        Fixture f;
        QVERIFY(writeFile(f.path("one")));
        QVERIFY(writeFile(f.path("two")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        bool redirected = false;
        connect(&f.model, &DirectoryModel::rowsRemoved, this, [&] {
            if (!std::exchange(redirected, true)) {
                f.model.setPath(f.path("missing"));
                f.model.setPath(QVariant::fromValue(Location(f.path())));
            }
        });
        f.model.setPrefix("one");
        QTRY_VERIFY(redirected);
        QTRY_COMPARE(names(f.model), QList<QString>{"one"});
        QTRY_COMPARE(f.services.reads->threads(), 0);
        QCOMPARE(Location::fromVariant(f.model.path()), Location(f.path()));
        QCOMPARE(f.model.status(), DirectoryModel::Ready);
        QVERIFY(f.model.error().isEmpty());
    }

    void awayAndBackWhileRowsChangeKeepsReading_data() {
        QTest::addColumn<QString>("interrupted");
        QTest::newRow("held-read") << QString("held-read");
        QTest::newRow("applying-read") << QString("applying-read");
        QTest::newRow("held-facts") << QString("held-facts");
    }

    void awayAndBackWhileRowsChangeKeepsReading() {
        QFETCH(QString, interrupted);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        const auto known = modelEntry(path, "one-link");
        auto waiting = *known.data();
        waiting.pending = true;
        const auto link = Entry::fromData(waiting);
        ScanResult source;
        source.folder = path;
        source.entries = {modelEntry(path, "one"), modelEntry(path, "two"), link};
        source.deferred = {{"/remote-key", {{link, Location("/remote-key"), {}, true, 0}}}};
        ScanResult facts;
        facts.entries = {known};
        auto scan = std::make_shared<ScanFeed>();
        auto follow = std::make_shared<ScanFeed>();
        scan->set(source);
        follow->set(facts, interrupted == "held-facts" ? 0 : std::numeric_limits<int>::max());
        DirectoryServices services;
        useScanFeed(services, scan);
        services.deferred = [follow](const auto &, const auto &, const auto &) {
            return follow->read({}, {}, {});
        };
        ReleaseScan releaseScan{scan};
        ReleaseScan releaseFollow{follow};
        UnwatchedModel model(&services, nullptr);
        QAbstractItemModelTester tester(&model,
                                        QAbstractItemModelTester::FailureReportingMode::QtTest);
        const auto waitsForFacts = [&] {
            const auto row = model.get(model.indexOf(QVariant::fromValue(known))).toMap();
            return row.value("entry").value<Entry>().data()->pending;
        };
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QTRY_COMPARE(follow->entered.load(), 1);
        if (interrupted != "held-facts")
            QTRY_VERIFY(!waitsForFacts());
        bool redirected = false;
        connect(&model, &DirectoryModel::rowsRemoved, this, [&] {
            if (!std::exchange(redirected, true)) {
                model.setPath(folder.filePath("elsewhere"));
                model.setPath(folder.path());
            }
        });
        if (interrupted == "held-read") {
            scan->set(source, 1);
            model.refresh();
            QTRY_COMPARE(scan->entered.load(), 2);
        }
        if (interrupted == "applying-read") {
            source.entries.removeAt(1);
            scan->set(source);
            model.refresh();
        } else {
            model.setPrefix("one");
        }
        QTRY_VERIFY(redirected);
        scan->set(source);
        follow->set(facts);
        QTRY_VERIFY(!model.refreshing());
        QTRY_VERIFY(!waitsForFacts());
        QTRY_COMPARE(services.reads->threads(), 0);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        model.refresh();
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(names(model), (QList<QString>{"one", "one-link"}));
        QCOMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(model.loadedPath(), path);
    }

    void recheckAfterAwayAndBackShowsHeldChange_data() {
        QTest::addColumn<bool>("reading");
        QTest::newRow("waits-for-read") << true;
        QTest::newRow("starts-its-own") << false;
    }

    void recheckAfterAwayAndBackShowsHeldChange() {
        QFETCH(bool, reading);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        const auto one = modelEntry(path, "one");
        ScanResult source;
        source.folder = path;
        source.entries = {one, modelEntry(path, "two", 4, 2)};
        auto scan = std::make_shared<ScanFeed>();
        scan->set(source);
        DirectoryServices services;
        useScanFeed(services, scan);
        ReleaseScan release{scan};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        const auto shownSize = [&] {
            const int row = model.indexOf(QVariant::fromValue(one));
            return model.get(row).toMap().value("size").toInt();
        };
        // An operation changed "one", and holds the name until every list shows it.
        model.holdNames(1, {"one"});
        if (reading) {
            scan->set(source, 1);
            model.refresh();
            QTRY_COMPARE(scan->entered.load(), 2);
        }
        source.entries[0] = modelEntry(path, "one", 9);
        QList<int> sizesWhenDone;
        bool redirected = false;
        connect(&model, &DirectoryModel::rowsRemoved, this, [&] {
            if (std::exchange(redirected, true))
                return;
            model.setPath(folder.filePath("elsewhere"));
            model.setPath(folder.path());
            scan->set(source);
            model.recheck({"one"}, [&] { sizesWhenDone.append(shownSize()); }, {1});
        });
        model.setPrefix("one");
        QTRY_VERIFY(redirected);
        QTRY_COMPARE(sizesWhenDone, QList<int>{9});
        model.releaseNames(1);
        QTRY_VERIFY(!model.refreshing());
        QTRY_COMPARE(services.reads->threads(), 0);
        QCOMPARE(shownSize(), 9);
        QCOMPARE(sizesWhenDone.size(), 1);
        QCOMPARE(model.loadedPath(), path);
    }

    void interruptedProjectionRepairsLoadedRows_data() {
        QTest::addColumn<QString>("destination");
        QTest::addColumn<bool>("bulk");
        for (const auto &destination : {"invalid", "missing", "loaded"})
            for (bool bulk : {false, true})
                QTest::newRow((QByteArray(destination) + (bulk ? "-bulk" : "-small")).constData())
                    << QString::fromLatin1(destination) << bulk;
    }

    void interruptedProjectionRepairsLoadedRows() {
        QFETCH(QString, destination);
        QFETCH(bool, bulk);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        auto feed = std::make_shared<ScanFeed>();
        ScanResult source;
        source.folder = path;
        const int population = bulk ? 150 : 6;
        for (int i = 0; i < population; ++i)
            source.entries.append(
                modelEntry(path, QByteArray::number(i) + (i % 2 ? ".odd" : ".even")));
        feed->set(source);
        DirectoryServices services;
        useScanFeed(services, feed);
        ReleaseScan release{feed};
        UnwatchedModel model(&services, nullptr);
        QAbstractItemModelTester tester(&model,
                                        QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        if (destination == "loaded")
            model.setPath("relative");
        // The same projection removes alternating rows and reverses the retained
        // rows. Interrupt its first begin/end pair, not its final notification.
        bool redirected = false;
        const auto redirect = [&] {
            if (std::exchange(redirected, true))
                return;
            if (destination == "invalid")
                model.setPath("relative");
            else if (destination == "missing") {
                ScanResult failed;
                failed.error = {"permission", Location(folder.filePath("B")), path};
                feed->set(failed);
                model.setPath(folder.filePath("B"));
            } else {
                // The loaded folder still exists but the attempted refresh fails.
                ScanResult failed;
                failed.error = {"permission", path, path};
                feed->set(failed);
                model.setPath(folder.path());
            }
        };
        if (bulk)
            connect(&model, &DirectoryModel::layoutChanged, this, redirect);
        else
            connect(&model, &DirectoryModel::rowsRemoved, this, redirect);
        model.setDescending(true);
        model.setTypeFilter({QVariantMap{{"glob", "*.even"}}});
        QTRY_VERIFY(redirected);
        if (destination == "loaded") {
            QTRY_VERIFY(!model.refreshing());
            QVERIFY(model.stale());
            QCOMPARE(model.refreshError().value("code").toString(), "permission");
        } else
            QTRY_COMPARE(model.status(), DirectoryModel::Error);
        ProjectionSettings settings;
        settings.descending = true;
        settings.typeRules = TypeRules::fromVariantList({QVariantMap{{"glob", "*.even"}}});
        const auto expected =
            std::async(std::launch::async, [=] {
                QList<QString> result;
                for (const auto &entry : project(source.entries, settings).entries)
                    result.append(entry.name());
                return result;
            }).get();
        QTRY_COMPARE(names(model), expected);
        QCOMPARE(model.loadedPath(), path);
        QCOMPARE(model.excludedCount(), population / 2);
    }

    void renameAfterRereadStillAnnounces_data() {
        QTest::addColumn<bool>("filtered");
        QTest::newRow("visible") << false;
        QTest::newRow("filtered") << true;
    }

    void renameAfterRereadStillAnnounces() {
        Fixture f;
        QVERIFY(writeFile(f.path("old.txt")));
        f.model.setTypeFilter({QVariantMap{{"glob", "*.txt"}}});
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        const auto old = f.model.get(0).toMap().value("entry").value<Entry>();
        QFETCH(bool, filtered);
        const auto nextName = filtered ? "new.png" : "new.txt";
        QVERIFY(QFile::rename(f.path("old.txt"), f.path(nextName)));
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        f.model.refresh();
        QTRY_COMPARE(refreshed.count(), 1);
        auto data = *old.data();
        data.name = nextName;
        data.location = Location(f.path(nextName));
        const auto next = Entry::fromData(data);
        bool observed = false;
        QSignalSpy renamed(&f.model, &DirectoryModel::entryRenamed);
        connect(&f.model, &DirectoryModel::entryRenamed, this, [&](Entry before, Entry after) {
            observed = before == old && after == next &&
                       f.model.indexOf(QVariant::fromValue(old)) == -1 &&
                       names(f.model) == (filtered ? QList<QString>{} : QList<QString>{"new.txt"});
        });
        f.model.applyEntryRenamed(old, next);
        QTRY_COMPARE(renamed.count(), 1);
        QVERIFY(observed);
        f.model.refresh();
        QTRY_COMPARE(refreshed.count(), 2);
        QCOMPARE(renamed.count(), 1);
    }

    void pendingRenameSurvivesFailedNavigation_data() {
        QTest::addColumn<bool>("invalid");
        QTest::newRow("invalid") << true;
        QTest::newRow("missing") << false;
    }

    void pendingRenameSurvivesFailedNavigation() {
        QFETCH(bool, invalid);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        QVERIFY(writeFile(folder.filePath("one")));
        auto gate = std::make_shared<StepGate>();
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        ReleaseSteps release{gate};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        gate->allow(1);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        const auto old = model.get(0).toMap().value("entry").value<Entry>();
        auto data = *old.data();
        data.name = "new";
        data.location = Location(folder.filePath("new"));
        QVERIFY(QFile::rename(folder.filePath("one"), folder.filePath("new")));
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        model.applyEntryRenamed(old, Entry::fromData(data));
        QTRY_COMPARE(gate->entered.load(), 2);
        model.setPath(invalid ? "relative" : folder.filePath("missing"));
        QTRY_COMPARE(model.status(), DirectoryModel::Error);
        gate->allow(std::numeric_limits<int>::max());
        QTRY_COMPARE(renamed.count(), 1);
        QCOMPARE(model.status(), DirectoryModel::Error);
        QCOMPARE(model.loadedPath(), Location(folder.path()));
        QCOMPARE(names(model), QList<QString>{"new"});
    }

    void navigationFromResetToMissingRetainsNewFolder() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("A")));
        QVERIFY(QDir().mkdir(f.path("C")));
        QVERIFY(writeFile(f.path("A/one")));
        QVERIFY(writeFile(f.path("C/other")));
        f.model.setPath(f.path("A"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        bool redirected = false;
        const auto connection = connect(&f.model, &DirectoryModel::modelReset, this, [&] {
            if (!std::exchange(redirected, true))
                f.model.setPath(f.path("missing"));
        });
        f.model.setPath(f.path("C"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Error);
        QCOMPARE(f.model.loadedPath(), Location(f.path("C")));
        QCOMPARE(names(f.model), QList<QString>{"other"});
        disconnect(connection);
        f.model.setPath(f.path("A"));
        QCOMPARE(f.model.status(), DirectoryModel::Loading);
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(names(f.model), QList<QString>{"one"});
    }

    void loadedMountTableDoesNotQueueAnotherWaitJob() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        QVERIFY(writeFile(folder.filePath("one")));
        DirectoryServices services;
        QTRY_VERIFY(services.mounts->loaded());
        auto blocker = std::make_shared<ProjectionGate>();
        ReleaseGate release{blocker};
        services.reads->submit(
            "fioqml:mount-table", true, this,
            [blocker](const auto &) {
                blocker->calculate({});
                return ReadPool::Result{};
            },
            [](auto) {});
        QTRY_COMPARE(blocker->entered.load(), 1);
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        model.refresh();
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(names(model), QList<QString>{"one"});
        blocker->release();
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void navigationFromCompletionDoesNotStartOldFollowups_data() {
        QTest::addColumn<QString>("signal");
        QTest::newRow("countsChanged") << QString("countsChanged");
        QTest::newRow("stateChanged") << QString("stateChanged");
        QTest::newRow("refreshed") << QString("refreshed");
    }

    void navigationFromCompletionDoesNotStartOldFollowups() {
        QFETCH(QString, signal);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location a(folder.filePath("A")), b(folder.filePath("B"));
        DirectoryServices services;
        auto addDeferred = std::make_shared<std::atomic<bool>>(false);
        services.scan = [a, b, addDeferred](const auto &path, const auto &, const auto &) {
            ScanResult result;
            result.folder = path;
            result.entries = {modelEntry(path, path == a ? "source" : "destination")};
            if (path == a && addDeferred->load())
                result.deferred = {
                    {"/old-followup",
                     {{result.entries.first(), Location("/old-followup"), {}, true, 0}}}};
            return result;
        };
        auto followups = std::make_shared<std::atomic<int>>(0);
        services.deferred = [followups](const auto &, const auto &, const auto &) {
            ++*followups;
            return ScanResult{};
        };
        UnwatchedModel model(&services, nullptr);
        model.setPath(QVariant::fromValue(a));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        *addDeferred = true;
        bool redirected = false;
        const auto redirect = [&] {
            if (!model.refreshing() && !std::exchange(redirected, true))
                model.setPath(QVariant::fromValue(b));
        };
        if (signal == "countsChanged")
            connect(&model, &DirectoryModel::countsChanged, this, redirect);
        else if (signal == "stateChanged")
            connect(&model, &DirectoryModel::stateChanged, this, redirect);
        else
            connect(&model, &DirectoryModel::refreshed, this, redirect);
        model.refresh();
        QTRY_VERIFY(redirected);
        QTRY_COMPARE(model.loadedPath(), b);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(names(model), QList<QString>{"destination"});
        QTRY_COMPARE(services.reads->threads(), 0);
        QCOMPARE(followups->load(), 0);
    }

    void navigationFromRenameStopsRemainingAnnouncements() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        QVERIFY(QDir().mkdir(folder.filePath("B")));
        QVERIFY(writeFile(folder.filePath("one")));
        QVERIFY(writeFile(folder.filePath("two")));
        auto gate = std::make_shared<StepGate>();
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        ReleaseSteps release{gate};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        gate->allow(1);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        model.setShowHidden(true);
        QTRY_COMPARE(gate->entered.load(), 2);
        for (const QString name : {"one", "two"}) {
            const auto old = model.get(model.indexOf(folder.filePath(name)))
                                 .toMap()
                                 .value("entry")
                                 .value<Entry>();
            auto data = *old.data();
            data.name = name.toUtf8() + "-new";
            data.location = Location(folder.filePath(name + "-new"));
            QVERIFY(QFile::rename(folder.filePath(name), folder.filePath(name + "-new")));
            model.applyEntryRenamed(old, Entry::fromData(data));
        }
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        connect(&model, &DirectoryModel::entryRenamed, this,
                [&](Entry, Entry) { model.setPath(folder.filePath("B")); });
        gate->allow(std::numeric_limits<int>::max());
        QTRY_COMPARE(model.loadedPath(), Location(folder.filePath("B")));
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(renamed.count(), 1);
        QCOMPARE(model.count(), 0);
    }

    void navigationFromSignals_data() {
        QTest::addColumn<QString>("signal");
        for (const char *signal :
             {"pathChanged", "stateChanged", "countsChanged", "settingsChanged", "watchChanged",
              "refreshed", "entryRenamed", "dataChanged", "modelAboutToBeReset", "modelReset",
              "rowsAboutToBeRemoved", "rowsRemoved", "rowsAboutToBeInserted", "rowsInserted",
              "rowsAboutToBeMoved", "rowsMoved", "layoutAboutToBeChanged", "layoutChanged"})
            QTest::newRow(signal) << QString::fromLatin1(signal);
    }

    void navigationFromSignals() {
        QFETCH(QString, signal);
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("A")));
        QVERIFY(QDir().mkdir(f.path("B")));
        QVERIFY(QDir().mkdir(f.path("C")));
        QVERIFY(writeFile(f.path("B/destination")));
        const bool bulk = signal.startsWith("layout");
        for (int i = 0; i < (bulk ? 150 : 3); ++i)
            QVERIFY(writeFile(f.path("A/item" + QString::number(i))));
        f.model.setPath(f.path("A"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        bool redirected = false;
        const auto redirect = [&] {
            if (!std::exchange(redirected, true))
                f.model.setPath(f.path("B"));
        };
        if (signal == "pathChanged")
            connect(&f.model, &DirectoryModel::pathChanged, this, redirect);
        else if (signal == "stateChanged")
            connect(&f.model, &DirectoryModel::stateChanged, this, redirect);
        else if (signal == "countsChanged")
            connect(&f.model, &DirectoryModel::countsChanged, this, redirect);
        else if (signal == "settingsChanged")
            connect(&f.model, &DirectoryModel::settingsChanged, this, redirect);
        else if (signal == "watchChanged")
            connect(&f.model, &DirectoryModel::watchChanged, this, redirect);
        else if (signal == "refreshed")
            connect(&f.model, &DirectoryModel::refreshed, this, redirect);
        else if (signal == "entryRenamed")
            connect(&f.model, &DirectoryModel::entryRenamed, this, redirect);
        else if (signal == "dataChanged")
            connect(&f.model, &DirectoryModel::dataChanged, this, redirect);
        else if (signal == "modelAboutToBeReset")
            connect(&f.model, &DirectoryModel::modelAboutToBeReset, this, redirect);
        else if (signal == "modelReset")
            connect(&f.model, &DirectoryModel::modelReset, this, redirect);
        else if (signal == "rowsAboutToBeRemoved")
            connect(&f.model, &DirectoryModel::rowsAboutToBeRemoved, this, redirect);
        else if (signal == "rowsRemoved")
            connect(&f.model, &DirectoryModel::rowsRemoved, this, redirect);
        else if (signal == "rowsAboutToBeInserted")
            connect(&f.model, &DirectoryModel::rowsAboutToBeInserted, this, redirect);
        else if (signal == "rowsInserted")
            connect(&f.model, &DirectoryModel::rowsInserted, this, redirect);
        else if (signal == "rowsAboutToBeMoved")
            connect(&f.model, &DirectoryModel::rowsAboutToBeMoved, this, redirect);
        else if (signal == "rowsMoved")
            connect(&f.model, &DirectoryModel::rowsMoved, this, redirect);
        else if (signal == "layoutAboutToBeChanged")
            connect(&f.model, &DirectoryModel::layoutAboutToBeChanged, this, redirect);
        else if (signal == "layoutChanged")
            connect(&f.model, &DirectoryModel::layoutChanged, this, redirect);
        if (signal == "pathChanged" || signal.startsWith("model"))
            f.model.setPath(f.path("C"));
        else if (signal == "watchChanged")
            f.model.setWatch(true);
        else if (signal == "entryRenamed") {
            const auto old = f.model.get(0).toMap().value("entry").value<Entry>();
            auto data = *old.data();
            data.name = "renamed";
            data.location = Location(f.path("A/renamed"));
            QVERIFY(QFile::rename(f.path("A/item0"), f.path("A/renamed")));
            f.model.applyEntryRenamed(old, Entry::fromData(data));
        } else if (signal.contains("Removed")) {
            QVERIFY(QFile::remove(f.path("A/item1")));
            f.model.refresh();
        } else if (signal.contains("Inserted")) {
            QVERIFY(writeFile(f.path("A/added")));
            f.model.refresh();
        } else if (signal == "dataChanged") {
            QVERIFY(writeFile(f.path("A/item0"), "changed"));
            f.model.refresh();
        } else if (signal == "refreshed")
            f.model.refresh();
        else
            f.model.setDescending(true);
        QTRY_VERIFY(redirected);
        QTRY_COMPARE(f.model.loadedPath(), Location(f.path("B")));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(names(f.model), QList<QString>{"destination"});
        QVERIFY(!f.model.refreshing());
        QVERIFY(f.model.error().isEmpty());
        QTRY_COMPARE(f.services.reads->threads(), 0);
    }

    void mixedSmallAndBulkUpdates_data() {
        QTest::addColumn<quint32>("seed");
        for (quint32 seed : {1u, 42u, 77123u, 0xdeadbeefu})
            QTest::newRow(QByteArray::number(seed).constData()) << seed;
    }

    void mixedSmallAndBulkUpdates() {
        QFETCH(quint32, seed);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        auto feed = std::make_shared<ScanFeed>();
        DirectoryServices services;
        useScanFeed(services, feed);
        UnwatchedModel model(&services, nullptr);
        QAbstractItemModelTester tester(&model,
                                        QAbstractItemModelTester::FailureReportingMode::QtTest);
        std::mt19937 random(seed);
        ScanResult source;
        source.folder = path;
        source.canWrite = true;
        source.entries = {modelEntry(path, "selected")};
        feed->set(source);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QPersistentModelIndex selected(model.index(0));
        QItemSelectionModel selection(&model);
        selection.select(selected, QItemSelectionModel::Select);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        bool sawSmall = false, sawBulk = false;
        QSignalSpy layouts(&model, &QAbstractItemModel::layoutChanged);
        for (int trial = 0; trial < 12; ++trial) {
            source.entries = {modelEntry(path, "selected", quint64(trial + 1))};
            const int population = trial % 2 ? 180 : 12;
            for (int i = 0; i < population; ++i)
                if (random() % 3)
                    source.entries.append(modelEntry(path, "item" + QByteArray::number(i),
                                                     random() % 100, quint64(i + 2)));
            feed->set(source);
            const bool descending = trial % 3 == 0;
            model.setDescending(descending);
            model.setSortBy(DirectoryModel::Size);
            ProjectionSettings settings;
            settings.descending = descending;
            settings.sortKey = ProjectionSettings::Size;
            auto expected = std::async(std::launch::async, [=] {
                                return project(source.entries, settings).entries;
                            }).get();
            layouts.clear();
            model.refresh();
            QTRY_COMPARE(refreshed.count(), trial + 1);
            QCOMPARE(model.count(), int(expected.size()));
            for (int row = 0; row < model.count(); ++row) {
                QCOMPARE(model.get(row).toMap().value("entry").value<Entry>(), expected[row]);
                QCOMPARE(model.indexOf(QVariant::fromValue(expected[row])), row);
            }
            QVERIFY(selected.isValid());
            QCOMPARE(selected.data(DirectoryModel::NameRole).toString(), "selected");
            QVERIFY(selection.isSelected(selected));
            sawBulk |= !layouts.isEmpty();
            sawSmall |= layouts.isEmpty();
        }
        QVERIFY(sawSmall);
        QVERIFY(sawBulk);
    }

    void renameDuringScanRejectsOldResultAndRepeatsScan() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        const auto old = modelEntry(path, "old");
        const auto next = modelEntry(path, "new");
        auto feed = std::make_shared<ScanFeed>();
        ScanResult source;
        source.folder = path;
        source.entries = {old};
        feed->set(source, 1);
        DirectoryServices services;
        useScanFeed(services, feed);
        ReleaseScan release{feed};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        model.refresh();
        QTRY_COMPARE(feed->entered.load(), 2);
        model.applyEntryRenamed(old, next);
        source.entries = {next};
        feed->set(source, 1);
        QTRY_COMPARE(renamed.count(), 1);
        QCOMPARE(names(model), QList<QString>{"new"});
        feed->set(source);
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(feed->entered.load(), 3);
        QCOMPARE(names(model), QList<QString>{"new"});
    }

    void renameBeforeRefreshTravelsWithItsProjection() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        const auto old = modelEntry(path, "old");
        const auto next = modelEntry(path, "new");
        auto feed = std::make_shared<ScanFeed>();
        auto gate = std::make_shared<StepGate>();
        ScanResult source;
        source.folder = path;
        source.entries = {old};
        feed->set(source);
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        useScanFeed(services, feed);
        ReleaseSteps release{gate};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        gate->allow(1);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QSignalSpy renamed(&model, &DirectoryModel::entryRenamed);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        model.applyEntryRenamed(old, next);
        QTRY_COMPARE(gate->entered.load(), 2);
        source.entries = {next};
        feed->set(source);
        model.refresh();
        QTRY_COMPARE(feed->entered.load(), 2);
        // The rename's projection is not a scan completion, even though a newer
        // scan has finished before it is delivered.
        gate->allow(2);
        QTRY_COMPARE(renamed.count(), 1);
        QCOMPARE(refreshed.count(), 0);
        QCOMPARE(names(model), QList<QString>{"new"});
        gate->allow(3);
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(renamed.count(), 1);
        QCOMPARE(names(model), QList<QString>{"new"});
    }

    void pendingFactsSurviveRefreshAndTimeout_data() {
        QTest::addColumn<bool>("mountFolder");
        QTest::newRow("link") << false;
        QTest::newRow("mount") << true;
    }

    void pendingFactsSurviveRefreshAndTimeout() {
        QFETCH(bool, mountFolder);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        auto pending = *modelEntry(path, "remote", 6, 7).data();
        if (mountFolder) {
            pending.own.reset();
            pending.mountFolder = true;
        } else {
            pending.own->type = S_IFLNK;
            pending.linkText = "/other/target";
        }
        pending.pending = true;
        auto known = pending;
        known.pending = false;
        const EntryFacts facts{2,      8,  mountFolder ? quint16(S_IFDIR) : quint16(S_IFREG),
                               {9, 0}, 77, FileTime{88, 0}};
        if (mountFolder) {
            known.own = facts;
            known.mountFolder = false;
        } else {
            known.target = facts;
        }
        const Entry remote = Entry::fromData(pending);
        ScanResult source;
        source.folder = path;
        source.entries = {modelEntry(path, "small", 1), remote};
        source.deferred = {
            {"/remote-key", {{remote, Location("/remote-key"), {}, !mountFolder, 0}}}};
        auto scan = std::make_shared<ScanFeed>();
        auto follow = std::make_shared<ScanFeed>();
        scan->set(source);
        ScanResult completed;
        completed.entries = {Entry::fromData(known)};
        follow->set(completed, 1);
        auto now = std::make_shared<std::atomic<qint64>>(0);
        DirectoryServices services(nullptr, [now] { return now->load(); });
        useScanFeed(services, scan);
        services.deferred = [follow](const auto &, const auto &, const auto &) {
            return follow->read({}, {}, {});
        };
        ReleaseScan release{follow};
        UnwatchedModel model(&services, nullptr);
        QAbstractItemModelTester tester(&model,
                                        QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.setSortBy(DirectoryModel::Size);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QTRY_VERIFY(
            model.get(model.indexOf(QVariant::fromValue(remote))).toMap().value("size").isValid());
        QTRY_COMPARE(follow->entered.load(), 1);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        bool factsAlwaysVisible = true;
        connect(&model, &DirectoryModel::countsChanged, this, [&] {
            const auto row = model.get(model.indexOf(QVariant::fromValue(remote))).toMap();
            factsAlwaysVisible &=
                row.value("size").toULongLong() == 77 &&
                row.value("modified").toDateTime() == Entry::fromData(known).modified();
        });
        model.refresh();
        QTRY_COMPARE(refreshed.count(), 1);
        QTRY_COMPARE(follow->entered.load(), 2);
        auto entry = model.get(model.indexOf(QVariant::fromValue(remote)))
                         .toMap()
                         .value("entry")
                         .value<Entry>();
        QVERIFY(entry.data()->pending);
        QCOMPARE(entry.size().toULongLong(), 77);
        QVERIFY(factsAlwaysVisible);
        QCOMPARE(names(model), (mountFolder ? QList<QString>{"remote", "small"}
                                            : QList<QString>{"small", "remote"}));
        *now = 6000;
        services.reads->poll();
        QTRY_VERIFY(!model.get(model.indexOf(QVariant::fromValue(remote)))
                         .toMap()
                         .value("entry")
                         .value<Entry>()
                         .data()
                         ->pending);
        QVERIFY(factsAlwaysVisible);
        QCOMPARE(model.get(model.indexOf(QVariant::fromValue(remote)))
                     .toMap()
                     .value("size")
                     .toULongLong(),
                 77);
        follow->release();
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void factsReadDuringHoldAreReadAgain() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        auto data = *modelEntry(path, "link", 6, 7).data();
        data.own->type = S_IFLNK;
        data.linkText = "/other/target";
        ScanResult source;
        source.folder = path;
        source.entries = {Entry::fromData(data)};
        auto scan = std::make_shared<ScanFeed>();
        scan->set(source);
        auto follow = std::make_shared<ScanFeed>();
        auto known = data;
        known.target = EntryFacts{2, 8, S_IFREG, {9, 0}, 77, FileTime{88, 0}};
        ScanResult completed;
        completed.entries = {Entry::fromData(known)};
        follow->set(completed, 0);
        DirectoryServices services;
        useScanFeed(services, scan);
        services.deferred = [follow](const auto &, const auto &, const auto &) {
            return follow->read({}, {}, {});
        };
        ReleaseScan release{follow};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        data.pending = true;
        source.entries = {Entry::fromData(data)};
        source.deferred = {
            {"/other", {{source.entries.first(), Location("/other/target"), {}, true, 0}}}};
        scan->set(source);
        model.holdNames(1, {"link"});
        bool rechecked = false;
        model.recheck({"link"}, [&] { rechecked = true; }, {1});
        QTRY_VERIFY(rechecked);
        QTRY_COMPARE(follow->entered.load(), 1);
        // The facts arrive while the name is still held for another model's sake.
        follow->release();
        QTRY_COMPARE(services.reads->threads(), 0);
        QCoreApplication::processEvents();
        QVERIFY(model.get(0).toMap().value("entry").value<Entry>().data()->pending);
        model.releaseNames(1);
        QTRY_VERIFY(!model.get(0).toMap().value("entry").value<Entry>().data()->pending);
        QCOMPARE(model.get(0).toMap().value("size").toULongLong(), 77);
        QCOMPARE(follow->entered.load(), 2);
        QTRY_COMPARE(services.reads->threads(), 0);
    }

    void pendingFactsRequireSameIdentityAndLinkText_data() {
        QTest::addColumn<int>("change");
        for (int change = 0; change < 6; ++change)
            QTest::newRow(QByteArray::number(change).constData()) << change;
    }

    void pendingFactsRequireSameIdentityAndLinkText() {
        QFETCH(int, change);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        auto known = *modelEntry(path, "link").data();
        known.own->type = S_IFLNK;
        known.linkText = "/first";
        known.target = EntryFacts{2, 3, S_IFREG, {}, 55, FileTime{55, 0}};
        auto pending = known;
        pending.target.reset();
        pending.pending = true;
        switch (change) {
        case 0:
            ++pending.own->device;
            break;
        case 1:
            ++pending.own->inode;
            break;
        case 2:
            pending.own->type = S_IFREG;
            pending.own->size.reset();
            break;
        case 3:
            pending.linkText = "/second";
            break;
        case 4:
            ++pending.own->changed.seconds;
            break; // Not part of own identity.
        case 5:
            pending.location = Location(folder.filePath("B/link"));
            break;
        }
        auto feed = std::make_shared<ScanFeed>();
        ScanResult result;
        result.folder = path;
        result.entries = {Entry::fromData(known)};
        feed->set(result);
        DirectoryServices services;
        useScanFeed(services, feed);
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        result.entries = {Entry::fromData(pending)};
        if (change == 5)
            result.folder = Location(folder.filePath("B"));
        feed->set(result);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        if (change == 5) {
            model.setPath(folder.filePath("B"));
            QTRY_COMPARE(model.status(), DirectoryModel::Ready);
            QCOMPARE(model.loadedPath(), result.folder);
        } else {
            model.refresh();
            QTRY_COMPARE(refreshed.count(), 1);
        }
        const auto size = model.get(0).toMap().value("size");
        QCOMPARE(size.isValid(), change == 4);
        if (change == 4)
            QCOMPARE(size.toULongLong(), 55);
    }

    void mimeCacheSurvivesFilteringAndDropsVanishedNames() {
        ProjectionInput input;
        EntryData data;
        data.name = "keep.txt";
        data.location = Location("/folder/keep.txt");
        input.entries = {Entry::fromData(data)};
        input.mimeTypes = {{"keep.txt", "cached/type"}, {"gone", "old/type"}};
        input.settings.prefix = "hidden";
        std::promise<ProjectionOutput> promise;
        ProjectionWorker worker;
        worker.submit(this, input, [&](auto output) { promise.set_value(std::move(output)); });
        auto future = promise.get_future();
        QTRY_VERIFY(future.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
        auto hidden = future.get();
        QVERIFY(hidden.projection.entries.isEmpty());
        QCOMPARE(hidden.mimeTypes.value("keep.txt"), "cached/type");
        QVERIFY(!hidden.mimeTypes.contains("gone"));
        input.mimeTypes = hidden.mimeTypes;
        input.settings.prefix.clear();
        bool done = false;
        worker.submit(this, input, [&](auto output) {
            QCOMPARE(output.mimeTypes.value("keep.txt"), "cached/type");
            QCOMPARE(output.projection.entries.size(), 1);
            done = true;
        });
        QTRY_VERIFY(done);
    }

    void bulkFilteringKeepsSelectionAndBoundsSignals() {
        Fixture f;
        for (int i = 0; i < 20000; ++i)
            QVERIFY(writeFile(f.path(QString::number(i) + (i % 2 ? ".odd" : ".even"))));
        f.model.setPath(f.path());
        QTRY_COMPARE_WITH_TIMEOUT(f.model.status(), DirectoryModel::Ready, 30000);
        QPersistentModelIndex selected(f.model.index(f.model.indexOf(f.path("100.even"))));
        QItemSelectionModel selection(&f.model);
        selection.select(selected, QItemSelectionModel::Select);
        QSignalSpy layouts(&f.model, &QAbstractItemModel::layoutChanged);
        QSignalSpy removals(&f.model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy insertions(&f.model, &QAbstractItemModel::rowsInserted);
        QSignalSpy moves(&f.model, &QAbstractItemModel::rowsMoved);
        for (bool filter : {true, false}) {
            layouts.clear();
            removals.clear();
            insertions.clear();
            moves.clear();
            f.model.setTypeFilter(filter ? QVariantList{QVariantMap{{"glob", "*.even"}}}
                                         : QVariantList{});
            QTRY_COMPARE_WITH_TIMEOUT(f.model.count(), filter ? 10000 : 20000, 30000);
            QVERIFY(layouts.count() + removals.count() + insertions.count() + moves.count() <= 4);
            QVERIFY(selected.isValid());
            QCOMPARE(selected.data(DirectoryModel::NameRole).toString(), "100.even");
            QVERIFY(selection.isSelected(selected));
            QCOMPARE(f.model.indexOf(f.path("100.even")), selected.row());
        }
    }

    void steadyChangesStillPublishEachProjection() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        QVERIFY(writeFile(folder.filePath("one")));
        auto gate = std::make_shared<StepGate>();
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        ReleaseSteps release{gate};
        UnwatchedModel model(&services, nullptr);
        QSignalSpy counts(&model, &DirectoryModel::countsChanged);
        model.setPath(folder.path());
        for (int step = 1; step <= 20; ++step) {
            QTRY_COMPARE(gate->entered.load(), step);
            model.setPrefix(step % 2 ? "missing" : "");
            gate->allow(step);
            QTRY_COMPARE(counts.count(), step);
            QCOMPARE(model.count(), step % 2 ? 1 : 0);
        }
        gate->allow(21);
        QTRY_COMPARE(counts.count(), 21);
        QCOMPARE(model.count(), 1);
    }

    void state1RequestedFolderKeepsRows() {
        Fixture f;
        QVERIFY(writeFile(f.path("one")));
        QVERIFY(QDir().mkdir(f.path("B")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        const auto a = f.model.loadedPath();
        const auto rows = names(f.model);
        QVERIFY(f.model.canWrite());
        f.model.setPath(f.path("B"));
        QCOMPARE(f.model.status(), DirectoryModel::Loading);
        QCOMPARE(f.model.loadedPath(), a);
        QCOMPARE(names(f.model), rows);
        QVERIFY(!f.model.canWrite());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
    }

    void state2OpenedFolderReplacesRows() {
        Fixture f;
        QVERIFY(writeFile(f.path("one")));
        QVERIFY(QDir().mkdir(f.path("B")));
        QVERIFY(writeFile(f.path("B/two")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QSignalSpy reset(&f.model, &QAbstractItemModel::modelReset);
        f.model.setPath(f.path("missing"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Error);
        f.model.setPath(f.path("B"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(reset.count(), 1);
        QCOMPARE(names(f.model), QList<QString>{"two"});
        QCOMPARE(f.model.loadedPath(), Location(f.path("B")));
        QVERIFY(f.model.error().isEmpty());
        QVERIFY(f.model.refreshError().isEmpty());
        QVERIFY(f.model.canWrite());
    }

    void state3FailedNavigationRetainsOldFolder() {
        Fixture f;
        QVERIFY(writeFile(f.path("one")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QPersistentModelIndex selected(f.model.index(0));
        QSignalSpy reset(&f.model, &QAbstractItemModel::modelReset);
        f.model.setPath(f.path("missing"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Error);
        QCOMPARE(f.model.error().value("code").toString(), "missing");
        QCOMPARE(f.model.error().value("location").value<Location>(), Location(f.path("missing")));
        QCOMPARE(f.model.error().value("nearestExisting").value<Location>(), Location(f.path()));
        QCOMPARE(f.model.loadedPath(), Location(f.path()));
        QCOMPARE(names(f.model), QList<QString>{"one"});
        QVERIFY(selected.isValid());
        QCOMPARE(reset.count(), 0);
        QVERIFY(f.model.canWrite());
    }

    void state4RefreshAppliesDifferencesBeforeSignal() {
        Fixture f;
        QVERIFY(writeFile(f.path("one")));
        QVERIFY(writeFile(f.path("remove")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QPersistentModelIndex selected(f.model.index(f.model.indexOf(f.path("one"))));
        QItemSelectionModel selection(&f.model);
        selection.select(selected, QItemSelectionModel::Select);
        QSignalSpy reset(&f.model, &QAbstractItemModel::modelReset);
        QSignalSpy inserted(&f.model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(&f.model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy updated(&f.model, &QAbstractItemModel::dataChanged);
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        bool observed = false;
        connect(&f.model, &DirectoryModel::refreshed, this, [&] {
            observed = names(f.model) == QList<QString>{"new", "one"} && !f.model.refreshing();
        });
        QVERIFY(QFile::remove(f.path("remove")));
        QVERIFY(writeFile(f.path("one"), "longer"));
        QVERIFY(writeFile(f.path("new")));
        f.model.refresh();
        QVERIFY(f.model.refreshing());
        QCOMPARE(f.model.status(), DirectoryModel::Ready);
        QTRY_COMPARE(refreshed.count(), 1);
        QVERIFY(observed);
        QCOMPARE(reset.count(), 0);
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(removed.count(), 1);
        QVERIFY(!updated.isEmpty());
        QVERIFY(selected.isValid());
        QCOMPARE(selected.data(DirectoryModel::NameRole).toString(), "one");
        QVERIFY(selection.isSelected(selected));
        QCOMPARE(selected.data(DirectoryModel::SizeRole).toULongLong(), 6);
    }

    void state5RefreshFailureKeepsStaleRows() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("A")));
        QVERIFY(writeFile(f.path("A/one")));
        f.model.setPath(f.path("A"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QVERIFY(::chmod(f.path("A").toUtf8().constData(), 0) == 0);
        f.model.refresh();
        QTRY_VERIFY(!f.model.refreshing());
        QVERIFY(::chmod(f.path("A").toUtf8().constData(), 0700) == 0);
        QCOMPARE(f.model.status(), DirectoryModel::Ready);
        QVERIFY(f.model.stale());
        QCOMPARE(f.model.refreshError().value("code").toString(), "permission");
        QCOMPARE(names(f.model), QList<QString>{"one"});
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        f.model.refresh();
        QTRY_COMPARE(refreshed.count(), 1);
        QVERIFY(!f.model.stale());
        QVERIFY(f.model.refreshError().isEmpty());
    }

    void state6RemovedFolderClearsRows() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("A")));
        QVERIFY(writeFile(f.path("A/one")));
        f.model.setPath(f.path("A"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QPersistentModelIndex selected(f.model.index(0));
        QVERIFY(QFile::remove(f.path("A/one")));
        QVERIFY(QDir().rmdir(f.path("A")));
        f.model.refresh();
        QTRY_VERIFY(!f.model.refreshing());
        QCOMPARE(f.model.status(), DirectoryModel::Error);
        QCOMPARE(f.model.count(), 0);
        QVERIFY(!f.model.loadedPath().valid());
        QVERIFY(!selected.isValid());
        QVERIFY(!f.model.canWrite());
        QCOMPARE(f.model.refreshError().value("code").toString(), "missing");
        QCOMPARE(f.model.refreshError().value("nearestExisting").value<Location>(),
                 Location(f.path()));
    }

    void state7BackToLoadedFolderReadyBeforeRefresh() {
        Fixture f;
        QVERIFY(writeFile(f.path("one")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QPersistentModelIndex selected(f.model.index(0));
        f.model.setPath(f.path("missing"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Error);
        QVERIFY(writeFile(f.path("two")));
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        f.model.setPath(f.path());
        QCOMPARE(f.model.status(), DirectoryModel::Ready);
        QVERIFY(f.model.error().isEmpty());
        QVERIFY(f.model.refreshing());
        QVERIFY(selected.isValid());
        QCOMPARE(f.model.count(), 1);
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(f.model.count(), 2);
        QVERIFY(selected.isValid());
    }

    void state8RefreshRetriesFailedRequestedPath() {
        Fixture f;
        QVERIFY(writeFile(f.path("one")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        f.model.setPath(f.path("B"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Error);
        QVERIFY(QDir().mkdir(f.path("B")));
        QVERIFY(writeFile(f.path("B/two")));
        f.model.refresh();
        QCOMPARE(f.model.status(), DirectoryModel::Loading);
        QCOMPARE(f.model.loadedPath(), Location(f.path()));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(f.model.loadedPath(), Location(f.path("B")));
        QCOMPARE(names(f.model), QList<QString>{"two"});
    }

    void invalidEmptyAndSamePath() {
        Fixture f;
        QVERIFY(writeFile(f.path(".hidden")));
        QVERIFY(writeFile(f.path("one")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QSignalSpy pathChanged(&f.model, &DirectoryModel::pathChanged);
        QSignalSpy stateChanged(&f.model, &DirectoryModel::stateChanged);
        QSignalSpy reset(&f.model, &QAbstractItemModel::modelReset);
        f.model.setPath(QVariant::fromValue(Location(f.path())));
        QCOMPARE(pathChanged.count(), 0);
        QCOMPARE(stateChanged.count(), 0);
        f.model.setPath("relative");
        QCOMPARE(f.model.status(), DirectoryModel::Error);
        QCOMPARE(f.model.error().value("code").toString(), "invalid");
        QCOMPARE(f.model.count(), 1);
        f.model.setPath("");
        QCOMPARE(f.model.status(), DirectoryModel::Empty);
        QVERIFY(!f.model.loadedPath().valid());
        QCOMPARE(f.model.count(), 0);
        QCOMPARE(f.model.hiddenCount(), 0);
        QCOMPARE(f.model.excludedCount(), 0);
        QVERIFY(f.model.error().isEmpty());
        QVERIFY(f.model.refreshError().isEmpty());
        QCOMPARE(reset.count(), 1);
    }

    void kindsEqualStat() {
        Fixture f;
        const auto at = [&](const QByteArray &name) {
            return QFile::encodeName(f.path()) + "/" + name;
        };
        const int listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        const auto closeSocket = qScopeGuard([&] { ::close(listener); });
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const auto socketPath = at("socket");
        QVERIFY(size_t(socketPath.size()) < sizeof(address.sun_path));
        std::memcpy(address.sun_path, socketPath.constData(), size_t(socketPath.size()));
        QVERIFY(writeFile(f.path("file")));
        QCOMPARE(::mkdir(at("folder").constData(), 0700), 0);
        QCOMPARE(::mkfifo(at("fifo").constData(), 0600), 0);
        QCOMPARE(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
        QMap<QString, QStringList> expected{{"file", {"file", ""}},
                                            {"folder", {"folder", ""}},
                                            {"fifo", {"other", ""}},
                                            {"socket", {"other", ""}},
                                            {"to-absent", {"link", ""}}};
        for (const QByteArray name : {"file", "folder", "fifo", "socket", "absent"}) {
            QCOMPARE(::symlink(name.constData(), at("to-" + name).constData()), 0);
            if (name != "absent")
                expected["to-" + name] = {"link", expected[name].first()};
        }
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(f.model.count(), expected.size());
        Files files(&f.services, nullptr);
        for (auto it = expected.cbegin(); it != expected.cend(); ++it) {
            const auto row = f.model.index(f.model.indexOf(f.path(it.key())));
            const auto entry = row.data(DirectoryModel::EntryRole).value<Entry>();
            const std::unique_ptr<FileOperation> stat(files.stat(f.path(it.key())));
            QTRY_VERIFY(!stat->running());
            const auto facts = stat->result().value("items").toList().value(0).toMap();
            QCOMPARE(
                (QStringList{facts.value("kind").toString(), facts.value("targetKind").toString()}),
                it.value());
            QCOMPARE((QStringList{row.data(DirectoryModel::KindRole).toString(),
                                  row.data(DirectoryModel::TargetKindRole).toString()}),
                     it.value());
            QCOMPARE((QStringList{entry.kind(), entry.targetKind()}), it.value());
        }
    }

    void settingsRolesAndIndex() {
        Fixture f;
        QVERIFY(writeFile(f.path("item2.txt")));
        QVERIFY(writeFile(f.path("item10.png")));
        QVERIFY(writeFile(f.path(".item")));
        QVERIFY(QDir().mkdir(f.path("item-folder")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(names(f.model), (QList<QString>{"item-folder", "item2.txt", "item10.png"}));
        QCOMPARE(f.model.hiddenCount(), 1);
        QVERIFY(!f.model.get(-1).isValid());
        QVERIFY(!f.model.get(99).isValid());
        QVERIFY(!f.model.data({f.model.index(0)}, -1).isValid());
        QVERIFY(!f.model.data({}, DirectoryModel::NameRole).isValid());
        QCOMPARE(f.model.rowCount(f.model.index(0)), 0);
        const auto roles = f.model.get(1).toMap();
        QCOMPARE(roles.size(), 12);
        QCOMPARE(roles.value("mimeType").toString(), "text/plain");
        QCOMPARE(roles.value("entry").value<Entry>().location(), Location(f.path("item2.txt")));
        QCOMPARE(roles.value("path").value<Location>(), Location(f.path("item2.txt")));
        QCOMPARE(roles.value("size").toULongLong(), 4);
        QVERIFY(!roles.value("isFolder").toBool());
        QVERIFY(!roles.value("isLink").toBool());
        QVERIFY(!roles.value("isBroken").toBool());
        QVERIFY(!roles.value("isNetwork").toBool());
        QVERIFY(roles.value("modified").toDateTime().isValid());
        QCOMPARE(f.model.indexOf(roles.value("entry")), 1);
        QCOMPARE(f.model.indexOf(f.path("absent")), -1);
        QCOMPARE(f.model.indexOf("/elsewhere/item2.txt"), -1);
        const QVariantList filter{QVariantMap{{"glob", "*.png"}}};
        f.model.setTypeFilter(filter);
        QCOMPARE(f.model.typeFilter(), filter);
        QTRY_COMPARE(f.model.count(), 2);
        QCOMPARE(f.model.excludedCount(), 1);
        f.model.setQueries({"10", "ITEM"});
        QCOMPARE(f.model.queries(), (QStringList{"10", "ITEM"}));
        QTRY_COMPARE(f.model.count(), 1);
        QCOMPARE(names(f.model), QList<QString>{"item10.png"});
        f.model.setQueries({});
        f.model.setTypeFilter({});
        f.model.setPrefix("item2");
        QCOMPARE(f.model.prefix(), "item2");
        QTRY_COMPARE(names(f.model), QList<QString>{"item2.txt"});
        f.model.setPrefix("");
        f.model.setFoldersOnly(true);
        QVERIFY(f.model.foldersOnly());
        QTRY_COMPARE(names(f.model), QList<QString>{"item-folder"});
        f.model.setFoldersOnly(false);
        f.model.setShowHidden(true);
        QVERIFY(f.model.showHidden());
        QTRY_COMPARE(f.model.count(), 4);
        QCOMPARE(f.model.hiddenCount(), 0);
        f.model.setSortBy(DirectoryModel::Type);
        QCOMPARE(f.model.sortBy(), DirectoryModel::Type);
        f.model.setDescending(true);
        QVERIFY(f.model.descending());
        QTRY_COMPARE(names(f.model),
                     (QList<QString>{"item-folder", "item2.txt", "item10.png", ".item"}));
        QSignalSpy settings(&f.model, &DirectoryModel::settingsChanged);
        f.model.setSortBy(DirectoryModel::Type);
        f.model.setDescending(true);
        f.model.setShowHidden(true);
        f.model.setPrefix("");
        f.model.setQueries({});
        f.model.setFoldersOnly(false);
        f.model.setTypeFilter({});
        QCOMPARE(settings.count(), 0);
        f.model.setWatch(true);
        QSignalSpy watching(&f.model, &DirectoryModel::watchChanged);
        QCOMPARE(f.model.watching(), DirectoryModel::Off);
        QVERIFY(f.model.watch());
        f.model.setWatch(false);
        f.model.setWatch(false);
        QCOMPARE(watching.count(), 1);
        QCOMPARE(f.model.watching(), DirectoryModel::Off);
        f.model.setSortBy(DirectoryModel::Size);
        f.model.setSortBy(DirectoryModel::Modified);
        f.model.setSortBy(DirectoryModel::Name);
        QTRY_COMPARE(names(f.model),
                     (QList<QString>{"item-folder", "item10.png", "item2.txt", ".item"}));
    }

    void imageFilterLeavesPdfOut() {
        Fixture f;
        QVERIFY(writeFile(f.path("photo.png")));
        QVERIFY(writeFile(f.path("report.pdf")));
        f.model.setTypeFilter({QVariantMap{{"mime", "image/*"}}});
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(names(f.model), QList<QString>{"photo.png"});
        QCOMPARE(f.model.excludedCount(), 1);
    }

    void persistentIndexesSmallMovesAndLayout() {
        Fixture f;
        for (int i = 0; i < 150; ++i)
            QVERIFY(writeFile(f.path(QString::number(i))));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QPersistentModelIndex first(f.model.index(0));
        QPersistentModelIndex last(f.model.index(149));
        QItemSelectionModel selection(&f.model);
        selection.select(first, QItemSelectionModel::Select);
        QSignalSpy layout(&f.model, &QAbstractItemModel::layoutChanged);
        QSignalSpy reset(&f.model, &QAbstractItemModel::modelReset);
        f.model.setDescending(true);
        QTRY_COMPARE(first.row(), 149);
        QCOMPARE(last.row(), 0);
        QCOMPARE(first.data(DirectoryModel::NameRole).toString(), "0");
        QVERIFY(selection.isSelected(first));
        QCOMPARE(layout.count(), 1);
        QCOMPARE(reset.count(), 0);
        f.model.setQueries({"1"});
        QTRY_COMPARE(f.model.count(), 69);
        QVERIFY(!first.isValid());
        QVERIFY(last.isValid());
        QCOMPARE(last.data(DirectoryModel::NameRole).toString(), "149");
    }

    void renameRetainsRowAndEmitsAfterChanges() {
        Fixture f;
        QVERIFY(writeFile(f.path("one")));
        QVERIFY(writeFile(f.path("two")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        const auto oldEntry = f.model.get(0).toMap().value("entry").value<Entry>();
        auto data = *oldEntry.data();
        data.name = "zzz";
        data.location = Location(f.path("zzz"));
        const auto renamed = Entry::fromData(data);
        QPersistentModelIndex selected(f.model.index(0));
        QItemSelectionModel selection(&f.model);
        selection.select(selected, QItemSelectionModel::Select);
        QSignalSpy moved(&f.model, &QAbstractItemModel::rowsMoved);
        QSignalSpy reset(&f.model, &QAbstractItemModel::modelReset);
        QSignalSpy renamedSignal(&f.model, &DirectoryModel::entryRenamed);
        bool observed = false;
        connect(&f.model, &DirectoryModel::entryRenamed, this, [&](Entry old, Entry next) {
            observed = old == oldEntry && next == renamed &&
                       names(f.model) == QList<QString>{"two", "zzz"} && selected.row() == 1;
        });
        f.model.applyEntryRenamed(oldEntry, renamed);
        QTRY_COMPARE(renamedSignal.count(), 1);
        QVERIFY(observed);
        QVERIFY(selected.isValid());
        QVERIFY(selection.isSelected(selected));
        QCOMPARE(moved.count(), 1);
        QCOMPARE(reset.count(), 0);
        QCOMPARE(f.model.indexOf(QVariant::fromValue(renamed)), 1);
        QCOMPARE(selected.data(DirectoryModel::EntryRole).value<Entry>(), renamed);
    }

    void renameFilteredOutStillEmits() {
        Fixture f;
        QVERIFY(writeFile(f.path("one.txt")));
        f.model.setTypeFilter({QVariantMap{{"glob", "*.txt"}}});
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        const auto oldEntry = f.model.get(0).toMap().value("entry").value<Entry>();
        auto data = *oldEntry.data();
        data.name = "one.png";
        data.location = Location(f.path("one.png"));
        QPersistentModelIndex selected(f.model.index(0));
        QSignalSpy renamed(&f.model, &DirectoryModel::entryRenamed);
        bool observed = false;
        connect(&f.model, &DirectoryModel::entryRenamed, this,
                [&](Entry, Entry) { observed = f.model.count() == 0 && !selected.isValid(); });
        f.model.applyEntryRenamed(oldEntry, Entry::fromData(data));
        QTRY_COMPARE(renamed.count(), 1);
        QVERIFY(observed);
        QCOMPARE(f.model.excludedCount(), 1);
    }

    void projectionCoalescesSettingsAndRefreshes() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        QVERIFY(writeFile(folder.filePath("one.txt")));
        QVERIFY(writeFile(folder.filePath("two.png")));
        auto gate = std::make_shared<ProjectionGate>();
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        ReleaseGate release{gate};
        UnwatchedModel model(&services, nullptr);
        QAbstractItemModelTester tester(&model,
                                        QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.setPath(folder.path());
        QTRY_COMPARE(gate->entered.load(), 1);
        model.refresh();
        model.refresh();
        model.setQueries({"ONE"});
        model.setPrefix("one");
        model.setDescending(true);
        model.setTypeFilter({QVariantMap{{"glob", "*.txt"}}});
        QCOMPARE(gate->entered.load(), 1);
        QSignalSpy refreshed(&model, &DirectoryModel::refreshed);
        gate->release();
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(names(model), QList<QString>{"one.txt"});
        QCOMPARE(gate->maximum.load(), 1);
        // First stale calculation, merged settings, then one coalesced refresh.
        QTRY_COMPARE(gate->entered.load(), 3);
        QCOMPARE(model.excludedCount(), 1);
    }

    void lateProjectionNavigationABA() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        QVERIFY(QDir().mkdir(folder.filePath("A")));
        QVERIFY(QDir().mkdir(folder.filePath("B")));
        QVERIFY(writeFile(folder.filePath("A/one")));
        QVERIFY(writeFile(folder.filePath("B/two")));
        auto gate = std::make_shared<ProjectionGate>();
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        ReleaseGate release{gate};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.filePath("A"));
        QTRY_COMPARE(gate->entered.load(), 1);
        model.setPath(folder.filePath("B"));
        model.setPath(folder.filePath("A"));
        gate->release();
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(model.loadedPath(), Location(folder.filePath("A")));
        QCOMPARE(names(model), QList<QString>{"one"});
    }

    void mountLoadWaitsOffUiAndRetriesFailure() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        QVERIFY(writeFile(folder.filePath("one")));
        auto source = std::make_shared<InitialMountSource>();
        DirectoryServices services(nullptr, {}, {}, source);
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        QTRY_COMPARE(source->attempts.load(), 1);
        QCOMPARE(model.status(), DirectoryModel::Loading);
        QVERIFY(!services.mounts->loaded());
        source->fail = true;
        source->release();
        QTRY_COMPARE(model.status(), DirectoryModel::Error);
        QCOMPARE(model.error().value("code").toString(), "unavailable");
        QVERIFY(!services.mounts->loaded());
        const int attemptsBeforeRefresh = source->attempts.load();
        {
            std::lock_guard lock(source->mutex);
            source->fail = false;
        }
        model.refresh();
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QCOMPARE(names(model), QList<QString>{"one"});
        QVERIFY(services.mounts->loaded());
        QCOMPARE(source->attempts.load(), attemptsBeforeRefresh + 1);
    }

    void mimeCacheAndWorkerThread() {
        ProjectionInput input;
        EntryData data;
        data.name = "name.txt";
        data.location = Location("/folder/name.txt");
        input.entries.append(Entry::fromData(data));
        input.mimeTypes.insert("name.txt", "cached/type");
        auto ui = QThread::currentThread();
        std::atomic<bool> offUi = false;
        ProjectionWorker worker(nullptr, [&](auto value) {
            offUi = QThread::currentThread() != ui;
            return ProjectionWorker::calculateListing(std::move(value));
        });
        worker.warmMimeDatabase();
        worker.warmMimeDatabase();
        bool done = false;
        worker.submit(this, input, [&](auto output) {
            QCOMPARE(QThread::currentThread(), ui);
            QCOMPARE(output.mimeTypes.value("name.txt"), "cached/type");
            QCOMPARE(output.changes.insertions.size(), 1);
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(offUi.load());
    }

    void requesterGoneDuringProjection() {
        auto gate = std::make_shared<ProjectionGate>();
        ProjectionWorker worker(nullptr,
                                [gate](auto value) { return gate->calculate(std::move(value)); });
        ReleaseGate release{gate};
        auto requester = new QObject;
        bool called = false;
        worker.submit(requester, {}, [&](auto) { called = true; });
        QTRY_COMPARE(gate->entered.load(), 1);
        delete requester;
        gate->release();
        bool drained = false;
        worker.submit(this, {}, [&](auto) { drained = true; });
        QTRY_VERIFY(drained);
        QVERIFY(!called);
    }

    void unsearchableFolderIsRefused_data() {
        QTest::addColumn<int>("mode");
        QTest::addColumn<bool>("entries");
        for (int mode : {0400, 0500})
            for (bool entries : {true, false})
                QTest::addRow("0%o-%s", mode, entries ? "entries" : "empty") << mode << entries;
    }
    void unsearchableFolderIsRefused() {
        QFETCH(int, mode);
        QFETCH(bool, entries);
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("old")));
        QVERIFY(writeFile(f.path("old/one")));
        QVERIFY(QDir().mkdir(f.path("next")));
        if (entries)
            QVERIFY(writeFile(f.path("next/two")));
        f.model.setPath(f.path("old"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        const auto next = QFile::encodeName(f.path("next"));
        const auto reopen = qScopeGuard([&] { ::chmod(next.constData(), 0700); });
        QCOMPARE(::chmod(next.constData(), mode_t(mode)), 0);
        f.model.setPath(f.path("next"));
        QTRY_VERIFY(f.model.status() != DirectoryModel::Loading);
        if (mode == 0500) {
            QCOMPARE(f.model.status(), DirectoryModel::Ready);
            QCOMPARE(names(f.model), entries ? QList<QString>{"two"} : QList<QString>{});
            return;
        }
        QCOMPARE(f.model.status(), DirectoryModel::Error);
        QCOMPARE(f.model.error().value("code").toString(), "permission");
        QCOMPARE(f.model.error().value("location").value<Location>(), Location(f.path("next")));
        QCOMPARE(f.model.loadedPath(), Location(f.path("old")));
        QCOMPARE(names(f.model), QList<QString>{"one"});
        f.model.setPath(f.path("old"));
        QCOMPARE(f.model.status(), DirectoryModel::Ready);
        QVERIFY(f.model.canWrite());
        QVERIFY(f.model.error().isEmpty());
        QTRY_VERIFY(!f.model.refreshing() && !f.model.arranging());
        QVERIFY(f.model.canWrite());
        QVERIFY(!f.model.stale());
        QCOMPARE(names(f.model), QList<QString>{"one"});
    }

    void loadedRefreshPreservesRequestedFailureStatus() {
        Fixture f;
        QVERIFY(writeFile(f.path("one")));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        f.model.setPath(f.path("B"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Error);
        QVERIFY(writeFile(f.path("two")));
        QSignalSpy refreshed(&f.model, &DirectoryModel::refreshed);
        f.model.refreshLoaded();
        QTRY_COMPARE(refreshed.count(), 1);
        QCOMPARE(f.model.status(), DirectoryModel::Error);
        QCOMPARE(f.model.error().value("location").value<Location>(), Location(f.path("B")));
        QCOMPARE(f.model.count(), 2);
        QVERIFY(QFile::remove(f.path("one")));
        QVERIFY(QFile::remove(f.path("two")));
        // The fixture's root must survive; use a separately loaded empty folder.
    }

    void linksOddBytesAndNoUiCalls() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("target")));
        QVERIFY(writeFile(f.path("target/one")));
        QVERIFY(::symlink("target", f.path("link").toUtf8().constData()) == 0);
        Sys::resetUiThreadCalls();
        f.model.setPath(f.path("link"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(f.model.loadedPath(), Location(f.path("link")));
        QCOMPARE(f.model.get(0).toMap().value("path").value<Location>(),
                 Location(f.path("link/one")));
        f.model.setPath(f.path("link/.."));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QCOMPARE(f.model.loadedPath(), Location(f.path()));
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }

    void arrangingFollowsEachSetter() {
        Fixture f;
        QVERIFY(writeFile(f.path("one")));
        QVERIFY(!f.model.arranging());
        f.model.setPrefix("on");
        QVERIFY(!f.model.arranging());
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QTRY_VERIFY(!f.model.arranging());
        const QList<std::function<void()>> setters{
            [&] { f.model.setShowHidden(true); },
            [&] { f.model.setQueries({"o"}); },
            [&] { f.model.setPrefix("o"); },
            [&] { f.model.setTypeFilter({QVariantMap{{"glob", "o*"}}}); },
            [&] { f.model.setFoldersOnly(true); },
            [&] { f.model.setSortBy(DirectoryModel::Size); },
            [&] { f.model.setDescending(true); }};
        QList<bool> announced;
        connect(&f.model, &DirectoryModel::arrangingChanged, this,
                [&] { announced.append(f.model.arranging()); });
        bool during = false;
        connect(&f.model, &DirectoryModel::settingsChanged, this,
                [&] { during = f.model.arranging(); });
        for (const auto &set : setters) {
            announced.clear();
            during = false;
            set();
            QVERIFY(during);
            QVERIFY(f.model.arranging());
            QTRY_VERIFY(!f.model.arranging());
            set();
            QVERIFY(!f.model.arranging());
            QCOMPARE(announced, (QList<bool>{true, false}));
        }
    }

    void arrangingEndsOnceWithTheLastSettings() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        for (const auto &name : {"one", "two", "two-more", ".two"})
            QVERIFY(writeFile(folder.filePath(name)));
        auto gate = std::make_shared<StepGate>();
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        ReleaseSteps release{gate};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        gate->allow(1);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QTRY_VERIFY(!model.arranging());
        QList<bool> announced;
        QList<QString> shown;
        QList<int> numbers;
        connect(&model, &DirectoryModel::arrangingChanged, this, [&] {
            announced.append(model.arranging());
            shown = names(model);
            numbers = {model.count(), model.hiddenCount(), model.excludedCount(),
                       model.indexOf(folder.filePath("two-more")),
                       model.indexOf(folder.filePath("one"))};
        });
        model.setQueries({"one"});
        QTRY_COMPARE(gate->entered.load(), 2);
        model.setQueries({"two"});
        model.setDescending(true);
        gate->allow(2);
        QTRY_COMPARE(gate->entered.load(), 3);
        QCOMPARE(names(model), QList<QString>{"one"});
        QVERIFY(model.arranging());
        QCOMPARE(announced, QList<bool>{true});
        gate->allow(3);
        QTRY_VERIFY(!model.arranging());
        QCOMPARE(announced, (QList<bool>{true, false}));
        QCOMPARE(shown, (QList<QString>{"two-more", "two"}));
        QCOMPARE(numbers, (QList<int>{2, 1, 1, 0, -1}));
        QCOMPARE(gate->entered.load(), 3);
    }

    void filterClearedAfterNavigating_data() {
        QTest::addColumn<bool>("ready");
        QTest::newRow("while loading") << false;
        QTest::newRow("once ready") << true;
    }
    void filterClearedAfterNavigating() {
        QFETCH(bool, ready);
        Fixture f;
        QVERIFY(QDir().mkdir(f.path("first")));
        QVERIFY(QDir().mkdir(f.path("second")));
        QVERIFY(writeFile(f.path("second/wanted")));
        f.model.setQueries({"absent"});
        f.model.setPath(f.path("first"));
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QTRY_VERIFY(!f.model.arranging());
        const Location second(f.path("second"));
        std::optional<int> found;
        const auto look = [&] {
            if (f.model.loadedPath() != second || f.model.status() != DirectoryModel::Ready)
                return;
            if (ready)
                f.model.setQueries({});
            if (!found && !f.model.arranging())
                found = f.model.indexOf(f.path("second/wanted"));
        };
        connect(&f.model, &DirectoryModel::stateChanged, this, look);
        connect(&f.model, &DirectoryModel::arrangingChanged, this, look);
        f.model.setPath(f.path("second"));
        if (!ready)
            f.model.setQueries({});
        QTRY_VERIFY(found);
        QCOMPARE(*found, 0);
    }

    void clearingEndsArranging() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        QVERIFY(writeFile(folder.filePath("one")));
        auto gate = std::make_shared<StepGate>();
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        ReleaseSteps release{gate};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        gate->allow(1);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QTRY_VERIFY(!model.arranging());
        QList<bool> announced;
        connect(&model, &DirectoryModel::arrangingChanged, this,
                [&] { announced.append(model.arranging()); });
        model.setDescending(true);
        QTRY_COMPARE(gate->entered.load(), 2);
        model.setPath("");
        QVERIFY(!model.arranging());
        model.setDescending(false);
        QVERIFY(!model.arranging());
        gate->release();
        bool drained = false;
        services.projections->submit(this, {}, [&](auto) { drained = true; });
        QTRY_VERIFY(drained);
        QCOMPARE(announced, (QList<bool>{true, false}));
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QTRY_VERIFY(!model.arranging());
        QCOMPARE(names(model), QList<QString>{"one"});
        QCOMPARE(announced, (QList<bool>{true, false, true, false}));
    }

    void clearedListingIsNeverReady_data() {
        QTest::addColumn<bool>("missing");
        QTest::addColumn<bool>("running");
        QTest::addColumn<bool>("awayAndBack");
        for (bool missing : {false, true})
            for (bool running : {false, true})
                for (bool awayAndBack : {false, true})
                    QTest::addRow("%s%s%s", missing ? "missing" : "empty",
                                  running ? "-running" : "", awayAndBack ? "-away-and-back" : "")
                        << missing << running << awayAndBack;
    }
    void clearedListingIsNeverReady() {
        QFETCH(bool, missing);
        QFETCH(bool, running);
        QFETCH(bool, awayAndBack);
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/model-XXXXXX");
        const Location path(folder.path());
        auto feed = std::make_shared<ScanFeed>();
        ScanResult source;
        source.folder = path;
        source.entries = {modelEntry(path, "one")};
        feed->set(source);
        auto gate = std::make_shared<StepGate>();
        DirectoryServices services(
            nullptr, {}, {}, {}, [gate](auto input) { return gate->calculate(std::move(input)); });
        useScanFeed(services, feed);
        ReleaseSteps release{gate};
        UnwatchedModel model(&services, nullptr);
        model.setPath(folder.path());
        gate->allow(1);
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QTRY_VERIFY(!model.arranging());
        if (running) {
            model.setDescending(true);
            QTRY_COMPARE(gate->entered.load(), 2);
        }
        QList<QByteArray> signalsSeen, wrong;
        SignalWatcher watcher(&model, [&](const QByteArray &signal) {
            signalsSeen.append(signal);
            if (!model.loadedPath().valid() && model.status() == DirectoryModel::Ready &&
                !model.arranging())
                wrong.append(signal);
        });
        if (awayAndBack)
            connect(
                &model, &DirectoryModel::modelReset, this,
                [&] {
                    model.setPath(folder.filePath("elsewhere"));
                    model.setPath(missing ? folder.path() : QString());
                },
                Qt::SingleShotConnection);
        if (missing) {
            ScanResult failed;
            failed.error = {"missing", path, path.parent()};
            feed->set(failed);
            model.refresh();
        } else {
            model.setPath("");
        }
        QTRY_COMPARE(model.status(), missing ? DirectoryModel::Error : DirectoryModel::Empty);
        QTRY_VERIFY(!model.arranging());
        QVERIFY(!model.loadedPath().valid());
        QVERIFY(signalsSeen.contains("modelReset"));
        QCOMPARE(signalsSeen.count("arrangingChanged"), running ? 1 : 0);
        gate->release();
        bool drained = false;
        services.projections->submit(this, {}, [&](auto) { drained = true; });
        QTRY_VERIFY(drained);
        QTRY_COMPARE(services.reads->threads(), 0);
        QCOMPARE(wrong, QList<QByteArray>());
        QVERIFY(!model.arranging());
    }

    void setterInsideSignalKeepsArranging_data() {
        QTest::addColumn<QByteArray>("signal");
        for (const auto &signal : {"rowsRemoved", "countsChanged", "stateChanged", "arranged"})
            QTest::newRow(signal) << QByteArray(signal);
    }
    void setterInsideSignalKeepsArranging() {
        QFETCH(QByteArray, signal);
        Fixture f;
        for (const auto &name : {"one", "two", "three"})
            QVERIFY(writeFile(f.path(name)));
        f.model.setPath(f.path());
        QTRY_COMPARE(f.model.status(), DirectoryModel::Ready);
        QTRY_VERIFY(!f.model.arranging());
        QList<bool> announced;
        QList<QString> shown;
        connect(&f.model, &DirectoryModel::arrangingChanged, this, [&] {
            announced.append(f.model.arranging());
            shown = names(f.model);
        });
        const auto change = [&] { f.model.setPrefix("two"); };
        if (signal == "rowsRemoved")
            connect(&f.model, &DirectoryModel::rowsRemoved, this, change);
        else if (signal == "countsChanged")
            connect(&f.model, &DirectoryModel::countsChanged, this, change);
        else if (signal == "stateChanged")
            connect(&f.model, &DirectoryModel::stateChanged, this, change);
        else
            connect(&f.model, &DirectoryModel::arrangingChanged, this, [&] {
                if (!f.model.arranging())
                    change();
            });
        f.model.setPrefix("t");
        QTRY_VERIFY(!f.model.arranging());
        QCOMPARE(names(f.model), QList<QString>{"two"});
        QCOMPARE(shown, QList<QString>{"two"});
        QCOMPARE(announced, signal == "arranged" ? (QList<bool>{true, false, true, false})
                                                 : (QList<bool>{true, false}));
    }

    void sharedServicesAndQmlSurface() {
        auto first = DirectoryServices::instance();
        QCOMPARE(first, DirectoryServices::instance());
        Files files;
        QCOMPARE(first, DirectoryServices::instance());
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import Fio\nDirectoryModel { watch: false; showHidden: true; "
                          "sortBy: DirectoryModel.Size; typeFilter: [{glob: '*.txt'}] }",
                          QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        QVERIFY2(object, qPrintable(component.errorString()));
        auto model = qobject_cast<DirectoryModel *>(object.get());
        QVERIFY(model);
        QCOMPARE(model->status(), DirectoryModel::Empty);
        QCOMPARE(model->watching(), DirectoryModel::Off);
        QVERIFY(!model->watch());
        QVERIFY(!object->property("arranging").toBool());
        QVERIFY(model->showHidden());
        QCOMPARE(model->sortBy(), DirectoryModel::Size);
    }
};

QTEST_GUILESS_MAIN(ModelTest)
#include "test_model.moc"
