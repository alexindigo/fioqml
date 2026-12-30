// SPDX-License-Identifier: LGPL-3.0-or-later
#include "files.h"
#include "core/typerules.h"
#include "directory/directoryservices.h"

namespace Fio {

Files::Files(QObject *parent) : QObject(parent) {
    DirectoryServices::instance()->projections->warmMimeDatabase();
}

Location Files::location(const QVariant &value) const { return Location::fromVariant(value); }

QStringList Files::suffixes(const QVariantList &typeFilter) const {
    return TypeRules::fromVariantList(typeFilter).suffixes();
}

bool Files::matches(const QString &name, const QVariantList &typeFilter) const {
    return TypeRules::fromVariantList(typeFilter).matches(name);
}

} // namespace Fio
