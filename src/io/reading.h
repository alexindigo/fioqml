// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/location.h"
#include "readpool.h"
#include "task.h"
#include <optional>

namespace Fio {

struct ReadRequest {
    Location path;
    quint64 offset = 0;
    qsizetype maximum = 0;
    bool text = false;
    bool valid = false;
};

ReadRequest readRequest(const QVariant &item, const QVariant &offset, const QVariant &maximum,
                        bool text);
std::optional<QString> decodeText(QByteArrayView bytes, bool truncated);
QVariantMap readFile(const ReadRequest &request, const std::shared_ptr<Task> &task,
                     const ReadPool::Progress &progress = {});

class DirectoryServices;

// Like Query, delivery belongs to the process services, not a view or engine.
class Contents : public QObject {
public:
    Contents(DirectoryServices *services, std::shared_ptr<Task> task, ReadRequest request);

private:
    void submit();
    void receive(ReadPool::Result result);
    DirectoryServices *m_services;
    std::shared_ptr<Task> m_task;
    ReadRequest m_request;
};

} // namespace Fio
