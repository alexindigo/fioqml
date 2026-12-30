// SPDX-License-Identifier: LGPL-3.0-or-later
#define FUSE_USE_VERSION 312
#include <fuse3/fuse.h>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <poll.h>
#include <spawn.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char **environ;

namespace {

struct Controls {
    bool interruptible = false;
    bool stopping = false;
    int openFolders = 0;
    std::mutex mutex;
    std::condition_variable condition;
    std::map<std::string, bool> gates;
    std::mutex output;

    void report(const std::string &line) {
        std::lock_guard lock(output);
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
    }

    bool wait(const std::string &operation, const char *path) {
        const auto key = operation + " " + path;
        std::unique_lock lock(mutex);
        if (!gates[key])
            return true;
        report("blocked " + key);
        if (interruptible) {
            // libfuse signals this callback's thread on interruption, but a
            // C++ condition variable need not wake for a signal.
            while (gates[key]) {
                if (fuse_interrupted()) {
                    report("interrupted " + key);
                    return false;
                }
                condition.wait_for(lock, std::chrono::milliseconds(10));
            }
        } else {
            condition.wait(lock, [&] { return !gates[key]; });
        }
        report("released " + key);
        return true;
    }

    void releaseAll() {
        std::lock_guard lock(mutex);
        gates.clear();
        condition.notify_all();
    }

    bool beginFolder() {
        std::lock_guard lock(mutex);
        if (stopping)
            return false;
        ++openFolders;
        return true;
    }

    void finishFolder() {
        std::lock_guard lock(mutex);
        --openFolders;
        condition.notify_all();
    }

    void drainFolders() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        releaseAll();
        std::unique_lock lock(mutex);
        // A released reader must close its DIR before libfuse loses the mount;
        // otherwise libfuse cannot receive releasedir and free that handle.
        condition.wait(lock, [&] { return openFolders == 0; });
    }

    bool command(const std::string &line) {
        std::istringstream input(line);
        std::string action, operation, path;
        input >> action >> operation >> path;
        if (action == "release-all" || action == "stop") {
            releaseAll();
        } else if ((action == "hang" || action == "release") &&
                   (operation == "open" || operation == "read" || operation == "facts") &&
                   !path.empty() && path.front() == '/') {
            std::lock_guard lock(mutex);
            gates[operation + " " + path] = action == "hang";
            condition.notify_all();
        } else {
            report("invalid " + line);
            return true;
        }
        report("ok " + line);
        return action != "stop";
    }
};

Controls &controls() { return *static_cast<Controls *>(fuse_get_context()->private_data); }

bool directory(const char *path) {
    return std::strcmp(path, "/") == 0 || std::strcmp(path, "/sub") == 0;
}

int facts(const char *path, struct stat *result, struct fuse_file_info *) {
    if (!controls().wait("facts", path))
        return -EINTR;
    std::memset(result, 0, sizeof(*result));
    result->st_uid = getuid();
    result->st_gid = getgid();
    result->st_mtime = 123;
    result->st_ctime = 123;
    if (directory(path)) {
        result->st_mode = S_IFDIR | 0700;
        result->st_nlink = 2;
        result->st_ino = std::strcmp(path, "/") == 0 ? 1 : 2;
    } else if (std::strcmp(path, "/one") == 0 || std::strcmp(path, "/two") == 0) {
        result->st_mode = S_IFREG | 0600;
        result->st_nlink = 1;
        result->st_ino = std::strcmp(path, "/one") == 0 ? 3 : 4;
        result->st_size = 7;
    } else {
        return -ENOENT;
    }
    return 0;
}

int openFolder(const char *path, struct fuse_file_info *) {
    const bool valid = directory(path);
    if (valid && !controls().beginFolder())
        return -EINTR;
    if (!controls().wait("open", path)) {
        if (valid)
            controls().finishFolder();
        return -EINTR;
    }
    return valid ? 0 : -ENOTDIR;
}

int closeFolder(const char *, struct fuse_file_info *) {
    controls().finishFolder();
    return 0;
}

int readFolder(const char *path, void *buffer, fuse_fill_dir_t fill, off_t offset,
               struct fuse_file_info *, enum fuse_readdir_flags) {
    if (!controls().wait("read", path))
        return -EINTR;
    if (!directory(path))
        return -ENOTDIR;
    const char *names[] = {".", "..", "one", "two", "sub"};
    const int count = std::strcmp(path, "/") == 0 ? 5 : 2;
    for (int i = int(offset); i < count; ++i)
        if (fill(buffer, names[i], nullptr, i + 1, fuse_fill_dir_flags(0)))
            break;
    return 0;
}

