// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/mounttable.h"
#include "watchhub.h"

namespace Fio {

class PathChain {
public:
    struct Edge {
        Location folder;
        QSet<QByteArray> names;
    };
    struct Result {
        QList<WatchHub::Handle> handles;
        bool watched = true;
        int error = 0;
        QList<Location> folders = {};
        bool refused = false; // A parent may not be watched; the others are.
    };
    using Progress = std::function<void()>;
    // Both functions run in the scan job, before opening the listed folder.
    static QList<Edge> edges(const Location &path, const Progress &progress = {});
    static Result install(const Location &path, const MountTable::Entries &mounts, WatchHub &hub,
                          const WatchHub::Subscriber &subscriber, const Progress &progress = {});
};

} // namespace Fio
