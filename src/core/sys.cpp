// SPDX-License-Identifier: LGPL-3.0-or-later
#include "sys.h"

#include <QCoreApplication>
#include <QThread>
#include <atomic>
#include <fcntl.h>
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

} // namespace Fio::Sys
