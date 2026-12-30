/*
    SPDX-FileCopyrightText: 2004 David Faure <faure@kde.org>
    SPDX-License-Identifier: LGPL-2.0-or-later
*/
#pragma once
#include "core/location.h"
#include <ctime>

namespace Fio::Kio {

QByteArray trashInfo(const Location &original, const Location &top, time_t date);

} // namespace Fio::Kio
