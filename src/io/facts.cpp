// SPDX-License-Identifier: LGPL-3.0-or-later
#include "facts.h"
#include "core/kio_readlink.h"
#include "core/kio_stat.h"
#include "core/operationresult.h"
#include "core/place.h"
#include "core/sys.h"
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace Fio {
namespace {

template <typename Work> auto readStep(const ReadPool::Progress &progress, Work work) {
    auto result = work();
    const int error = errno;
    if (progress)
        progress();
    errno = error;
    return result;
}

QString fileKind(quint16 type) {
    switch (type) {
    case S_IFREG:
        return "file";
    case S_IFDIR:
        return "folder";
    case S_IFLNK:
        return "link";
    default:
        return "other";
    }
}

Location nearestParent(Location path, const ReadPool::Progress &progress) {
    for (path = path.parent(); path.valid(); path = path.parent()) {
        Descriptor fd(readStep(
            progress, [&] { return Sys::open(path.bytes(), O_PATH | O_DIRECTORY | O_CLOEXEC); }));
        if (fd.get() >= 0)
            return readStep(progress, [&] { return descriptorLocation(fd.get()); });
        if (path.isRoot())
            break;
    }
    return {};
}

QVariantMap resolved(const Location &real, bool exists) {
    return operationResult("done", {}, {},
                           {{"real", QVariant::fromValue(real)},
                            {"exists", exists},
                            {"parentExists", true},
                            {"nearestExisting", QVariant::fromValue(real.parent())}});
}

QVariantMap resolveFailure(const Location &path, int error, const ReadPool::Progress &progress) {
    return operationResult(
        "failed", fileErrorCode(error), path,
        {{"real", QVariant::fromValue(Location())},
         {"exists", false},
         {"parentExists", false},
         {"nearestExisting", QVariant::fromValue(nearestParent(path, progress))}});
}

bool accessible(int fd, int mode, const ReadPool::Progress &progress) {
    if (fd < 0)
        return false;
    return readStep(progress, [&] {
               return Sys::accessAt(AT_FDCWD, "/proc/self/fd/" + QByteArray::number(fd), mode);
           }) == 0;
}

QVariantMap entryItem(EntryData data, int parentFd, int targetFd, const MountTable::Entries &mounts,
                      const ReadPool::Progress &progress) {
    const auto physical = readStep(progress, [&] {
        return targetFd >= 0 ? descriptorLocation(targetFd)
                             : appendName(descriptorLocation(parentFd), data.name);
    });
    const auto mount = MountTable::covering(mounts, physical);
    data.network = mount && mount->network;
    const auto entry = Entry::fromData(std::move(data));
    const auto own = entry.data()->own;
    const auto target = entry.data()->target;
    return {{"entry", QVariant::fromValue(entry)},
            {"location", QVariant::fromValue(entry.location())},
            {"exists", true},
            {"isLink", entry.isLink()},
            {"isBroken", entry.isBroken()},
            {"kind", fileKind(own->type)},
            {"targetKind", entry.isLink() && target ? fileKind(target->type) : QString()},
            {"size", entry.size()},
            {"modified", entry.modified()},
            {"readable", accessible(targetFd, R_OK, progress)},
            {"writable", accessible(targetFd, W_OK, progress)},
            {"searchable", accessible(targetFd, X_OK, progress)},
            {"isNetwork", entry.isNetwork()},
            {"code", QString()}};
}

} // namespace

QVariantMap statItem(const Location &path, const MountTable::Entries &mounts,
                     const ReadPool::Progress &progress) {
    auto place = readStep(progress, [&] { return Place::open(path); });
    if (!place.valid())
        return itemFailure(path, fileErrorCode(place.error));
    const auto own = readStep(progress, [&] {
        return freshFacts(place.folder.get(), place.name, AT_SYMLINK_NOFOLLOW, Kio::statMask());
    });
    if (!own)
        return itemFailure(path, errno == ENOENT ? QByteArray() : fileErrorCode(errno));
    EntryData data;
    data.location = path;
    data.name = path.isRoot() ? QByteArray() : place.name;
    data.own = Kio::entryFacts(*own);
    Descriptor target(readStep(
        progress, [&] { return Sys::openAt(place.folder.get(), place.name, O_PATH | O_CLOEXEC); }));
    if (target.get() < 0) {
        const int error = errno;
        if (data.own->type != S_IFLNK || (error != ENOENT && error != ENOTDIR))
            return itemFailure(path, fileErrorCode(error));
        data.broken = true;
    } else {
        const auto facts = readStep(
            progress, [&] { return freshFacts(target.get(), "", AT_EMPTY_PATH, Kio::statMask()); });
        if (!facts)
            return itemFailure(path, fileErrorCode(errno));
        if (data.own->type == S_IFLNK)
            data.target = Kio::entryFacts(*facts);
        else
            data.own = Kio::entryFacts(*facts);
    }
    return entryItem(std::move(data), place.folder.get(), target.get(), mounts, progress);
}

QVariantMap resolvePath(const Location &path, const ReadPool::Progress &progress) {
    if (!path.valid())
        return resolveFailure(path, EINVAL, progress);
    auto current = path;
    for (int hops = 0; hops <= 40; ++hops) {
        Descriptor fd(
            readStep(progress, [&] { return Sys::open(current.bytes(), O_PATH | O_CLOEXEC); }));
        if (fd.get() >= 0) {
            const auto real = readStep(progress, [&] { return descriptorLocation(fd.get()); });
            return real.valid() ? resolved(real, true) : resolveFailure(current, EIO, progress);
        }
        const int error = errno;
        if (error != ENOENT)
            return resolveFailure(current, error, progress);
        auto place = readStep(progress, [&] { return Place::open(current); });
        if (!place.valid())
            return resolveFailure(current, place.error, progress);
        const auto realParent =
            readStep(progress, [&] { return descriptorLocation(place.folder.get()); });
        if (!realParent.valid())
            return resolveFailure(current, EIO, progress);
        const auto own = readStep(progress, [&] {
            return freshFacts(place.folder.get(), place.name, AT_SYMLINK_NOFOLLOW,
                              STATX_TYPE | STATX_SIZE);
        });
        if (!own) {
            const int lookupError = errno;
            return lookupError == ENOENT ? resolved(appendName(realParent, place.name), false)
                                         : resolveFailure(current, lookupError, progress);
        }
        if ((own->stx_mode & S_IFMT) != S_IFLNK)
            return resolveFailure(current, ENOENT, progress);
        const auto link = readStep(
            progress, [&] { return Kio::readLink(place.folder.get(), place.name, own->stx_size); });
        if (!link)
            return resolveFailure(current, errno, progress);
        current =
            link->startsWith('/') ? Location::fromBytes(*link) : appendName(realParent, *link);
    }
    return resolveFailure(current, ELOOP, progress);
}

} // namespace Fio
