// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/location.h"
#include <QObject>
#include <QtQml/qqmlregistration.h>

namespace Fio {

class Files : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
public:
    explicit Files(QObject *parent = nullptr);
    Q_INVOKABLE Fio::Location location(const QVariant &value) const;
    Q_INVOKABLE QStringList suffixes(const QVariantList &typeFilter) const;
    Q_INVOKABLE bool matches(const QString &name, const QVariantList &typeFilter) const;
};

} // namespace Fio
