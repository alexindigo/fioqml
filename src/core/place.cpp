// SPDX-License-Identifier: LGPL-3.0-or-later
#include "place.h"
#include "kio_readlink.h"
#include "kio_stat.h"
#include "sys.h"
#include <cerrno>
#include <fcntl.h>
#include <utility>

namespace Fio {

Descriptor::Descriptor(int fd) : m_fd(fd) {}
Descriptor::~Descriptor() {
    if (m_fd >= 0)
        Sys::close(m_fd);
}
Descriptor::Descriptor(Descriptor &&other) noexcept : m_fd(other.release()) {}
Descriptor &Descriptor::operator=(Descriptor &&other) noexcept {
    if (this != &other) {
        if (m_fd >= 0)
            Sys::close(m_fd);
        m_fd = other.release();
    }
    return *this;
}
int Descriptor::get() const { return m_fd; }
int Descriptor::release() { return std::exchange(m_fd, -1); }

Place Place::open(const Location &path) {
    Place result;
    result.location = path;
    if (!path.valid()) {
        result.error = EINVAL;
        return result;
    }
    result.name =
        path.isRoot() ? QByteArray(".") : path.bytes().mid(path.bytes().lastIndexOf('/') + 1);
    result.folder = Descriptor(Sys::open(path.parent().bytes(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!result.valid())
        result.error = errno;
    return result;
}
bool Place::valid() const { return folder.get() >= 0; }

bool namesItself(const Location &path) {
    const auto name = path.bytes().mid(path.bytes().lastIndexOf('/') + 1);
    return !name.isEmpty() && name != "." && name != "..";
}
Location appendName(const Location &parent, const QByteArray &name) {
    return Location::fromBytes(parent.bytes() + (parent.isRoot() ? "" : "/") + name);
}
Location descriptorLocation(int fd) {
    const auto path = Kio::readLink(AT_FDCWD, "/proc/self/fd/" + QByteArray::number(fd));
    return path ? Location::fromBytes(*path) : Location();
}

std::optional<struct statx> freshFacts(int fd, const QByteArray &name, int flags, unsigned mask) {
    struct statx facts{};
    if (Sys::statAt(fd, name, flags | AT_STATX_FORCE_SYNC, mask, &facts) < 0)
        return {};
    if ((facts.stx_mask & mask) != mask) {
        errno = EIO;
        return {};
    }
    return facts;
}

std::optional<EntryFacts> identity(const Place &place) {
    constexpr unsigned mask = STATX_TYPE | STATX_INO | STATX_CTIME;
    if (!place.valid()) {
        errno = place.error;
        return {};
    }
    if (!freshFacts(place.folder.get(), "", AT_EMPTY_PATH, mask))
        return {};
    const auto facts = freshFacts(place.folder.get(), place.name, AT_SYMLINK_NOFOLLOW, mask);
    return facts ? std::optional(Kio::entryFacts(*facts)) : std::nullopt;
}
bool nameAbsent(int error) { return error == ENOENT || error == ENAMETOOLONG; }
bool sameFile(const EntryFacts &left, const EntryFacts &right) {
    return left.device == right.device && left.inode == right.inode && left.type == right.type;
}
bool unchanged(const EntryFacts &left, const EntryFacts &right) {
    return sameFile(left, right) && left.changed == right.changed;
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

} // namespace Fio
