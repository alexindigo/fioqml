// SPDX-License-Identifier: LGPL-3.0-or-later
#include "watchhub.h"
#include "core/sys.h"
#include <QHash>
#include <QThread>
#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace Fio {

struct WatchHub::Delivery {
    std::mutex mutex;
    QObject *receiver = nullptr;
    Changed changed;
    Change pending;
    bool queued = false;
};

class WatchHub::Receiver final : public QObject {
public:
    Receiver(QObject *parent, Subscriber delivery)
        : QObject(parent), m_delivery(std::move(delivery)) {
        m_delivery->receiver = this;
    }
    ~Receiver() override {
        Changed changed;
        {
            std::lock_guard lock(m_delivery->mutex);
            m_delivery->receiver = nullptr;
            m_delivery->pending = {};
            m_delivery->queued = false;
            changed = std::move(m_delivery->changed);
        }
    }

private:
    Subscriber m_delivery;
};

struct WatchHub::State {
    struct Binding {
        Subscriber subscriber;
        Interest interest;
    };
    ~State() {
        if (descriptor >= 0)
            ::close(descriptor);
        if (interrupt >= 0)
            ::close(interrupt);
    }
    std::mutex mutex;
    std::condition_variable condition;
    int descriptor = -1;
    int interrupt = -1;
    quint64 next = 0;
    QHash<int, QHash<quint64, Binding>> watches;
    bool running = false;
    bool stopped = false;
    bool pause = false;
    bool paused = false;
    quint64 requested = 0;
    quint64 acknowledged = 0;
};

struct WatchHub::Lease {
    std::shared_ptr<State> state;
    int wd;
    quint64 id;
    ~Lease() { release(state, wd, id); }
};

WatchHub::WatchHub() : m_state(std::make_shared<State>()) {}

WatchHub::~WatchHub() {
    std::lock_guard lock(m_state->mutex);
    m_state->stopped = true;
    for (auto it = m_state->watches.cbegin(); it != m_state->watches.cend(); ++it)
        ::inotify_rm_watch(m_state->descriptor, it.key());
    m_state->watches.clear();
    wake(m_state);
}

WatchHub::Subscriber WatchHub::subscriber(QObject *context, Changed changed) {
    Q_ASSERT(context && context->thread() == QThread::currentThread());
    auto delivery = std::make_shared<Delivery>();
    delivery->changed = std::move(changed);
    new Receiver(context, delivery);
    return delivery;
}

bool WatchHub::Handle::active() const {
    if (!m_lease)
        return false;
    std::lock_guard lock(m_lease->state->mutex);
    const auto node = m_lease->state->watches.constFind(m_lease->wd);
    return node != m_lease->state->watches.cend() && node->contains(m_lease->id);
}

int WatchHub::Handle::error() const { return m_error; }

WatchHub::Handle WatchHub::watch(int fd, const Subscriber &subscriber) {
    return watch(fd, subscriber, Interest{});
}

WatchHub::Handle WatchHub::watch(int fd, const Subscriber &subscriber, const Interest &interest) {
    Handle handle;
    if (!subscriber) {
        handle.m_error = EINVAL;
        return handle;
    }
    {
        std::lock_guard lock(subscriber->mutex);
        if (!subscriber->receiver) {
            handle.m_error = ECANCELED;
            return handle;
        }
    }
    std::lock_guard lock(m_state->mutex);
    if (m_state->stopped) {
        handle.m_error = ECANCELED;
        return handle;
    }
    if (m_state->descriptor < 0)
        m_state->descriptor = ::inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (m_state->descriptor < 0) {
        handle.m_error = errno;
        return handle;
    }
    if (m_state->interrupt < 0)
        m_state->interrupt = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (m_state->interrupt < 0) {
        handle.m_error = errno;
        return handle;
    }
    const auto path = "/proc/self/fd/" + QByteArray::number(fd);
    constexpr quint32 mask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_MODIFY |
                             IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF |
                             IN_ONLYDIR;
    const int wd = ::inotify_add_watch(m_state->descriptor, path.constData(), mask);
    if (wd < 0) {
        handle.m_error = errno;
        return handle;
    }
    const auto id = ++m_state->next;
    m_state->watches[wd].insert(id, {subscriber, interest});
    handle.m_lease = std::make_shared<Lease>();
    handle.m_lease->state = m_state;
    handle.m_lease->wd = wd;
    handle.m_lease->id = id;
    if (!m_state->running) {
        m_state->running = true;
        std::thread(&WatchHub::run, m_state).detach();
    } else {
        wake(m_state);
    }
    return handle;
}

void WatchHub::wake(const std::shared_ptr<State> &state) {
    if (state->interrupt < 0)
        return;
    const uint64_t value = 1;
    while (::write(state->interrupt, &value, sizeof(value)) < 0 && errno == EINTR) {
    }
}

