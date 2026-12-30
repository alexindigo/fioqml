// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "directoryservices.h"
#include "pathstamp.h"
#include <QTimer>

namespace Fio {

class PathWatcher : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QVariantList paths READ paths WRITE setPaths NOTIFY pathsChanged)
    Q_PROPERTY(bool ready READ ready NOTIFY readyChanged)
    Q_PROPERTY(Watching watching READ watching NOTIFY watchingChanged)
public:
    enum Watching { Live, Polling, Off };
    Q_ENUM(Watching)
    explicit PathWatcher(QObject *parent = nullptr);
    explicit PathWatcher(DirectoryServices *services, QObject *parent);
    ~PathWatcher() override;
    QVariantList paths() const;
    void setPaths(const QVariantList &paths);
    bool ready() const;
    Watching watching() const;

signals:
    void pathsChanged();
    void readyChanged();
    void watchingChanged();
    void changed(Fio::Location path);

private:
    struct Path {
        Location location;
        std::optional<EntryFacts> stamp;
        bool stamped = false;
        bool initialized = false;
        bool running = false;
        bool polling = true;
        std::shared_ptr<FolderWatch> current;
        std::shared_ptr<FolderWatch> candidate;
        QTimer *pollTimer = nullptr;
    };
    using Item = std::shared_ptr<Path>;
    static QVariantList validPaths(const QVariantList &paths);
    void clearPaths();
    void requestStamp(const Item &item);
    void submitStamp(const Item &item, quint64 generation);
    void stampFinished(const Item &item, quint64 generation, ReadPool::Result result);
    std::shared_ptr<FolderWatch> createWatches(const Item &item);
    void receiveWatch(const std::weak_ptr<Path> &item, const std::weak_ptr<FolderWatch> &owner,
                      WatchHub::Change change);
    void gatherPath(const Item &item);
    void gatherExpired();
    void dispatchChanges();
    void schedulePolling(const Item &item);
    void pollExpired(const Item &item);
    void mountsChanged();
    bool publishState(quint64 generation);

    DirectoryServices *m_services;
    QVariantList m_paths;
    QList<Item> m_items;
    QSet<Location> m_pending;
    QTimer *m_gatherTimer = nullptr;
    bool m_gatherReady = false;
    bool m_ready = true;
    Watching m_watching = Off;
    quint64 m_generation = 0;
};

} // namespace Fio
