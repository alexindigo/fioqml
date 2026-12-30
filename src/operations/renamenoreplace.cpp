// SPDX-License-Identifier: LGPL-3.0-or-later
#include "renamenoreplace.h"
#include "core/kio_stat.h"
#include "core/sys.h"
#include <cerrno>
#include <fcntl.h>

namespace Fio {
namespace {

QList<Location> possiblePlace(const Place &place, bool uncertain = false) {
    if (uncertain)
        return {place.location};
    const auto facts = identity(place);
    return facts || !nameAbsent(errno) ? QList<Location>{place.location} : QList<Location>{};
}

std::optional<EntryFacts> reservedFolderIdentity(int folder) {
    const unsigned mask = STATX_TYPE | STATX_INO | STATX_CTIME;
    const auto facts = freshFacts(folder, "", AT_EMPTY_PATH, mask);
    if (!facts)
        return {};
    if ((facts->stx_mode & S_IFMT) != S_IFDIR) {
        errno = EPERM;
        return {};
    }
    return Kio::entryFacts(*facts);
}

RenameResult moveFolder(const Place &oldPlace, const Place &newPlace, const EntryFacts &own) {
    const int made = Sys::makeDirectoryAt(newPlace.folder.get(), newPlace.name, 0777);
    const int makeError = made < 0 ? errno : 0;
    if (makeError) {
        const auto state = reconcile(oldPlace, newPlace, own, makeError);
        return {state, makeError, true,
                makeError == EEXIST ? QList<Location>{}
                                    : possiblePlace(newPlace, state == Reconciled::Unknown)};
    }
    Descriptor reserved(Sys::openAt(newPlace.folder.get(), newPlace.name,
                                    O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const auto reservation =
        reserved.get() >= 0 ? reservedFolderIdentity(reserved.get()) : std::nullopt;
    if (!reservation) {
        const int error = errno;
        const auto state = reconcile(oldPlace, newPlace, own, error);
        return {state, error, true, possiblePlace(newPlace, state == Reconciled::Unknown)};
    }
    const int renamed = Sys::renameAt(oldPlace.folder.get(), oldPlace.name + "/",
                                      newPlace.folder.get(), newPlace.name + "/");
    const int error = renamed < 0 ? errno : 0;
    if (!error)
        return {Reconciled::New, 0, true};
    const auto state = reconcile(oldPlace, newPlace, own, error);
    if (state == Reconciled::Old) {
        const auto current = identity(newPlace);
        if (current && sameFile(*current, *reservation))
            Sys::unlinkAt(newPlace.folder.get(), newPlace.name, AT_REMOVEDIR);
    }
    return {state, error, true,
            state == Reconciled::New ? QList<Location>{}
                                     : possiblePlace(newPlace, state == Reconciled::Unknown)};
}

// Held at old without an error of ours: another program took the new name away.
RenameResult linkedState(const Place &oldPlace, const Place &newPlace, const EntryFacts &own,
                         int error) {
    const auto state = reconcile(oldPlace, newPlace, own, error);
    return {state, !error && state == Reconciled::Old ? ESTALE : error, true, {}, true};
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
        return {
            reconcile(oldPlace, newPlace, own, linkError), error, true, {}, linkError != EEXIST};
    if (const int holdError = holdByName(item, newPlace, own))
        return linkedState(oldPlace, newPlace, own, holdError);
    const auto next = identity(newPlace);
    const auto old = identity(oldPlace);
    if (!next || !old || !sameFile(*next, own) || !sameFile(*old, own))
        return linkedState(oldPlace, newPlace, own, 0);
    const int removed = Sys::unlinkAt(oldPlace.folder.get(), oldPlace.name);
    return linkedState(oldPlace, newPlace, own, removed < 0 ? errno : 0);
}

RenameResult renameOnce(Descriptor &item, const Place &oldPlace, const Place &newPlace,
                        const EntryFacts &own) {
    const auto old = identity(oldPlace);
    if (!old)
        return {Reconciled::Unknown, errno};
    if (!sameFile(*old, own))
        return {reconcile(oldPlace, newPlace, own, 0), ESTALE};
    const int renamed = Sys::renameNoReplace(oldPlace.folder.get(), oldPlace.name,
                                             newPlace.folder.get(), newPlace.name);
    const int error = renamed < 0 ? errno : 0;
    if (!error)
        return {Reconciled::New, 0, true};
    const auto state = reconcile(oldPlace, newPlace, own, error);
    if ((error == EINVAL || error == ENOSYS) &&
        (state == Reconciled::Old || state == Reconciled::Both))
        return own.type == S_IFDIR ? moveFolder(oldPlace, newPlace, own)
                                   : linkOpened(item, oldPlace, newPlace, own);
    return {state, error, true};
}

bool caseOnlyNames(const QByteArray &oldName, const QByteArray &newName) {
    if (oldName == newName)
        return false;
    if (oldName.toLower() == newName.toLower())
        return true;
    const auto oldText = QString::fromUtf8(oldName);
    const auto newText = QString::fromUtf8(newName);
    return oldText.toUtf8() == oldName && newText.toUtf8() == newName &&
           oldText.compare(newText, Qt::CaseInsensitive) == 0;
}

struct CaseListing {
    bool oneName = false;
    int error = 0;
};

CaseListing listedAsOne(const Place &oldPlace, const Place &newPlace) {
    Descriptor folder(Sys::openAt(oldPlace.folder.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (folder.get() < 0)
        return {false, errno};
    DIR *directory = Sys::openDirectory(folder.get());
    if (!directory)
        return {false, errno};
    folder.release();
    bool hasOld = false, hasNew = false;
    int error = 0;
    for (;;) {
        errno = 0;
        const auto entry = Sys::readDirectory(directory);
        if (!entry) {
            error = errno;
            break;
        }
        const QByteArray name(entry->d_name);
        hasOld |= name == oldPlace.name;
        hasNew |= name == newPlace.name;
    }
    if (Sys::closeDirectory(directory) < 0 && !error)
        error = errno;
    return {!error && hasOld && !hasNew, error};
}

void addExtraPlaces(RenameResult &result, const QList<Location> &places) {
    for (const auto &place : places)
        if (!result.extraPlaces.contains(place))
            result.extraPlaces.append(place);
}

RenameResult changeCase(Descriptor &item, const Place &oldPlace, const Place &newPlace,
                        const EntryFacts &own) {
    const auto name = temporaryName();
    if (!name)
        return {Reconciled::Old, errno};
    const auto temporary = namedPlace(oldPlace, *name);
    if (!temporary.valid())
        return {Reconciled::Old, temporary.error};
    const auto first = renameOnce(item, oldPlace, temporary, own);
    if (first.places != Reconciled::New) {
        RenameResult result{first.places == Reconciled::Old    ? Reconciled::Old
                            : first.places == Reconciled::Both ? Reconciled::Old
                                                               : Reconciled::Unknown,
                            first.error ? first.error : ESTALE, first.attempted, first.extraPlaces,
                            first.linked};
        if (first.places != Reconciled::Old)
            addExtraPlaces(result, {temporary.location});
        return result;
    }
    const auto second = renameOnce(item, temporary, newPlace, own);
    if (second.places == Reconciled::New || second.places == Reconciled::Both) {
        RenameResult result{Reconciled::New, second.error, true, second.extraPlaces,
                            first.linked || second.linked};
        if (second.places == Reconciled::Both)
            addExtraPlaces(result, {temporary.location});
        return result;
    }
    if (second.places != Reconciled::Old) {
        RenameResult result{Reconciled::Unknown, second.error, true, second.extraPlaces,
                            first.linked || second.linked};
        addExtraPlaces(result, {temporary.location});
        return result;
    }
    const auto restored = renameOnce(item, temporary, oldPlace, own);
    RenameResult result{
        restored.places == Reconciled::New || restored.places == Reconciled::Both ? Reconciled::Old
        : restored.places == Reconciled::Old ? Reconciled::Neither
                                             : Reconciled::Unknown,
        second.error, true, second.extraPlaces, first.linked || second.linked || restored.linked};
    addExtraPlaces(result, restored.extraPlaces);
    if (restored.places != Reconciled::New)
        addExtraPlaces(result, {temporary.location});
    return result;
}

} // namespace

RenameResult renameNoReplace(Descriptor &item, const Place &oldPlace, const Place &newPlace,
                             bool allowCaseChange) {
    const auto own = openedIdentity(item.get());
    if (!own)
        return {Reconciled::Unknown, errno};
    // Same spelling is a no-op only in the same opened folder.
    const auto oldFolder = openedIdentity(oldPlace.folder.get());
    const auto newFolder = openedIdentity(newPlace.folder.get());
    if (!oldFolder || !newFolder)
        return {Reconciled::Unknown, errno};
    const bool sameFolder = sameFile(*oldFolder, *newFolder);
    if (sameFolder && oldPlace.name == newPlace.name) {
        const auto old = identity(oldPlace);
        return {old && sameFile(*old, *own) ? Reconciled::Old : Reconciled::Unknown,
                old ? (sameFile(*old, *own) ? 0 : ESTALE) : errno};
    }
    auto result = renameOnce(item, oldPlace, newPlace, *own);
    if (!allowCaseChange || result.error != EEXIST || result.places != Reconciled::Both ||
        !sameFolder || !caseOnlyNames(oldPlace.name, newPlace.name))
        return result;
    const auto listing = listedAsOne(oldPlace, newPlace);
    return listing.oneName ? changeCase(item, oldPlace, newPlace, *own) : result;
}

} // namespace Fio
