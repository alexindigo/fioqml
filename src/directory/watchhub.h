// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <QObject>
#include <QSet>
#include <functional>
#include <memory>

namespace Fio {

class WatchHub {
    struct State;
    struct Delivery;
    struct Lease;
    class Receiver;

public:
    struct Change {
        QSet<QByteArray> names;
        bool everything = false;
        bool itself = false;
    };
    struct Interest {
        bool everything = true;
        QSet<QByteArray> names;
    };
    using Subscriber = std::shared_ptr<Delivery>;
    using Changed = std::function<void(Change)>;

    class Handle {
    public:
        Handle() = default;
        bool active() const;
        int error() const;

    private:
        friend class WatchHub;
        std::shared_ptr<Lease> m_lease;
        int m_error = 0;
    };

    WatchHub();
    ~WatchHub();
    WatchHub(const WatchHub &) = delete;
    WatchHub &operator=(const WatchHub &) = delete;
    // Construct on context's thread. Destroying context cancels queued delivery.
    static Subscriber subscriber(QObject *context, Changed changed);
    // Called from a read job. The already-open directory fd is borrowed.
    Handle watch(int fd, const Subscriber &subscriber, const Interest &interest);
    Handle watch(int fd, const Subscriber &subscriber);
    int watches() const;
    int threads() const;

    // Test barriers: drain queued kernel events, then acknowledge the requested
    // reader state. No timers or synthetic events are used.
    void setPausedForTest(bool paused);
    static bool deliveryPending(const Subscriber &subscriber);

private:
    static void wake(const std::shared_ptr<State> &state);
    static void release(const std::shared_ptr<State> &state, int wd, quint64 id);
    static void enqueue(const Subscriber &subscriber, const Change &change);
    static void deliver(const Subscriber &subscriber);
    static void event(const std::shared_ptr<State> &state, int wd, quint32 mask,
                      const QByteArray &name);
    static void drain(const std::shared_ptr<State> &state);
    static void run(const std::shared_ptr<State> &state);
    std::shared_ptr<State> m_state;
};

} // namespace Fio
