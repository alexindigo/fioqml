// SPDX-License-Identifier: LGPL-3.0-or-later
#include "trashfolders.h"
#include "core/reconcile.h"
#include "core/sys.h"
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace Fio {
namespace {

void trashProgress(const ChangePool::Progress &progress) {
    const int error = errno;
    if (progress)
        progress();
    errno = error;
}

Descriptor trashDirectory(int parent, const QByteArray &name, bool follow = false) {
    const int flags = O_PATH | O_DIRECTORY | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW);
    Descriptor result(Sys::openAt(parent, name, flags));
    if (result.get() < 0 && errno == ENOENT) {
        if (Sys::makeDirectoryAt(parent, name, 0700) < 0 && errno != EEXIST)
            return Descriptor();
        result = Descriptor(Sys::openAt(parent, name, flags));
    }
    return result;
}

bool privateTrashFolder(int fd, bool &otherWritable) {
    const auto facts = freshFacts(fd, "", AT_EMPTY_PATH, STATX_TYPE | STATX_MODE | STATX_UID);
    if (!facts || (facts->stx_mode & S_IFMT) != S_IFDIR || facts->stx_uid != ::getuid())
        return false;
    otherWritable |= (facts->stx_mode & 0022) != 0;
    return true;
}

TrashFolders trashChildren(Descriptor root, const Location &top) {
    TrashFolders result;
    result.root = std::move(root);
    result.top = top;
    if (result.root.get() < 0 || !privateTrashFolder(result.root.get(), result.otherWritable))
        return {};
    result.location = descriptorLocation(result.root.get());
    if (!result.location.valid())
        return {};
    result.files = trashDirectory(result.root.get(), "files");
    result.info = trashDirectory(result.root.get(), "info");
    if (result.files.get() < 0 || result.info.get() < 0 ||
        !privateTrashFolder(result.files.get(), result.otherWritable) ||
        !privateTrashFolder(result.info.get(), result.otherWritable))
        return {};
    return result;
}

} // namespace

bool TrashFolders::valid() const { return root.get() >= 0 && files.get() >= 0 && info.get() >= 0; }

std::optional<MountTable::Entries> trashMounts(const ChangePool::Progress &progress) {
    Descriptor file(Sys::open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC));
    if (file.get() < 0)
        return {};
    QByteArray bytes;
    char buffer[8192];
    for (;;) {
        const auto count = Sys::read(file.get(), buffer, sizeof(buffer));
        trashProgress(progress);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            return {};
        if (!count)
            break;
        bytes.append(buffer, count);
    }
    if (Sys::close(file.release()) < 0)
        return {};
    const auto mounts = MountTable::parse(bytes);
    if (mounts.isEmpty()) {
        errno = EIO;
        return {};
    }
    return mounts;
}
std::optional<quint64> descriptorMount(int fd) {
    const auto facts = freshFacts(fd, "", AT_EMPTY_PATH, STATX_MNT_ID);
    return facts ? std::optional(facts->stx_mnt_id) : std::nullopt;
}
bool pathInside(const Location &path, const Location &folder) {
    return path.valid() && folder.valid() &&
           (path == folder ||
            path.bytes().startsWith(folder.bytes() + (folder.isRoot() ? "" : "/")));
}
bool hasMountInside(const MountTable::Entries &mounts, const Location &path) {
    for (const auto &mount : mounts)
        if (pathInside(Location::fromBytes(mount.path), path))
            return true;
    return false;
}
std::optional<Mount> mountById(const MountTable::Entries &mounts, quint64 id) {
    for (const auto &mount : mounts)
        if (quint64(mount.id) == id)
            return mount;
    return {};
}
Location homeTrashLocation() {
    const auto home = qgetenv("HOME");
    if (!home.startsWith('/'))
        return {};
    auto data = qgetenv("XDG_DATA_HOME");
    if (!data.startsWith('/'))
        data = home + "/.local/share";
    return appendName(Location::fromBytes(data), "Trash");
}
Location realHomeTrash(const Location &home) {
    QList<QByteArray> missing;
    for (auto path = home; path.valid(); path = path.parent()) {
        Descriptor folder(Sys::open(path.bytes(), O_PATH | O_DIRECTORY | O_CLOEXEC));
        if (folder.get() >= 0) {
            auto real = descriptorLocation(folder.get());
            if (!real.valid())
                break;
            for (const auto &name : missing)
                real = appendName(real, name);
            return real;
        }
        if (errno != ENOENT || path.isRoot())
            break;
        missing.prepend(path.bytes().mid(path.bytes().lastIndexOf('/') + 1));
    }
    return home;
}
TrashFolders openHomeTrash(const Location &home, const ChangePool::Progress &progress) {
    if (!home.valid())
        return {};
    Descriptor parent(Sys::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (parent.get() < 0)
        return {};
    for (const auto &name : home.bytes().split('/')) {
        if (name.isEmpty())
            continue;
        auto next = trashDirectory(parent.get(), name, true);
        trashProgress(progress);
        if (next.get() < 0)
            return {};
        parent = std::move(next);
    }
    return trashChildren(std::move(parent), {});
}
TrashFolders openMountTrash(const Location &top) {
    Descriptor parent(Sys::open(top.bytes(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (parent.get() < 0)
        return {};
    const auto uid = QByteArray::number(::getuid());
    Descriptor shared(
        Sys::openAt(parent.get(), ".Trash", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (shared.get() >= 0) {
        const auto facts = freshFacts(shared.get(), "", AT_EMPTY_PATH, STATX_TYPE | STATX_MODE);
        if (facts && (facts->stx_mode & S_ISVTX)) {
            auto result = trashChildren(trashDirectory(shared.get(), uid), top);
            if (result.valid())
                return result;
        }
    }
    return trashChildren(trashDirectory(parent.get(), ".Trash-" + uid), top);
}
bool insideTrash(const Location &path, const Location &home, const Location &top) {
    return pathInside(path, home) || pathInside(home, path) ||
           pathInside(path, appendName(top, ".Trash")) ||
           pathInside(path, appendName(top, ".Trash-" + QByteArray::number(::getuid())));
}

TrashAncestry trashAncestry(int folder, const Location &home, const Location &top) {
    QList<EntryFacts> roots;
    const QList<Location> paths{
        home, top.valid() ? appendName(top, ".Trash") : Location(),
        top.valid() ? appendName(top, ".Trash-" + QByteArray::number(::getuid())) : Location()};
    for (const auto &path : paths) {
        if (!path.valid())
            continue;
        const int flags = O_PATH | O_DIRECTORY | O_CLOEXEC | (path == home ? 0 : O_NOFOLLOW);
        Descriptor root(Sys::open(path.bytes(), flags));
        if (root.get() < 0) {
            if (errno == ENOENT || errno == ENOTDIR)
                continue;
            return {false, errno};
        }
        const auto facts = openedIdentity(root.get());
        if (!facts)
            return {false, errno};
        roots.append(*facts);
    }
    Descriptor current(Sys::duplicate(folder));
    if (current.get() < 0)
        return {false, errno};
    auto facts = openedIdentity(current.get());
    if (!facts)
        return {false, errno};
    for (;;) {
        for (const auto &root : roots)
            if (sameFile(*facts, root))
                return {true};
        Descriptor parent(
            Sys::openAt(current.get(), "..", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (parent.get() < 0)
            return {false, errno};
        const auto above = openedIdentity(parent.get());
        if (!above)
            return {false, errno};
        if (sameFile(*facts, *above))
            return {};
        current = std::move(parent);
        facts = above;
    }
}

} // namespace Fio
