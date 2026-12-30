// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "entry.h"
#include <QSet>

namespace Fio {

struct RenameHold;
struct FolderChange {
    EntryFacts folder;
    QSet<QByteArray> names;
    QList<QPair<Entry, Entry>> renames;
    std::shared_ptr<RenameHold> hold = {};
    bool whole = false;
};

struct ChangeResult {
    QVariantMap result;
    QList<FolderChange> touched;
    ChangeResult(QVariantMap value = {}) : result(std::move(value)) {}
};

// Worker-only. Record the opened folder before a call that can change its names.
bool recordChange(QList<FolderChange> *changes, int folder, const QByteArray &name);
void recordWholeFolderChange(QList<FolderChange> &changes, const std::optional<EntryFacts> &folder,
                             bool attempted = true);

} // namespace Fio
