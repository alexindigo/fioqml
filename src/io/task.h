// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include <QVariantMap>
#include <functional>
#include <mutex>

namespace Fio {

// Worker state only. The observer owns its delivery gate, never a QML object.
class Task {
public:
    enum class Kind { Read, Change };
    struct State {
        bool running = true;
        bool cancelling = false;
        bool started = false;
        qint64 done = 0;
        qint64 total = -1;
        QVariantMap result;
    };
    explicit Task(Kind kind = Kind::Read);
    Kind kind() const;
    State state() const;
    bool begin();
    void cancel();
    bool cancelled() const;
    void progress(qint64 done, qint64 total);
    void onCancellation(std::function<QVariantMap()> result);
    void observe(std::function<void()> observer);
    // Runs under the task lock before its end is visible. Must not call back into Task.
    void onEnd(std::function<void()> ended);
    bool finish(QVariantMap result);

private:
    const Kind m_kind;
    mutable std::mutex m_mutex;
    State m_state;
    std::function<QVariantMap()> m_cancelResult;
    std::function<void()> m_observer;
    std::function<void()> m_ended;
};

} // namespace Fio
