// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "task.h"
#include <QObject>
#include <QtQml/qqmlregistration.h>
#include <memory>

namespace Fio {

class FileOperation : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Returned by Files")
    Q_PROPERTY(bool running READ running NOTIFY stateChanged)
    Q_PROPERTY(bool cancelling READ cancelling NOTIFY stateChanged)
    Q_PROPERTY(QVariantMap progress READ progress NOTIFY stateChanged)
    Q_PROPERTY(QVariantMap result READ result NOTIFY stateChanged)
public:
    explicit FileOperation(std::shared_ptr<Task> task);
    ~FileOperation() override;
    bool running() const;
    bool cancelling() const;
    QVariantMap progress() const;
    QVariantMap result() const;
    std::shared_ptr<Task> task() const;
    Q_INVOKABLE void cancel();
    void abandon();
    void afterFinished(std::function<void(FileOperation *, const QVariantMap &)> callback);
signals:
    void stateChanged();
    void finished(const QVariantMap &result);

private:
    struct Delivery;
    void deliver();
    std::shared_ptr<Task> m_task;
    std::shared_ptr<Delivery> m_delivery;
    Task::State m_state;
    bool m_silent = false;
    std::function<void(FileOperation *, const QVariantMap &)> m_afterFinished;
};

} // namespace Fio
