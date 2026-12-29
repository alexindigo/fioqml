// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "listingdiff.h"
#include "projection.h"
#include "scan.h"
#include <QObject>
#include <QThread>
#include <functional>

namespace Fio {

struct ProjectionContext {
    quint64 visit = 0;
    quint64 listing = 0;
    quint64 scan = 0;
    quint64 rename = 0;
    bool completesScan = false;
    bool refresh = false;
    bool canWrite = false;
    Location folder;
    Location request;
    QList<Entry> entries;
    QList<DeferredScan> deferred;
    QList<QPair<Entry, Entry>> renames;
    std::optional<EntryFacts> folderFacts;
    Location physicalFolder;
    std::shared_ptr<const MountTable::Entries> mounts;
    std::shared_ptr<FolderWatch> watches;
    bool named = false;
};

struct RowMove {
    int from = 0;
    int before = 0;
};

struct ListingLayout {
    QList<Entry> rows;
    QList<int> destinations;
    bool needed = false;
};

struct ProjectionInput {
    QList<Entry> entries;
    QList<Entry> shown;
    ProjectionSettings settings;
    QHash<QByteArray, QString> mimeTypes;
    QList<QPair<Entry, Entry>> renames;
    ProjectionContext context;
};

struct ProjectionOutput {
    Projection projection;
    ListingDiff changes;
    QHash<QByteArray, QString> mimeTypes;
    QHash<QByteArray, int> index;
    QList<ListingUpdate> renamedRows;
    QList<RowMove> moves;
    bool bulk = false;
    ListingLayout retainedLayout;
    int retainedCount = 0;
    QList<Entry> appended;
    ListingLayout finalLayout;
    ProjectionContext context;
};

// This worker never runs reads on ReadPool, nor calculations on its caller.
class ProjectionWorker : public QObject {
    Q_OBJECT
public:
    using Calculate = std::function<ProjectionOutput(ProjectionInput)>;
    using Finished = std::function<void(ProjectionOutput)>;
    explicit ProjectionWorker(QObject *parent = nullptr, Calculate calculate = calculateListing);
    ~ProjectionWorker() override;
    void submit(QObject *requester, ProjectionInput input, Finished finished);
    void warmMimeDatabase();
    static ProjectionOutput calculateListing(ProjectionInput input);

private:
    QThread m_thread;
    QObject *m_worker;
    Calculate m_calculate;
    bool m_mimeWarmed = false;
};

} // namespace Fio
