// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/mounttable.h"
#include "core/place.h"
#include "io/changepool.h"

namespace Fio {

struct TrashFolders {
    Descriptor root{-1};
    Descriptor files{-1};
    Descriptor info{-1};
    Location location;
    Location top; // Invalid for home trash.
    bool otherWritable = false;
    bool valid() const;
};
std::optional<MountTable::Entries> trashMounts(const ChangePool::Progress &progress = {});
std::optional<quint64> descriptorMount(int fd);
bool pathInside(const Location &path, const Location &folder);
bool hasMountInside(const MountTable::Entries &mounts, const Location &path);
std::optional<Mount> mountById(const MountTable::Entries &mounts, quint64 id);
Location homeTrashLocation();
// Links resolved as far as the path exists, so a missing trash still compares.
Location realHomeTrash(const Location &home);
TrashFolders openHomeTrash(const Location &home, const ChangePool::Progress &progress = {});
TrashFolders openMountTrash(const Location &top);
bool insideTrash(const Location &path, const Location &home, const Location &top);
struct TrashAncestry {
    bool inside = false;
    int error = 0;
};
TrashAncestry trashAncestry(int folder, const Location &home, const Location &top);

} // namespace Fio
