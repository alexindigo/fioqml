// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QCollator>

namespace Fio {

class NameOrder {
public:
    struct Key {
        QCollatorSortKey collation;
        QByteArray bytes;
    };
    explicit NameOrder(const QLocale &locale = QLocale());
    Key key(const QByteArray &name) const;
    static int compare(const Key &left, const Key &right);

private:
    QCollator m_collator;
};

} // namespace Fio
