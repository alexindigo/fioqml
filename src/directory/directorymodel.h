// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "directoryservices.h"
#include "kio_modelnotifications.h"
#include "scan.h"
#include <QPointer>
#include <QTimer>

namespace Fio {

class DirectoryModel : public Kio::ModelNotifications {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QVariant path READ path WRITE setPath NOTIFY pathChanged)
    Q_PROPERTY(Fio::Location loadedPath READ loadedPath NOTIFY stateChanged)
    Q_PROPERTY(Status status READ status NOTIFY stateChanged)
    Q_PROPERTY(QVariantMap error READ error NOTIFY stateChanged)
    Q_PROPERTY(bool refreshing READ refreshing NOTIFY stateChanged)
    Q_PROPERTY(bool stale READ stale NOTIFY stateChanged)
    Q_PROPERTY(QVariantMap refreshError READ refreshError NOTIFY stateChanged)
    Q_PROPERTY(bool canWrite READ canWrite NOTIFY stateChanged)
    Q_PROPERTY(bool arranging READ arranging NOTIFY arrangingChanged)
    Q_PROPERTY(bool watch READ watch WRITE setWatch NOTIFY watchChanged)
    Q_PROPERTY(Watching watching READ watching NOTIFY stateChanged)
    Q_PROPERTY(int count READ count NOTIFY countsChanged)
    Q_PROPERTY(int hiddenCount READ hiddenCount NOTIFY countsChanged)
    Q_PROPERTY(int excludedCount READ excludedCount NOTIFY countsChanged)
    Q_PROPERTY(bool showHidden READ showHidden WRITE setShowHidden NOTIFY settingsChanged)
    Q_PROPERTY(QStringList queries READ queries WRITE setQueries NOTIFY settingsChanged)
    Q_PROPERTY(QString prefix READ prefix WRITE setPrefix NOTIFY settingsChanged)
    Q_PROPERTY(QVariantList typeFilter READ typeFilter WRITE setTypeFilter NOTIFY settingsChanged)
    Q_PROPERTY(bool foldersOnly READ foldersOnly WRITE setFoldersOnly NOTIFY settingsChanged)
    Q_PROPERTY(SortBy sortBy READ sortBy WRITE setSortBy NOTIFY settingsChanged)
    Q_PROPERTY(bool descending READ descending WRITE setDescending NOTIFY settingsChanged)

public:
    enum Status { Empty, Loading, Ready, Error };
    Q_ENUM(Status)
    enum Watching { Live, Polling, Off };
    Q_ENUM(Watching)
    enum SortBy { Name, Size, Type, Modified };
    Q_ENUM(SortBy)
    enum Role {
        EntryRole = Qt::UserRole + 1,
        NameRole,
        PathRole,
        IsFolderRole,
        IsLinkRole,
        IsBrokenRole,
        IsNetworkRole,
        SizeRole,
        ModifiedRole,
        MimeTypeRole,
        KindRole,
        TargetKindRole
    };
    Q_ENUM(Role)

    explicit DirectoryModel(QObject *parent = nullptr);
    explicit DirectoryModel(DirectoryServices *services, QObject *parent);
    ~DirectoryModel() override;
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    QVariant path() const;
    void setPath(const QVariant &path);
    Location loadedPath() const;
    Status status() const;
    QVariantMap error() const;
    bool refreshing() const;
    bool stale() const;
    QVariantMap refreshError() const;
    bool canWrite() const;
    bool arranging() const;
    bool watch() const;
    void setWatch(bool watch);
    Watching watching() const;
    int count() const;
    int hiddenCount() const;
    int excludedCount() const;
    bool showHidden() const;
    void setShowHidden(bool value);
    QStringList queries() const;
    void setQueries(const QStringList &value);
    QString prefix() const;
    void setPrefix(const QString &value);
    QVariantList typeFilter() const;
    void setTypeFilter(const QVariantList &value);
    bool foldersOnly() const;
    void setFoldersOnly(bool value);
    SortBy sortBy() const;
    void setSortBy(SortBy value);
    bool descending() const;
    void setDescending(bool value);
    Q_INVOKABLE int indexOf(const QVariant &entryOrLocation) const;
    Q_INVOKABLE QVariant get(int row) const;
    Q_INVOKABLE void refresh();

