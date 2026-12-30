// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>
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
int openAt(int fd, const QByteArray &path, int flags);
int openAtNoMount(int fd, const QByteArray &path, int flags);
int statAt(int fd, const QByteArray &path, int flags, unsigned mask, struct statx *facts);
ssize_t readLinkAt(int fd, const QByteArray &path, char *buffer, size_t size);
DIR *openDirectory(int fd);
dirent *readDirectory(DIR *directory);
int closeDirectory(DIR *directory);
int accessAt(int fd, const QByteArray &path, int mode);
int duplicate(int fd);

} // namespace Fio::Sys
