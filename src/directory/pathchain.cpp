// SPDX-License-Identifier: LGPL-3.0-or-later
#include "pathchain.h"
#include "core/kio_readlink.h"
#include "core/sys.h"
#include "watchsupport.h"
#include <QHash>
#include <algorithm>
#include <cerrno>
#include <deque>
#include <fcntl.h>

namespace Fio {
namespace {

Location appendName(const Location &parent, const QByteArray &name) {
    return Location::fromBytes(parent.bytes() + (parent.isRoot() ? "" : "/") + name);
}

void addEdges(QHash<Location, QSet<QByteArray>> &edges, Location path) {
    while (path.valid() && !path.isRoot()) {
        const auto name = path.bytes().mid(path.bytes().lastIndexOf('/') + 1);
        const auto parent = path.parent();
        if (name != ".")
            edges[parent].insert(name);
        path = parent;
    }
}

void prependParts(std::deque<QByteArray> &parts, const QByteArray &path) {
    const auto added = path.split('/');
    for (auto it = added.crbegin(); it != added.crend(); ++it)
        if (!it->isEmpty() && *it != ".")
            parts.push_front(*it);
}

void addLinkEdges(QHash<Location, QSet<QByteArray>> &edges, const Location &path,
                  const PathChain::Progress &progress) {
    Location current("/");
    std::deque<QByteArray> parts;
    prependParts(parts, path.bytes());
    int hops = 0;
    while (!parts.empty()) {
        const auto part = parts.front();
        parts.pop_front();
        if (part == "..") {
            current = current.parent();
            continue;
        }
        const auto entry = appendName(current, part);
        const auto destination = Kio::readLink(AT_FDCWD, entry.bytes());
        if (destination) {
            addEdges(edges, entry);
            if (++hops > 40)
                return;
            if (destination->startsWith('/'))
                current = Location("/");
            prependParts(parts, *destination);
        } else {
            current = entry;
        }
        if (progress)
            progress();
    }
    addEdges(edges, current);
}

qsizetype depth(const Location &path) { return path.isRoot() ? 0 : path.bytes().count('/'); }

// Such a parent is noticed through its own parent once it appears.
bool absentParent(int error) { return error == ENOENT || error == ENOTDIR; }

void recordFailure(PathChain::Result &result, int error) {
    if (absentParent(error))
        return;
    if (error == EACCES || error == EPERM) {
        result.refused = true;
        return;
    }
    result.watched = false;
    result.error = error;
}

WatchHub::Handle watchParent(int fd, const MountTable::Entries &mounts, WatchHub &hub,
                             const WatchHub::Subscriber &subscriber,
                             const WatchHub::Interest &interest) {
    const auto physical = Kio::readLink(AT_FDCWD, "/proc/self/fd/" + QByteArray::number(fd));
    if (!physical || !watchable(mounts, Location::fromBytes(*physical)))
        return {};
    return hub.watch(fd, subscriber, interest);
}

} // namespace

QList<PathChain::Edge> PathChain::edges(const Location &path, const Progress &progress) {
    if (!path.valid())
        return {};
    QHash<Location, QSet<QByteArray>> edges;
    addEdges(edges, path);
    addLinkEdges(edges, path, progress);
    QList<Edge> result;
    for (auto it = edges.cbegin(); it != edges.cend(); ++it)
        result.append({it.key(), it.value()});
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) {
        const auto left = depth(a.folder);
        const auto right = depth(b.folder);
        return left == right ? a.folder.bytes() < b.folder.bytes() : left < right;
    });
    return result;
}

PathChain::Result PathChain::install(const Location &path, const MountTable::Entries &mounts,
                                     WatchHub &hub, const WatchHub::Subscriber &subscriber,
                                     const Progress &progress) {
    Result result;
    if (!path.valid())
        return {{}, false, EINVAL, {}};
    const auto chain = edges(path, progress);
    for (const auto &edge : chain) {
        result.folders.append(edge.folder);
        const int fd = Sys::open(edge.folder.bytes(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0) {
            auto handle = watchParent(fd, mounts, hub, subscriber, {false, edge.names});
            Sys::close(fd);
            if (handle.active())
                result.handles.append(std::move(handle));
            else
                recordFailure(result, handle.error());
        } else {
            recordFailure(result, errno);
        }
        if (progress)
            progress();
    }
    if (!chain.isEmpty() && result.handles.isEmpty())
        result.watched = false;
    return result;
}

} // namespace Fio
