// SPDX-License-Identifier: LGPL-3.0-or-later
#include "watchsupport.h"
#include <mutex>
#include <utility>

namespace Fio {

namespace {

// Only the kernel can tell where "link/.." leads.
bool unresolved(const Location &path) {
    const auto parts = path.bytes().split('/');
    return parts.contains(".") || parts.contains("..");
}

// Pairs the deleter, on any thread, with the parent destroying the context.
struct ContextGuard {
    std::mutex mutex;
    QObject *context = nullptr;
};

class WatchContext final : public QObject {
public:
    WatchContext(QObject *parent, std::shared_ptr<ContextGuard> guard)
        : QObject(parent), m_guard(std::move(guard)) {
        m_guard->context = this;
    }
    ~WatchContext() override {
        std::lock_guard lock(m_guard->mutex);
        m_guard->context = nullptr;
    }

private:
    std::shared_ptr<ContextGuard> m_guard;
};

} // namespace

ReadRoute readRoute(const MountTable::Entries &mounts, const Location &path) {
    const auto mount = MountTable::covering(mounts, path);
    const bool local = mount && mount->local && !unresolved(path);
    return {local || !mount ? path.bytes() : mount->path, local};
}

bool watchable(const MountTable::Entries &mounts, const Location &physicalFolder) {
    const auto mount = MountTable::covering(mounts, physicalFolder);
    if (!mount)
        return true;
    const auto type = mount->filesystem.split('.').first(); // Without a FUSE subtype.
    return !mount->network && type != "fuse" && type != "fuseblk" && type != "virtiofs";
}

void mergeWatchChanges(WatchHub::Change &pending, const WatchHub::Change &change) {
    pending.everything |= change.everything;
    pending.itself |= change.itself;
    if (!pending.everything && !pending.itself) {
        pending.names.unite(change.names);
        pending.everything = pending.names.size() > 1000;
    }
    if (pending.everything || pending.itself)
        pending.names.clear();
}

std::shared_ptr<QObject> watchContext(QObject *parent) {
    const auto guard = std::make_shared<ContextGuard>();
    return std::shared_ptr<QObject>(new WatchContext(parent, guard), [guard](QObject *) {
        std::lock_guard lock(guard->mutex);
        if (guard->context)
            guard->context->deleteLater();
    });
}

void startWatchTimer(QTimer *&timer, QObject *owner, const char *name, int interval,
                     std::function<void()> expired) {
    if (timer)
        return;
    timer = new QTimer(owner);
    timer->setObjectName(QString::fromLatin1(name));
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, owner, std::move(expired));
    timer->start(interval);
}

void stopWatchTimer(QTimer *&timer) {
    if (timer)
        delete std::exchange(timer, nullptr);
}

void expireWatchTimer(QTimer *&timer) {
    if (timer)
        std::exchange(timer, nullptr)->deleteLater();
}

} // namespace Fio
