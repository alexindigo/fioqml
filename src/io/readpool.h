// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <QObject>
#include <QVariant>
#include <functional>
#include <memory>

class QTimer;

namespace Fio {

class ReadPool : public QObject {
    Q_OBJECT
public:
    struct Result {
        QVariant value;
        QByteArray error;
    };
    struct Limits {
        int active = 8;
        int nonLocal = 6;
        int total = 16;
    };
    using Clock = std::function<qint64()>;
    using Progress = std::function<void()>;
    using Work = std::function<Result(const Progress &)>;
    using Finished = std::function<void(Result)>;

    explicit ReadPool(QObject *parent = nullptr);
    ReadPool(Clock clock, Limits limits, QObject *parent = nullptr);
    ~ReadPool() override;
    // Call on requester's thread. Work and clock must own everything they use:
    // detached jobs can outlive this pool and process static destruction.
    void submit(QByteArray key, bool local, QObject *requester, Work work, Finished finished);
    void poll();
    bool stuck(const QByteArray &key) const;
    int threads() const;
#ifdef FIO_TESTING
    quint64 queueSteps() const;
#endif

private:
    struct State;
    struct Job;
    static void schedule(const std::shared_ptr<State> &state);
    static void run(const std::shared_ptr<State> &state, const std::shared_ptr<Job> &job);
    static void progress(const std::shared_ptr<State> &state, const std::shared_ptr<Job> &job);
    static void finish(const std::shared_ptr<Job> &job, Result result);
    static qint64 steadyNow();
    static void notifyTimer(const std::shared_ptr<State> &state);
    void updateTimer();
    std::shared_ptr<State> m_state;
    QTimer *m_timer = nullptr;
};

} // namespace Fio
