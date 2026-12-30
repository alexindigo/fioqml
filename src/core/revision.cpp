// SPDX-License-Identifier: LGPL-3.0-or-later
#include "revision.h"
#include <sys/sysmacros.h>

namespace Fio {

Revision Revision::absent() {
    Revision result;
    result.m_valid = true;
    result.m_absent = true;
    return result;
}
std::optional<Revision> Revision::fromStat(const struct statx &facts) {
    constexpr unsigned mask = STATX_INO | STATX_SIZE | STATX_MTIME | STATX_CTIME;
    if ((facts.stx_mask & mask) != mask)
        return {};
    Revision result;
    result.m_valid = true;
    result.m_device = makedev(facts.stx_dev_major, facts.stx_dev_minor);
    result.m_inode = facts.stx_ino;
    result.m_size = facts.stx_size;
    result.m_modified = {facts.stx_mtime.tv_sec, facts.stx_mtime.tv_nsec};
    result.m_changed = {facts.stx_ctime.tv_sec, facts.stx_ctime.tv_nsec};
    return result;
}
bool Revision::valid() const { return m_valid; }

} // namespace Fio
