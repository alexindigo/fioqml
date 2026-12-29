/*
    SPDX-FileCopyrightText: 1998, 1999 Torben Weis <weis@kde.org>
    SPDX-FileCopyrightText: 2000 Carsten Pfeiffer <pfeiffer@kde.org>
    SPDX-FileCopyrightText: 2003-2005 David Faure <faure@kde.org>
    SPDX-FileCopyrightText: 2001-2006 Michael Brade <brade@kde.org>
    SPDX-FileCopyrightText: 2023 Alexander Lohnau <alexander.lohnau@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/
#include "kio_names.h"

namespace Fio::Kio {

bool acceptName(const QByteArray &name, QSet<QByteArray> &seen) {
    if (name == "." || name == ".." || seen.contains(name))
        return false;
    seen.insert(name);
    return true;
}

} // namespace Fio::Kio
