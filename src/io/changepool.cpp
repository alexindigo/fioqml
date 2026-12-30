// SPDX-License-Identifier: LGPL-3.0-or-later
#include "changepool.h"
#include "core/operationresult.h"
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <thread>
#include <vector>

namespace Fio {

struct ChangePool::Count {
    std::mutex mutex;
    std::atomic<int> running = 0;
    ChangePool *owner = nullptr;
};
struct ChangePool::Job {
    QList<QByteArray> keys;
    Location location;
    std::shared_ptr<Task> task;
    Work work;
    qint64 lastProgress = 0;
    bool stalled = false;
};
struct ChangePool::State {
    std::mutex mutex;
    Clock clock;
    Limits limits;
    ChangePool *owner = nullptr;
    bool stopped = false;
    std::deque<std::shared_ptr<Job>> queued;
    std::vector<std::shared_ptr<Job>> working;
};
struct ChangePool::Ending {
    std::shared_ptr<Task> task;
    ChangeResult change;
    ~Ending() { task->finish(std::move(change.result)); }
    void finish() { task->finish(change.result); }
};

qint64 ChangePool::steadyNow() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
ChangePool::ChangePool(QObject *parent) : ChangePool(steadyNow, Limits{}, parent) {}
ChangePool::ChangePool(Clock clock, Limits limits, QObject *parent)
    : QObject(parent), m_state(std::make_shared<State>()), m_count(std::make_shared<Count>()),
      m_timer(new QTimer(this)) {
    Q_ASSERT(limits.active > 0 && limits.total >= limits.active);
    m_state->clock = std::move(clock);
    m_state->limits = limits;
    m_state->owner = this;
    m_count->owner = this;
    m_timer->setInterval(100);
    connect(m_timer, &QTimer::timeout, this, &ChangePool::poll);
}
ChangePool::~ChangePool() {
    {
        std::lock_guard lock(m_count->mutex);
        m_count->owner = nullptr;
    }
    std::deque<std::shared_ptr<Job>> queued;
    {
        std::lock_guard lock(m_state->mutex);
        m_state->owner = nullptr;
        m_state->stopped = true;
        queued.swap(m_state->queued);
    }
    for (const auto &job : queued)
        job->task->finishNotStarted("cancelled");
}
void ChangePool::ended(const std::shared_ptr<Count> &count) {
    --count->running;
    std::lock_guard lock(count->mutex);
    if (count->owner)
        QMetaObject::invokeMethod(count->owner, &ChangePool::settled, Qt::QueuedConnection);
}
void ChangePool::settled() {
    poll();
    emit runningChanged();
}
void ChangePool::submit(QByteArray key, std::shared_ptr<Task> task, Work work, Location location) {
    submitFolders({std::move(key)}, std::move(task), std::move(work), std::move(location));
}
void ChangePool::submitFolders(QList<QByteArray> keys, std::shared_ptr<Task> task, Work work,
                               Location location) {
    Q_ASSERT(task->kind() == Task::Kind::Change);
    ++m_count->running;
    task->onEnd([count = m_count] { ended(count); });
    QMetaObject::invokeMethod(this, &ChangePool::settled, Qt::QueuedConnection);
    std::unique_lock lock(m_state->mutex);
    if (int(m_state->working.size()) >= m_state->limits.total) {
        lock.unlock();
        task->finishNotStarted("failed", "busy", location);
        return;
    }
    auto job = std::make_shared<Job>();
    job->keys = std::move(keys);
    job->location = std::move(location);
    job->task = std::move(task);
    job->work = std::move(work);
    m_state->queued.push_back(job);
    schedule(m_state);
    notify(m_state);
}
void ChangePool::notify(const std::shared_ptr<State> &state) {
    if (state->owner)
        QMetaObject::invokeMethod(state->owner, &ChangePool::updateTimer, Qt::QueuedConnection);
}
void ChangePool::updateTimer() {
    std::lock_guard lock(m_state->mutex);
    const bool needed = std::any_of(m_state->working.begin(), m_state->working.end(),
                                    [](const auto &job) { return !job->stalled; });
    if (needed && !m_timer->isActive())
        m_timer->start();
    else if (!needed)
        m_timer->stop();
}
bool ChangePool::sharesFolder(const Job &left, const Job &right) {
    return std::any_of(left.keys.begin(), left.keys.end(),
                       [&](const auto &key) { return right.keys.contains(key); });
}
void ChangePool::schedule(const std::shared_ptr<State> &state) {
    if (state->stopped)
        return;
    auto active = std::count_if(state->working.begin(), state->working.end(),
                                [](const auto &job) { return !job->stalled; });
    for (auto it = state->queued.begin(); it != state->queued.end();) {
        auto job = *it;
        if (!job->task->state().running) {
            it = state->queued.erase(it);
            continue;
        }
        if (active >= state->limits.active || int(state->working.size()) >= state->limits.total) {
            ++it;
            continue;
        }
        const bool sameFolder =
            std::any_of(state->working.begin(), state->working.end(),
                        [&](const auto &other) { return sharesFolder(*other, *job); });
        const bool earlierWaiting = std::any_of(state->queued.begin(), it, [&](const auto &other) {
            return other->task->state().running && sharesFolder(*other, *job);
        });
        if (sameFolder || earlierWaiting) {
            ++it;
            continue;
        }
        it = state->queued.erase(it);
        if (!job->task->begin())
            continue;
        job->lastProgress = state->clock();
        state->working.push_back(job);
        ++active;
        std::thread(&ChangePool::run, state, job).detach();
    }
}
void ChangePool::progress(const std::shared_ptr<State> &state, const std::shared_ptr<Job> &job) {
    std::lock_guard lock(state->mutex);
    job->lastProgress = state->clock();
    job->stalled = false;
    notify(state);
}
void ChangePool::run(const std::shared_ptr<State> &state, const std::shared_ptr<Job> &job) {
    auto ending = std::make_shared<Ending>();
    ending->task = job->task;
    ending->change = job->work([state, job] { progress(state, job); });
    if (ending->change.touched.isEmpty())
        ending->finish();
    std::lock_guard lock(state->mutex);
    std::erase(state->working, job);
    schedule(state);
    notify(state);
    // The queue is free now; model delivery never occupies a worker slot.
    if (auto owner = state->owner; owner && !ending->change.touched.isEmpty())
        QMetaObject::invokeMethod(
            owner, [owner, ending] { owner->complete(ending); }, Qt::QueuedConnection);
}
void ChangePool::setCompletion(Completion completion) { m_completion = std::move(completion); }
void ChangePool::complete(const std::shared_ptr<Ending> &ending) {
    if (m_completion && !ending->change.touched.isEmpty())
        m_completion(ending->change.touched, [ending] { ending->finish(); });
    else
        ending->finish();
}
void ChangePool::poll() {
    QList<std::shared_ptr<Task>> inactive;
    std::deque<std::shared_ptr<Job>> rejected;
    {
        std::lock_guard lock(m_state->mutex);
        const auto now = m_state->clock();
        for (const auto &job : m_state->working) {
            const bool stalled = now - job->lastProgress >= 5000;
            if (stalled && !job->stalled)
                inactive.append(job->task);
            job->stalled = stalled;
        }
        schedule(m_state);
        if (int(m_state->working.size()) >= m_state->limits.total) {
            rejected.swap(m_state->queued);
        }
        notify(m_state);
    }
    for (const auto &job : rejected)
        job->task->finishNotStarted("failed", "busy", job->location);
    for (const auto &task : inactive)
        task->inactive();
}
int ChangePool::threads() const {
    std::lock_guard lock(m_state->mutex);
    return int(m_state->working.size());
}
int ChangePool::running() const { return m_count->running.load(); }

} // namespace Fio
