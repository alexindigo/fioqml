// SPDX-License-Identifier: LGPL-3.0-or-later
#include "scan.h"
#include "core/kio_readlink.h"
#include "core/kio_stat.h"
#include "core/sys.h"
#include "kio_names.h"
#include "watchsupport.h"
#include <algorithm>
#include <cerrno>
#include <deque>
#include <fcntl.h>
#include <memory>
#include <unistd.h>
#include <utility>

namespace Fio {
namespace {

class Descriptor {
public:
    explicit Descriptor(int fd) : m_fd(fd) {}
    ~Descriptor() {
        if (m_fd >= 0)
            Sys::close(m_fd);
    }
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    int get() const { return m_fd; }
    int release() { return std::exchange(m_fd, -1); }
    void reset(int fd) {
        if (m_fd >= 0)
            Sys::close(m_fd);
        m_fd = fd;
    }

private:
    int m_fd;
};

Location appendBytes(const Location &parent, const QByteArray &name) {
    return Location::fromBytes(parent.bytes() + (parent.isRoot() ? "" : "/") + name);
}

Location descriptorPath(int fd) {
    const auto bytes = Kio::readLink(AT_FDCWD, "/proc/self/fd/" + QByteArray::number(fd));
    return bytes ? Location::fromBytes(*bytes) : Location();
}

bool hasParentStep(const Location &path) { return path.bytes().split('/').contains(".."); }

Location nearestExisting(Location path) {
    for (path = path.parent(); path.valid(); path = path.parent()) {
        Descriptor fd(Sys::open(path.bytes(), O_PATH | O_DIRECTORY | O_CLOEXEC));
        if (fd.get() >= 0)
            return hasParentStep(path) ? descriptorPath(fd.get()) : path;
        if (path.isRoot())
            break;
    }
    return {};
}

std::optional<EntryFacts> readFacts(int fd, const QByteArray &name, int flags) {
    struct statx facts{};
    if (Sys::statAt(fd, name, flags | AT_NO_AUTOMOUNT, Kio::statMask(), &facts) < 0)
        return {};
    return Kio::entryFacts(facts);
}

void reportProgress(const std::function<void()> &progress) {
    if (progress)
        progress();
}

void defer(ScanResult &result, EntryData data, const Location &anchor, QByteArray remainder,
           bool target, int hops, const MountTable::Entries &mounts) {
    data.pending = true;
    const auto mount = MountTable::covering(mounts, anchor);
    data.network = mount && mount->network;
    const QByteArray key = mount ? mount->path : anchor.bytes();
    const auto entry = Entry::fromData(std::move(data));
    result.entries.append(entry);
    auto group = std::find_if(result.deferred.begin(), result.deferred.end(),
                              [&](const auto &item) { return item.key == key; });
    if (group == result.deferred.end()) {
        result.deferred.append({key, {}});
        group = std::prev(result.deferred.end());
    }
    group->entries.append({entry, anchor, std::move(remainder), target, hops});
}

bool differentMount(const MountTable::Entries &mounts, const Location &from, const Location &to) {
    const auto source = MountTable::covering(mounts, from);
    const auto target = MountTable::covering(mounts, to);
    return target && (!source || source->id != target->id);
}

QByteArray remainingPath(const std::deque<QByteArray> &parts) {
    QByteArray result;
    for (const auto &part : parts) {
        if (!result.isEmpty())
            result += '/';
        result += part;
    }
    return result;
}

void prependParts(std::deque<QByteArray> &parts, const QByteArray &path) {
    if (path.endsWith('/'))
        parts.push_front(".");
    const auto added = path.split('/');
    for (auto it = added.crbegin(); it != added.crend(); ++it)
        if (!it->isEmpty())
            parts.push_front(*it);
}

void finishTarget(ScanResult &result, EntryData data, std::optional<EntryFacts> facts) {
    data.target = std::move(facts);
    data.broken = !data.target;
    data.pending = false;
    result.entries.append(Entry::fromData(std::move(data)));
}

// Resolve one mount at a time. A later job can discover another mount through
// a link; it returns another deferred batch rather than blocking the wrong key.
void walkTarget(ScanResult &result, EntryData data, int anchorFd, Location current,
                const QByteArray &remainder, int hops, const MountTable::Entries &mounts,
                const std::function<void()> &progress) {
    Descriptor fd(Sys::duplicate(anchorFd));
    if (fd.get() < 0) {
        finishTarget(result, std::move(data), {});
        return;
    }
    std::deque<QByteArray> parts;
    prependParts(parts, remainder);
    while (!parts.empty()) {
        const auto part = parts.front();
        parts.pop_front();
        if (part == ".") {
            const auto facts = readFacts(fd.get(), "", AT_EMPTY_PATH);
            if (!facts || facts->type != S_IFDIR) {
                finishTarget(result, std::move(data), {});
                return;
            }
            reportProgress(progress);
            continue;
        }
        const auto candidate = part == ".." ? current.parent() : appendBytes(current, part);
        if (differentMount(mounts, current, candidate)) {
            defer(result, std::move(data), candidate, remainingPath(parts), true, hops, mounts);
            return;
        }
        int next = Sys::openAtNoMount(fd.get(), part, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOSYS)
            next = Sys::openAt(fd.get(), part, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) {
            if (errno == EXDEV)
                defer(result, std::move(data), candidate, remainingPath(parts), true, hops, mounts);
            else
                finishTarget(result, std::move(data), {});
            return;
        }
        Descriptor child(next);
        const auto facts = readFacts(child.get(), "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW);
        if (!facts) {
            finishTarget(result, std::move(data), {});
            return;
        }
        if (facts->type == S_IFLNK) {
            if (++hops > 40) {
                finishTarget(result, std::move(data), {});
                return;
            }
            const auto link = Kio::readLink(child.get(), "", facts->size.value_or(0));
            if (!link || link->isEmpty()) {
                finishTarget(result, std::move(data), {});
                return;
            }
            prependParts(parts, *link);
            if (link->startsWith('/')) {
                const Location root("/");
                if (differentMount(mounts, current, root)) {
                    defer(result, std::move(data), root, remainingPath(parts), true, hops, mounts);
                    return;
                }
                fd.reset(Sys::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
                if (fd.get() < 0) {
                    finishTarget(result, std::move(data), {});
                    return;
                }
                current = root;
            }
        } else {
            // Even a final slash requires a directory. Intermediate components
            // likewise must not let file/../name turn into a valid path.
            if ((!parts.empty()) && facts->type != S_IFDIR) {
                finishTarget(result, std::move(data), {});
                return;
            }
            fd.reset(child.release());
            current = candidate;
        }
        reportProgress(progress);
    }
    finishTarget(result, std::move(data), readFacts(fd.get(), "", AT_EMPTY_PATH));
}

std::optional<QList<QByteArray>> readNames(DIR *directory, const ScanOptions &options) {
    QList<QByteArray> result;
    QSet<QByteArray> seen;
    for (;;) {
        errno = 0;
        const auto item =
            options.readNext ? options.readNext(directory) : Sys::readDirectory(directory);
        if (!item)
            return errno ? std::nullopt : std::optional(result);
        const QByteArray name(item->d_name);
        if (Kio::acceptName(name, seen))
            result.append(name);
        reportProgress(options.progress);
    }
}

void scanName(ScanResult &result, int fd, const Location &physicalFolder, const QByteArray &name,
              const MountTable::Entries &mounts, const ScanOptions &options) {
    EntryData data;
    data.location = appendBytes(result.folder, name);
    data.name = name;
    const auto physical = appendBytes(physicalFolder, name);
    const auto mount = MountTable::covering(mounts, physical);
    data.network = mount && mount->network;
    if (mount && mount->path == physical.bytes() && !mount->local) {
        data.mountFolder = true;
        defer(result, std::move(data), physical, {}, false, 0, mounts);
        return;
    }
    data.own = readFacts(fd, name, AT_SYMLINK_NOFOLLOW);
    if (!data.own)
        return; // An entry can vanish while a listing is read.
    if (data.own->type != S_IFLNK) {
        result.entries.append(Entry::fromData(std::move(data)));
        return;
    }
    data.linkText = Kio::readLink(fd, name, data.own->size.value_or(0));
    const auto openTarget = options.openTarget ? options.openTarget : Sys::openAtNoMount;
    Descriptor target(openTarget(fd, name, O_PATH | O_CLOEXEC));
    if (target.get() >= 0) {
        finishTarget(result, std::move(data), readFacts(target.get(), "", AT_EMPTY_PATH));
    } else if (errno == ENOSYS) {
        // No constrained open: every link goes to a separate job. Its walker
        // uses no-follow components and the mount snapshot on old kernels.
        defer(result, std::move(data), physicalFolder, name, true, 0, mounts);
    } else if (errno == EXDEV) {
        walkTarget(result, std::move(data), fd, physicalFolder, name, 0, mounts, options.progress);
    } else {
        finishTarget(result, std::move(data), {});
    }
}

} // namespace

QByteArray scanErrorCode(int error) {
    switch (error) {
    case ENOENT:
        return "missing";
    case EACCES:
    case EPERM:
        return "permission";
    case ENOTDIR:
        return "not-a-folder";
    case ELOOP:
        return "link-loop";
    case ENAMETOOLONG:
        return "name-too-long";
    case ETIMEDOUT:
        return "not-responding";
    case EINVAL:
        return "invalid";
    default:
        return "unavailable";
    }
}

ScanResult scanFolder(const Location &folder, const MountTable::Entries &mounts,
                      const ScanOptions &options) {
    ScanResult result;
    if (!folder.valid()) {
        result.error = {"invalid", folder, {}};
        return result;
    }
    if (options.watch && options.watches && options.hub)
        options.watches->installChain(PathChain::install(
            folder, mounts, *options.hub, options.watches->chainSubscriber, options.progress));
    const int fd = Sys::open(folder.bytes(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        const int error = errno;
        result.error = {scanErrorCode(error), folder, nearestExisting(folder)};
        return result;
    }
    std::unique_ptr<DIR, decltype(&Sys::closeDirectory)> directory(Sys::openDirectory(fd),
                                                                   Sys::closeDirectory);
    if (!directory) {
        const int error = errno;
        Sys::close(fd);
        result.error = {scanErrorCode(error), folder, nearestExisting(folder)};
        return result;
    }
    const auto physicalFolder = descriptorPath(fd);
    if (!physicalFolder.valid()) {
        result.error = {"unavailable", folder, nearestExisting(folder)};
        return result;
    }
    result.folder = hasParentStep(folder) ? physicalFolder : folder;
    result.physicalFolder = physicalFolder;
    result.folderFacts = readFacts(fd, "", AT_EMPTY_PATH);
    if (!options.names.isEmpty() && (!options.expectedFolder || !result.folderFacts ||
                                     options.expectedFolder->device != result.folderFacts->device ||
                                     options.expectedFolder->inode != result.folderFacts->inode)) {
        result.rescan = true;
        return result;
    }
    result.checkedNames = options.names;
    result.watches = options.watches;
    if (options.watch && options.watches && options.hub && watchable(mounts, physicalFolder))
        result.watchAdded = options.watches->installContents(
            options.hub->watch(fd, options.watches->contentsSubscriber));
    if (options.watch && options.addWatch)
        result.watchAdded = options.addWatch(fd);
    result.canWrite = Sys::accessAt(fd, ".", W_OK | X_OK) == 0;
    const auto names = options.names.isEmpty()
                           ? readNames(directory.get(), options)
                           : std::optional<QList<QByteArray>>(options.names.values());
    if (!names) {
        result.error = {scanErrorCode(errno), folder, result.folder};
        return result;
    }
    for (const auto &name : *names) {
        scanName(result, fd, physicalFolder, name, mounts, options);
        reportProgress(options.progress);
    }
    return result;
}

ScanResult scanDeferred(const DeferredScan &scan, const MountTable::Entries &mounts,
                        const std::function<void()> &progress) {
    ScanResult result;
    for (const auto &pending : scan.entries) {
        auto data = *pending.entry.data();
        data.pending = false;
        Descriptor fd(Sys::open(pending.anchor.bytes(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        if (pending.target) {
            if (fd.get() < 0)
                finishTarget(result, std::move(data), {});
            else
                walkTarget(result, std::move(data), fd.get(), pending.anchor, pending.remainder,
                           pending.hops, mounts, progress);
        } else {
            data.own = fd.get() >= 0 ? readFacts(fd.get(), "", AT_EMPTY_PATH) : std::nullopt;
            data.mountFolder = !data.own;
            result.entries.append(Entry::fromData(std::move(data)));
        }
        reportProgress(progress);
    }
    return result;
}

} // namespace Fio