    // Internal event entry points, also used by the operation and watcher layers.
    void refreshLoaded();
    void applyEntryRenamed(const Entry &oldEntry, const Entry &newEntry);
    bool showsFolder(const EntryFacts &folder) const;
    void recheck(QSet<QByteArray> names, std::function<void()> done,
                 QSet<quintptr> allowedHolds = {}, bool whole = false);
    void holdNames(quintptr hold, const QSet<QByteArray> &names);
    void releaseNames(quintptr hold, bool refresh = true);

signals:
    void pathChanged();
    void stateChanged();
    void countsChanged();
    void arrangingChanged();
    void settingsChanged();
    void watchChanged();
    void refreshed();
    void entryRenamed(Fio::Entry oldEntry, Fio::Entry newEntry);

private:
    void changePath(const QVariant &value, const Location &requested, bool empty);
    void applyPendingPath();
    void repeatDroppedReads();
    void restoreLoadedEntries();
    QList<Entry> renamedLoadedEntries() const;
    // Callers set the final status first and call updateArranging() after their signals.
    void clearListing();
    void requestScan(const Location &path, bool refresh);
    void submitScan(quint64 visit, quint64 scan, Location path, bool refresh);
    void scanFinished(quint64 visit, quint64 listing, quint64 scan, quint64 rename, Location path,
                      bool refresh, ScanResult result);
    void scanFailed(Location path, bool refresh, ScanError error);
    void applyScanFailure(Location path, bool refresh, ScanError error);
    void finishScan();
    void dispatchRechecks();
    void completeRechecks(bool all = false);
    std::shared_ptr<FolderWatch> createWatches();
    void receiveWatch(const std::weak_ptr<FolderWatch> &owner, WatchHub::Change change, bool chain);
    void gatherChanges(WatchHub::Change change);
    void gatherExpired();
    void dispatchChanges();
    void clearGatheredChanges();
    void requestNamed(QSet<QByteArray> names);
    void dropWatches();
    void cancelPendingWatches();
    void adoptWatches(const ProjectionContext &context);
    void mountsChanged();
    static MountTable::Entries relevantMounts(const MountTable::Entries &mounts,
                                              const Location &folder);
    void stopPolling();
    void schedulePolling();
    void pollExpired();
    void pollFolder();
    QList<DeferredScan> currentDeferred(quint64 scan, const QList<DeferredScan> &groups);
    ScanResult mergeNamed(ScanResult result);
    void submitDeferred(quint64 visit, quint64 listing, quint64 scan,
                        const QList<DeferredScan> &groups);
    void deferredFinished(quint64 visit, quint64 listing, quint64 scan, const DeferredScan &group,
                          ScanResult result);
    ScanResult deferredTimedOut(const DeferredScan &group) const;
    void settingsUpdated();
    void requestProjection();
    void startProjection();
    void updateArranging();
    void projectionFinished(ProjectionOutput output);
    void applyProjection(ProjectionOutput output);
    void adoptProjectionState(const ProjectionContext &context, int hiddenCount, int excludedCount);
    bool applySmallSteps(const ProjectionOutput &output, quint64 visit, quint64 listing);
    bool applyBulkSteps(const ProjectionOutput &output, quint64 visit, quint64 listing);
    bool applyLayout(const ListingLayout &layout, quint64 visit, quint64 listing);
    bool currentListing(quint64 visit, quint64 listing) const;
    void rebuildIndex() const;
    static QVariantMap errorMap(const ScanError &error);
    static QList<Entry> preservePendingFacts(QList<Entry> entries, const QList<Entry> &known);
    QSet<QByteArray> heldNames(const QSet<quintptr> &allowed = {}) const;
    void preserveHeldEntries(ScanResult &result);

    DirectoryServices *m_services;
    QPointer<ModelRegistry> m_registry;
    struct Recheck {
        quint64 scan = 0;
        QSet<QByteArray> names;
        std::function<void()> done;
        QSet<quintptr> allowedHolds;
        bool whole = false;
    };
    QList<Recheck> m_rechecks;
    QHash<quintptr, QSet<QByteArray>> m_holds;
    QSet<quintptr> m_readAllowedHolds;
    bool m_repeatHeldScan = false;
    QVariant m_path = QString();
    Location m_requested;
    Location m_loadedPath;
    Location m_loadedRequest;
    Location m_sourcePath;
    Status m_status = Empty;
    QVariantMap m_error;
    QVariantMap m_refreshError;
    bool m_refreshing = false;
    bool m_stale = false;
    bool m_watch = true;
    bool m_loadedCanWrite = false;
    ProjectionSettings m_settings;
    QVariantList m_typeFilter;
    QList<Entry> m_entries;
    QList<Entry> m_loadedEntries;
    QList<Entry> m_rows;
    mutable QHash<QByteArray, int> m_index;
    mutable bool m_indexDirty = false;
    QHash<QByteArray, QString> m_mimeTypes;
    int m_hiddenCount = 0;
    int m_excludedCount = 0;
    quint64 m_visit = 0;
    quint64 m_listing = 0;
    quint64 m_scan = 0;
    quint64 m_rename = 0;
    bool m_scanRunning = false;
    bool m_refreshAgain = false;
    bool m_projectionRunning = false;
    bool m_projectionDirty = false;
    bool m_arranging = false; // As last announced.
    bool m_publishScan = false;
    bool m_scanIsRefresh = false;
    Location m_scanRequest;
    bool m_sourceCanWrite = false;
    QList<DeferredScan> m_deferred;
    QList<QPair<Entry, Entry>> m_renames;
    bool m_applying = false;
    std::optional<QVariant> m_pendingPath;
    Watching m_watching = Off;
    std::shared_ptr<FolderWatch> m_loadedWatches;
    std::shared_ptr<FolderWatch> m_sourceWatches;
    QList<std::weak_ptr<FolderWatch>> m_watchSetups;
    WatchHub::Change m_changes;
    QTimer *m_gatherTimer = nullptr;
    QTimer *m_pollTimer = nullptr;
    bool m_gatherReady = false;
    QSet<QByteArray> m_readNames;
    QHash<QByteArray, quint64> m_deferredScans;
    std::optional<EntryFacts> m_folderFacts;
    std::optional<EntryFacts> m_sourceFolderFacts;
    Location m_physicalFolder;
    Location m_sourcePhysicalFolder;
    std::shared_ptr<const MountTable::Entries> m_loadedMounts;
    std::shared_ptr<const MountTable::Entries> m_sourceMounts;
};

} // namespace Fio
