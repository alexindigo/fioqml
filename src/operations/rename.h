// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "renamenoreplace.h"
#include "io/changepool.h"

namespace Fio {

using RenameHoldRequest = std::function<void(QList<FolderChange> &, const std::shared_ptr<Task> &)>;
QVariantMap renameItemResult(const RenameResult &result, const Location &oldPath,
                             const Location &newPath, const Location &temporary = {});
Entry renamedEntry(const Entry &oldEntry, const Location &newPath, int item);
ChangeResult renameEntry(const Entry &entry, const Location &newPath,
                         const std::shared_ptr<Task> &task,
                         const ChangePool::Progress &progress = {},
                         const RenameHoldRequest &hold = {});

} // namespace Fio
