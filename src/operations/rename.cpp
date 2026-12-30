// SPDX-License-Identifier: LGPL-3.0-or-later
#include "rename.h"
#include "core/kio_stat.h"
#include "core/operationresult.h"
#include "core/sys.h"
#include <fcntl.h>

namespace Fio {
namespace {

QVariantMap operationFromRename(QVariantMap item, const Entry &entry = {}) {
    const auto status = item.value("status").toString();
    const auto code = item.value("code").toString().toLatin1();
    return operationResult(status == "untouched" || status == "unknown" ? "failed" : status, code,
                           code.isEmpty() ? Location() : item.value("location").value<Location>(),
                           {{"entry", QVariant::fromValue(entry)}, {"items", QVariantList{item}}});
}

Location temporaryItem(const RenameResult &result, const Place &old, const EntryFacts &own) {
    for (const auto &path : result.extraPlaces) {
        const auto place = namedPlace(old, path.bytes().mid(path.bytes().lastIndexOf('/') + 1));
        const auto facts = identity(place);
        if (facts && sameFile(*facts, own))
            return path;
    }
    return {};
}

bool renamedAnotherItem(const RenameResult &result, const Place &next, const EntryFacts &own) {
    if (result.places != Reconciled::New && !(result.places == Reconciled::Both && result.linked))
        return false;
    const auto installed = identity(next);
    return installed && !sameFile(*installed, own);
}

QVariantMap changedRenameItem(const RenameResult &result, const Location &oldPath,
                              const Location &newPath) {
    auto item =
        renameItemResult({Reconciled::Unknown, ESTALE, true, result.extraPlaces}, oldPath, newPath);
    auto places = item.value("places").toList();
    places.swapItemsAt(0, 1);
    item.insert("places", places);
    return item;
}

} // namespace

QVariantMap renameItemResult(const RenameResult &result, const Location &oldPath,
                             const Location &newPath, const Location &temporary) {
    QString status;
    QList<Location> places;
    QByteArray code = result.error == ESTALE ? QByteArray("changed")
                      : result.error         ? fileErrorCode(result.error)
                                             : QByteArray();
    if (!result.attempted && !(result.places == Reconciled::Old && !result.error)) {
        status = "untouched";
        places = {oldPath};
    } else if (result.places == Reconciled::New) {
        status = result.extraPlaces.isEmpty() ? "done" : "partial";
        places = {newPath};
    } else if (result.places == Reconciled::Both) {
        status = result.linked ? "partial" : "untouched";
        places =
            result.linked ? QList<Location>{newPath, oldPath} : QList<Location>{oldPath, newPath};
    } else if (result.places == Reconciled::Old) {
        status = result.extraPlaces.isEmpty() ? (result.error ? "untouched" : "done") : "partial";
        places = {oldPath};
    } else if (result.places == Reconciled::Neither && temporary.valid()) {
        status = "partial";
        places = {temporary};
    } else {
        status = "unknown";
        places = {oldPath, newPath};
    }
    for (const auto &place : result.extraPlaces)
        if (!places.contains(place))
            places.append(place);
    if (status == "done")
        code.clear();
    else if (code.isEmpty())
        code = "unknown";
    QVariantList values;
    for (const auto &place : places)
        values.append(QVariant::fromValue(place));
    return {{"location", QVariant::fromValue(oldPath)},
            {"status", status},
            {"code", QString::fromLatin1(code)},
            {"places", values},
            {"removed", 0},
            {"failed", code.isEmpty() ? 0 : 1},
            {"failures", code.isEmpty()
                             ? QVariantList{}
                             : QVariantList{QVariantMap{{"location", QVariant::fromValue(oldPath)},
                                                        {"code", QString::fromLatin1(code)}}}}};
}

Entry renamedEntry(const Entry &oldEntry, const Location &newPath, int item) {
    auto data = *oldEntry.data();
    data.location = newPath;
    data.name = newPath.bytes().mid(newPath.bytes().lastIndexOf('/') + 1);
    const auto facts = freshFacts(item, "", AT_EMPTY_PATH, Kio::statMask());
    if (facts)
        data.own = Kio::entryFacts(*facts);
    return Entry::fromData(std::move(data));
}

ChangeResult renameEntry(const Entry &entry, const Location &newPath,
                         const std::shared_ptr<Task> &task, const ChangePool::Progress &progress,
                         const RenameHoldRequest &hold) {
    ChangeResult change;
    const auto oldPath = entry.location();
    RenameResult result;
    if (!entry.data() || !entry.data()->own || !oldPath.valid() || !namesItself(oldPath) ||
        !newPath.valid() || newPath.parent() != oldPath.parent() || newPath.isRoot()) {
        result.error = EINVAL;
        change.result = operationFromRename(renameItemResult(result, oldPath, newPath));
        return change;
    }
    auto old = Place::open(oldPath);
    Place next;
    if (old.valid())
        next = namedPlace(old, newPath.bytes().mid(newPath.bytes().lastIndexOf('/') + 1));
    Descriptor item(old.valid()
                        ? Sys::openAt(old.folder.get(), old.name, O_PATH | O_NOFOLLOW | O_CLOEXEC)
                        : -1);
    const auto own = item.get() >= 0 ? openedIdentity(item.get()) : std::nullopt;
    if (!old.valid() || !next.valid() || !own) {
        result.error = !old.valid() ? old.error : !next.valid() ? next.error : errno;
    } else if (!sameFile(*own, *entry.data()->own)) {
        result.error = ESTALE;
    } else if (!recordChange(&change.touched, old.folder.get(), old.name) ||
               !recordChange(&change.touched, next.folder.get(), next.name)) {
        result.error = errno;
    } else {
        if (hold && old.name != next.name)
            hold(change.touched, task);
        result = renameNoReplace(item, old, next, true);
        recordWholeFolderChange(change.touched, own, result.attempted);
    }
    if (progress)
        progress();
    const auto temporary = own ? temporaryItem(result, old, *own) : Location();
    if (!change.touched.isEmpty())
        for (const auto &place : result.extraPlaces)
            change.touched.first().names.insert(
                place.bytes().mid(place.bytes().lastIndexOf('/') + 1));
    if (own && renamedAnotherItem(result, next, *own)) {
        change.result = operationFromRename(changedRenameItem(result, oldPath, newPath));
        return change;
    }
    auto mapped = renameItemResult(result, oldPath, newPath, temporary);
    Entry renamed;
    if (result.places == Reconciled::New || (result.places == Reconciled::Both && result.linked) ||
        (result.places == Reconciled::Old && !result.error)) {
        renamed =
            renamedEntry(entry, result.places == Reconciled::Old ? oldPath : newPath, item.get());
        if (oldPath != renamed.location() && !change.touched.isEmpty())
            change.touched.first().renames.append({entry, renamed});
        task->progress(1, 1);
    }
    change.result = operationFromRename(std::move(mapped), renamed);
    return change;
}

} // namespace Fio
