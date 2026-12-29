// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/reconcile.h"

namespace Fio {

struct RenameResult {
    Reconciled places = Reconciled::Unknown;
    int error = 0;
    bool attempted = false;
};
// item pins the inode. The fallback links this descriptor, never a re-opened name, and
// then holds the item by its new name: NFS can't remove a name that is held open.
RenameResult renameNoReplace(Descriptor &item, const Place &oldPlace, const Place &newPlace);

} // namespace Fio
