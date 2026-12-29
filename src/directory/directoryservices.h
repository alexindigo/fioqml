// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/mounttable.h"
#include "io/readpool.h"
#include "projectionworker.h"

namespace Fio {

class DirectoryServices : public QObject {
    Q_OBJECT
public:
    explicit DirectoryServices(
        QObject *parent = nullptr, ReadPool::Clock clock = {}, ReadPool::Limits limits = {},
        std::shared_ptr<MountTable::Source> source = {},
        ProjectionWorker::Calculate calculate = ProjectionWorker::calculateListing);
    static DirectoryServices *instance();
    std::shared_ptr<MountTable> mounts;
    ReadPool *reads;
    ProjectionWorker *projections;
    std::shared_ptr<WatchHub> hub;
    int gatherInterval = 100;
    int pollInterval = 5000;
    std::function<ScanResult(const Location &, const MountTable::Entries &, const ScanOptions &)>
        scan = scanFolder;
    std::function<ScanResult(const DeferredScan &, const MountTable::Entries &,
                             const ReadPool::Progress &)>
        deferred = scanDeferred;
};

} // namespace Fio