void WatchHub::release(const std::shared_ptr<State> &state, int wd, quint64 id) {
    std::lock_guard lock(state->mutex);
    const auto node = state->watches.find(wd);
    if (node == state->watches.end())
        return;
    node->remove(id);
    if (node->isEmpty()) {
        state->watches.erase(node);
        ::inotify_rm_watch(state->descriptor, wd);
    }
    wake(state);
}

void WatchHub::enqueue(const Subscriber &subscriber, const Change &change) {
    std::lock_guard lock(subscriber->mutex);
    if (!subscriber->receiver)
        return;
    auto &pending = subscriber->pending;
    pending.itself |= change.itself;
    pending.everything |= change.everything;
    if (!pending.everything) {
        pending.names.unite(change.names);
        pending.everything = pending.names.size() > 1000;
    }
    if (pending.everything)
        pending.names.clear();
    if (!subscriber->queued) {
        subscriber->queued = true;
        QMetaObject::invokeMethod(
            subscriber->receiver, [subscriber] { deliver(subscriber); }, Qt::QueuedConnection);
    }
}

void WatchHub::deliver(const Subscriber &subscriber) {
    Changed changed;
    Change change;
    {
        std::lock_guard lock(subscriber->mutex);
        subscriber->queued = false;
        change = std::exchange(subscriber->pending, {});
        changed = subscriber->changed;
    }
    if (changed)
        changed(std::move(change));
}

void WatchHub::event(const std::shared_ptr<State> &state, int wd, quint32 mask,
                     const QByteArray &name) {
    // The reader holds state->mutex. No path is looked up here.
    if (mask & IN_Q_OVERFLOW) {
        for (const auto &bindings : state->watches)
            for (const auto &binding : bindings)
                enqueue(binding.subscriber, {{}, true, true});
        return;
    }
    const auto node = state->watches.find(wd);
    if (node == state->watches.end())
        return;
    constexpr quint32 self = IN_DELETE_SELF | IN_MOVE_SELF | IN_ATTRIB | IN_UNMOUNT | IN_IGNORED;
    for (const auto &binding : *node) {
        if (name.isEmpty()) {
            if (mask & self)
                enqueue(binding.subscriber, {{}, false, true});
        } else if (binding.interest.everything || binding.interest.names.contains(name)) {
            enqueue(binding.subscriber, {{name}, false, false});
        }
    }
    if (mask & IN_IGNORED)
        state->watches.erase(node);
}

void WatchHub::drain(const std::shared_ptr<State> &state) {
    std::array<char, 65536> buffer;
    for (;;) {
        const auto size = Sys::read(state->descriptor, buffer.data(), buffer.size());
        if (size < 0 && errno == EINTR)
            continue;
        if (size <= 0)
            return;
        size_t offset = 0;
        while (offset + sizeof(inotify_event) <= size_t(size)) {
            inotify_event header;
            std::memcpy(&header, buffer.data() + offset, sizeof(header));
            offset += sizeof(header);
            if (header.len > size_t(size) - offset)
                return;
            const auto name = QByteArray(buffer.data() + offset,
                                         qsizetype(strnlen(buffer.data() + offset, header.len)));
            event(state, header.wd, header.mask, name);
            offset += header.len;
        }
    }
}

void WatchHub::run(const std::shared_ptr<State> &state) {
    for (;;) {
        bool paused;
        {
            std::lock_guard lock(state->mutex);
            if (state->stopped || state->watches.isEmpty()) {
                state->running = false;
                state->condition.notify_all();
                return;
            }
            paused = state->paused;
        }
        pollfd descriptors[] = {{paused ? -1 : state->descriptor, POLLIN, 0},
                                {state->interrupt, POLLIN, 0}};
        int ready;
        do {
            ready = Sys::poll(descriptors, 2, -1);
        } while (ready < 0 && errno == EINTR);
        std::lock_guard lock(state->mutex);
        if (descriptors[1].revents & POLLIN) {
            uint64_t value;
            while (::read(state->interrupt, &value, sizeof(value)) < 0 && errno == EINTR) {
            }
        }
        if (!state->paused || !state->pause)
            drain(state);
        state->paused = state->pause;
        state->acknowledged = state->requested;
        state->condition.notify_all();
    }
}

int WatchHub::watches() const {
    std::lock_guard lock(m_state->mutex);
    return m_state->watches.size();
}

int WatchHub::threads() const {
    std::lock_guard lock(m_state->mutex);
    return m_state->running ? 1 : 0;
}

void WatchHub::setPausedForTest(bool paused) {
    std::unique_lock lock(m_state->mutex);
    m_state->pause = paused;
    const auto requested = ++m_state->requested;
    if (!m_state->running) {
        m_state->paused = paused;
        m_state->acknowledged = requested;
        return;
    }
    wake(m_state);
    m_state->condition.wait(
        lock, [&] { return m_state->acknowledged >= requested || !m_state->running; });
}

bool WatchHub::deliveryPending(const Subscriber &subscriber) {
    std::lock_guard lock(subscriber->mutex);
    return subscriber->queued;
}

} // namespace Fio
