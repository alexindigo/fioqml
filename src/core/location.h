// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QString>
#include <QVariant>
#include <QtQml/qqmlregistration.h>

namespace Fio {

class Location {
    Q_GADGET
    QML_VALUE_TYPE(location)
    QML_CONSTRUCTIBLE_VALUE
    Q_PROPERTY(QString uri READ uri CONSTANT)
    Q_PROPERTY(QString text READ text CONSTANT)
    Q_PROPERTY(QString name READ name CONSTANT)
    Q_PROPERTY(Fio::Location parent READ parent CONSTANT)
    Q_PROPERTY(QVariantList ancestors READ ancestors CONSTANT)
    Q_PROPERTY(bool isRoot READ isRoot CONSTANT)
    Q_PROPERTY(bool valid READ valid CONSTANT)

public:
    Location() = default;
    Q_INVOKABLE explicit Location(const QString &value);

    static Location fromBytes(QByteArray bytes);
    static Location fromVariant(const QVariant &value);
    const QByteArray &bytes() const;
    QString uri() const;
    QString text() const;
    QString name() const;
    Location parent() const;
    QVariantList ancestors() const;
    bool isRoot() const;
    bool valid() const;
    Q_INVOKABLE Fio::Location child(const QString &name) const;
    Q_INVOKABLE QString toString() const;
    friend bool operator==(const Location &, const Location &) = default;

private:
    QByteArray m_bytes;
};

size_t qHash(const Location &location, size_t seed = 0);

} // namespace Fio

Q_DECLARE_METATYPE(Fio::Location)
