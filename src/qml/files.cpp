// SPDX-License-Identifier: LGPL-3.0-or-later
#include "files.h"
#include "core/typerules.h"

namespace Fio {

Location Files::location(const QVariant &value) const { return Location::fromVariant(value); }

QStringList Files::suffixes(const QVariantList &typeFilter) const {
    return TypeRules::fromVariantList(typeFilter).suffixes();
}

bool Files::matches(const QString &name, const QVariantList &typeFilter) const {
    return TypeRules::fromVariantList(typeFilter).matches(name);
}

} // namespace Fio
