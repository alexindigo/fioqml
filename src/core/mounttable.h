// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "location.h"
#include <QObject>
#include <memory>
#include <optional>

namespace Fio {

struct Mount {
    qint64 id = 0;
    QByteArray path;
    QByteArray filesystem;
    bool local = false;
    bool network = false;
    friend bool operator==(const Mount &, const Mount &) = default;
};

class MountTable : public QObject {
    Q_OBJECT
public:
    using Entries = QList<Mount>;

    // A source runs only on the reader thread. interrupt() must be non-blocking
    // and safe on the owner's thread; it releases waitForChange() at shutdown.
    class Source {
    public:
        virtual ~Source() = default;
        virtual std::optional<QByteArray> read() = 0;
        virtual bool waitForChange() = 0;
        virtual void interrupt() = 0;
    };

    explicit MountTable(QObject *parent = nullptr, std::shared_ptr<Source> source = {});
    static std::shared_ptr<Source> procSource();
    ~MountTable() override;
    std::shared_ptr<const Entries> snapshot() const;
    bool loaded() const;
    // Worker-only: wait for the initial read; retry a previously failed read.
    bool waitUntilLoaded() const;
    static Entries parse(const QByteArray &mountinfo);
    static std::optional<Mount> covering(const Entries &mounts, const Location &path);
    static bool isLocal(const QByteArray &filesystem);
    static bool isNetwork(const QByteArray &filesystem);

signals:
    void changed();

private:
    struct State;
    static void monitor(const std::shared_ptr<State> &state, const std::shared_ptr<Source> &source);
    static void publish(const std::shared_ptr<State> &state, Entries entries);
    std::shared_ptr<State> m_state;
    std::shared_ptr<Source> m_source;
};

} // namespace Fio
