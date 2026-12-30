// SPDX-License-Identifier: LGPL-3.0-or-later
#include "modelregistry.h"
#include "directorymodel.h"
#include "io/task.h"
#include "core/place.h"
#include <QCoreApplication>
#include <QPointer>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace Fio {

struct RenameHold {
    std::mutex mutex;
    std::condition_variable changed;
    bool acknowledged = false;
    bool released = false;
    EntryFacts folder;
    QSet<QByteArray> names;
    QList<QPointer<DirectoryModel>> models; // Application thread only.
};

struct ModelRegistry::Bridge {
    std::mutex mutex;
    ModelRegistry *owner = nullptr;
    QList<std::weak_ptr<RenameHold>> holds;
};

struct ModelRegistry::Pending {
    int remaining = 1;
    std::function<void()> done;
    void finish() {
        if (auto callback = std::exchange(done, {}))
            callback();
    }
    void applied() {
        if (!--remaining)
            finish();
    }
};

ModelRegistry::ModelRegistry(QObject *parent)
    : QObject(parent), m_bridge(std::make_shared<Bridge>()) {
    if (auto app = QCoreApplication::instance()) {
        m_bridge->owner = this;
        connect(app, &QObject::destroyed, this, &ModelRegistry::shutdownHolds,
                Qt::DirectConnection);
    }
}
ModelRegistry::~ModelRegistry() {
    const auto pending = m_pending;
    shutdownHolds();
    for (const auto &weak : pending)
        if (auto waiting = weak.lock())
            waiting->finish();
}
ModelRegistry::HoldRequest ModelRegistry::holdRequest() const {
    return [bridge = m_bridge](auto &changes, const auto &task) {
        requestHold(bridge, changes, task);
    };
}
#ifdef FIO_TESTING
int ModelRegistry::pendingHolds() const {
    std::lock_guard lock(m_bridge->mutex);
    return int(m_bridge->holds.size());
}
#endif
void ModelRegistry::shutdownHolds() {
    QList<std::shared_ptr<RenameHold>> holds;
    {
        std::lock_guard lock(m_bridge->mutex);
        m_bridge->owner = nullptr;
        for (const auto &weak : std::as_const(m_bridge->holds))
            if (auto hold = weak.lock())
                holds.append(std::move(hold));
        m_bridge->holds.clear();
    }
    for (const auto &hold : holds)
        endHold(hold, false);
}
void ModelRegistry::requestHold(const std::shared_ptr<Bridge> &bridge, QList<FolderChange> &changes,
                                const std::shared_ptr<Task> &task) {
    for (auto &change : changes) {
        auto hold = std::make_shared<RenameHold>();
        hold->folder = change.folder;
        hold->names = change.names;
        {
            std::lock_guard lock(bridge->mutex);
            if (!bridge->owner)
                continue;
            bridge->holds.removeIf([](const auto &weak) { return weak.expired(); });
            bridge->holds.append(hold);
            auto owner = bridge->owner;
            QMetaObject::invokeMethod(
                owner, [owner, hold] { owner->beginHold(hold); }, Qt::QueuedConnection);
        }
        change.hold = hold;
        task->onInactive([bridge, hold] { releaseHold(bridge, hold); });
        std::unique_lock lock(hold->mutex);
        hold->changed.wait(lock, [&] { return hold->acknowledged || hold->released; });
    }
}
void ModelRegistry::beginHold(const std::shared_ptr<RenameHold> &hold) {
    {
        std::lock_guard lock(hold->mutex);
        if (hold->released)
            return;
    }
    QList<QPointer<DirectoryModel>> models;
    for (auto model : std::as_const(m_models))
        models.append(model);
    for (auto model : models)
        if (model && model->showsFolder(hold->folder)) {
            {
                std::lock_guard lock(hold->mutex);
                if (hold->released)
                    break;
            }
            hold->models.append(model);
            model->holdNames(quintptr(hold.get()), hold->names);
        }
    {
        std::lock_guard lock(hold->mutex);
        hold->acknowledged = true;
    }
    hold->changed.notify_all();
}
void ModelRegistry::releaseHold(const std::shared_ptr<Bridge> &bridge,
                                const std::shared_ptr<RenameHold> &hold) {
    std::lock_guard lock(bridge->mutex);
    if (auto owner = bridge->owner)
        QMetaObject::invokeMethod(
            owner, [owner, hold] { owner->endHold(hold); }, Qt::QueuedConnection);
}
void ModelRegistry::endHold(const std::shared_ptr<RenameHold> &hold, bool refresh) {
    {
        std::lock_guard lock(hold->mutex);
        if (std::exchange(hold->released, true))
            return;
    }
    hold->changed.notify_all();
    const auto models = hold->models;
    for (const auto &model : models)
        if (model)
            model->releaseNames(quintptr(hold.get()), refresh);
}
void ModelRegistry::add(DirectoryModel *model) { m_models.insert(model); }
void ModelRegistry::remove(DirectoryModel *model) { m_models.remove(model); }
void ModelRegistry::recheck(const QList<FolderChange> &changes, std::function<void()> done) {
    auto pending = std::make_shared<Pending>();
    pending->done = std::move(done);
    m_pending.removeIf([](const auto &weak) { return weak.expired(); });
    m_pending.append(pending);
    // Everything using registry members is prepared before model callbacks.
    const auto finish = std::move(pending->done);
    pending->done = [bridge = m_bridge, changes, finish] {
        for (const auto &change : changes)
            if (change.hold)
                releaseHold(bridge, change.hold);
        finish();
    };
    // Snapshot before any model callback can navigate or destroy another model.
    QList<QPointer<DirectoryModel>> models;
    for (auto model : std::as_const(m_models))
        models.append(model);
    for (const auto &model : models) {
        if (!model)
            continue;
        QSet<QByteArray> names;
        QSet<quintptr> holds;
        bool whole = false;
        for (const auto &change : changes)
            if (model->showsFolder(change.folder)) {
                names.unite(change.names);
                whole |= change.whole;
                if (change.hold)
                    holds.insert(quintptr(change.hold.get()));
                for (const auto &[oldEntry, newEntry] : change.renames) {
                    auto oldData = *oldEntry.data();
                    auto newData = *newEntry.data();
                    oldData.location = appendName(model->loadedPath(), oldData.name);
                    newData.location = appendName(model->loadedPath(), newData.name);
                    model->applyEntryRenamed(Entry::fromData(std::move(oldData)),
                                             Entry::fromData(std::move(newData)));
                }
            }
        if (names.isEmpty() && !whole)
            continue;
        ++pending->remaining;
        model->recheck(
            std::move(names), [pending] { pending->applied(); }, std::move(holds), whole);
    }
    // Keep the hold until every model's named read and projection have settled.
    pending->applied();
}

} // namespace Fio
