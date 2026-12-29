// SPDX-License-Identifier: LGPL-3.0-or-later
#include "fileoperation.h"
#include <QPointer>

namespace Fio {

struct FileOperation::Delivery {
    std::mutex mutex;
    FileOperation *view = nullptr;
    bool queued = false;
    void post() {
        std::lock_guard lock(mutex);
        if (!view || queued)
            return;
        queued = true;
        QMetaObject::invokeMethod(view, &FileOperation::deliver, Qt::QueuedConnection);
    }
};

FileOperation::FileOperation(std::shared_ptr<Task> task)
    : m_task(std::move(task)), m_delivery(std::make_shared<Delivery>()) {
    m_delivery->view = this;
    m_task->observe([delivery = m_delivery] { delivery->post(); });
}
FileOperation::~FileOperation() {
    {
        std::lock_guard lock(m_delivery->mutex);
        m_delivery->view = nullptr;
    }
    m_task->observe({});
}
bool FileOperation::running() const { return m_state.running; }
bool FileOperation::cancelling() const { return m_state.cancelling; }
QVariantMap FileOperation::progress() const {
    return {{"done", m_state.done}, {"total", m_state.total}};
}
QVariantMap FileOperation::result() const { return m_state.result; }
std::shared_ptr<Task> FileOperation::task() const { return m_task; }
void FileOperation::cancel() { m_task->cancel(); }
void FileOperation::abandon() {
    if (m_task->kind() != Task::Kind::Read)
        return;
    m_silent = true;
    m_task->cancel();
}
void FileOperation::afterFinished(
    std::function<void(FileOperation *, const QVariantMap &)> callback) {
    m_afterFinished = std::move(callback);
}
void FileOperation::deliver() {
    {
        std::lock_guard lock(m_delivery->mutex);
        m_delivery->queued = false;
    }
    if (!m_state.running || m_silent)
        return;
    m_state = m_task->state();
    const QPointer<FileOperation> guard(this);
    const auto result = m_state.result;
    const auto callback = m_afterFinished;
    const bool ended = !m_state.running;
    emit stateChanged();
    if (!guard || m_silent || !ended)
        return;
    emit finished(result);
    if (guard && callback)
        callback(this, result);
}

} // namespace Fio
