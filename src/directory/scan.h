// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/entry.h"
#include "core/mounttable.h"
#include <dirent.h>
#include <functional>

namespace Fio {

struct ScanError {
    QByteArray code;
    Location location;
    Location nearestExisting;
};

struct DeferredEntry {
    Entry entry;
    Location anchor;
    QByteArray remainder;
    bool target = true;
    int hops = 0;
};

struct DeferredScan {
    QByteArray key;
    QList<DeferredEntry> entries;
};

struct ScanResult {
    Location folder;
    QList<Entry> entries;
    QList<DeferredScan> deferred;
    bool canWrite = false;
    bool watchAdded = false;
    ScanError error;
};

struct ScanOptions {
    bool watch = false;
    // Runs in the scan job, before reading any names. The fd is borrowed.
    std::function<bool(int)> addWatch;
    std::function<void()> progress;
    // Same errno contract as readdir; injectable to test errors and duplicates.
    std::function<dirent *(DIR *)> readNext;
    // Old kernels return ENOSYS. Injectable to cover that path.
    std::function<int(int, const QByteArray &, int)> openTarget;
};

ScanResult scanFolder(const Location &folder, const MountTable::Entries &mounts,
                      const ScanOptions &options = {});
ScanResult scanDeferred(const DeferredScan &scan, const MountTable::Entries &mounts,
                        const std::function<void()> &progress = {});
QByteArray scanErrorCode(int error);

} // namespace Fio
