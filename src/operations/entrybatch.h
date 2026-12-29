// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/entry.h"

namespace Fio {

QList<Entry> entryBatch(const QVariant &value);
bool validEntryBatch(const QList<Entry> &entries);
QList<Location> batchLocations(const QList<Entry> &entries);
QList<QByteArray> batchFolders(const QList<Entry> &entries);
QVariantMap batchResult(const QVariantList &items, bool cancelled = false);
QVariantMap changedItemResult(const Location &path, const QString &status, const QByteArray &code,
                              const QList<Location> &places);

} // namespace Fio
