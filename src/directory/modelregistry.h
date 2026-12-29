// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/change.h"
#include <QObject>
#include <functional>
#include <memory>

namespace Fio {

class DirectoryModel;

class ModelRegistry : public QObject {
public:
    explicit ModelRegistry(QObject *parent = nullptr);
    ~ModelRegistry() override;
    void add(DirectoryModel *model);
    void remove(DirectoryModel *model);
    void recheck(const QList<FolderChange> &changes, std::function<void()> done);

private:
    struct Pending;
    QSet<DirectoryModel *> m_models;
    QList<std::weak_ptr<Pending>> m_pending;
};

} // namespace Fio
