// SPDX-License-Identifier: LGPL-3.0-or-later
#include "entrybatch.h"
#include "core/operationresult.h"
#include "core/place.h"
#include <QJSValue>
#include <QSet>

namespace Fio {

QList<Entry> entryBatch(const QVariant &value) {
    QList<Entry> entries;
    for (auto item : itemList(value)) {
        if (item.metaType() == QMetaType::fromType<QJSValue>())
            item = item.value<QJSValue>().toVariant();
        entries.append(item.metaType() == QMetaType::fromType<Entry>() ? item.value<Entry>()
                                                                       : Entry());
    }
    return entries;
}
bool validEntryBatch(const QList<Entry> &entries) {
    if (entries.isEmpty())
        return false;
    QSet<Location> paths;
    for (const auto &entry : entries) {
        const auto path = entry.location();
        if (!entry.data() || !entry.data()->own || !path.valid() || !namesItself(path) ||
            paths.contains(path))
            return false;
        paths.insert(path);
    }
    for (const auto &entry : entries)
        for (auto parent = entry.location().parent(); !parent.isRoot(); parent = parent.parent())
            if (paths.contains(parent))
                return false;
    return true;
}
QList<Location> batchLocations(const QList<Entry> &entries) {
    QList<Location> paths;
    for (const auto &entry : entries)
        paths.append(entry.location());
    return paths;
}
QList<QByteArray> batchFolders(const QList<Entry> &entries) {
    QList<QByteArray> folders;
    for (const auto &entry : entries) {
        const auto folder = entry.location().parent().bytes();
        if (!folders.contains(folder))
            folders.append(folder);
    }
    return folders;
}
QVariantMap changedItemResult(const Location &path, const QString &status, const QByteArray &code,
                              const QList<Location> &places) {
    QVariantList values;
    for (const auto &place : places)
        values.append(QVariant::fromValue(place));
    const QVariantList failures =
        code.isEmpty() ? QVariantList{}
                       : QVariantList{QVariantMap{{"location", QVariant::fromValue(path)},
                                                  {"code", QString::fromLatin1(code)}}};
    return {{"location", QVariant::fromValue(path)},
            {"status", status},
            {"code", QString::fromLatin1(code)},
            {"places", values},
            {"removed", 0},
            {"failed", failures.size()},
            {"failures", failures}};
}
QVariantMap batchResult(const QVariantList &items, bool cancelled) {
    qsizetype done = 0, untouched = 0;
    QByteArray code;
    Location location;
    for (const auto &value : items) {
        const auto item = value.toMap();
        const auto status = item.value("status").toString();
        done += status == "done";
        untouched += status == "untouched" || status == "unknown";
        if (code.isEmpty() && !item.value("code").toString().isEmpty()) {
            code = item.value("code").toString().toLatin1();
            location = item.value("location").value<Location>();
        }
    }
    return operationResult(cancelled                   ? "cancelled"
                           : done == items.size()      ? "done"
                           : untouched == items.size() ? "failed"
                                                       : "partial",
                           code, location, {{"items", items}});
}

} // namespace Fio
