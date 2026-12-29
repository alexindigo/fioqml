// SPDX-License-Identifier: LGPL-3.0-or-later
#include "change.h"
#include "reconcile.h"

namespace Fio {

bool recordChange(QList<FolderChange> *changes, int folder, const QByteArray &name) {
    if (!changes)
        return true;
    const auto facts = openedIdentity(folder);
    if (!facts)
        return false;
    for (auto &change : *changes)
        if (sameFile(change.folder, *facts)) {
            change.names.insert(name);
            return true;
        }
    changes->append({*facts, {name}, {}, {}});
    return true;
}

} // namespace Fio
