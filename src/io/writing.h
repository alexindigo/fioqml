// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "changepool.h"
#include "core/location.h"
#include "core/revision.h"
#include <optional>

namespace Fio {

struct WriteRequest {
    Location path;
    QByteArray data;
    std::optional<Revision> revision;
    Location lock;
    mode_t mode = 0600;
    bool valid = false;
};
WriteRequest writeRequest(const QVariant &path, const QVariant &data, const QVariantMap &options);
QVariantMap writeAtomic(const WriteRequest &request, const std::shared_ptr<Task> &task,
                        const ChangePool::Progress &progress = {},
                        QList<FolderChange> *touched = nullptr);
QVariantMap makePath(const Location &path, const std::shared_ptr<Task> &task,
                     const ChangePool::Progress &progress = {},
                     QList<FolderChange> *touched = nullptr);

} // namespace Fio
