// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/mounttable.h"
#include "io/readpool.h"
#include "io/changepool.h"
#include "projectionworker.h"
#include "pathstamp.h"
#include "modelregistry.h"

namespace Fio {

class DirectoryServices : public QObject {
    Q_OBJECT
public:
    explicit DirectoryServices(
        QObject *parent = nullptr, ReadPool::Clock clock = {}, ReadPool::Limits limits = {},
        std::shared_ptr<MountTable::Source> source = {},
        ProjectionWorker::Calculate calculate = ProjectionWorker::calculateListing);
    static DirectoryServices *instance();
    void whenMountsReady(QObject *requester, ReadPool::Finished finished);
    std::shared_ptr<MountTable> mounts;
    ReadPool *reads;
    ChangePool *changes;
    ProjectionWorker *projections;
    std::shared_ptr<WatchHub> hub;
    ModelRegistry *models;
    int gatherInterval = 100;
    int pollInterval = 5000;
    std::function<PathStamp(const Location &, const MountTable::Entries &, WatchHub &,
                            const std::shared_ptr<FolderWatch> &, const ReadPool::Progress &)>
        stamp = readPathStamp;
    std::function<ScanResult(const Location &, const MountTable::Entries &, const ScanOptions &)>
        scan = scanFolder;
    std::function<ScanResult(const DeferredScan &, const MountTable::Entries &,
                             const ReadPool::Progress &)>
        deferred = scanDeferred;
};

} // namespace Fio
