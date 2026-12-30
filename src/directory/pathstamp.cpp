// SPDX-License-Identifier: LGPL-3.0-or-later
#include "pathstamp.h"
#include "core/kio_readlink.h"
#include "core/kio_stat.h"
#include "core/sys.h"
#include "scan.h"
#include "watchsupport.h"
#include <cerrno>
#include <fcntl.h>

namespace Fio {

PathStamp readPathStamp(const Location &path, const MountTable::Entries &mounts, WatchHub &hub,
                        const std::shared_ptr<FolderWatch> &watches,
                        const ReadPool::Progress &progress) {
    auto chain = PathChain::install(path, mounts, hub, watches->chainSubscriber, progress);
    PathStamp result;
    result.local = readRoute(mounts, path).local;
    for (const auto &folder : chain.folders)
        result.local &= readRoute(mounts, folder).local;
    watches->installChain(std::move(chain));
    const int fd = Sys::open(path.bytes(), O_PATH | O_CLOEXEC);
    if (fd >= 0) {
        struct statx facts{};
        if (Sys::statAt(fd, "", AT_EMPTY_PATH, Kio::statMask(), &facts) == 0)
            result.facts = Kio::entryFacts(facts);
        else
            result.error = scanErrorCode(errno);
        // The parents' watches don't report changes inside a folder.
        result.local &= !result.facts || result.facts->type != S_IFDIR;
        const auto physical = Kio::readLink(AT_FDCWD, "/proc/self/fd/" + QByteArray::number(fd));
        result.local &= physical && readRoute(mounts, Location::fromBytes(*physical)).local;
        Sys::close(fd);
    } else if (errno != ENOENT && errno != ENOTDIR) {
        result.error = scanErrorCode(errno);
    }
    if (progress)
        progress();
    return result;
}

} // namespace Fio
