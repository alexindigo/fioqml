// SPDX-License-Identifier: LGPL-3.0-or-later
#include "makefolder.h"
#include "core/operationresult.h"
#include "core/place.h"
#include "core/sys.h"
#include "io/facts.h"
#include <cerrno>

namespace Fio {
namespace {

QVariantMap folderResult(const Location &path, const QString &status, const QByteArray &code,
                         const Entry &entry = {}, bool knownPlace = false) {
    const QVariantList places =
        knownPlace ? QVariantList{QVariant::fromValue(path)} : QVariantList{};
    const QVariantMap item{
        {"location", QVariant::fromValue(path)},
        {"status", status == "failed" ? "untouched" : status},
        {"code", QString::fromLatin1(code)},
        {"places", places},
        {"removed", 0},
        {"failed", code.isEmpty() ? 0 : 1},
        {"failures", code.isEmpty()
                         ? QVariantList{}
                         : QVariantList{QVariantMap{{"location", QVariant::fromValue(path)},
                                                    {"code", QString::fromLatin1(code)}}}}};
    return operationResult(status == "unknown" ? "failed" : status, code,
                           code.isEmpty() ? Location() : path,
                           {{"entry", QVariant::fromValue(entry)}, {"items", QVariantList{item}}});
}

} // namespace

ChangeResult makeFolder(const Location &path, const MountTable::Entries &mounts,
                        const std::shared_ptr<Task> &task, const ChangePool::Progress &progress) {
    ChangeResult change;
    if (!path.valid() || path.isRoot()) {
        change.result = folderResult(path, "failed", "invalid");
        return change;
    }
    auto place = Place::open(path);
    if (!place.valid() || !recordChange(&change.touched, place.folder.get(), place.name)) {
        change.result =
            folderResult(path, "failed", fileErrorCode(place.valid() ? errno : place.error));
        return change;
    }
    const int made = Sys::makeDirectoryAt(place.folder.get(), place.name, 0777);
    const int error = made < 0 ? errno : 0;
    if (progress)
        progress();
    if (error == EEXIST) {
        change.result = folderResult(path, "failed", "exists");
        return change;
    }
    const auto facts = identity(place);
    if (error) {
        const bool absent = !facts && nameAbsent(errno);
        change.result =
            folderResult(path, absent ? "failed" : "unknown",
                         absent ? fileErrorCode(error) : QByteArray("unknown"), {}, !absent);
        return change;
    }
    const auto item = statItem(path, mounts, progress);
    const auto entry = item.value("entry").value<Entry>();
    const bool known = facts && facts->type == S_IFDIR && entry.data() && entry.data()->own &&
                       sameFile(*facts, *entry.data()->own);
    if (!known) {
        change.result = folderResult(path, "unknown", "unknown", {}, true);
        return change;
    }
    task->progress(1, 1);
    change.result = folderResult(path, "done", {}, entry, true);
    return change;
}

} // namespace Fio
