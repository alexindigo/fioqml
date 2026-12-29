// SPDX-License-Identifier: LGPL-3.0-or-later
#include "files.h"
#include "core/typerules.h"
#include "core/operationresult.h"
#include "directory/directoryservices.h"
#include "io/query.h"
#include "io/reading.h"
#include <QQmlEngine>

namespace Fio {

Files::Files(QObject *parent) : Files(DirectoryServices::instance(), parent) {}

Files::Files(DirectoryServices *services, QObject *parent) : QObject(parent), m_services(services) {
    m_services->projections->warmMimeDatabase();
}

Revision Files::absent() const { return Revision::absent(); }
int Files::running() const { return 0; }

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
    if (owner)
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
