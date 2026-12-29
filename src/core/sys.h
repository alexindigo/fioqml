// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <poll.h>
#include <sys/types.h>

namespace Fio::Sys {

int open(const QByteArray &path, int flags);
ssize_t read(int fd, void *buffer, size_t size);
off_t seek(int fd, off_t offset, int whence);
int close(int fd);
int poll(pollfd *fds, nfds_t count, int timeout);
quint64 uiThreadCalls();
void resetUiThreadCalls();
int lastPollTimeout();

} // namespace Fio::Sys
