/*
    SPDX-FileCopyrightText: 2004 David Faure <faure@kde.org>
    SPDX-License-Identifier: LGPL-2.0-or-later
*/
#include "kio_trash.h"

namespace Fio::Kio {

// trashimpl.cpp createInfo: record format, local date, absolute home path or
// mount-relative path. Work on encoded bytes, not QUrl's decoded display text.
QByteArray trashInfo(const Location &original, const Location &top, time_t date) {
    auto path = original.uri().toLatin1().mid(7);
    if (top.valid())
        path = path.mid(top.uri().toLatin1().mid(7).size() + (top.isRoot() ? 0 : 1));
    // Not QDateTime: its calendars are gone when a detached worker outlives main.
    struct tm local{};
    char text[32]{};
    ::tzset();
    if (::localtime_r(&date, &local))
        ::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &local);
    return "[Trash Info]\nPath=" + path + "\nDeletionDate=" + text + '\n';
}

} // namespace Fio::Kio
