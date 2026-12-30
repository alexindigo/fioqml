/*
    SPDX-FileCopyrightText: 2024 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/
#pragma once
#include "entry.h"
#include <sys/stat.h>

namespace Fio::Kio {
unsigned statMask();
EntryFacts entryFacts(const struct statx &facts);
} // namespace Fio::Kio
