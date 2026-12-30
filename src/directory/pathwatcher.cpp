// SPDX-License-Identifier: LGPL-3.0-or-later
#include "pathwatcher.h"
#include "watchsupport.h"
#include <QPointer>
#include <algorithm>
#include <utility>

namespace Fio {

PathWatcher::PathWatcher(QObject *parent) : PathWatcher(DirectoryServices::instance(), parent) {}

PathWatcher::PathWatcher(DirectoryServices *services, QObject *parent)
    : QObject(parent), m_services(services) {
    connect(services->mounts.get(), &MountTable::changed, this, &PathWatcher::mountsChanged);
}

PathWatcher::~PathWatcher() { clearPaths(); }
QVariantList PathWatcher::paths() const { return m_paths; }
bool PathWatcher::ready() const { return m_ready; }
PathWatcher::Watching PathWatcher::watching() const { return m_watching; }

QVariantList PathWatcher::validPaths(const QVariantList &paths) {
    QVariantList result;
    QSet<Location> seen;
    for (const auto &value : paths) {
        const auto location = Location::fromVariant(value);
        if (location.valid() && !seen.contains(location)) {
            seen.insert(location);
            result.append(QVariant::fromValue(location));
        }
    }
    return result;
}

void PathWatcher::setPaths(const QVariantList &paths) {
    const auto valid = validPaths(paths);
    if (valid == m_paths)
        return;
    const auto generation = ++m_generation;
    clearPaths();
    m_paths = valid;
    for (const auto &value : m_paths) {
        auto item = std::make_shared<Path>();
        item->location = value.value<Location>();
        m_items.append(std::move(item));
    }
    if (!publishState(generation))
        return;
    const QPointer guard(this);
    emit pathsChanged();
    if (!guard || generation != m_generation)
        return;
    const auto items = m_items;
    for (const auto &item : items)
        requestStamp(item);
}

void PathWatcher::clearPaths() {
    stopWatchTimer(m_gatherTimer);
    m_pending.clear();
    m_gatherReady = false;
    for (const auto &item : std::as_const(m_items)) {
        stopWatchTimer(item->pollTimer);
        if (item->current)
            item->current->cancel();
        if (item->candidate)
            item->candidate->cancel();
        item->current.reset();
        item->candidate.reset();
    }
    m_items.clear();
}

void PathWatcher::requestStamp(const Item &item) {
    if (item->running)
        return;
    stopWatchTimer(item->pollTimer);
    item->running = true;
    const auto generation = m_generation;
    m_services->whenMountsReady(this, [this, item, generation](auto result) {
        if (generation != m_generation)
            return;
        if (!result.error.isEmpty())
            stampFinished(item, generation, std::move(result));
        else
            submitStamp(item, generation);
    });
}

std::shared_ptr<FolderWatch> PathWatcher::createWatches(const Item &item) {
    auto watches = std::make_shared<FolderWatch>();
    watches->context = watchContext(this);
    watches->chainSubscriber = WatchHub::subscriber(
        watches->context.get(),
        [this, weakItem = std::weak_ptr<Path>(item), owner = std::weak_ptr<FolderWatch>(watches)](
            auto change) { receiveWatch(weakItem, owner, std::move(change)); });
    return watches;
}

void PathWatcher::submitStamp(const Item &item, quint64 generation) {
    const auto mounts = m_services->mounts->snapshot();
    const auto route = readRoute(*mounts, item->location);
    const auto watches = createWatches(item);
    item->candidate = watches;
    m_services->reads->submit(
        route.key, route.local, this,
        [path = item->location, mounts, watches, hub = m_services->hub,
         stamp = m_services->stamp](const auto &progress) {
            const auto result = stamp(path, *mounts, *hub, watches, progress);
            return ReadPool::Result{QVariant::fromValue(result), result.error};
        },
        [this, item, generation](auto result) {
            stampFinished(item, generation, std::move(result));
        });
}

void PathWatcher::stampFinished(const Item &item, quint64 generation, ReadPool::Result result) {
    if (generation != m_generation)
        return;
    bool different = false;
    if (result.error.isEmpty()) {
        const auto stamp = result.value.value<PathStamp>();
        different = item->stamped && item->stamp != stamp.facts;
        item->stamp = stamp.facts;
        item->stamped = true;
        item->current = std::exchange(item->candidate, {});
        item->polling = !stamp.local || !item->current->chainComplete();
        const auto pending = std::exchange(item->current->pending, {});
        if (pending.everything || pending.itself || !pending.names.isEmpty())
            gatherPath(item);
    } else {
        if (item->candidate)
            item->candidate->cancel();
        item->candidate.reset();
        item->polling = true;
    }
    item->initialized = true;
    item->running = false;
    schedulePolling(item);
    if (!publishState(generation))
        return;
    const QPointer guard(this);
    if (different)
        emit changed(item->location);
    if (guard && generation == m_generation)
        dispatchChanges();
}

void PathWatcher::receiveWatch(const std::weak_ptr<Path> &weakItem,
                               const std::weak_ptr<FolderWatch> &owner, WatchHub::Change change) {
    const auto item = weakItem.lock();
    const auto watches = owner.lock();
    if (!item || !watches)
        return;
    if (watches == item->current)
        gatherPath(item);
    else if (watches == item->candidate)
        mergeWatchChanges(watches->pending, change);
}

void PathWatcher::gatherPath(const Item &item) {
    m_pending.insert(item->location);
    if (m_gatherReady)
        dispatchChanges();
    else
        startWatchTimer(m_gatherTimer, this, "fioqml-gather", m_services->gatherInterval,
                        [this] { gatherExpired(); });
}

void PathWatcher::gatherExpired() {
    expireWatchTimer(m_gatherTimer);
    m_gatherReady = true;
    dispatchChanges();
}

void PathWatcher::dispatchChanges() {
    if (!m_gatherReady)
        return;
    const auto items = m_items;
    for (const auto &item : items)
        if (!item->running && m_pending.remove(item->location))
            requestStamp(item);
    m_gatherReady = !m_pending.isEmpty();
}

void PathWatcher::schedulePolling(const Item &item) {
    if (!item->polling || item->running)
        return;
    startWatchTimer(item->pollTimer, this, "fioqml-poll", m_services->pollInterval,
                    [this, weak = std::weak_ptr<Path>(item)] {
                        if (const auto current = weak.lock())
                            pollExpired(current);
                    });
}

void PathWatcher::pollExpired(const Item &item) {
    expireWatchTimer(item->pollTimer);
    const auto route = readRoute(*m_services->mounts->snapshot(), item->location);
    if (m_services->reads->stuck(route.key))
        schedulePolling(item);
    else
        requestStamp(item);
}

void PathWatcher::mountsChanged() {
    for (const auto &item : std::as_const(m_items))
        gatherPath(item);
}

bool PathWatcher::publishState(quint64 generation) {
    const bool ready = std::all_of(m_items.cbegin(), m_items.cend(),
                                   [](const auto &item) { return item->initialized; });
    const auto watching = m_items.isEmpty() ? Off
                          : std::any_of(m_items.cbegin(), m_items.cend(),
                                        [](const auto &item) { return item->polling; })
                              ? Polling
                              : Live;
    const bool readyChanged = std::exchange(m_ready, ready) != ready;
    const bool watchingChanged = std::exchange(m_watching, watching) != watching;
    const QPointer guard(this);
    if (watchingChanged)
        emit this->watchingChanged();
    if (!guard || generation != m_generation)
        return false;
    if (readyChanged)
        emit this->readyChanged();
    return guard && generation == m_generation;
}

} // namespace Fio
