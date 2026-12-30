// SPDX-License-Identifier: LGPL-3.0-or-later
#include "trash.h"
#include "kio_trash.h"
#include "trashfolders.h"
#include "trashrecord.h"
#include "core/operationresult.h"
#include "core/sys.h"
#include <cerrno>
#include <ctime>
#include <fcntl.h>

namespace Fio {
namespace {

QVariantMap untouchedTrash(const Location &path, const QByteArray &code) {
    return changedItemResult(path, "untouched", code, {path});
}

Place trashPlace(const TrashFolders &folders, const QByteArray &name) {
    Place result;
    result.folder = Descriptor(Sys::duplicate(folders.files.get()));
    result.error = result.valid() ? 0 : errno;
    result.name = name;
    result.location = appendName(appendName(folders.location, "files"), name);
    return result;
}

bool recordTrashChanges(QList<FolderChange> &touched, const Place &old, const TrashFolders &folders,
                        const QByteArray &name) {
    return recordChange(&touched, old.folder.get(), old.name) &&
           recordChange(&touched, folders.files.get(), name) &&
           recordChange(&touched, folders.info.get(), name + ".trashinfo");
}

int ensureTrashRecord(TrashRecord &record, const TrashFolders &folders, const QByteArray &name,
                      const QByteArray &contents, const ChangePool::Progress &progress,
                      bool &repaired) {
    const int recordError = record.ready ? trashRecordError(record) : record.error;
    if (record.ready && !recordError)
        return 0;
    const auto current = identity(record.place);
    if (current)
        return recordError ? recordError : ESTALE;
    if (errno != ENOENT)
        return errno;
    repaired = true;
    record = writeTrashRecord(folders, name, contents, progress);
    if (!record.ready)
        return record.error;
    return trashRecordError(record);
}

RenameResult rollbackMountedTrash(Descriptor &item, const Place &old, const Place &next,
                                  const RenameResult &move) {
    auto restored = renameNoReplace(item, next, old);
    restored.places = restored.places == Reconciled::New   ? Reconciled::Old
                      : restored.places == Reconciled::Old ? Reconciled::New
                                                           : restored.places;
    restored.attempted = true; // The forward move already ran.
    for (const auto &place : move.extraPlaces)
        if (!restored.extraPlaces.contains(place))
            restored.extraPlaces.append(place);
    return restored;
}

struct TrashAttempt {
    QVariantMap item;
    bool crossDevice = false;
    bool unusable = false;
    bool nextName = false;
};

struct TrashObservation {
    Reconciled places = Reconciled::Unknown;
    bool empty = false;
    bool foreign = false;
    bool atOld = false;
};

TrashObservation observeTrashMove(const Place &old, const Place &next, const EntryFacts &own,
                                  const RenameResult &move) {
    TrashObservation result{move.places};
    const auto atOld = identity(old);
    const int oldError = atOld ? 0 : errno;
    const auto atTrash = identity(next);
    const int trashError = atTrash ? 0 : errno;
    if (!canReconcileNames(old, next, move.attempted ? move.error : 0)) {
        result.places = Reconciled::Unknown;
        return result;
    }
    result.empty = !atTrash && nameAbsent(trashError);
    result.foreign = atTrash && !sameFile(*atTrash, own);
    result.atOld = atOld && sameFile(*atOld, own);
    if (!move.error && move.attempted && move.places == Reconciled::Old && atOld && !result.atOld) {
        result.places = Reconciled::Unknown;
        result.foreign = true;
    }
    if (move.error && move.attempted) {
        if ((oldError && !nameAbsent(oldError)) || (trashError && !nameAbsent(trashError)))
            result.places = Reconciled::Unknown;
        else {
            const bool source = atOld && sameFile(*atOld, own);
            const bool destination = atTrash && sameFile(*atTrash, own);
            result.places = source ? (destination ? Reconciled::Both : Reconciled::Old)
                                   : (destination ? Reconciled::New : Reconciled::Neither);
        }
    }
    return result;
}

TrashAttempt finishTrashAttempt(Descriptor &item, const Place &old, const Place &next,
                                const EntryFacts &own, const TrashFolders &folders,
                                TrashRecord &record, RenameResult move, const QByteArray &contents,
                                const ChangePool::Progress &progress) {
    auto observed = observeTrashMove(old, next, own, move);
    QByteArray code = record.unsuitable ? QByteArray("no-trash") : QByteArray();
    const bool installed = move.places == Reconciled::New || move.places == Reconciled::Both;
    if (installed && !observed.foreign && own.type == S_IFDIR) {
        const auto mounts = trashMounts(progress);
        const auto atTrash = descriptorLocation(item.get());
        if (!mounts || !atTrash.valid() || hasMountInside(*mounts, atTrash)) {
            code = mounts && atTrash.valid() ? QByteArray("mounted") : QByteArray("unavailable");
            move = rollbackMountedTrash(item, old, next, move);
            observed = observeTrashMove(old, next, own, move);
        }
    }
    move.places = observed.places;
    const bool reservation = move.places == Reconciled::Old && observed.atOld &&
                             move.extraPlaces.contains(next.location);
    const bool foreign = move.attempted && observed.foreign && !reservation;
    const bool collision = move.attempted && move.places == Reconciled::Old &&
                           move.error == EEXIST && !move.linked && code.isEmpty();
    const bool mayRemove =
        !move.attempted || ((move.places == Reconciled::Old && observed.atOld) &&
                            (observed.empty || (move.error == EEXIST && foreign)));
    const int cleanupError = mayRemove ? removeTrashRecord(record) : 0;
    const bool removed = mayRemove && !cleanupError;
    bool repaired = false;
    int repairError = 0;
    if (!removed && !observed.empty)
        repairError = ensureTrashRecord(record, folders, next.name, contents, progress, repaired);
    const bool ready = record.ready && !repairError;
    // Cleanup and repair failures must not be hidden by the move's earlier errno.
    if (cleanupError || repairError) {
        const int error = repairError ? repairError : cleanupError;
        code = error == ESTALE ? QByteArray("changed") : fileErrorCode(error);
    } else if (foreign && !collision)
        code.clear(); // A known foreign inode is changed, not the rollback's reason.
    if (repaired && !ready) {
        const auto leftover = identity(record.place);
        if ((leftover || errno != ENOENT) && !move.extraPlaces.contains(record.place.location))
            move.extraPlaces.append(record.place.location);
    }
    if (move.error == EOPNOTSUPP && move.places == Reconciled::Old && removed &&
        move.extraPlaces.isEmpty())
        code = "no-trash";
    const auto mapped = trashItemResult(move, old.location, next.location, record.place.location,
                                        ready, removed, foreign && !collision, code);
    return {mapped.item,
            move.error == EXDEV && move.places == Reconciled::Old && removed &&
                move.extraPlaces.isEmpty(),
            record.unsuitable && removed, mapped.nextName};
}

TrashAttempt trashInto(Descriptor &item, const Place &old, const EntryFacts &own,
                       const Location &real, const TrashFolders &folders,
                       QList<FolderChange> &touched, const ChangePool::Progress &progress) {
    const auto contents = Kio::trashInfo(real, folders.top, ::time(nullptr));
    for (quint64 number = 1;; ++number) {
        const auto name = trashName(old.name, number);
        auto next = trashPlace(folders, name);
        if (!next.valid() || !recordTrashChanges(touched, old, folders, name))
            return {untouchedTrash(old.location, fileErrorCode(next.valid() ? errno : next.error))};
        auto record = writeTrashRecord(folders, name, contents, progress);
        if (record.error == EEXIST)
            continue;
        const auto moved = record.ready ? renameNoReplace(item, old, next)
                                        : RenameResult{Reconciled::Old, record.error, false};
        recordWholeFolderChange(touched, own, moved.attempted);
        if (progress)
            progress();
        auto finished =
            finishTrashAttempt(item, old, next, own, folders, record, moved, contents, progress);
        if (finished.nextName)
            continue;
        return finished;
    }
}

QVariantMap trashEntry(const Entry &entry, QList<FolderChange> &touched,
                       const ChangePool::Progress &progress) {
    const auto path = entry.location();
    auto old = Place::open(path);
    if (!old.valid())
        return untouchedTrash(path, fileErrorCode(old.error));
    Descriptor item(Sys::openAt(old.folder.get(), old.name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
    const auto own = item.get() >= 0 ? openedIdentity(item.get()) : std::nullopt;
    if (!own)
        return untouchedTrash(path, fileErrorCode(errno));
    if (!sameFile(*own, *entry.data()->own))
        return untouchedTrash(path, "changed");
    const auto parentMount = descriptorMount(old.folder.get());
    const auto itemMount = descriptorMount(item.get());
    if (!parentMount || !itemMount)
        return untouchedTrash(path, fileErrorCode(errno));
    if (*parentMount != *itemMount)
        return untouchedTrash(path, "mounted");
    const auto parent = descriptorLocation(old.folder.get());
    const auto real = appendName(parent, old.name);
    if (!parent.valid())
        return untouchedTrash(path, fileErrorCode(errno));
    const auto mounts = trashMounts(progress);
    if (!mounts)
        return untouchedTrash(path, fileErrorCode(errno));
    const auto mount = mountById(*mounts, *parentMount);
    if (!mount)
        return untouchedTrash(path, "no-trash");
    const auto top = Location::fromBytes(mount->path);
    const auto home = homeTrashLocation();
    if (insideTrash(real, realHomeTrash(home), top))
        return untouchedTrash(path, "in-trash");
    const auto ancestry = trashAncestry(old.folder.get(), home, top);
    if (ancestry.error || ancestry.inside)
        return untouchedTrash(path, ancestry.inside ? QByteArray("in-trash")
                                                    : fileErrorCode(ancestry.error));
    if (own->type == S_IFDIR && hasMountInside(*mounts, real))
        return untouchedTrash(path, "mounted");
    auto homeFolders = openHomeTrash(home, progress);
    if (homeFolders.valid()) {
        const auto homeMount = descriptorMount(homeFolders.files.get());
        if (!homeMount)
            return untouchedTrash(path, fileErrorCode(errno));
        if (*homeMount == *parentMount) {
            auto attempt = trashInto(item, old, *own, real, homeFolders, touched, progress);
            if (!attempt.crossDevice && !attempt.unusable)
                return attempt.item;
        }
    }
    auto mountFolders = openMountTrash(top);
    if (!mountFolders.valid())
        return untouchedTrash(path, "no-trash");
    const auto trashMount = descriptorMount(mountFolders.files.get());
    if (!trashMount || *trashMount != *parentMount)
        return untouchedTrash(path, "no-trash");
    const auto attempt = trashInto(item, old, *own, real, mountFolders, touched, progress);
    return attempt.crossDevice || attempt.unusable ? untouchedTrash(path, "no-trash")
                                                   : attempt.item;
}

} // namespace

TrashMapping trashItemResult(const RenameResult &move, const Location &old, const Location &trash,
                             const Location &record, bool recordReady, bool recordRemoved,
                             bool foreign, const QByteArray &failureCode) {
    QByteArray code = failureCode.isEmpty() ? (move.error == ESTALE ? QByteArray("changed")
                                               : move.error         ? fileErrorCode(move.error)
                                                                    : QByteArray())
                                            : failureCode;
    QString status;
    QList<Location> places;
    if (foreign) {
        status = "unknown";
        code = failureCode.isEmpty() ? QByteArray("changed") : failureCode;
        places = {trash, old};
    } else if (!move.attempted) {
        status = recordRemoved ? "untouched" : "partial";
        places = recordRemoved ? QList<Location>{old} : QList<Location>{old, record};
    } else if (move.places == Reconciled::Old && move.error == EEXIST && !move.linked &&
               recordRemoved && move.extraPlaces.isEmpty() && failureCode.isEmpty()) {
        return {{}, true};
    } else if (move.places == Reconciled::New) {
        status =
            recordReady && move.extraPlaces.isEmpty() && failureCode.isEmpty() ? "done" : "partial";
        places = {trash};
    } else if (move.places == Reconciled::Old) {
        status = recordRemoved && move.extraPlaces.isEmpty() ? "untouched" : "partial";
        places = {old};
        if (move.extraPlaces.isEmpty() && !recordRemoved)
            places.append(record);
    } else if (move.places == Reconciled::Both) {
        status = "partial";
        places = {trash, old};
    } else {
        status = "unknown";
        places = {trash, old};
    }
    for (const auto &place : move.extraPlaces)
        if (!places.contains(place))
            places.append(place);
    if (status == "done")
        code.clear();
    else if (code.isEmpty())
        code = "unknown";
    return {changedItemResult(old, status, code, places)};
}

ChangeResult trashEntries(const QList<Entry> &entries, const std::shared_ptr<Task> &task,
                          const ChangePool::Progress &progress) {
    ChangeResult change;
    if (!validEntryBatch(entries)) {
        change.result = unstartedItemsResult(batchLocations(entries), "failed", "invalid");
        return change;
    }
    QVariantList items;
    qint64 done = 0;
    bool cancelled = false;
    task->progress(0, entries.size());
    for (const auto &entry : entries) {
        cancelled |= task->cancelled();
        auto item = cancelled ? unstartedItemResult(entry.location())
                              : trashEntry(entry, change.touched, progress);
        done += item.value("status").toString() == "done";
        items.append(item);
        task->progress(done, entries.size());
        if (progress)
            progress();
    }
    change.result = batchResult(items, cancelled);
    return change;
}

} // namespace Fio
