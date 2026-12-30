// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/vfs.h>
#ifdef FIO_TESTING
#include <functional>
#endif

namespace Fio::Sys {

#ifdef FIO_TESTING
enum class CallKind {
    Open,
    Read,
    Seek,
    Close,
    Poll,
    OpenAt,
    OpenAtNoMount,
    StatAt,
    ReadLinkAt,
    OpenDirectory,
    ReadDirectory,
    CloseDirectory,
    AccessAt,
    Duplicate,
    CreateAt,
    Write,
    Permissions,
    Sync,
    Lock,
    Random,
    RenameAt,
    RenameNoReplace,
    LinkAt,
    UnlinkAt,
    MakeDirectoryAt,
    Filesystem,
    OpenFolderInside
};
enum class Phase { Before, After };
struct Call {
    CallKind kind;
    int fd = -1;
    QByteArray path = {};
    int flags = 0;
    unsigned mask = 0;
    void *output = nullptr;
    qintptr result = -1;
    int otherFd = -1;
    QByteArray otherPath = {};
};
// Return an errno to fail; After runs only if the real call was made.
using Hook = std::function<int(const Call &, Phase)>;
class ScopedHook {
public:
    explicit ScopedHook(Hook hook);
    ~ScopedHook();
    ScopedHook(const ScopedHook &) = delete;
    ScopedHook &operator=(const ScopedHook &) = delete;

private:
    Hook m_hook;
    Hook *m_previous;
};
#endif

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
int openFolderInside(int fd, const QByteArray &name);
int statAt(int fd, const QByteArray &path, int flags, unsigned mask, struct statx *facts);
ssize_t readLinkAt(int fd, const QByteArray &path, char *buffer, size_t size);
DIR *openDirectory(int fd);
dirent *readDirectory(DIR *directory);
int closeDirectory(DIR *directory);
int accessAt(int fd, const QByteArray &path, int mode);
int duplicate(int fd);
int createAt(int fd, const QByteArray &path, int flags, mode_t mode);
ssize_t write(int fd, const void *buffer, size_t size);
int permissions(int fd, mode_t mode);
int sync(int fd);
int lock(int fd, int operation);
ssize_t random(void *buffer, size_t size);
int renameAt(int oldFd, const QByteArray &oldName, int newFd, const QByteArray &newName);
int renameNoReplace(int oldFd, const QByteArray &oldName, int newFd, const QByteArray &newName);
int linkAt(int oldFd, const QByteArray &oldName, int newFd, const QByteArray &newName, int flags);
int unlinkAt(int fd, const QByteArray &name, int flags = 0);
int makeDirectoryAt(int fd, const QByteArray &name, mode_t mode);
int filesystem(int fd, struct statfs *facts);

} // namespace Fio::Sys
