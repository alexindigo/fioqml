// SPDX-License-Identifier: LGPL-3.0-or-later
#include "mounttable.h"
#include "sys.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <fcntl.h>
#include <mutex>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>

namespace Fio {
namespace {

std::optional<QByteArray> unescape(const QByteArray &field) {
    QByteArray result;
    for (qsizetype i = 0; i < field.size(); ++i) {
        if (field[i] != '\\') {
            result += field[i];
            continue;
        }
        if (i + 3 >= field.size())
            return {};
        int byte = 0;
        for (qsizetype j = 1; j <= 3; ++j) {
            const char digit = field[i + j];
            if (digit < '0' || digit > '7')
                return {};
            byte = byte * 8 + digit - '0';
        }
        if (byte == 0 || byte > 255)
            return {};
        result += char(byte);
        i += 3;
    }
    return result;
}

class ProcMountSource final : public MountTable::Source {
public:
    ProcMountSource() : m_interrupt(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
    ~ProcMountSource() override {
        if (m_fd >= 0)
            Sys::close(m_fd);
        if (m_interrupt >= 0)
            Sys::close(m_interrupt);
    }

    std::optional<QByteArray> read() override {
        if (m_interrupt < 0)
            return {};
        if (m_fd < 0)
            m_fd = Sys::open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
        if (m_fd < 0 || Sys::seek(m_fd, 0, SEEK_SET) < 0)
            return {};
        QByteArray result;
        char buffer[8192];
        for (;;) {
            const auto count = Sys::read(m_fd, buffer, sizeof(buffer));
            if (count == 0)
                return result;
            if (count < 0) {
                if (errno == EINTR)
                    continue;
                return {};
            }
            result.append(buffer, count);
        }
    }

    bool waitForChange() override {
        if (m_interrupt < 0)
            return false;
        pollfd descriptors[] = {{m_fd, POLLPRI | POLLERR, 0}, {m_interrupt, POLLIN, 0}};
        int result;
        do {
            result = Sys::poll(descriptors, 2, -1);
        } while (result < 0 && errno == EINTR);
        return result > 0 && !(descriptors[1].revents & POLLIN) &&
               (descriptors[0].revents & (POLLPRI | POLLERR));
    }

    void interrupt() override {
        const uint64_t value = 1;
        // Non-blocking, permanent wake-up. Only the reader closes this descriptor.
        while (::write(m_interrupt, &value, sizeof(value)) < 0 && errno == EINTR) {
        }
    }

private:
    int m_fd = -1;
    const int m_interrupt;
};

} // namespace

struct MountTable::State {
    std::mutex receiverMutex;
    MountTable *receiver = nullptr;
    std::atomic<bool> stopped = false;
    std::atomic<std::shared_ptr<const Entries>> entries = std::make_shared<const Entries>();
    std::atomic<bool> loaded = false;
    std::mutex loadMutex;
    std::condition_variable loadCondition;
    unsigned attempts = 0;
    bool retry = false;
};

MountTable::MountTable(QObject *parent, std::shared_ptr<Source> source)
    : QObject(parent), m_state(std::make_shared<State>()),
      m_source(source ? std::move(source) : procSource()) {
    m_state->receiver = this;
    std::thread(&MountTable::monitor, m_state, m_source).detach();
}

std::shared_ptr<MountTable::Source> MountTable::procSource() {
    return std::make_shared<ProcMountSource>();
}

MountTable::~MountTable() {
    {
        std::lock_guard lock(m_state->receiverMutex);
        m_state->receiver = nullptr;
    }
    m_source->interrupt();
    // Let the reader keep the final source reference, so its descriptor is
    // always closed there rather than on the owner's thread.
    m_source.reset();
    {
        std::lock_guard lock(m_state->loadMutex);
        m_state->stopped = true;
    }
    m_state->loadCondition.notify_all();
}

std::shared_ptr<const MountTable::Entries> MountTable::snapshot() const {
    return m_state->entries.load();
}

bool MountTable::loaded() const { return m_state->loaded; }

bool MountTable::waitUntilLoaded() const {
    std::unique_lock lock(m_state->loadMutex);
    if (m_state->loaded)
        return true;
    const auto attempts = m_state->attempts;
    if (attempts > 0) {
        m_state->retry = true;
        m_state->loadCondition.notify_all();
    }
    m_state->loadCondition.wait(
        lock, [&] { return m_state->loaded || m_state->stopped || m_state->attempts > attempts; });
    return m_state->loaded;
}

bool MountTable::isLocal(const QByteArray &filesystem) {
    static constexpr const char *types[] = {
        "ext2",     "ext3", "ext4",  "btrfs", "xfs",     "f2fs",  "bcachefs", "zfs",     "jfs",
        "reiserfs", "vfat", "exfat", "ntfs3", "fuseblk", "tmpfs", "overlay",  "iso9660", "udf"};
    return std::any_of(std::begin(types), std::end(types),
                       [&](const char *type) { return filesystem == type; });
}

bool MountTable::isNetwork(const QByteArray &filesystem) {
    static constexpr const char *types[] = {
        "cifs",  "smb",    "smb3",   "nfs",        "nfs4",        "sshfs",           "sftp",
        "davfs", "davfs2", "webdav", "fuse.sshfs", "fuse.rclone", "fuse.gvfsd-fuse", "ceph",
        "9p",    "afs"};
    return std::any_of(std::begin(types), std::end(types),
                       [&](const char *type) { return filesystem == type; });
}

MountTable::Entries MountTable::parse(const QByteArray &mountinfo) {
    Entries result;
    for (const auto &line : mountinfo.split('\n')) {
        const auto separator = line.indexOf(" - ");
        if (separator < 0)
            continue;
        const auto before = line.first(separator).split(' ');
        const auto after = line.mid(separator + 3).split(' ');
        if (before.size() < 6 || after.size() < 3)
            continue;
        bool idValid = false;
        const auto id = before[0].toLongLong(&idValid);
        const auto path = unescape(before[4]);
        if (!idValid || id <= 0 || !path || !path->startsWith('/') || path->contains('\0') ||
            after[0].isEmpty())
            continue;
        result.append({id, Location::fromBytes(*path).bytes(), after[0], isLocal(after[0]),
                       isNetwork(after[0])});
    }
    return result;
}

std::optional<Mount> MountTable::covering(const Entries &mounts, const Location &path) {
    std::optional<Mount> result;
    if (!path.valid())
        return result;
    for (const auto &mount : mounts) {
        const auto &prefix = mount.path;
        if ((path.bytes() == prefix ||
             path.bytes().startsWith(prefix == "/" ? prefix : prefix + "/")) &&
            (!result || prefix.size() >= result->path.size()))
            result = mount;
    }
    return result;
}

void MountTable::publish(const std::shared_ptr<State> &state, Entries entries) {
    state->entries = std::make_shared<const Entries>(std::move(entries));
    state->loaded = true;
    // Pair posting with destruction so invokeMethod never sees a dying QObject.
    std::lock_guard lock(state->receiverMutex);
    if (auto receiver = state->receiver)
        QMetaObject::invokeMethod(
            receiver, [receiver] { emit receiver->changed(); }, Qt::QueuedConnection);
}

void MountTable::monitor(const std::shared_ptr<State> &state,
                         const std::shared_ptr<Source> &source) {
    while (!state->stopped && !state->loaded) {
        if (const auto contents = source->read())
            publish(state, parse(*contents));
        std::unique_lock lock(state->loadMutex);
        ++state->attempts;
        state->loadCondition.notify_all();
        if (!state->loaded) {
            state->loadCondition.wait(lock, [&] { return state->retry || state->stopped; });
            state->retry = false;
        }
    }
    while (!state->stopped) {
        if (source->waitForChange() && !state->stopped) {
            if (const auto contents = source->read())
                publish(state, parse(*contents));
        }
    }
}

} // namespace Fio
