// SPDX-License-Identifier: LGPL-3.0-or-later
#define FUSE_USE_VERSION 312
#include <fuse3/fuse.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

struct Fixture {
    std::string backing;
    std::string pid;
    std::map<std::string, int> uncertainNames;
    std::mutex mutex;
    ~Fixture() {
        for (const auto &[name, fd] : uncertainNames)
            ::close(fd);
    }
    std::string path(const char *name) const { return backing + name; }
};
struct Handle {
    int fd;
    DIR *directory = nullptr;
};
Handle &handle(fuse_file_info *file) { return *reinterpret_cast<Handle *>(file->fh); }
Fixture &fixture() { return *static_cast<Fixture *>(fuse_get_context()->private_data); }
int answer(int result) { return result < 0 ? -errno : result; }
int facts(const char *path, struct stat *result, fuse_file_info *file) {
    std::lock_guard lock(fixture().mutex);
    const auto retained = fixture().uncertainNames.find(path);
    if (retained != fixture().uncertainNames.end())
        return answer(::fstat(retained->second, result));
    return answer(file && file->fh ? ::fstat(handle(file).fd, result)
                                   : ::lstat(fixture().path(path).c_str(), result));
}
int accessPath(const char *path, int mode) {
    return answer(::access(fixture().path(path).c_str(), mode));
}
int readLink(const char *path, char *buffer, size_t size) {
    const auto count = ::readlink(fixture().path(path).c_str(), buffer, size - 1);
    if (count < 0)
        return -errno;
    buffer[count] = 0;
    return 0;
}
int openFile(const char *path, fuse_file_info *file) {
    const int fd = ::open(fixture().path(path).c_str(), file->flags | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    file->fh = reinterpret_cast<uintptr_t>(new Handle{fd});
    return 0;
}
int createFile(const char *path, mode_t mode, fuse_file_info *file) {
    const int fd = ::open(fixture().path(path).c_str(), file->flags | O_CREAT | O_CLOEXEC, mode);
    if (fd < 0)
        return -errno;
    const auto context = fuse_get_context();
    if (::fchown(fd, context->uid, context->gid) < 0) {
        const int error = errno;
        ::close(fd);
        return -error;
    }
    file->fh = reinterpret_cast<uintptr_t>(new Handle{fd});
    return 0;
}
int closeFile(const char *, fuse_file_info *file) {
    const int result = answer(::close(handle(file).fd));
    delete &handle(file);
    return result;
}
int readFile(const char *, char *buffer, size_t size, off_t offset, fuse_file_info *file) {
    return answer(int(::pread(handle(file).fd, buffer, size, offset)));
}
int writeFile(const char *, const char *buffer, size_t size, off_t offset, fuse_file_info *file) {
    return answer(int(::pwrite(handle(file).fd, buffer, size, offset)));
}
int syncFile(const char *, int, fuse_file_info *file) { return answer(::fsync(handle(file).fd)); }
int permissionsPath(const char *path, mode_t mode, fuse_file_info *file) {
    return answer(file && file->fh ? ::fchmod(handle(file).fd, mode)
                                   : ::chmod(fixture().path(path).c_str(), mode));
}
int ownerPath(const char *path) {
    const auto context = fuse_get_context();
    return answer(::lchown(fixture().path(path).c_str(), context->uid, context->gid));
}
int makeFolder(const char *path, mode_t mode) {
    if (::mkdir(fixture().path(path).c_str(), mode) < 0)
        return -errno;
    return ownerPath(path);
}
int removeFile(const char *path) { return answer(::unlink(fixture().path(path).c_str())); }
int removeFolder(const char *path) { return answer(::rmdir(fixture().path(path).c_str())); }
int makeLink(const char *target, const char *path) {
    if (::symlink(target, fixture().path(path).c_str()) < 0)
        return -errno;
    return ownerPath(path);
}
int noHardLinks(const char *, const char *) { return -EOPNOTSUPP; }
int renamePath(const char *old, const char *next, unsigned flags) {
    if (flags)
        return -EINVAL;
    auto &state = fixture();
    const std::string name(old);
    const auto parent = name.substr(0, name.find_last_of('/'));
    const bool fail = ::access(state.path((parent + "/.rename-eio").c_str()).c_str(), F_OK) == 0;
    const int pinned = fail ? ::open(state.path(old).c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC) : -1;
    const int result = answer(::rename(state.path(old).c_str(), state.path(next).c_str()));
    if (!result && fail && pinned >= 0) {
        std::lock_guard lock(state.mutex);
        if (auto previous = state.uncertainNames.find(old); previous != state.uncertainNames.end())
            ::close(previous->second);
        state.uncertainNames.insert_or_assign(old, pinned);
        return -EIO;
    }
    if (pinned >= 0)
        ::close(pinned);
    return result;
}
int openFolder(const char *path, fuse_file_info *file) {
    const auto directory = ::opendir(fixture().path(path).c_str());
    if (!directory)
        return -errno;
    file->fh = reinterpret_cast<uintptr_t>(new Handle{::dirfd(directory), directory});
    return 0;
}
int closeFolder(const char *, fuse_file_info *file) {
    const int result = answer(::closedir(handle(file).directory));
    delete &handle(file);
    return result;
}
int readFolder(const char *, void *buffer, fuse_fill_dir_t fill, off_t offset, fuse_file_info *file,
               fuse_readdir_flags) {
    auto directory = handle(file).directory;
    ::seekdir(directory, offset);
    for (;;) {
        errno = 0;
        const auto entry = ::readdir(directory);
        if (!entry)
            return errno ? -errno : 0;
        struct stat facts{};
        facts.st_ino = entry->d_ino;
        facts.st_mode = entry->d_type << 12;
        if (fill(buffer, entry->d_name, &facts, ::telldir(directory), fuse_fill_dir_flags(0)))
            return 0;
    }
}
void *initialize(fuse_conn_info *, fuse_config *config) {
    config->use_ino = true;
    config->entry_timeout = 3600;
    config->attr_timeout = 3600;
    config->negative_timeout = 3600;
    auto &state = fixture();
    FILE *pid = std::fopen(state.pid.c_str(), "w");
    if (pid) {
        std::fprintf(pid, "%ld\n", long(::getpid()));
        std::fclose(pid);
    }
    return &state;
}
} // namespace

int main(int argc, char **argv) {
    if (argc != 4)
        return 2;
    Fixture state{argv[1], argv[3], {}, {}};
    fuse_operations operations{};
    operations.init = initialize;
    operations.getattr = facts;
    operations.access = accessPath;
    operations.readlink = readLink;
    operations.open = openFile;
    operations.create = createFile;
    operations.release = closeFile;
    operations.read = readFile;
    operations.write = writeFile;
    operations.fsync = syncFile;
    operations.fsyncdir = syncFile;
    operations.chmod = permissionsPath;
    operations.mkdir = makeFolder;
    operations.unlink = removeFile;
    operations.rmdir = removeFolder;
    operations.symlink = makeLink;
    operations.link = noHardLinks;
    operations.rename = renamePath;
    operations.opendir = openFolder;
    operations.releasedir = closeFolder;
    operations.readdir = readFolder;
    char program[] = "nolinksfs", option[] = "-o";
    char options[] = "fsname=fioqml-nolinks,subtype=fioqml-nolinks,allow_other,default_permissions";
    char *arguments[] = {program, argv[2], option, options, nullptr};
    return fuse_main(4, arguments, &operations, &state);
}
