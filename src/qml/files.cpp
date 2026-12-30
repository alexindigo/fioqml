// SPDX-License-Identifier: LGPL-3.0-or-later
#include "files.h"
#include "core/typerules.h"
#include "core/operationresult.h"
#include "directory/directoryservices.h"
#include "io/query.h"
#include "io/reading.h"
#include "io/writing.h"
#include "operations/makefolder.h"
#include "operations/rename.h"
#include "operations/trash.h"
#include "operations/remove.h"
#include <QQmlEngine>

namespace Fio {

Files::Files(QObject *parent) : Files(DirectoryServices::instance(), parent) {}

Files::Files(DirectoryServices *services, QObject *parent) : QObject(parent), m_services(services) {
    m_services->projections->warmMimeDatabase();
    connect(m_services->changes, &ChangePool::runningChanged, this, &Files::runningChanged);
}

Revision Files::absent() const { return Revision::absent(); }
int Files::running() const { return m_services->changes->running(); }

Location Files::location(const QVariant &value) const { return Location::fromVariant(value); }

QStringList Files::suffixes(const QVariantList &typeFilter) const {
    return TypeRules::fromVariantList(typeFilter).suffixes();
}

bool Files::matches(const QString &name, const QVariantList &typeFilter) const {
    return TypeRules::fromVariantList(typeFilter).matches(name);
}

FileOperation *Files::stat(const QVariant &items, QObject *owner) {
    QList<Location> paths;
    for (const auto &item : itemList(items))
        paths.append(itemLocation(item));
    return query(std::move(paths), false, owner);
}

FileOperation *Files::resolve(const QVariant &path, QObject *owner) {
    return query({itemLocation(path)}, true, owner);
}

FileOperation *Files::query(QList<Location> paths, bool resolve, QObject *owner) {
    auto task = std::make_shared<Task>();
    auto operation = view(task, owner);
    new Query(m_services, task, std::move(paths), resolve);
    return operation;
}

FileOperation *Files::read(const QVariant &item, const QVariant &offset, const QVariant &maxBytes,
                           QObject *owner) {
    return contents(readRequest(item, offset, maxBytes, false), owner);
}

FileOperation *Files::readText(const QVariant &item, const QVariant &maxBytes, QObject *owner) {
    return contents(readRequest(item, 0, maxBytes, true), owner);
}

FileOperation *Files::contents(ReadRequest request, QObject *owner) {
    auto task = std::make_shared<Task>();
    auto operation = view(task, owner);
    new Contents(m_services, task, std::move(request));
    return operation;
}

FileOperation *Files::writeAtomic(const QVariant &path, const QVariant &data,
                                  const QVariantMap &options, QObject *owner) {
    const auto request = writeRequest(path, data, options);
    const auto task = std::make_shared<Task>(Task::Kind::Change);
    return change(
        request.path,
        [request, task](const auto &progress) {
            ChangeResult change;
            change.result = Fio::writeAtomic(request, task, progress, &change.touched);
            return change;
        },
        task, owner);
}

FileOperation *Files::makePath(const QVariant &path, QObject *owner) {
    const auto location = itemLocation(path);
    const auto task = std::make_shared<Task>(Task::Kind::Change);
    return change(
        location,
        [location, task](const auto &progress) {
            ChangeResult change;
            change.result = Fio::makePath(location, task, progress, &change.touched);
            return change;
        },
        task, owner);
}

FileOperation *Files::makeFolder(const QVariant &parent, const QString &name, QObject *owner) {
    const auto path = itemLocation(parent).child(name);
    const auto task = std::make_shared<Task>(Task::Kind::Change);
    task->onNotStarted([path](const auto &status, const auto &code) {
        return unstartedItemsResult({path}, status, code);
    });
    const auto mounts = m_services->mounts;
    return change(
        path,
        [path, task, mounts](const auto &progress) {
            mounts->waitUntilLoaded();
            return Fio::makeFolder(path, *mounts->snapshot(), task, progress);
        },
        task, owner);
}

FileOperation *Files::change(const Location &path, ChangePool::Work work,
                             const std::shared_ptr<Task> &task, QObject *owner) {
    auto operation = view(task, owner);
    task->progress(0, 1);
    m_services->changes->submit(path.parent().bytes(), task, std::move(work), path);
    return operation;
}

FileOperation *Files::rename(const Entry &entry, const QString &newName, QObject *owner) {
    const auto path = entry.location();
    const auto next = path.parent().child(newName);
    const auto task = std::make_shared<Task>(Task::Kind::Change);
    task->onNotStarted([path](const auto &status, const auto &code) {
        return unstartedItemsResult({path}, status, code);
    });
    const auto hold = m_services->models->holdRequest();
    return change(
        path,
        [entry, next, task, hold](const auto &progress) {
            return renameEntry(entry, next, task, progress, hold);
        },
        task, owner);
}

FileOperation *Files::trash(const QVariant &value, QObject *owner) {
    const auto entries = entryBatch(value);
    const auto paths = batchLocations(entries);
    const auto task = std::make_shared<Task>(Task::Kind::Change);
    task->onNotStarted([paths](const auto &status, const auto &code) {
        return unstartedItemsResult(paths, status, code);
    });
    auto operation = view(task, owner);
    task->progress(0, entries.size());
    m_services->changes->submitFolders(
        batchFolders(entries), task,
        [entries, task](const auto &progress) { return trashEntries(entries, task, progress); },
        paths.isEmpty() ? Location() : paths.first());
    return operation;
}

FileOperation *Files::remove(const QVariant &value, const QVariantMap &options, QObject *owner) {
    const auto checked = removeOptions(options);
    const auto entries = entryBatch(value);
    const auto paths = batchLocations(entries);
    const auto task = std::make_shared<Task>(Task::Kind::Change);
    task->onNotStarted([paths](const auto &status, const auto &code) {
        return unstartedItemsResult(paths, status, code);
    });
    auto operation = view(task, owner);
    m_services->changes->submitFolders(
        batchFolders(entries), task,
        [entries, task, checked](const auto &progress) {
            return removeEntries(entries, task, progress, checked);
        },
        paths.isEmpty() ? Location() : paths.first());
    return operation;
}

FileOperation *Files::view(const std::shared_ptr<Task> &task, QObject *owner) {
    auto view = new FileOperation(task);
    if (auto engine = qmlEngine(this)) {
        QJSEngine::setObjectOwnership(view, QJSEngine::JavaScriptOwnership);
        m_roots.insert(view, engine->newQObject(view));
    }
    view->afterFinished([guard = QPointer<Files>(this)](auto operation, const auto &result) {
        if (guard)
            guard->completed(operation, result);
    });
    connect(view, &QObject::destroyed, this, [this, view] { m_roots.remove(view); });
    if (owner && task->kind() == Task::Kind::Read)
        connect(owner, &QObject::destroyed, view, [guard = QPointer<Files>(this), view] {
            view->abandon();
            if (guard)
                guard->ownerGone(view);
        });
    return view;
}

void Files::completed(FileOperation *view, const QVariantMap &result) {
    const QPointer<Files> guard(this);
    emit finished(view, result);
    if (guard)
        m_roots.remove(view);
}

void Files::ownerGone(FileOperation *view) { m_roots.remove(view); }

} // namespace Fio
