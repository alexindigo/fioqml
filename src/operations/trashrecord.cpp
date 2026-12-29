// SPDX-License-Identifier: LGPL-3.0-or-later
#include "trashrecord.h"
#include "core/kio_stat.h"
#include "core/sys.h"
#include <cerrno>
#include <fcntl.h>

namespace Fio {
namespace {

QByteArray bytePrefix(const QByteArray &bytes, qsizetype limit) {
    if (limit >= bytes.size())
        return bytes;
    limit = std::max<qsizetype>(0, limit);
    // Invalid UTF-8 is a byte name, not text. Never rewrite those bytes.
    if (QString::fromUtf8(bytes).toUtf8() == bytes)
        while (limit > 0 && (uchar(bytes[limit]) & 0xc0) == 0x80)
            --limit;
    return bytes.first(limit);
}

int writeRecordBytes(int fd, const QByteArray &bytes, const ChangePool::Progress &progress) {
    qsizetype done = 0;
    while (done < bytes.size()) {
        const auto count = Sys::write(fd, bytes.constData() + done, size_t(bytes.size() - done));
        const int error = errno;
        if (progress)
            progress();
        errno = error;
        if (count < 0 && error == EINTR)
            continue;
        if (count <= 0)
            return count < 0 ? error : EIO;
        done += count;
    }
    return 0;
}

} // namespace

QByteArray trashName(const QByteArray &name, quint64 number) {
    constexpr qsizetype limit = 255 - 10; // ".trashinfo"
    const auto numbered = number > 1 ? "." + QByteArray::number(number) : QByteArray();
    const auto dot = name.lastIndexOf('.');
    const auto extension = dot > 0 ? name.mid(dot) : QByteArray();
    if (extension.size() + numbered.size() < limit)
        return bytePrefix(extension.isEmpty() ? name : name.first(dot),
                          limit - extension.size() - numbered.size()) +
               numbered + extension;
    return bytePrefix(name, limit - numbered.size()) + numbered;
}

TrashRecord writeTrashRecord(const TrashFolders &folders, const QByteArray &name,
                             const QByteArray &contents, const ChangePool::Progress &progress) {
    TrashRecord result;
    result.place.location = appendName(appendName(folders.location, "info"), name + ".trashinfo");
    result.place.name = name + ".trashinfo";
    result.place.folder = Descriptor(Sys::duplicate(folders.info.get()));
    if (!result.place.valid()) {
        result.error = errno;
        return result;
    }
    Descriptor file(Sys::createAt(folders.info.get(), result.place.name,
                                  O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (file.get() < 0) {
        result.error = errno;
        return result;
    }
    constexpr unsigned mask = STATX_TYPE | STATX_MODE | STATX_INO | STATX_CTIME;
    auto facts = freshFacts(file.get(), "", AT_EMPTY_PATH, mask);
    if (!facts)
        facts = freshFacts(file.get(), "", AT_EMPTY_PATH, mask);
    if (!facts) {
        result.error = errno;
        return result;
    }
    result.own = Kio::entryFacts(*facts);
    result.pin = Descriptor(Sys::duplicate(file.get()));
    if (result.pin.get() < 0) {
        result.error = errno;
        // Retain the writer as the pin, even though no checked write/close took place.
        result.pin = std::move(file);
        return result;
    }
    if (folders.otherWritable && !(facts->stx_mode & 0066)) {
        result.unsuitable = true;
        result.error = EACCES;
    }
    if (!result.error)
        result.error = writeRecordBytes(file.get(), contents, progress);
    if (!result.error && Sys::sync(file.get()) < 0)
        result.error = errno;
    const int closed = Sys::close(file.release());
    if (!result.error && closed < 0)
        result.error = errno;
    result.ready = !result.error;
    return result;
}

int trashRecordError(const TrashRecord &record) {
    if (!record.own || record.pin.get() < 0)
        return record.error ? record.error : ESTALE;
    const auto own = openedIdentity(record.pin.get());
    if (!own)
        return errno;
    const auto current = identity(record.place);
    if (!current)
        return errno;
    return sameFile(*own, *record.own) && sameFile(*current, *own) ? 0 : ESTALE;
}
int removeTrashRecord(const TrashRecord &record) {
    const auto current = identity(record.place);
    if (!current && errno == ENOENT)
        return 0;
    if (!current)
        return errno;
    const int ownershipError = trashRecordError(record);
    if (ownershipError)
        return ownershipError;
    const int removed = Sys::unlinkAt(record.place.folder.get(), record.place.name);
    const int error = removed < 0 ? errno : 0;
    if (!canReconcileNames(record.place, record.place, error))
        return error ? error : EIO;
    const auto remaining = identity(record.place);
    if (!remaining && errno == ENOENT)
        return 0;
    return error ? error : remaining ? ESTALE : errno;
}

} // namespace Fio
