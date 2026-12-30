// SPDX-License-Identifier: LGPL-3.0-or-later
#include "reconcile.h"
#include "kio_stat.h"
#include "sys.h"
#include <cerrno>
#include <fcntl.h>
#include <linux/magic.h>

namespace Fio {

std::optional<EntryFacts> openedIdentity(int fd) {
    const auto facts = freshFacts(fd, "", AT_EMPTY_PATH, STATX_TYPE | STATX_INO | STATX_CTIME);
    return facts ? std::optional(Kio::entryFacts(*facts)) : std::nullopt;
}
bool namespaceObservationTrusted(std::optional<quint64> magic, int error) {
    switch (error) {
    case 0:
    case EEXIST:
    case ENOTEMPTY:
    case EACCES:
    case EPERM:
    case EROFS:
    case ENOSPC:
    case EDQUOT:
    case EINVAL:
    case ENOSYS:
    case EOPNOTSUPP:
    case EXDEV:
    case EMLINK:
    case ENAMETOOLONG:
    case EBUSY:
    case ENOTDIR:
    case EISDIR:
        return true;
    default:
        break;
    }
    if (!magic)
        return false;
    switch (*magic) {
    case FUSE_SUPER_MAGIC:
    case SMB_SUPER_MAGIC:
    case CIFS_SUPER_MAGIC:
    case SMB2_SUPER_MAGIC:
    case V9FS_MAGIC:
    case CEPH_SUPER_MAGIC:
    case AFS_SUPER_MAGIC:
    case AFS_FS_MAGIC:
        return false;
    default:
        return true;
    }
}
bool canReconcileNames(const Place &oldPlace, const Place &newPlace, int error) {
    if (namespaceObservationTrusted({}, error))
        return true;
    for (int fd : {oldPlace.folder.get(), newPlace.folder.get()}) {
        struct statfs facts{};
        const auto magic = Sys::filesystem(fd, &facts) == 0
                               ? std::optional<quint64>(quint32(facts.f_type))
                               : std::nullopt;
        if (!namespaceObservationTrusted(magic, error))
            return false;
    }
    return true;
}
Reconciled reconcile(const Place &oldPlace, const Place &newPlace, const EntryFacts &item,
                     int error) {
    if (!canReconcileNames(oldPlace, newPlace, error))
        return Reconciled::Unknown;
    errno = 0;
    const auto old = identity(oldPlace);
    const int oldError = old ? 0 : errno;
    const auto next = identity(newPlace);
    const int newError = next ? 0 : errno;
    if ((oldError && !nameAbsent(oldError)) || (newError && !nameAbsent(newError)))
        return Reconciled::Unknown;
    const bool atOld = old && sameFile(*old, item);
    const bool atNew = next && sameFile(*next, item);
    return atOld ? (atNew ? Reconciled::Both : Reconciled::Old)
                 : (atNew ? Reconciled::New : Reconciled::Neither);
}

} // namespace Fio
