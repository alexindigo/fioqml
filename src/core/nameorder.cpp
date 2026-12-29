// SPDX-License-Identifier: LGPL-3.0-or-later
#include "nameorder.h"

namespace Fio {

NameOrder::NameOrder(const QLocale &locale)
    : m_collator(locale.language() == QLocale::C ? QLocale("en_US") : locale) {
    m_collator.setNumericMode(true);
    m_collator.setCaseSensitivity(Qt::CaseInsensitive);
}

NameOrder::Key NameOrder::key(const QByteArray &name) const {
    return {m_collator.sortKey(QString::fromUtf8(name)), name};
}

int NameOrder::compare(const Key &left, const Key &right) {
    const int order = left.collation.compare(right.collation);
    return order ? order : left.bytes.compare(right.bytes);
}

} // namespace Fio
