// SPDX-License-Identifier: LGPL-3.0-or-later
#include "sys.h"

#include <QCoreApplication>
#include <QThread>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/syscall.h>
#include <sys/file.h>
#include <sys/random.h>
#include <unistd.h>
#include <type_traits>

namespace Fio::Sys {
namespace {

std::atomic<quint64> uiCalls = 0;
std::atomic<int> pollTimeout = 0;

#ifdef FIO_TESTING
// A pointer only: nothing used by a detached worker has a static destructor.
thread_local Hook *currentHook = nullptr;

void recordCall() {
    const auto app = QCoreApplication::instance();
    if (app && app->thread() == QThread::currentThread())
        ++uiCalls;
}

int runHook(Hook *hook, const Call &call, Phase phase) {
    if (!hook)
        return 0;
    const auto saved = currentHook;
    currentHook = nullptr;
    const auto error = (*hook)(call, phase);
    currentHook = saved;
    return error;
}

bool testFolderWithinRoot(int folder, const QByteArray &root) {
    const int boundary = ::open(root.constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (boundary < 0)
        return false;
    struct stat expected{};
    int current = ::fcntl(folder, F_DUPFD_CLOEXEC, 0);
    bool inside = false;
    if (::fstat(boundary, &expected) == 0) {
        while (current >= 0) {
            struct stat own{}, above{};
            if (::fstat(current, &own))
                break;
            if (own.st_dev == expected.st_dev && own.st_ino == expected.st_ino) {
                inside = true;
                break;
            }
            const int parent =
                ::openat(current, "..", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (parent < 0)
                break;
            const bool atRoot = ::fstat(parent, &above) != 0 ||
                                (own.st_dev == above.st_dev && own.st_ino == above.st_ino);
            ::close(current);
            current = parent;
            if (atRoot)
                break;
        }
    }
    if (current >= 0)
        ::close(current);
    ::close(boundary);
    return inside;
}

bool unlinkWithinTestRoot(int folder, const QByteArray &name) {
    const auto root = qgetenv("FIO_TEST_UNLINK_ROOT");
    if (root.isEmpty())
        return true;
    if (!root.startsWith('/') || name.isEmpty() || name == "." || name == ".." ||
        name.contains('/') || name.contains('\0'))
        return false;
    const auto path = "/proc/self/fd/" + QByteArray::number(folder);
    QByteArray bytes(1024, Qt::Uninitialized);
    for (;;) {
        const auto count = ::readlink(path.constData(), bytes.data(), size_t(bytes.size()));
        if (count < 0)
            return errno == ENAMETOOLONG && testFolderWithinRoot(folder, root);
        if (count < bytes.size()) {
            bytes.resize(count);
            return bytes == root || bytes.startsWith(root + "/");
        }
        bytes.resize(bytes.size() * 2);
    }
}

template <typename Work> auto invoke(Call call, Work work) {
    using Result = decltype(work());
    recordCall();
    const auto hook = currentHook;
    auto error = runHook(hook, call, Phase::Before);
    if (!error) {
        const auto result = work();
        const int saved = errno;
        if constexpr (std::is_pointer_v<Result>)
            call.result = reinterpret_cast<qintptr>(result);
        else
            call.result = static_cast<qintptr>(result);
        error = runHook(hook, call, Phase::After);
        if (!error) {
            errno = saved;
            return result;
        }
    }
    errno = error;
    if constexpr (std::is_pointer_v<Result>)
        return Result(nullptr);
    else
        return Result(-1);
}

#define FIO_SYS_CALL(call, expression) invoke(call, [&] { return (expression); })
#else
#define FIO_SYS_CALL(call, expression) (expression)
#endif

} // namespace

#ifdef FIO_TESTING
ScopedHook::ScopedHook(Hook hook) : m_hook(std::move(hook)), m_previous(currentHook) {
    currentHook = &m_hook;
}
ScopedHook::~ScopedHook() { currentHook = m_previous; }
#endif

int open(const QByteArray &path, int flags) {
    return FIO_SYS_CALL((Call{CallKind::Open, -1, path, flags}), ::open(path.constData(), flags));
}

ssize_t read(int fd, void *buffer, size_t size) {
    return FIO_SYS_CALL((Call{CallKind::Read, fd, {}, 0, 0, buffer}), ::read(fd, buffer, size));
}

off_t seek(int fd, off_t offset, int whence) {
    return FIO_SYS_CALL((Call{CallKind::Seek, fd, {}, whence}), ::lseek(fd, offset, whence));
}

int close(int fd) { return FIO_SYS_CALL((Call{CallKind::Close, fd}), ::close(fd)); }

int poll(pollfd *fds, nfds_t count, int timeout) {
#ifdef FIO_TESTING
    pollTimeout = timeout;
#endif
    return FIO_SYS_CALL((Call{CallKind::Poll, -1, {}, timeout, 0, fds}),
                        ::poll(fds, count, timeout));
}

quint64 uiThreadCalls() { return uiCalls.load(); }

void resetUiThreadCalls() { uiCalls = 0; }

int lastPollTimeout() { return pollTimeout.load(); }

int openAt(int fd, const QByteArray &path, int flags) {
    return FIO_SYS_CALL((Call{CallKind::OpenAt, fd, path, flags}),
                        ::openat(fd, path.constData(), flags));
}

int openAtNoMount(int fd, const QByteArray &path, int flags) {
    const open_how how{static_cast<quint64>(flags), 0, RESOLVE_NO_XDEV};
    return FIO_SYS_CALL(
        (Call{CallKind::OpenAtNoMount, fd, path, flags}),
        static_cast<int>(::syscall(SYS_openat2, fd, path.constData(), &how, sizeof(how))));
}

int openFolderInside(int fd, const QByteArray &name) {
    constexpr int flags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    const open_how how{flags, 0, RESOLVE_NO_XDEV | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS};
    return FIO_SYS_CALL(
        (Call{CallKind::OpenFolderInside, fd, name, flags}),
        static_cast<int>(::syscall(SYS_openat2, fd, name.constData(), &how, sizeof(how))));
}

int statAt(int fd, const QByteArray &path, int flags, unsigned mask, struct statx *facts) {
    return FIO_SYS_CALL((Call{CallKind::StatAt, fd, path, flags, mask, facts}),
                        ::statx(fd, path.constData(), flags, mask, facts));
}

ssize_t readLinkAt(int fd, const QByteArray &path, char *buffer, size_t size) {
    return FIO_SYS_CALL((Call{CallKind::ReadLinkAt, fd, path, 0, 0, buffer}),
                        ::readlinkat(fd, path.constData(), buffer, size));
}

DIR *openDirectory(int fd) {
    return FIO_SYS_CALL((Call{CallKind::OpenDirectory, fd}), ::fdopendir(fd));
}

dirent *readDirectory(DIR *directory) {
    return FIO_SYS_CALL((Call{CallKind::ReadDirectory, -1, {}, 0, 0, directory}),
                        ::readdir(directory));
}

int closeDirectory(DIR *directory) {
    return FIO_SYS_CALL((Call{CallKind::CloseDirectory, -1, {}, 0, 0, directory}),
                        ::closedir(directory));
}

int accessAt(int fd, const QByteArray &path, int mode) {
    return FIO_SYS_CALL((Call{CallKind::AccessAt, fd, path, mode}),
                        ::faccessat(fd, path.constData(), mode, 0));
}

int duplicate(int fd) {
    return FIO_SYS_CALL((Call{CallKind::Duplicate, fd}), ::fcntl(fd, F_DUPFD_CLOEXEC, 0));
}

int createAt(int fd, const QByteArray &path, int flags, mode_t mode) {
    return FIO_SYS_CALL((Call{CallKind::CreateAt, fd, path, flags}),
                        ::openat(fd, path.constData(), flags, mode));
}
ssize_t write(int fd, const void *buffer, size_t size) {
    return FIO_SYS_CALL((Call{CallKind::Write, fd}), ::write(fd, buffer, size));
}
int permissions(int fd, mode_t mode) {
    return FIO_SYS_CALL((Call{CallKind::Permissions, fd, {}, int(mode)}), ::fchmod(fd, mode));
}
int sync(int fd) { return FIO_SYS_CALL((Call{CallKind::Sync, fd}), ::fsync(fd)); }
int lock(int fd, int operation) {
    return FIO_SYS_CALL((Call{CallKind::Lock, fd, {}, operation}), ::flock(fd, operation));
}
ssize_t random(void *buffer, size_t size) {
    return FIO_SYS_CALL((Call{CallKind::Random, -1, {}, 0, 0, buffer}),
                        ::getrandom(buffer, size, 0));
}
int renameAt(int oldFd, const QByteArray &oldName, int newFd, const QByteArray &newName) {
    return FIO_SYS_CALL(
        (Call{CallKind::RenameAt, oldFd, oldName, 0, 0, nullptr, -1, newFd, newName}),
        ::renameat(oldFd, oldName.constData(), newFd, newName.constData()));
}
int renameNoReplace(int oldFd, const QByteArray &oldName, int newFd, const QByteArray &newName) {
    return FIO_SYS_CALL((Call{CallKind::RenameNoReplace, oldFd, oldName, RENAME_NOREPLACE, 0,
                              nullptr, -1, newFd, newName}),
                        static_cast<int>(::syscall(SYS_renameat2, oldFd, oldName.constData(), newFd,
                                                   newName.constData(), RENAME_NOREPLACE)));
}
int linkAt(int oldFd, const QByteArray &oldName, int newFd, const QByteArray &newName, int flags) {
    return FIO_SYS_CALL(
        (Call{CallKind::LinkAt, oldFd, oldName, flags, 0, nullptr, -1, newFd, newName}),
        ::linkat(oldFd, oldName.constData(), newFd, newName.constData(), flags));
}
int unlinkAt(int fd, const QByteArray &name, int flags) {
#ifdef FIO_TESTING
    if (!unlinkWithinTestRoot(fd, name)) {
        errno = EPERM;
        return -1;
    }
#endif
    return FIO_SYS_CALL((Call{CallKind::UnlinkAt, fd, name, flags}),
                        ::unlinkat(fd, name.constData(), flags));
}
int makeDirectoryAt(int fd, const QByteArray &name, mode_t mode) {
    return FIO_SYS_CALL((Call{CallKind::MakeDirectoryAt, fd, name, int(mode)}),
                        ::mkdirat(fd, name.constData(), mode));
}
int filesystem(int fd, struct statfs *facts) {
    return FIO_SYS_CALL((Call{CallKind::Filesystem, fd, {}, 0, 0, facts}), ::fstatfs(fd, facts));
}
#undef FIO_SYS_CALL
} // namespace Fio::Sys
