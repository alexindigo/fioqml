// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "task.h"
#include "core/mounttable.h"
#include "readpool.h"

namespace Fio {

class DirectoryServices;

// Delivery and batch accounting live on the caller thread, independently of
// a view or engine. Detached work captures only values and the shared Task.
class Query : public QObject {
public:
    Query(DirectoryServices *services, std::shared_ptr<Task> task, QList<Location> paths,
          bool resolve);

private:
    struct Answers;
    void submit();
    void receive(qsizetype index, ReadPool::Result result);
    static ReadPool::Result run(const std::shared_ptr<Task> &task, const Location &path,
                                bool resolve, const MountTable::Entries &mounts,
                                const ReadPool::Progress &progress);
    DirectoryServices *m_services;
    std::shared_ptr<Task> m_task;
    QList<Location> m_paths;
    bool m_resolve;
    std::shared_ptr<Answers> m_answers;
    qsizetype m_remaining;
};

} // namespace Fio
