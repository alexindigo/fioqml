// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "location.h"
#include <QVariantMap>

namespace Fio {

QVariantMap operationResult(const QString &status, const QByteArray &code = {},
                            const Location &location = {}, QVariantMap fields = {});
QVariantMap itemFailure(const Location &location, const QByteArray &code);
QVariantMap factsResult(const QVariantList &items);
QVariantMap unstartedItemResult(const Location &path, const QByteArray &code = {});
QVariantMap unstartedItemsResult(const QList<Location> &paths, const QString &status,
                                 const QByteArray &code);
QByteArray fileErrorCode(int error);
QByteArray pathErrorCode(int error);
// QML can pass a value still wrapped for JavaScript.
QVariant unbox(const QVariant &value);
Location itemLocation(const QVariant &value);
QVariantList itemList(const QVariant &value);

} // namespace Fio
