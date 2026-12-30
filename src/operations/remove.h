// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "entrybatch.h"
#include "io/changepool.h"
#include <QHash>
#include <sys/stat.h>

namespace Fio {

enum class RemovePresence { Present, Gone, Foreign, Unknown, Missing };
struct RemoveEntryState {
    Location path;
    RemovePresence presence = RemovePresence::Present;
    qint64 removed = 0;
    qint64 failed = 0;
    QVariantList failures;
    QByteArray code;
};

struct RemoveOptions {
    // Any mount on or inside a confirmed folder keeps the whole batch.
    bool refuseMounts = false;
};
// Nothing for a value of the wrong type.
std::optional<RemoveOptions> removeOptions(const QVariantMap &options);

// One result builder for every way out, including preflight and cancellation.
QVariantMap finishRemoveEntry(const RemoveEntryState &state);
bool onlyRemovedLink(const struct statx &before, const struct statx &after,
                     const EntryFacts &expected);
using RemoveLinkIndex = QHash<std::pair<quint64, quint64>, QList<qsizetype>>;
RemoveLinkIndex indexRemoveLinks(const QList<EntryFacts> &expected);
Location removeLocation(const Location &root, const QList<QByteArray> &names,
                        const QByteArray &child = {});
ChangeResult removeEntries(const QList<Entry> &entries, const std::shared_ptr<Task> &task,
                           const ChangePool::Progress &progress = {},
                           const std::optional<RemoveOptions> &options = RemoveOptions{});

} // namespace Fio
