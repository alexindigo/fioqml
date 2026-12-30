// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "io/changepool.h"
#include "core/mounttable.h"

namespace Fio {

ChangeResult makeFolder(const Location &path, const MountTable::Entries &mounts,
                        const std::shared_ptr<Task> &task,
                        const ChangePool::Progress &progress = {});

} // namespace Fio
