// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "entry.h"
#include <sys/stat.h>

namespace Fio {

class Descriptor {
public:
    explicit Descriptor(int fd = -1);
    ~Descriptor();
    Descriptor(Descriptor &&other) noexcept;
    Descriptor &operator=(Descriptor &&other) noexcept;
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    int get() const;
    int release();

private:
    int m_fd;
};

struct Place {
    Descriptor folder;
    QByteArray name;
    Location location;
    int error = 0;
    static Place open(const Location &path);
    bool valid() const;
};

// False for the root and for a path ending in "." or "..", whose text names no item.
bool namesItself(const Location &path);
Location appendName(const Location &parent, const QByteArray &name);
Location descriptorLocation(int fd);
std::optional<struct statx> freshFacts(int fd, const QByteArray &name, int flags, unsigned mask);
std::optional<EntryFacts> identity(const Place &place);
// After a failed look for a name in an open folder: no entry of that name is there.
bool nameAbsent(int error);
bool sameFile(const EntryFacts &left, const EntryFacts &right);
bool unchanged(const EntryFacts &left, const EntryFacts &right);
std::optional<QByteArray> temporaryName();
Place namedPlace(const Place &target, const QByteArray &name);

} // namespace Fio
