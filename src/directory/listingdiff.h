// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/entry.h"

namespace Fio {

struct RowRange {
    qsizetype first = 0;
    qsizetype last = 0;
    friend bool operator==(const RowRange &, const RowRange &) = default;
};

struct ListingMove {
    QByteArray name;
    QByteArray before; // Empty means the end of the retained rows.
    friend bool operator==(const ListingMove &, const ListingMove &) = default;
};

struct ListingInsert {
    qsizetype row = 0;
    QList<Entry> entries;
};

struct ListingUpdate {
    qsizetype row = 0;
    Entry entry;
};

struct ListingDiff {
    QList<RowRange> removals;
    QList<ListingMove> moves;
    QList<ListingInsert> insertions;
    QList<ListingUpdate> updates;
    quint64 steps = 0; // Loop steps and LIS comparisons, for complexity tests.
};

// Lists are from the same folder, with unique, nonempty byte names.
// Apply removals in given (descending old-row) order, then keyed moves in given
// order, then insertions (ascending final rows), then updates (final rows).
// Each move relocates a retained name immediately before its retained anchor.
// This keeps calculation O(n log n), without simulating vector erases/moves.
ListingDiff diff(const QList<Entry> &oldEntries, const QList<Entry> &newEntries);

} // namespace Fio
