/*
    SPDX-FileCopyrightText: 2000-2002 Stephan Kulow <coolo@kde.org>
    SPDX-FileCopyrightText: 2000-2002 David Faure <faure@kde.org>
    SPDX-FileCopyrightText: 2000-2002 Waldo Bastian <bastian@kde.org>
    SPDX-FileCopyrightText: 2006 Allan Sandfeld Jensen <sandfeld@kde.org>
    SPDX-FileCopyrightText: 2007 Thiago Macieira <thiago@kde.org>
    SPDX-FileCopyrightText: 2007 Christian Ehrlicher <ch.ehrlicher@gmx.de>
    SPDX-FileCopyrightText: 2021-2024 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/
#include "kio_readlink.h"
#include "sys.h"
#include <algorithm>
#include <cerrno>
#include <limits>

namespace Fio::Kio {

std::optional<QByteArray> readLink(int fd, const QByteArray &path, quint64 size) {
    qsizetype bufferSize = static_cast<qsizetype>(std::clamp<quint64>(size, 255, 1023) + 1);
    QByteArray buffer(bufferSize, Qt::Uninitialized);
    for (;;) {
        const auto count = Sys::readLinkAt(fd, path, buffer.data(), size_t(bufferSize));
        if (count < 0 && errno != ERANGE)
            return {};
        if (count >= 0 && count < bufferSize) {
            buffer.truncate(count);
            return buffer;
        }
        if (bufferSize > std::numeric_limits<qsizetype>::max() / 2) {
            errno = ENAMETOOLONG;
            return {};
        }
        bufferSize *= 2;
        buffer.resize(bufferSize);
    }
}

} // namespace Fio::Kio
