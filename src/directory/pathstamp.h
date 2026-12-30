// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/entry.h"
#include "core/mounttable.h"
#include "folderwatch.h"
#include "io/readpool.h"

namespace Fio {

struct PathStamp {
    std::optional<EntryFacts> facts;
    bool local = false;
    QByteArray error = {}; // Set when the path could not be read; it may still exist.
};

PathStamp readPathStamp(const Location &path, const MountTable::Entries &mounts, WatchHub &hub,
                        const std::shared_ptr<FolderWatch> &watches,
                        const ReadPool::Progress &progress);

} // namespace Fio

Q_DECLARE_METATYPE(Fio::PathStamp)
