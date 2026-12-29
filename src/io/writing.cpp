// SPDX-License-Identifier: LGPL-3.0-or-later
#include "writing.h"
#include "core/kio_readlink.h"
#include "core/kio_stat.h"
#include "core/operationresult.h"
#include "core/place.h"
#include "core/reconcile.h"
#include "core/sys.h"
#include "operations/renamenoreplace.h"
#include <QJSValue>
#include <QStringEncoder>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <fcntl.h>
#include <sys/file.h>
#include <thread>

namespace Fio {
namespace {

constexpr unsigned targetMask =
    STATX_TYPE | STATX_MODE | STATX_INO | STATX_SIZE | STATX_MTIME | STATX_CTIME;

template <typename Work> auto changeStep(const ChangePool::Progress &progress, Work work) {
    auto result = work();
    const int error = errno;
    if (progress)
        progress();
    errno = error;
    return result;
}

QVariant unbox(const QVariant &value) {
    return value.metaType() == QMetaType::fromType<QJSValue>() ? value.value<QJSValue>().toVariant()
                                                               : value;
}

std::optional<mode_t> writeMode(const QVariant &value) {
    const auto number = unbox(value);
    switch (number.typeId()) {
    case QMetaType::Int:
    case QMetaType::UInt:
    case QMetaType::LongLong:
    case QMetaType::ULongLong:
    case QMetaType::Double:
    case QMetaType::Float:
        break;
    default:
        return {};
    }
    const double mode = number.toDouble();
    if (!std::isfinite(mode) || mode < 0 || mode > 07777 || std::floor(mode) != mode)
        return {};
    return mode_t(mode);
}

QVariantMap writeFailure(const Location &path, const QByteArray &code) {
    return operationResult("failed", code, path);
}

std::optional<struct statx> targetFacts(const Place &place) {
    if (!freshFacts(place.folder.get(), "", AT_EMPTY_PATH, STATX_TYPE | STATX_INO))
        return {};
    return freshFacts(place.folder.get(), place.name, AT_SYMLINK_NOFOLLOW, targetMask);
}

Place writeTarget(const Location &path) {
    auto place = Place::open(path);
    for (int hops = 0; place.valid(); ++hops) {
        const auto facts = targetFacts(place);
        if (!facts) {
            if (errno != ENOENT)
                place.error = errno;
            return place;
        }
        if ((facts->stx_mode & S_IFMT) != S_IFLNK)
            return place;
        if (hops == 40) {
            place.error = ELOOP;
            return place;
        }
        Descriptor link(
            Sys::openAt(place.folder.get(), place.name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
        if (link.get() < 0) {
            place.error = errno;
            return place;
        }
        const auto text = Kio::readLink(link.get(), "", facts->stx_size);
        if (!text) {
            place.error = errno;
            return place;
        }
        const auto parent = descriptorLocation(place.folder.get());
        if (!parent.valid()) {
            place.error = errno;
            return place;
        }
        place = Place::open(text->startsWith('/') ? Location::fromBytes(*text)
                                                  : appendName(parent, *text));
    }
    return place;
}

struct LockFile {
    Descriptor file;
    int error = 0;
    bool cancelled = false;
};

LockFile lockFile(const Location &path, const std::shared_ptr<Task> &task,
                  const ChangePool::Progress &progress, QList<FolderChange> *touched) {
    LockFile result;
    if (!path.valid())
        return result;
    auto place = changeStep(progress, [&] { return Place::open(path); });
    if (!place.valid()) {
        result.error = place.error;
        return result;
    }
    if (!changeStep(progress,
                    [&] { return recordChange(touched, place.folder.get(), place.name); })) {
        result.error = errno;
        return result;
    }
    result.file = Descriptor(changeStep(progress, [&] {
        return Sys::createAt(place.folder.get(), place.name,
                             O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    }));
    if (result.file.get() < 0) {
        result.error = errno;
        return result;
    }
    // Never lock a device or a pipe supplied under the lock name.
    const auto facts = changeStep(progress, [&] { return openedIdentity(result.file.get()); });
    if (!facts || facts->type != S_IFREG) {
        result.error = facts ? EINVAL : errno;
        return result;
    }
    while (!task->cancelled()) {
        const auto locked = Sys::lock(result.file.get(), LOCK_EX | LOCK_NB);
        const int error = errno;
        if (!locked) {
            if (progress)
                progress();
            return result;
        }
        if (error != EAGAIN && error != EWOULDBLOCK && error != EINTR) {
            result.error = error;
            return result;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    result.cancelled = true;
    return result;
}

std::optional<QByteArray> temporaryName() {
    QByteArray bytes(8, Qt::Uninitialized);
    qsizetype done = 0;
    while (done < bytes.size()) {
        const auto count = Sys::random(bytes.data() + done, size_t(bytes.size() - done));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            if (!count)
                errno = EIO;
            return {};
        }
        done += count;
    }
    return ".fio-" + bytes.toHex();
}

Place namedPlace(const Place &target, const QByteArray &name) {
    Place place;
    place.folder = Descriptor(Sys::duplicate(target.folder.get()));
    place.error = place.valid() ? 0 : errno;
    place.name = name;
    place.location = appendName(target.location.parent(), name);
    return place;
}

void nameLeftover(QVariantMap &result, const Place &place) {
    const auto facts = identity(place);
    if (facts || errno != ENOENT)
        result.insert("places", QVariantList{QVariant::fromValue(place.location)});
}

// The still-open inode prevents reuse. A failed unlink is observed, never retried blindly.
void cleanTemporary(QVariantMap &result, const Place &place, int pinned) {
    const auto own = openedIdentity(pinned);
    const auto atName = identity(place);
    if (!atName && errno == ENOENT)
        return;
    if (own && atName && sameFile(*own, *atName))
        Sys::unlinkAt(place.folder.get(), place.name);
    nameLeftover(result, place);
}

int writePieces(int fd, QByteArrayView bytes, const std::shared_ptr<Task> &task,
                const ChangePool::Progress &progress) {
    qsizetype done = 0;
    while (done < bytes.size()) {
        if (task->cancelled())
            return ECANCELED;
        const auto count = changeStep(progress, [&] {
            return Sys::write(fd, bytes.data() + done,
                              size_t(std::min<qsizetype>(bytes.size() - done, 1024 * 1024)));
        });
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return count < 0 ? errno : EIO;
        done += count;
    }
    return 0;
}

QVariantMap cancelledOrFailed(const Location &path, int error) {
    return error == ECANCELED ? operationResult("cancelled")
                              : writeFailure(path, fileErrorCode(error));
}

bool revisionMatches(const std::optional<struct statx> &facts, const WriteRequest &request) {
    const auto revision = facts ? Revision::fromStat(*facts) : std::optional(Revision::absent());
    return !request.revision || (revision && *revision == *request.revision);
}

bool installedWrite(const RenameResult &swapped, const Place &target, const EntryFacts &own,
                    const ChangePool::Progress &progress) {
    if (swapped.places == Reconciled::New || swapped.places == Reconciled::Both)
        return true;
    if (!swapped.attempted || swapped.places != Reconciled::Unknown)
        return false;
    // Not knowing the old name must not hide a confirmed save at the target.
    const auto next = changeStep(progress, [&] { return identity(target); });
    return next && sameFile(*next, own);
}

std::optional<struct statx> createdFileFacts(int fd) {
    return freshFacts(fd, "", AT_EMPTY_PATH, STATX_TYPE | STATX_MODE | STATX_INO | STATX_CTIME);
}

std::optional<struct statx> installedFacts(int fd, const ChangePool::Progress &progress) {
    auto facts =
        changeStep(progress, [&] { return freshFacts(fd, "", AT_EMPTY_PATH, targetMask); });
    if (!facts)
        facts = changeStep(progress, [&] { return freshFacts(fd, "", AT_EMPTY_PATH, targetMask); });
    return facts;
}

QVariantMap syncWritten(const Place &target, int pinned, const ChangePool::Progress &progress) {
    QVariantMap fields{{"durable", false}};
    const auto facts = installedFacts(pinned, progress);
    int error = facts ? 0 : errno;
    Location failedAt = error ? target.location : Location();
    if (facts)
        fields.insert("revision", QVariant::fromValue(*Revision::fromStat(*facts)));
    Descriptor folder(changeStep(progress, [&] {
        return Sys::openAt(target.folder.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    }));
    const bool durable =
        folder.get() >= 0 && changeStep(progress, [&] { return Sys::sync(folder.get()); }) == 0;
    fields.insert("durable", durable);
    if (!durable && !error) {
        error = errno;
        failedAt = target.location.parent();
    }
    return operationResult("done", error ? fileErrorCode(error) : QByteArray(), failedAt,
                           std::move(fields));
}

} // namespace

WriteRequest writeRequest(const QVariant &path, const QVariant &data, const QVariantMap &options) {
    WriteRequest result;
    result.path = itemLocation(path);
    if (!result.path.valid())
        return result;
    const auto value = unbox(data);
    if (value.metaType() == QMetaType::fromType<QString>()) {
        QStringEncoder encoder(QStringEncoder::Utf8, QStringEncoder::Flag::Stateless);
        result.data = encoder(value.toString());
        if (encoder.hasError())
            return result;
    } else if (value.metaType() == QMetaType::fromType<QByteArray>()) {
        result.data = value.toByteArray();
    } else {
        return result;
    }
    if (options.contains("ifRevision")) {
        const auto revision = unbox(options.value("ifRevision"));
        if (revision.metaType() != QMetaType::fromType<Revision>() ||
            !revision.value<Revision>().valid())
            return result;
        result.revision = revision.value<Revision>();
    }
    if (options.contains("lockFile")) {
        result.lock = itemLocation(options.value("lockFile"));
        if (!result.lock.valid())
            return result;
    }
    if (options.contains("mode")) {
        const auto mode = writeMode(options.value("mode"));
        if (!mode)
            return result;
        result.mode = *mode;
    }
    result.valid = true;
    return result;
}

QVariantMap writeAtomic(const WriteRequest &request, const std::shared_ptr<Task> &task,
                        const ChangePool::Progress &progress, QList<FolderChange> *touched) {
    if (!request.valid)
        return writeFailure(request.path, "invalid");
    if (task->cancelled())
        return operationResult("cancelled");
    auto lock = lockFile(request.lock, task, progress, touched);
    if (lock.cancelled)
        return operationResult("cancelled");
    if (lock.error)
        return writeFailure(request.lock, fileErrorCode(lock.error));
    auto target = changeStep(progress, [&] { return writeTarget(request.path); });
    if (!target.valid() || target.error)
        return writeFailure(request.path, fileErrorCode(target.error));
    const auto before = changeStep(progress, [&] { return targetFacts(target); });
    if (!before && errno != ENOENT)
        return writeFailure(request.path, fileErrorCode(errno));
    if (before && (before->stx_mode & S_IFMT) != S_IFREG)
        return writeFailure(request.path, "not-a-file");
    if (!revisionMatches(before, request))
        return writeFailure(request.path, "changed");
    if (!changeStep(progress,
                    [&] { return recordChange(touched, target.folder.get(), target.name); }))
        return writeFailure(request.path, fileErrorCode(errno));
    const auto name = changeStep(progress, temporaryName);
    if (!name)
        return writeFailure(request.path, fileErrorCode(errno));
    auto temporary = changeStep(progress, [&] { return namedPlace(target, *name); });
    if (!temporary.valid())
        return writeFailure(request.path, fileErrorCode(temporary.error));
    if (!changeStep(progress,
                    [&] { return recordChange(touched, target.folder.get(), temporary.name); }))
        return writeFailure(request.path, fileErrorCode(errno));
    Descriptor file(changeStep(progress, [&] {
        return Sys::createAt(temporary.folder.get(), temporary.name,
                             O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    }));
    if (file.get() < 0) {
        auto result = writeFailure(request.path, fileErrorCode(errno));
        nameLeftover(result, temporary);
        return result;
    }
    auto created = changeStep(progress, [&] { return createdFileFacts(file.get()); });
    if (!created)
        created = changeStep(progress, [&] { return createdFileFacts(file.get()); });
    if (!created) {
        auto result = writeFailure(request.path, fileErrorCode(errno));
        nameLeftover(result, temporary);
        return result;
    }
    const auto own = Kio::entryFacts(*created);
    const bool keepsPermissions = (created->stx_mode & 07777) == 0600;
    Descriptor pin(changeStep(progress, [&] { return Sys::duplicate(file.get()); }));
    if (pin.get() < 0) {
        auto result = writeFailure(request.path, fileErrorCode(errno));
        cleanTemporary(result, temporary, file.get());
        return result;
    }
    int error = writePieces(file.get(), request.data, task, progress);
    if (!error && keepsPermissions &&
        changeStep(progress, [&] {
            return Sys::permissions(file.get(),
                                    before ? mode_t(before->stx_mode & 07777) : request.mode);
        }) < 0)
        error = errno;
    if (!error && changeStep(progress, [&] { return Sys::sync(file.get()); }) < 0)
        error = errno;
    // close exactly once, even when it reports an error. pin remains open for cleanup.
    const int closed = changeStep(progress, [&] { return Sys::close(file.release()); });
    if (!error && closed < 0)
        error = errno;
    if (!error && task->cancelled())
        error = ECANCELED;
    if (error) {
        auto result = cancelledOrFailed(request.path, error);
        cleanTemporary(result, temporary, pin.get());
        return result;
    }
    const auto current = changeStep(progress, [&] { return targetFacts(target); });
    if ((!current && errno != ENOENT) || !revisionMatches(current, request) ||
        (current && (current->stx_mode & S_IFMT) != S_IFREG)) {
        auto result =
            writeFailure(request.path, !current && errno != ENOENT ? fileErrorCode(errno)
                                                                   : QByteArray("changed"));
        cleanTemporary(result, temporary, pin.get());
        return result;
    }
    if (task->cancelled()) {
        auto result = operationResult("cancelled");
        cleanTemporary(result, temporary, pin.get());
        return result;
    }
    RenameResult swapped;
    if (!before || (request.revision && *request.revision == Revision::absent())) {
        swapped = changeStep(progress, [&] { return renameNoReplace(pin, temporary, target); });
    } else {
        const auto atTemporary = changeStep(progress, [&] { return identity(temporary); });
        if (!atTemporary || !sameFile(*atTemporary, own)) {
            auto result = writeFailure(request.path,
                                       atTemporary ? QByteArray("changed") : fileErrorCode(errno));
            cleanTemporary(result, temporary, pin.get());
            return result;
        }
        const auto renamed = changeStep(progress, [&] {
            return Sys::renameAt(temporary.folder.get(), temporary.name, target.folder.get(),
                                 target.name);
        });
        const int renameError = renamed < 0 ? errno : 0;
        swapped = {renameError
                       ? changeStep(progress, [&] { return reconcile(temporary, target, own); })
                       : Reconciled::New,
                   renameError, true};
    }
    if (!installedWrite(swapped, target, own, progress)) {
        const bool untouched = !swapped.attempted || swapped.places == Reconciled::Old;
        auto result =
            writeFailure(request.path, !untouched                ? QByteArray("unknown")
                                       : swapped.error == ESTALE ? QByteArray("changed")
                                                                 : fileErrorCode(swapped.error));
        if (untouched)
            cleanTemporary(result, temporary, pin.get());
        else
            nameLeftover(result, temporary);
        return result;
    }
    auto result = syncWritten(target, pin.get(), progress);
    if (swapped.places == Reconciled::Both || swapped.places == Reconciled::Unknown)
        nameLeftover(result, temporary);
    task->progress(1, 1);
    return result;
}

QVariantMap makePath(const Location &path, const std::shared_ptr<Task> &task,
                     const ChangePool::Progress &progress, QList<FolderChange> *touched) {
    if (!path.valid())
        return writeFailure(path, "invalid");
    Descriptor folder(
        changeStep(progress, [&] { return Sys::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC); }));
    if (folder.get() < 0)
        return writeFailure(path, fileErrorCode(errno));
    const auto names = path.bytes().split('/');
    for (const auto &name : names) {
        if (name.isEmpty())
            continue;
        if (task->cancelled())
            return operationResult("cancelled");
        Descriptor next(changeStep(progress, [&] {
            return Sys::openAt(folder.get(), name, O_PATH | O_DIRECTORY | O_CLOEXEC);
        }));
        if (next.get() < 0) {
            if (errno != ENOENT)
                return writeFailure(path, fileErrorCode(errno));
            if (!changeStep(progress, [&] { return recordChange(touched, folder.get(), name); }))
                return writeFailure(path, fileErrorCode(errno));
            const auto made = changeStep(
                progress, [&] { return Sys::makeDirectoryAt(folder.get(), name, 0777); });
            const int error = made < 0 ? errno : 0;
            next = Descriptor(changeStep(progress, [&] {
                return Sys::openAt(folder.get(), name, O_PATH | O_DIRECTORY | O_CLOEXEC);
            }));
            if (next.get() < 0)
                return writeFailure(path, fileErrorCode(error ? error : errno));
        }
        folder = std::move(next);
    }
    const auto real = changeStep(progress, [&] { return descriptorLocation(folder.get()); });
    if (!real.valid())
        return writeFailure(path, fileErrorCode(errno));
    task->progress(1, 1);
    return operationResult("done", {}, {}, {{"real", QVariant::fromValue(real)}});
}

} // namespace Fio
