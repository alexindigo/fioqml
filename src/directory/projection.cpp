// SPDX-License-Identifier: LGPL-3.0-or-later
#include "projection.h"
#include "core/nameorder.h"
#include <algorithm>
#include <vector>

namespace Fio {
namespace {

struct ProjectedRow {
    Entry entry;
    NameOrder::Key name;
    QString extension;
    std::optional<quint64> size;
    std::optional<FileTime> modified;
};

QString extension(const QString &name) {
    const auto dot = name.lastIndexOf('.');
    return dot > 0 ? name.mid(dot + 1).toCaseFolded() : QString();
}

const EntryFacts *knownFacts(const Entry &entry) {
    if (entry.data()->pending)
        return nullptr;
    const auto &facts = entry.isLink() ? entry.data()->target : entry.data()->own;
    return facts ? &*facts : nullptr;
}

ProjectedRow projectedRow(const Entry &entry, const NameOrder &order) {
    const auto facts = knownFacts(entry);
    return {entry, order.key(entry.data()->name), extension(entry.name()),
            facts ? facts->size : std::nullopt, facts ? facts->modified : std::nullopt};
}

bool included(const Entry &entry, const ProjectionSettings &settings, const QStringList &queries,
              const QString &prefix) {
    const auto name = entry.name();
    const auto folded = name.toCaseFolded();
    if (!folded.startsWith(prefix))
        return false;
    for (const auto &query : queries)
        if (!folded.contains(query))
            return false;
    return entry.isFolder() || (!settings.foldersOnly && settings.typeRules.matches(name));
}

int compareTime(const FileTime &left, const FileTime &right) {
    if (left.seconds != right.seconds)
        return left.seconds < right.seconds ? -1 : 1;
    return left.nanoseconds < right.nanoseconds ? -1 : left.nanoseconds > right.nanoseconds ? 1 : 0;
}

template <typename T, typename Compare>
int compareOptional(const std::optional<T> &left, const std::optional<T> &right, Compare compare) {
    if (left && right)
        return compare(*left, *right);
    return left ? 1 : right ? -1 : 0;
}

int compareSize(quint64 left, quint64 right) { return left < right ? -1 : left > right ? 1 : 0; }

int compareRows(const ProjectedRow &left, const ProjectedRow &right,
                const ProjectionSettings &settings) {
    if (left.entry.isFolder() != right.entry.isFolder())
        return left.entry.isFolder() ? -1 : 1;
    int order = 0;
    switch (settings.sortKey) {
    case ProjectionSettings::Name:
        break;
    case ProjectionSettings::Size:
        order = compareOptional(left.size, right.size, compareSize);
        break;
    case ProjectionSettings::Type:
        order = left.extension.compare(right.extension);
        break;
    case ProjectionSettings::Modified:
        order = compareOptional(left.modified, right.modified, compareTime);
        break;
    }
    if (!order)
        order = NameOrder::compare(left.name, right.name);
    // Normalize before reversing; a comparison may return any negative integer.
    const int sign = order < 0 ? -1 : order > 0 ? 1 : 0;
    return settings.descending ? -sign : sign;
}

} // namespace

Projection project(const QList<Entry> &entries, const ProjectionSettings &settings) {
    Projection result;
    QStringList queries;
    for (const auto &query : settings.queries)
        queries.append(query.toCaseFolded());
    const auto prefix = settings.prefix.toCaseFolded();
    const NameOrder order(settings.locale);
    std::vector<ProjectedRow> rows;
    rows.reserve(size_t(entries.size()));
    for (const auto &entry : entries) {
        const bool hidden = entry.data()->name.startsWith('.');
        if ((hidden && !settings.showHidden) || !included(entry, settings, queries, prefix)) {
            if (hidden)
                ++result.hiddenCount;
            else
                ++result.excludedCount;
        } else {
            rows.push_back(projectedRow(entry, order));
        }
    }
    std::sort(rows.begin(), rows.end(), [&](const auto &left, const auto &right) {
        return compareRows(left, right, settings) < 0;
    });
    result.entries.reserve(qsizetype(rows.size()));
    for (const auto &row : rows)
        result.entries.append(row.entry);
    return result;
}

} // namespace Fio