int accessPath(const char *, int) { return 0; }

void *initialize(struct fuse_conn_info *connection, struct fuse_config *config) {
    // Otherwise the kernel serializes lookups in the same directory, defeating
    // independent per-name gates even with a multithreaded server.
    connection->want |= connection->capable & FUSE_CAP_PARALLEL_DIROPS;
    config->entry_timeout = 0;
    config->negative_timeout = 0;
    config->attr_timeout = 0;
    config->intr = controls().interruptible;
    return fuse_get_context()->private_data;
}

bool unmount(const std::string &path, bool lazy) {
    char command[] = "fusermount3", normal[] = "-u", force[] = "-uz";
    char *args[] = {command, lazy ? force : normal, const_cast<char *>(path.c_str()), nullptr};
    pid_t child = -1;
    if (posix_spawnp(&child, command, nullptr, nullptr, args, environ) != 0)
        return false;
    int status = 0;
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool consume(Controls &state, std::string &buffer, int fd) {
    char bytes[1024];
    const auto count = ::read(fd, bytes, sizeof(bytes));
    if (count <= 0)
        return count < 0 && (errno == EAGAIN || errno == EINTR);
    buffer.append(bytes, size_t(count));
    for (;;) {
        const auto end = buffer.find('\n');
        if (end == std::string::npos)
            return true;
        const auto line = buffer.substr(0, end);
        buffer.erase(0, end + 1);
        if (!state.command(line))
            return false;
    }
}

void controlLoop(Controls &state, const std::string &mountpoint, int recovery) {
    std::string buffers[2];
    pollfd descriptors[] = {{STDIN_FILENO, POLLIN, 0}, {recovery, POLLIN, 0}};
    bool running = true;
    while (running) {
        const int result = poll(descriptors, 2, -1);
        if (result < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        for (int i = 0; i < 2 && running; ++i)
            if (descriptors[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
                running = consume(state, buffers[i], descriptors[i].fd);
    }
    // Parent EOF also takes this path, including when the test crashes.
    state.drainFolders();
    if (!unmount(mountpoint, false))
        unmount(mountpoint, true);
}

int run(const char *mountpoint, const char *pipe, bool interruptible) {
    if (mkfifo(pipe, 0600) < 0 && errno != EEXIST)
        return 2;
    const int recovery = open(pipe, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (recovery < 0)
        return 2;
    Controls state;
    state.interruptible = interruptible;
    fuse_args args = FUSE_ARGS_INIT(0, nullptr);
    fuse_opt_add_arg(&args, "hangfs");
    fuse_opt_add_arg(&args, "-o");
    fuse_opt_add_arg(&args, "fsname=hangfs,subtype=hangfs");
    fuse_operations operations{};
    operations.init = initialize;
    operations.getattr = facts;
    operations.opendir = openFolder;
    operations.releasedir = closeFolder;
    operations.readdir = readFolder;
    operations.access = accessPath;
    auto filesystem = fuse_new(&args, &operations, sizeof(operations), &state);
    fuse_opt_free_args(&args);
    if (!filesystem || fuse_mount(filesystem, mountpoint) < 0) {
        if (filesystem)
            fuse_destroy(filesystem);
        close(recovery);
        unlink(pipe);
        return 2;
    }
    state.report("ready");
    std::thread controller(controlLoop, std::ref(state), mountpoint, recovery);
    auto config = fuse_loop_cfg_create();
    fuse_loop_cfg_set_max_threads(config, 4);
    const int result = fuse_loop_mt(filesystem, config);
    fuse_loop_cfg_destroy(config);
    controller.join();
    fuse_unmount(filesystem);
    fuse_destroy(filesystem);
    close(recovery);
    unlink(pipe);
    return result < 0 ? 1 : 0;
}

} // namespace

int main(int argc, char **argv) {
    std::signal(SIGPIPE, SIG_IGN);
    const bool interruptible = argc == 4 && std::strcmp(argv[3], "--interruptible") == 0;
    return argc == 3 || interruptible ? run(argv[1], argv[2], interruptible) : 2;
}
