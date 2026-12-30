// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/location.h"
#include "core/revision.h"
#include "io/fileoperation.h"
#include "io/changepool.h"
#include <QHash>
#include <QJSValue>
#include <QObject>
#include <QPointer>
#include <QtQml/qqmlregistration.h>

namespace Fio {

class DirectoryServices;
struct ReadRequest;

class Files : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(Fio::Revision absent READ absent CONSTANT)
    Q_PROPERTY(int running READ running NOTIFY runningChanged)
public:
    explicit Files(QObject *parent = nullptr);
    Files(DirectoryServices *services, QObject *parent);
    Revision absent() const;
    int running() const;
    Q_INVOKABLE Fio::Location location(const QVariant &value) const;
    Q_INVOKABLE QStringList suffixes(const QVariantList &typeFilter) const;
    Q_INVOKABLE bool matches(const QString &name, const QVariantList &typeFilter) const;
    Q_INVOKABLE Fio::FileOperation *stat(const QVariant &items, QObject *owner = nullptr);
    Q_INVOKABLE Fio::FileOperation *resolve(const QVariant &path, QObject *owner = nullptr);
    Q_INVOKABLE Fio::FileOperation *read(const QVariant &item, const QVariant &offset,
                                         const QVariant &maxBytes, QObject *owner = nullptr);
    Q_INVOKABLE Fio::FileOperation *readText(const QVariant &item, const QVariant &maxBytes,
                                             QObject *owner = nullptr);
    Q_INVOKABLE Fio::FileOperation *writeAtomic(const QVariant &path, const QVariant &data,
                                                const QVariantMap &options = {},
                                                QObject *owner = nullptr);
    Q_INVOKABLE Fio::FileOperation *makePath(const QVariant &path, QObject *owner = nullptr);
    Q_INVOKABLE Fio::FileOperation *makeFolder(const QVariant &parent, const QString &name,
                                               QObject *owner = nullptr);
    Q_INVOKABLE Fio::FileOperation *rename(const Fio::Entry &entry, const QString &newName,
                                           QObject *owner = nullptr);
    Q_INVOKABLE Fio::FileOperation *trash(const QVariant &entries, QObject *owner = nullptr);
    Q_INVOKABLE Fio::FileOperation *remove(const QVariant &entries, const QVariantMap &options = {},
                                           QObject *owner = nullptr);
signals:
    void runningChanged();
    void finished(Fio::FileOperation *operation, const QVariantMap &result);

private:
    FileOperation *query(QList<Location> paths, bool resolve, QObject *owner);
    FileOperation *contents(ReadRequest request, QObject *owner);
    FileOperation *change(const Location &path, ChangePool::Work work,
                          const std::shared_ptr<Task> &task, QObject *owner);
    FileOperation *view(const std::shared_ptr<Task> &task, QObject *owner);
    void completed(FileOperation *view, const QVariantMap &result);
    void ownerGone(FileOperation *view);
    DirectoryServices *m_services;
    QHash<FileOperation *, QJSValue> m_roots;
};

} // namespace Fio
