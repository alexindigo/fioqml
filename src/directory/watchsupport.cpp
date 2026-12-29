// SPDX-License-Identifier: LGPL-3.0-or-later
#include "watchsupport.h"
#include <QPointer>
#include <utility>

namespace Fio {

ReadRoute readRoute(const MountTable::Entries &mounts, const Location &path) {
    const auto mount = MountTable::covering(mounts, path);
    const bool local = mount && mount->local;
    return {local || !mount ? path.bytes() : mount->path, local};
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
    auto context = new QObject(parent);
    return std::shared_ptr<QObject>(context, [guard = QPointer<QObject>(context)](QObject *) {
        if (guard)
            guard->deleteLater();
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
