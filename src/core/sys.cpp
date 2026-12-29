// SPDX-License-Identifier: LGPL-3.0-or-later
#include "sys.h"

#include <QCoreApplication>
#include <QThread>
#include <atomic>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace Fio::Sys {
namespace {

std::atomic<quint64> uiCalls = 0;
std::atomic<int> pollTimeout = 0;

void recordCall() {
#ifdef FIO_TESTING
    const auto app = QCoreApplication::instance();
    if (app && app->thread() == QThread::currentThread())
        ++uiCalls;
#endif
}

} // namespace

int open(const QByteArray &path, int flags) {
    recordCall();
    return ::open(path.constData(), flags);
}

ssize_t read(int fd, void *buffer, size_t size) {
    recordCall();
    return ::read(fd, buffer, size);
}

off_t seek(int fd, off_t offset, int whence) {
    recordCall();
    return ::lseek(fd, offset, whence);
}

int close(int fd) {
    recordCall();
    return ::close(fd);
}

int poll(pollfd *fds, nfds_t count, int timeout) {
    recordCall();
    pollTimeout = timeout;
    return ::poll(fds, count, timeout);
}

quint64 uiThreadCalls() { return uiCalls.load(); }

void resetUiThreadCalls() { uiCalls = 0; }

int lastPollTimeout() { return pollTimeout.load(); }

int openAt(int fd, const QByteArray &path, int flags) {
    recordCall();
    return ::openat(fd, path.constData(), flags);
}

int openAtNoMount(int fd, const QByteArray &path, int flags) {
    recordCall();
    const open_how how{static_cast<quint64>(flags), 0, RESOLVE_NO_XDEV};
    return static_cast<int>(::syscall(SYS_openat2, fd, path.constData(), &how, sizeof(how)));
}

int statAt(int fd, const QByteArray &path, int flags, unsigned mask, struct statx *facts) {
    recordCall();
    return ::statx(fd, path.constData(), flags, mask, facts);
}

ssize_t readLinkAt(int fd, const QByteArray &path, char *buffer, size_t size) {
    recordCall();
    return ::readlinkat(fd, path.constData(), buffer, size);
}

DIR *openDirectory(int fd) {
    recordCall();
    return ::fdopendir(fd);
}

dirent *readDirectory(DIR *directory) {
    recordCall();
    return ::readdir(directory);
}

int closeDirectory(DIR *directory) {
    recordCall();
    return ::closedir(directory);
}

int accessAt(int fd, const QByteArray &path, int mode) {
    recordCall();
    return ::faccessat(fd, path.constData(), mode, 0);
}

int duplicate(int fd) {
    recordCall();
    return ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
}

} // namespace Fio::Sys
