// SPDX-License-Identifier: LGPL-3.0-or-later
#include "operationresult.h"
#include "entry.h"
#include <QJSValue>
#include <cerrno>

namespace Fio {

QVariantMap operationResult(const QString &status, const QByteArray &code, const Location &location,
                            QVariantMap fields) {
    fields.insert("status", status);
    fields.insert("code", QString::fromLatin1(code));
    fields.insert("location", QVariant::fromValue(location));
    return fields;
}
QVariantMap itemFailure(const Location &location, const QByteArray &code) {
    return {{"location", QVariant::fromValue(location)},
            {"exists", false},
            {"entry", QVariant::fromValue(Entry())},
            {"isLink", false},
            {"isBroken", false},
            {"kind", QString()},
            {"targetKind", QString()},
            {"size", QVariant()},
            {"modified", QDateTime()},
            {"readable", false},
            {"writable", false},
            {"searchable", false},
            {"isNetwork", false},
            {"code", QString::fromLatin1(code)}};
}
QVariantMap unstartedItemResult(const Location &path, const QByteArray &code) {
    const QVariantList failures =
        code.isEmpty() ? QVariantList{}
                       : QVariantList{QVariantMap{{"location", QVariant::fromValue(path)},
                                                  {"code", QString::fromLatin1(code)}}};
    return {{"location", QVariant::fromValue(path)},
            {"status", "untouched"},
            {"code", QString::fromLatin1(code)},
            {"places", QVariantList{QVariant::fromValue(path)}},
            {"removed", 0},
            {"failed", failures.size()},
            {"failures", failures}};
}
QVariantMap unstartedItemsResult(const QList<Location> &paths, const QString &status,
                                 const QByteArray &code) {
    QVariantList items;
    for (const auto &path : paths)
        items.append(unstartedItemResult(path, code));
    return operationResult(status, code, paths.isEmpty() ? Location() : paths.first(),
                           {{"items", items}});
}
QVariantMap factsResult(const QVariantList &items) {
    qsizetype failed = 0;
    QByteArray code;
    Location location;
    for (const auto &item : items) {
        const auto map = item.toMap();
        const auto error = map.value("code").toString().toLatin1();
        if (error.isEmpty())
            continue;
        if (!failed) {
            code = error;
            location = map.value("location").value<Location>();
        }
        ++failed;
    }
    return operationResult(!failed                  ? "done"
                           : failed == items.size() ? "failed"
                                                    : "partial",
                           code, location, {{"items", items}});
}
QByteArray fileErrorCode(int error) {
    switch (error) {
    case EEXIST:
        return "exists";
    case ENOTEMPTY:
        return "not-empty";
    case EROFS:
        return "read-only";
    case ENOSPC:
    case EDQUOT:
        return "no-space";
    case EXDEV:
    case EBUSY:
        return "mounted";
    case ENOSYS:
    case EOPNOTSUPP:
        return "unsupported";
    default:
        return pathErrorCode(error);
    }
}
QByteArray pathErrorCode(int error) {
    switch (error) {
    case ENOENT:
        return "missing";
    case EACCES:
    case EPERM:
        return "permission";
    case ENOTDIR:
        return "not-a-folder";
    case ELOOP:
        return "link-loop";
    case ENAMETOOLONG:
        return "name-too-long";
    case ETIMEDOUT:
        return "not-responding";
    case EINVAL:
        return "invalid";
    default:
        return "unavailable";
    }
}
QVariant unbox(const QVariant &value) {
    return value.metaType() == QMetaType::fromType<QJSValue>() ? value.value<QJSValue>().toVariant()
                                                               : value;
}
Location itemLocation(const QVariant &value) {
    if (value.metaType() == QMetaType::fromType<QJSValue>())
        return itemLocation(value.value<QJSValue>().toVariant());
    if (value.metaType() == QMetaType::fromType<Entry>())
        return value.value<Entry>().location();
    return Location::fromVariant(value);
}
QVariantList itemList(const QVariant &value) {
    if (value.metaType() == QMetaType::fromType<QJSValue>())
        return itemList(value.value<QJSValue>().toVariant());
    return value.metaType() == QMetaType::fromType<QVariantList>() ? value.toList()
                                                                   : QVariantList{value};
}

} // namespace Fio
