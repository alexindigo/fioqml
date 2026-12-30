// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "entry.h"
#include <sys/stat.h>

namespace Fio {

class Revision {
    Q_GADGET
    QML_VALUE_TYPE(revision)
public:
    Revision() = default;
    static Revision absent();
    static std::optional<Revision> fromStat(const struct statx &facts);
    bool valid() const;
    friend bool operator==(const Revision &, const Revision &) = default;

private:
    bool m_valid = false;
    bool m_absent = false;
    quint64 m_device = 0;
    quint64 m_inode = 0;
    quint64 m_size = 0;
    FileTime m_modified;
    FileTime m_changed;
};

} // namespace Fio
Q_DECLARE_METATYPE(Fio::Revision)
