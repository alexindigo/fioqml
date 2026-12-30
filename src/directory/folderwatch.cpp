// SPDX-License-Identifier: LGPL-3.0-or-later
#include "folderwatch.h"
#include <algorithm>

namespace Fio {

void FolderWatch::installChain(PathChain::Result result) {
    std::lock_guard lock(m_mutex);
    if (!m_cancelled)
        m_chain = std::move(result);
}

bool FolderWatch::installContents(WatchHub::Handle handle) {
    std::lock_guard lock(m_mutex);
    if (m_cancelled)
        return false;
    m_contents = std::move(handle);
    return m_contents.active();
}

void FolderWatch::cancel() {
    std::lock_guard lock(m_mutex);
    m_cancelled = true;
    m_chain = {};
    m_contents = {};
}

bool FolderWatch::complete() const {
    std::lock_guard lock(m_mutex);
    return !m_cancelled && m_contents.active() && m_chain.watched &&
           std::all_of(m_chain.handles.cbegin(), m_chain.handles.cend(),
                       [](const auto &handle) { return handle.active(); });
}

bool FolderWatch::chainComplete() const {
    std::lock_guard lock(m_mutex);
    return !m_cancelled && m_chain.watched && !m_chain.refused &&
           std::all_of(m_chain.handles.cbegin(), m_chain.handles.cend(),
                       [](const auto &handle) { return handle.active(); });
}

} // namespace Fio
