// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "entrybatch.h"
#include "renamenoreplace.h"
#include "io/changepool.h"

namespace Fio {

struct TrashMapping {
    QVariantMap item;
    bool nextName = false;
};
TrashMapping trashItemResult(const RenameResult &move, const Location &old, const Location &trash,
                             const Location &record, bool recordReady, bool recordRemoved,
                             bool foreign = false, const QByteArray &code = {});
ChangeResult trashEntries(const QList<Entry> &entries, const std::shared_ptr<Task> &task,
                          const ChangePool::Progress &progress = {});

} // namespace Fio
