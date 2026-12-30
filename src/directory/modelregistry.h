// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/change.h"
#include <QObject>
#include <functional>
#include <memory>

namespace Fio {

class DirectoryModel;
class Task;

class ModelRegistry : public QObject {
public:
    explicit ModelRegistry(QObject *parent = nullptr);
    ~ModelRegistry() override;
    void add(DirectoryModel *model);
    void remove(DirectoryModel *model);
    void recheck(const QList<FolderChange> &changes, std::function<void()> done);
    using HoldRequest = std::function<void(QList<FolderChange> &, const std::shared_ptr<Task> &)>;
    HoldRequest holdRequest() const;
#ifdef FIO_TESTING
    int pendingHolds() const;
#endif

private:
    struct Pending;
    struct Bridge;
    static void requestHold(const std::shared_ptr<Bridge> &bridge, QList<FolderChange> &changes,
                            const std::shared_ptr<Task> &task);
    static void releaseHold(const std::shared_ptr<Bridge> &bridge,
                            const std::shared_ptr<RenameHold> &hold);
    void beginHold(const std::shared_ptr<RenameHold> &hold);
    static void endHold(const std::shared_ptr<RenameHold> &hold, bool refresh = true);
    void shutdownHolds();
    QSet<DirectoryModel *> m_models;
    QList<std::weak_ptr<Pending>> m_pending;
    std::shared_ptr<Bridge> m_bridge;
};

} // namespace Fio
