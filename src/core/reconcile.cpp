// SPDX-License-Identifier: LGPL-3.0-or-later
#include "reconcile.h"
#include "kio_stat.h"
#include <cerrno>
#include <fcntl.h>

namespace Fio {

std::optional<EntryFacts> openedIdentity(int fd) {
    const auto facts = freshFacts(fd, "", AT_EMPTY_PATH, STATX_TYPE | STATX_INO | STATX_CTIME);
    return facts ? std::optional(Kio::entryFacts(*facts)) : std::nullopt;
}
Reconciled reconcile(const Place &oldPlace, const Place &newPlace, const EntryFacts &item) {
    errno = 0;
    const auto old = identity(oldPlace);
    const int oldError = old ? 0 : errno;
    const auto next = identity(newPlace);
    const int newError = next ? 0 : errno;
    if ((oldError && oldError != ENOENT) || (newError && newError != ENOENT))
        return Reconciled::Unknown;
    const bool atOld = old && sameFile(*old, item);
    const bool atNew = next && sameFile(*next, item);
    return atOld ? (atNew ? Reconciled::Both : Reconciled::Old)
                 : (atNew ? Reconciled::New : Reconciled::Neither);
}

} // namespace Fio
