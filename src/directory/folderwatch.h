// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "pathchain.h"
#include <mutex>

namespace Fio {

// A scan's interests stay separate from the shown folder until its rows apply.
// Cancellation also covers a scan still installing watches on a read thread.
struct FolderWatch {
    std::shared_ptr<QObject> context;
    WatchHub::Subscriber contentsSubscriber;
    WatchHub::Subscriber chainSubscriber;
    WatchHub::Change pending; // Accessed only on the model thread.
    void installChain(PathChain::Result result);
    bool installContents(WatchHub::Handle handle);
    void cancel();
    bool complete() const;
    bool chainComplete() const;

private:
    mutable std::mutex m_mutex;
    PathChain::Result m_chain;
    WatchHub::Handle m_contents;
    bool m_cancelled = false;
};

} // namespace Fio
