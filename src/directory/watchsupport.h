// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/mounttable.h"
#include "watchhub.h"
#include <QTimer>

namespace Fio {

struct ReadRoute {
    QByteArray key;
    bool local = false;
};

ReadRoute readRoute(const MountTable::Entries &mounts, const Location &path);
// False where a server answers: adding a watch asks it, with the hub locked.
bool watchable(const MountTable::Entries &mounts, const Location &physicalFolder);
void mergeWatchChanges(WatchHub::Change &pending, const WatchHub::Change &change);
std::shared_ptr<QObject> watchContext(QObject *parent);
void startWatchTimer(QTimer *&timer, QObject *owner, const char *name, int interval,
                     std::function<void()> expired);
void stopWatchTimer(QTimer *&timer);
void expireWatchTimer(QTimer *&timer);

} // namespace Fio
