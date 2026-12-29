/*
    SPDX-FileCopyrightText: 2024 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/
#include "kio_stat.h"
#include <sys/sysmacros.h>

namespace Fio::Kio {

unsigned statMask() {
    // stat_unix.h: basic type/size, times, and inode; add ctime for identity.
    return STATX_TYPE | STATX_MODE | STATX_SIZE | STATX_MTIME | STATX_CTIME | STATX_INO;
}

EntryFacts entryFacts(const struct statx &facts) {
    EntryFacts result;
    result.device = makedev(facts.stx_dev_major, facts.stx_dev_minor);
    result.inode = facts.stx_ino;
    result.type = facts.stx_mode & S_IFMT;
    result.changed = {facts.stx_ctime.tv_sec, facts.stx_ctime.tv_nsec};
    if (facts.stx_mask & STATX_SIZE)
        result.size = facts.stx_size;
    if (facts.stx_mask & STATX_MTIME)
        result.modified = FileTime{facts.stx_mtime.tv_sec, facts.stx_mtime.tv_nsec};
    return result;
}

} // namespace Fio::Kio
