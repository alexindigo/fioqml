// SPDX-License-Identifier: LGPL-3.0-or-later
#include "listingdiff.h"
#include <QHash>
#include <QSet>
#include <algorithm>

namespace Fio {
namespace {

struct RetainedRow {
    qsizetype oldRow;
    qsizetype newRow;
};

QSet<QByteArray> longestOrderedRun(const QList<RetainedRow> &rows, const QList<Entry> &newEntries,
                                   quint64 &steps) {
    QList<qsizetype> tails;
    QList<qsizetype> previous(rows.size(), -1);
    for (qsizetype i = 0; i < rows.size(); ++i) {
        ++steps;
        qsizetype low = 0, high = tails.size();
        while (low < high) {
            ++steps;
            const auto middle = low + (high - low) / 2;
            if (rows[tails[middle]].oldRow < rows[i].oldRow)
                low = middle + 1;
            else
                high = middle;
        }
        if (low)
            previous[i] = tails[low - 1];
        if (low == tails.size())
            tails.append(i);
        else
            tails[low] = i;
    }
    QSet<QByteArray> kept;
    for (auto i = tails.isEmpty() ? -1 : tails.last(); i >= 0; i = previous[i]) {
        ++steps;
        kept.insert(newEntries[rows[i].newRow].data()->name);
    }
    return kept;
}

QList<RowRange> removedRanges(const QList<Entry> &oldEntries, const QSet<QByteArray> &wanted,
                              quint64 &steps) {
    QList<RowRange> result;
    for (qsizetype i = 0; i < oldEntries.size(); ++i) {
        ++steps;
        if (!wanted.contains(oldEntries[i].data()->name)) {
            if (!result.isEmpty() && result.last().last == i - 1)
                result.last().last = i;
            else
                result.append({i, i});
        }
    }
    std::reverse(result.begin(), result.end());
    return result;
}

void appendInsertion(ListingDiff &result, qsizetype row, const Entry &entry) {
    if (!result.insertions.isEmpty() &&
        result.insertions.last().row + result.insertions.last().entries.size() == row)
        result.insertions.last().entries.append(entry);
    else
        result.insertions.append({row, {entry}});
}

QList<ListingMove> movedRows(const QList<RetainedRow> &rows, const QList<Entry> &newEntries,
                             const QSet<QByteArray> &kept, quint64 &steps) {
    QList<ListingMove> result;
    QByteArray before;
    for (auto i = rows.size(); i > 0; --i) {
        ++steps;
        const auto &name = newEntries[rows[i - 1].newRow].data()->name;
        if (!kept.contains(name))
            result.append({name, before});
        before = name;
    }
    return result;
}

} // namespace

ListingDiff diff(const QList<Entry> &oldEntries, const QList<Entry> &newEntries) {
    ListingDiff result;
    QHash<QByteArray, qsizetype> oldRows;
    oldRows.reserve(oldEntries.size());
    for (qsizetype i = 0; i < oldEntries.size(); ++i) {
        ++result.steps;
        oldRows.insert(oldEntries[i].data()->name, i);
    }
    QSet<QByteArray> wanted;
    wanted.reserve(newEntries.size());
    QList<RetainedRow> retained;
    retained.reserve(std::min(oldEntries.size(), newEntries.size()));
    for (qsizetype i = 0; i < newEntries.size(); ++i) {
        ++result.steps;
        const auto &entry = newEntries[i];
        wanted.insert(entry.data()->name);
        const auto old = oldRows.constFind(entry.data()->name);
        if (old == oldRows.cend()) {
            appendInsertion(result, i, entry);
        } else {
            retained.append({*old, i});
            if (oldEntries[*old] != entry)
                result.updates.append({i, entry});
        }
    }
    result.removals = removedRanges(oldEntries, wanted, result.steps);
    const auto kept = longestOrderedRun(retained, newEntries, result.steps);
    result.moves = movedRows(retained, newEntries, kept, result.steps);
    return result;
}

} // namespace Fio
