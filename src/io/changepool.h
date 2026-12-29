// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "task.h"
#include "core/location.h"
#include <QObject>
#include <memory>

class QTimer;

namespace Fio {

class ChangePool : public QObject {
    Q_OBJECT
public:
    struct Limits {
        int active = 4;
        int total = 16;
    };
    using Clock = std::function<qint64()>;
    using Progress = std::function<void()>;
    using Work = std::function<QVariantMap(const Progress &)>;
    explicit ChangePool(QObject *parent = nullptr);
    ChangePool(Clock clock, Limits limits, QObject *parent = nullptr);
    ~ChangePool() override;
    void submit(QByteArray key, std::shared_ptr<Task> task, Work work, Location location = {});
    void poll();
    int threads() const;
    int running() const;
signals:
    void runningChanged();

private:
    struct Job;
    struct State;
    struct Count;
    static qint64 steadyNow();
    static void schedule(const std::shared_ptr<State> &state);
    static void run(const std::shared_ptr<State> &state, const std::shared_ptr<Job> &job);
    static void progress(const std::shared_ptr<State> &state, const std::shared_ptr<Job> &job);
    static void notify(const std::shared_ptr<State> &state);
    static void ended(const std::shared_ptr<Count> &count);
    void settled();
    void updateTimer();
    std::shared_ptr<State> m_state;
    std::shared_ptr<Count> m_count;
    QTimer *m_timer;
};

} // namespace Fio
