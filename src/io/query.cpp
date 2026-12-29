// SPDX-License-Identifier: LGPL-3.0-or-later
#include "query.h"
#include "core/operationresult.h"
#include "directory/directoryservices.h"
#include "directory/watchsupport.h"
#include "facts.h"

namespace Fio {

struct Query::Answers {
    std::mutex mutex;
    QVariantList items;
    QList<Location> paths;
    bool resolve;

    Answers(const QList<Location> &locations, bool resolving)
        : paths(locations), resolve(resolving) {
        for (const auto &path : paths)
            items.append(itemFailure(path, "unknown"));
    }
    void set(qsizetype index, QVariantMap value) {
        std::lock_guard lock(mutex);
        items[index] = std::move(value);
    }
    QVariantMap result() {
        std::lock_guard lock(mutex);
        return resolve ? items.first().toMap() : factsResult(items);
    }
    QVariantMap cancelled() {
        std::lock_guard lock(mutex);
        auto result = resolve
                          ? operationResult("cancelled", "unknown", paths.first(),
                                            {{"real", QVariant::fromValue(Location())},
                                             {"exists", false},
                                             {"parentExists", false},
                                             {"nearestExisting", QVariant::fromValue(Location())}})
                          : factsResult(items);
        result.insert("status", "cancelled");
        return result;
    }
};

Query::Query(DirectoryServices *services, std::shared_ptr<Task> task, QList<Location> paths,
             bool resolve)
    : QObject(services), m_services(services), m_task(std::move(task)), m_paths(std::move(paths)),
      m_resolve(resolve), m_answers(std::make_shared<Answers>(m_paths, resolve)),
      m_remaining(m_paths.size()) {
    m_task->onCancellation([answers = m_answers] { return answers->cancelled(); });
    m_services->whenMountsReady(this, [this](auto) { submit(); });
}

void Query::submit() {
    if (m_task->cancelled()) {
        deleteLater();
        return;
    }
    m_task->progress(0, m_paths.size());
    if (m_paths.isEmpty()) {
        m_task->finish(factsResult({}));
        deleteLater();
        return;
    }
    const auto mounts = m_services->mounts->snapshot();
    for (qsizetype index = 0; index < m_paths.size(); ++index) {
        const auto path = m_paths[index];
        const auto route = readRoute(*mounts, path);
        m_services->reads->submit(
            route.key, route.local, this,
            [task = m_task, path, resolve = m_resolve, mounts](const auto &progress) {
                return run(task, path, resolve, *mounts, progress);
            },
            [this, index](auto result) { receive(index, std::move(result)); });
    }
}

ReadPool::Result Query::run(const std::shared_ptr<Task> &task, const Location &path, bool resolve,
                            const MountTable::Entries &mounts, const ReadPool::Progress &progress) {
    if (!task->begin())
        return {};
    const auto value = resolve ? resolvePath(path, progress) : statItem(path, mounts, progress);
    progress();
    return {value, {}};
}

void Query::receive(qsizetype index, ReadPool::Result result) {
    auto value = result.value.toMap();
    if (!result.error.isEmpty()) {
        const auto path = m_paths[index];
        value = m_resolve ? operationResult("failed", result.error, path,
                                            {{"real", QVariant::fromValue(Location())},
                                             {"exists", false},
                                             {"parentExists", false},
                                             {"nearestExisting", QVariant::fromValue(Location())}})
                          : itemFailure(path, result.error);
    }
    m_answers->set(index, std::move(value));
    --m_remaining;
    m_task->progress(m_paths.size() - m_remaining, m_paths.size());
    if (!m_remaining) {
        m_task->finish(m_answers->result());
        deleteLater();
    }
}

} // namespace Fio
