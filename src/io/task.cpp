// SPDX-License-Identifier: LGPL-3.0-or-later
#include "task.h"
#include "core/operationresult.h"
#include <utility>

namespace Fio {

Task::Task(Kind kind) : m_kind(kind) {}
Task::Kind Task::kind() const { return m_kind; }
Task::State Task::state() const {
    std::lock_guard lock(m_mutex);
    return m_state;
}
bool Task::begin() {
    std::lock_guard lock(m_mutex);
    if (!m_state.running || m_state.cancelling)
        return false;
    m_state.started = true;
    return true;
}
void Task::cancel() {
    std::function<void()> observer;
    std::function<QVariantMap()> result;
    bool end = false;
    {
        std::lock_guard lock(m_mutex);
        if (!m_state.running || m_state.cancelling)
            return;
        m_state.cancelling = true;
        end = m_kind == Kind::Read || !m_state.started;
        result = m_cancelResult;
        observer = m_observer;
    }
    if (end) {
        if (result)
            finish(result());
        else
            finishNotStarted("cancelled");
    } else if (observer) {
        observer();
    }
}
bool Task::cancelled() const {
    std::lock_guard lock(m_mutex);
    return m_state.cancelling || !m_state.running;
}
void Task::onInactive(std::function<void()> inactive) {
    bool already;
    {
        std::lock_guard lock(m_mutex);
        if (!m_state.running)
            return;
        already = m_wasInactive;
        if (!already)
            m_inactive = inactive;
    }
    if (already && inactive)
        inactive();
}
void Task::inactive() {
    std::function<void()> callback;
    {
        std::lock_guard lock(m_mutex);
        m_wasInactive = true;
        callback = std::exchange(m_inactive, {});
    }
    if (callback)
        callback();
}
void Task::progress(qint64 done, qint64 total) {
    std::function<void()> observer;
    {
        std::lock_guard lock(m_mutex);
        if (!m_state.running)
            return;
        m_state.done = done;
        m_state.total = total;
        observer = m_observer;
    }
    if (observer)
        observer();
}
void Task::observe(std::function<void()> observer) {
    std::lock_guard lock(m_mutex);
    m_observer = std::move(observer);
}
void Task::onCancellation(std::function<QVariantMap()> result) {
    std::lock_guard lock(m_mutex);
    if (m_state.running)
        m_cancelResult = std::move(result);
}
void Task::onNotStarted(UnstartedResult result) {
    std::lock_guard lock(m_mutex);
    m_unstartedResult = std::move(result);
}
bool Task::finishNotStarted(const QString &status, const QByteArray &code,
                            const Location &location) {
    UnstartedResult result;
    {
        std::lock_guard lock(m_mutex);
        result = m_unstartedResult;
    }
    return finish(result ? result(status, code) : operationResult(status, code, location));
}
void Task::onEnd(std::function<void()> ended) {
    std::lock_guard lock(m_mutex);
    if (m_state.running)
        m_ended = std::move(ended);
    else if (ended)
        ended();
}
bool Task::finish(QVariantMap result) {
    std::function<void()> observer;
    {
        std::lock_guard lock(m_mutex);
        if (!m_state.running)
            return false;
        if (m_ended)
            std::exchange(m_ended, {})();
        m_state.running = false;
        m_inactive = {};
        m_state.result = std::move(result);
        observer = m_observer;
    }
    if (observer)
        observer();
    return true;
}

} // namespace Fio
