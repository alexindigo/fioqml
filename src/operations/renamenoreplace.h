// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/reconcile.h"

namespace Fio {

struct RenameResult {
    Reconciled places = Reconciled::Unknown;
    int error = 0;
    bool attempted = false;
    // Extra names left by reservations or case-only recovery, not necessarily I.
    QList<Location> extraPlaces = {};
    // Only a link attempt not answered EEXIST may have made a second name.
    bool linked = false;
};
// item pins the inode. The fallback links this descriptor, never a re-opened name, and
// then holds the item by its new name: NFS can't remove a name that is held open.
// Writers/trash use cases 1-4; only an entry rename opts into case-only recovery.
RenameResult renameNoReplace(Descriptor &item, const Place &oldPlace, const Place &newPlace,
                             bool allowCaseChange = false);

} // namespace Fio
