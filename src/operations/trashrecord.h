// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "trashfolders.h"
#include "core/reconcile.h"

namespace Fio {

struct TrashRecord {
    Place place;
    Descriptor pin;
    std::optional<EntryFacts> own;
    bool ready = false;
    bool unsuitable = false;
    int error = 0;
};
QByteArray trashName(const QByteArray &name, quint64 number);
TrashRecord writeTrashRecord(const TrashFolders &folders, const QByteArray &name,
                             const QByteArray &contents, const ChangePool::Progress &progress = {});
int trashRecordError(const TrashRecord &record);
// The attempt finalizer alone decides whether removal is allowed.
// Zero means the name is known absent; otherwise return the cleanup error.
int removeTrashRecord(const TrashRecord &record);

} // namespace Fio
