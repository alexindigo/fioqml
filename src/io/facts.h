// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/mounttable.h"
#include "readpool.h"
#include <QVariantMap>

namespace Fio {

QVariantMap statItem(const Location &path, const MountTable::Entries &mounts,
                     const ReadPool::Progress &progress = {});
QVariantMap resolvePath(const Location &path, const ReadPool::Progress &progress = {});

} // namespace Fio
