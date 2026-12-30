// SPDX-License-Identifier: LGPL-3.0-or-later
#include "readpool.h"

#include <QTimer>
#include <algorithm>
#include <chrono>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace Fio {
namespace {

struct Delivery {
    std::mutex mutex;
    QObject *receiver = nullptr;
};

class Receiver final : public QObject {
public:
    Receiver(QObject *parent, std::shared_ptr<Delivery> delivery)
        : QObject(parent), m_delivery(std::move(delivery)) {
        m_delivery->receiver = this;
    }
    ~Receiver() override {
        std::lock_guard lock(m_delivery->mutex);
        m_delivery->receiver = nullptr;
    }

private:
    std::shared_ptr<Delivery> m_delivery;
};

} // namespace

struct ReadPool::Job {
    QByteArray key;
    bool local = false;
    bool timedOut = false;
    qint64 lastProgress = 0;
    Work work;
    Finished finished;
    std::shared_ptr<Delivery> delivery;
};

struct ReadPool::State {
    std::mutex mutex;
    Clock clock;
    Limits limits;
    bool stopped = false;
    ReadPool *owner = nullptr;
    int physical = 0;
    std::deque<std::shared_ptr<Job>> queued;
    std::vector<std::shared_ptr<Job>> running;
};

qint64 ReadPool::steadyNow() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

ReadPool::ReadPool(QObject *parent) : ReadPool(steadyNow, Limits{}, parent) {}

ReadPool::ReadPool(Clock clock, Limits limits, QObject *parent)
    : QObject(parent), m_state(std::make_shared<State>()) {
    Q_ASSERT(limits.active > 0 && limits.nonLocal > 0 && limits.nonLocal <= limits.active &&
             limits.total >= limits.active);
    m_state->clock = std::move(clock);
    m_state->limits = limits;
    m_state->owner = this;
    m_timer = new QTimer(this);
    m_timer->setInterval(100);
    connect(m_timer, &QTimer::timeout, this, &ReadPool::poll);
}

ReadPool::~ReadPool() {
    std::lock_guard lock(m_state->mutex);
    m_state->stopped = true;
    m_state->owner = nullptr;
    m_state->queued.clear();
}

void ReadPool::finish(const std::shared_ptr<Job> &job, Result result) {
    std::lock_guard lock(job->delivery->mutex);
    if (auto receiver = job->delivery->receiver) {
        QMetaObject::invokeMethod(
            receiver,
            [receiver, finished = job->finished, result = std::move(result)]() mutable {
                receiver->deleteLater();
                finished(std::move(result));
            },
            Qt::QueuedConnection);
    }
}

void ReadPool::submit(QByteArray key, bool local, QObject *requester, Work work,
                      Finished finished) {
    auto job = std::make_shared<Job>();
    job->key = std::move(key);
    job->local = local;
    job->work = std::move(work);
    job->finished = std::move(finished);
    job->delivery = std::make_shared<Delivery>();
    new Receiver(requester, job->delivery);
    std::lock_guard lock(m_state->mutex);
    const auto &running = m_state->running;
    const bool blocked = std::any_of(running.begin(), running.end(), [&](const auto &other) {
        return other->key == job->key && other->timedOut;
    });
    const auto stuckNonLocal = std::count_if(running.begin(), running.end(), [](const auto &other) {
        return !other->local && other->timedOut;
    });
    if (blocked || m_state->physical >= m_state->limits.total ||
        (!local && stuckNonLocal >= m_state->limits.nonLocal)) {
        finish(job, {{}, "not-responding"});
        return;
    }
    m_state->queued.push_back(job);
    schedule(m_state);
    notifyTimer(m_state);
}

void ReadPool::notifyTimer(const std::shared_ptr<State> &state) {
    // Called with the state locked, paired with owner destruction.
    if (auto owner = state->owner)
        QMetaObject::invokeMethod(owner, &ReadPool::updateTimer, Qt::QueuedConnection);
}

void ReadPool::updateTimer() {
    std::lock_guard lock(m_state->mutex);
    const bool needed =
        !m_state->queued.empty() || std::any_of(m_state->running.begin(), m_state->running.end(),
                                                [](const auto &job) { return !job->timedOut; });
    if (needed && !m_timer->isActive())
        m_timer->start();
    else if (!needed)
        m_timer->stop();
}

void ReadPool::schedule(const std::shared_ptr<State> &state) {
    if (state->stopped)
        return;
    auto active = std::count_if(state->running.begin(), state->running.end(),
                                [](const auto &job) { return !job->timedOut; });
    auto nonLocal = std::count_if(state->running.begin(), state->running.end(),
                                  [](const auto &job) { return !job->local; });
    for (auto it = state->queued.begin(); it != state->queued.end();) {
        const auto job = *it;
        const bool sameKey = std::any_of(state->running.begin(), state->running.end(),
                                         [&](const auto &other) { return other->key == job->key; });
        if (sameKey || active >= state->limits.active || state->physical >= state->limits.total ||
            (!job->local && nonLocal >= state->limits.nonLocal)) {
            ++it;
            continue;
        }
        it = state->queued.erase(it);
        job->lastProgress = state->clock();
        state->running.push_back(job);
        ++state->physical;
        ++active;
        if (!job->local)
            ++nonLocal;
        std::thread(&ReadPool::run, state, job).detach();
    }
}

void ReadPool::progress(const std::shared_ptr<State> &state, const std::shared_ptr<Job> &job) {
    std::lock_guard lock(state->mutex);
    if (!job->timedOut)
        job->lastProgress = state->clock();
}

void ReadPool::run(const std::shared_ptr<State> &state, const std::shared_ptr<Job> &job) {
    const auto result = job->work([state, job] { progress(state, job); });
    std::lock_guard lock(state->mutex);
    --state->physical;
    std::erase(state->running, job);
    if (!job->timedOut && !state->stopped)
        finish(job, result);
    schedule(state);
    notifyTimer(state);
}

void ReadPool::poll() {
    std::lock_guard lock(m_state->mutex);
    const auto now = m_state->clock();
    for (const auto &job : m_state->running) {
        if (job->timedOut || now - job->lastProgress < 5000)
            continue;
        job->timedOut = true;
        finish(job, {{}, "not-responding"});
        for (auto it = m_state->queued.begin(); it != m_state->queued.end();) {
            if ((*it)->key == job->key) {
                finish(*it, {{}, "not-responding"});
                it = m_state->queued.erase(it);
            } else {
                ++it;
            }
        }
    }
    const auto stuckNonLocal =
        std::count_if(m_state->running.begin(), m_state->running.end(),
                      [](const auto &job) { return !job->local && job->timedOut; });
    if (stuckNonLocal >= m_state->limits.nonLocal || m_state->physical >= m_state->limits.total) {
        for (auto it = m_state->queued.begin(); it != m_state->queued.end();) {
            if (!(*it)->local || m_state->physical >= m_state->limits.total) {
                finish(*it, {{}, "not-responding"});
                it = m_state->queued.erase(it);
            } else {
                ++it;
            }
        }
    }
    schedule(m_state);
    notifyTimer(m_state);
}

bool ReadPool::stuck(const QByteArray &key) const {
    std::lock_guard lock(m_state->mutex);
    return std::any_of(m_state->running.begin(), m_state->running.end(),
                       [&](const auto &job) { return job->key == key && job->timedOut; });
}

int ReadPool::threads() const {
    std::lock_guard lock(m_state->mutex);
    return m_state->physical;
}

} // namespace Fio
