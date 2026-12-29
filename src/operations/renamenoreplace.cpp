// SPDX-License-Identifier: LGPL-3.0-or-later
#include "renamenoreplace.h"
#include "core/sys.h"
#include <cerrno>
#include <fcntl.h>

namespace Fio {
namespace {

// Held at old without an error of ours: another program took the new name away.
RenameResult linkedState(const Place &oldPlace, const Place &newPlace, const EntryFacts &own,
                         int error) {
    const auto state = reconcile(oldPlace, newPlace, own);
    return {state, !error && state == Reconciled::Old ? ESTALE : error, true};
}

// Zero, or why the item is still held by its former name.
int holdByName(Descriptor &item, const Place &place, const EntryFacts &own) {
    Descriptor renewed(
        Sys::openAt(place.folder.get(), place.name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (renewed.get() < 0)
        return errno == ENOENT ? ESTALE : errno;
    const auto facts = openedIdentity(renewed.get());
    if (!facts)
        return errno;
    if (!sameFile(*facts, own))
        return ESTALE;
    item = std::move(renewed);
    return 0;
}

RenameResult linkOpened(Descriptor &item, const Place &oldPlace, const Place &newPlace,
                        const EntryFacts &own) {
    const auto source = "/proc/self/fd/" + QByteArray::number(item.get());
    const int linked =
        Sys::linkAt(AT_FDCWD, source, newPlace.folder.get(), newPlace.name, AT_SYMLINK_FOLLOW);
    const int linkError = linked < 0 ? errno : 0;
    const int error = linkError == EPERM || linkError == EMLINK ? EOPNOTSUPP : linkError;
    // EEXIST may describe a hard link which predated us. Never remove the old name.
    if (error)
        return {reconcile(oldPlace, newPlace, own), error, true};
    if (const int holdError = holdByName(item, newPlace, own))
        return linkedState(oldPlace, newPlace, own, holdError);
    if (reconcile(oldPlace, newPlace, own) != Reconciled::Both)
        return linkedState(oldPlace, newPlace, own, 0);
    const int removed = Sys::unlinkAt(oldPlace.folder.get(), oldPlace.name);
    return linkedState(oldPlace, newPlace, own, removed < 0 ? errno : 0);
}

} // namespace

RenameResult renameNoReplace(Descriptor &item, const Place &oldPlace, const Place &newPlace) {
    const auto own = openedIdentity(item.get());
    if (!own)
        return {Reconciled::Unknown, errno};
    const auto old = identity(oldPlace);
    if (!old)
        return {Reconciled::Unknown, errno};
    if (!sameFile(*old, *own))
        return {reconcile(oldPlace, newPlace, *own), ESTALE};
    const int renamed = Sys::renameNoReplace(oldPlace.folder.get(), oldPlace.name,
                                             newPlace.folder.get(), newPlace.name);
    const int error = renamed < 0 ? errno : 0;
    if (!error)
        return {Reconciled::New, 0, true};
    if (error == EINVAL || error == ENOSYS)
        return linkOpened(item, oldPlace, newPlace, *own);
    return {reconcile(oldPlace, newPlace, *own), error, true};
}

} // namespace Fio
