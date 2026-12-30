// SPDX-License-Identifier: LGPL-3.0-or-later
#include "directorymodel.h"
#include "watchsupport.h"
#include "core/place.h"
#include <QPointer>
#include <algorithm>
#include <utility>

namespace Fio {

DirectoryModel::DirectoryModel(QObject *parent)
    : DirectoryModel(DirectoryServices::instance(), parent) {}

DirectoryModel::DirectoryModel(DirectoryServices *services, QObject *parent)
    : Kio::ModelNotifications(parent), m_services(services), m_registry(services->models) {
    connect(services->mounts.get(), &MountTable::changed, this, &DirectoryModel::mountsChanged);
    services->models->add(this);
}

DirectoryModel::~DirectoryModel() {
    if (m_registry)
        m_registry->remove(this);
    completeRechecks(true);
    dropWatches();
}

bool DirectoryModel::showsFolder(const EntryFacts &folder) const {
    return m_loadedPath.valid() && m_folderFacts && sameFile(*m_folderFacts, folder);
}

void DirectoryModel::recheck(QSet<QByteArray> names, std::function<void()> done,
                             QSet<quintptr> allowedHolds, bool whole) {
    if (!m_loadedPath.valid() || (names.isEmpty() && !whole)) {
        done();
        return;
    }
    m_rechecks.append({0, std::move(names), std::move(done), std::move(allowedHolds), whole});
    dispatchRechecks();
}

void DirectoryModel::dispatchRechecks() {
    if (m_scanRunning || !m_loadedPath.valid())
        return;
    QSet<QByteArray> names;
    QSet<quintptr> allowed;
    bool whole = false;
    for (auto &check : m_rechecks)
        if (!check.scan) {
            check.scan = m_scan + 1;
            names.unite(check.names);
            allowed.unite(check.allowedHolds);
            whole |= check.whole;
        }
    if (whole || !names.isEmpty()) {
        m_readAllowedHolds = std::move(allowed);
        requestNamed(whole ? QSet<QByteArray>() : std::move(names));
    }
}

QSet<QByteArray> DirectoryModel::heldNames(const QSet<quintptr> &allowed) const {
    QSet<QByteArray> result;
    for (auto it = m_holds.cbegin(); it != m_holds.cend(); ++it)
        if (!allowed.contains(it.key()))
            result.unite(it.value());
    return result;
}

void DirectoryModel::holdNames(quintptr hold, const QSet<QByteArray> &names) {
    m_holds.insert(hold, names);
    ++m_rename;
    // A read may have reached the source but not its projection yet.
    if (m_sourcePath == m_loadedPath) {
        const auto loaded = renamedLoadedEntries();
        m_entries.removeIf([&](const auto &entry) { return names.contains(entry.data()->name); });
        for (const auto &entry : loaded)
            if (names.contains(entry.data()->name))
                m_entries.append(entry);
    }
    m_repeatHeldScan |= m_scanRunning;
    requestProjection();
}

void DirectoryModel::releaseNames(quintptr hold, bool refresh) {
    if (!m_holds.remove(hold))
        return;
    ++m_rename;
    if (!refresh)
        return;
    if (m_holds.isEmpty() && std::exchange(m_repeatHeldScan, false))
        refreshLoaded();
    requestProjection();
}

void DirectoryModel::preserveHeldEntries(ScanResult &result) {
    if (result.folder != m_loadedPath)
        return;
    const auto held = heldNames(m_readAllowedHolds);
    if (held.isEmpty())
        return;
    m_repeatHeldScan = true;
    result.entries.removeIf([&](const auto &entry) { return held.contains(entry.data()->name); });
    for (const auto &entry : std::as_const(m_entries))
        if (held.contains(entry.data()->name))
            result.entries.append(entry);
}

void DirectoryModel::completeRechecks(bool all) {
    if (!all && !m_renames.isEmpty())
        return;
    QList<std::function<void()>> callbacks;
    for (auto it = m_rechecks.begin(); it != m_rechecks.end();)
        if (all || (it->scan && it->scan <= m_scan)) {
            callbacks.append(std::move(it->done));
            it = m_rechecks.erase(it);
        } else {
            ++it;
        }
    for (const auto &callback : callbacks)
        callback();
}

int DirectoryModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : int(m_rows.size());
}

QVariant DirectoryModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.model() != this || index.column() != 0 || index.row() < 0 ||
        index.row() >= count())
        return {};
    const auto &entry = m_rows[index.row()];
    switch (role) {
    case EntryRole:
        return QVariant::fromValue(entry);
    case Qt::DisplayRole:
    case NameRole:
        return entry.name();
    case PathRole:
        return QVariant::fromValue(entry.location());
    case IsFolderRole:
        return entry.isFolder();
    case IsLinkRole:
        return entry.isLink();
    case IsBrokenRole:
        return entry.isBroken();
    case IsNetworkRole:
        return entry.isNetwork();
    case SizeRole:
        return entry.size();
    case ModifiedRole:
        return entry.modified();
    case MimeTypeRole:
        return m_mimeTypes.value(entry.data()->name);
    case KindRole:
        return entry.kind();
    case TargetKindRole:
        return entry.targetKind();
    default:
        return {};
    }
}

QHash<int, QByteArray> DirectoryModel::roleNames() const {
    return {{EntryRole, "entry"},         {NameRole, "name"},     {PathRole, "path"},
            {IsFolderRole, "isFolder"},   {IsLinkRole, "isLink"}, {IsBrokenRole, "isBroken"},
            {IsNetworkRole, "isNetwork"}, {SizeRole, "size"},     {ModifiedRole, "modified"},
            {MimeTypeRole, "mimeType"},   {KindRole, "kind"},     {TargetKindRole, "targetKind"}};
}

QVariant DirectoryModel::path() const { return m_path; }
Location DirectoryModel::loadedPath() const { return m_loadedPath; }
DirectoryModel::Status DirectoryModel::status() const { return m_status; }
QVariantMap DirectoryModel::error() const { return m_error; }
bool DirectoryModel::refreshing() const { return m_refreshing; }
bool DirectoryModel::stale() const { return m_stale; }
QVariantMap DirectoryModel::refreshError() const { return m_refreshError; }
bool DirectoryModel::canWrite() const { return m_loadedCanWrite && m_status != Loading; }
bool DirectoryModel::arranging() const { return m_arranging; }
bool DirectoryModel::watch() const { return m_watch; }
DirectoryModel::Watching DirectoryModel::watching() const { return m_watching; }
int DirectoryModel::count() const { return int(m_rows.size()); }
int DirectoryModel::hiddenCount() const { return m_hiddenCount; }
int DirectoryModel::excludedCount() const { return m_excludedCount; }
bool DirectoryModel::showHidden() const { return m_settings.showHidden; }
QStringList DirectoryModel::queries() const { return m_settings.queries; }
QString DirectoryModel::prefix() const { return m_settings.prefix; }
QVariantList DirectoryModel::typeFilter() const { return m_typeFilter; }
bool DirectoryModel::foldersOnly() const { return m_settings.foldersOnly; }
DirectoryModel::SortBy DirectoryModel::sortBy() const { return SortBy(m_settings.sortKey); }
bool DirectoryModel::descending() const { return m_settings.descending; }

void DirectoryModel::setWatch(bool value) {
    if (m_watch == value)
        return;
    m_watch = value;
    const auto visit = m_visit;
    if (!value) {
        dropWatches();
        m_watching = Off;
    } else if (m_loadedPath.valid())
        refreshLoaded();
    else if (m_scanRunning)
        m_refreshAgain = true;
    emit watchChanged();
    if (visit == m_visit)
        emit stateChanged();
}

std::shared_ptr<FolderWatch> DirectoryModel::createWatches() {
    auto watches = std::make_shared<FolderWatch>();
    watches->context = watchContext(this);
    const auto context = watches->context.get();
    const std::weak_ptr<FolderWatch> owner(watches);
    watches->contentsSubscriber = WatchHub::subscriber(
        context, [this, owner](auto change) { receiveWatch(owner, std::move(change), false); });
    watches->chainSubscriber = WatchHub::subscriber(
        context, [this, owner](auto change) { receiveWatch(owner, std::move(change), true); });
    m_watchSetups.removeIf([](const auto &setup) { return setup.expired(); });
    m_watchSetups.append(watches);
    return watches;
}

void DirectoryModel::receiveWatch(const std::weak_ptr<FolderWatch> &owner, WatchHub::Change change,
                                  bool chain) {
    const auto watches = owner.lock();
    if (!m_watch || !watches)
        return;
    if (chain)
        change.everything = true;
    if (watches == m_loadedWatches)
        gatherChanges(std::move(change));
    else
        mergeWatchChanges(watches->pending, change);
}

void DirectoryModel::gatherChanges(WatchHub::Change change) {
    if (!m_watch || !m_loadedPath.valid() ||
        (!change.everything && !change.itself && change.names.isEmpty()))
        return;
    mergeWatchChanges(m_changes, change);
    if (m_gatherTimer || m_gatherReady)
        return;
    startWatchTimer(m_gatherTimer, this, "", m_services->gatherInterval,
                    [this] { gatherExpired(); });
}

void DirectoryModel::gatherExpired() {
    expireWatchTimer(m_gatherTimer);
    m_gatherReady = true;
    dispatchChanges();
}

void DirectoryModel::dispatchChanges() {
    if (!m_gatherReady || m_scanRunning || !m_watch || !m_loadedPath.valid())
        return;
    m_gatherReady = false;
    auto change = std::exchange(m_changes, {});
    const auto held = heldNames();
    const auto blocked = change.names & held;
    if (!blocked.isEmpty()) {
        change.names.subtract(blocked);
        m_repeatHeldScan = true;
    }
    if (change.everything || change.itself)
        refreshLoaded();
    else if (!change.names.isEmpty())
        requestNamed(change.names);
}

void DirectoryModel::requestNamed(QSet<QByteArray> names) {
    stopPolling();
    m_readNames = std::move(names);
    if (m_readNames.isEmpty()) {
        m_deferred.clear();
        m_deferredScans.clear();
    }
    for (const auto &name : std::as_const(m_readNames))
        m_deferredScans.remove(name);
    m_scanRunning = true;
    m_refreshing = true;
    submitScan(m_visit, ++m_scan, m_loadedPath, true);
    emit stateChanged();
}

void DirectoryModel::dropWatches() {
    stopPolling();
    for (const auto &setup : std::as_const(m_watchSetups))
        if (auto watches = setup.lock())
            watches->cancel();
    m_loadedWatches.reset();
    m_sourceWatches.reset();
    clearGatheredChanges();
}

void DirectoryModel::cancelPendingWatches() {
    for (const auto &setup : std::as_const(m_watchSetups))
        if (auto watches = setup.lock(); watches && watches != m_loadedWatches)
            watches->cancel();
}

void DirectoryModel::clearGatheredChanges() {
    stopWatchTimer(m_gatherTimer);
    m_changes = {};
    m_gatherReady = false;
}

void DirectoryModel::adoptWatches(const ProjectionContext &context) {
    if (context.named) {
        // Only a full listing describes every directly contained mount. A
        // newer table used for a few names must not acknowledge the others.
        mountsChanged();
        return;
    }
    m_folderFacts = context.folderFacts;
    m_physicalFolder = context.physicalFolder;
    m_loadedMounts = context.mounts;
    m_loadedWatches = m_watch ? context.watches : nullptr;
    m_watching = !m_watch ? Off
                 : m_loadedWatches && m_loadedWatches->complete() && context.mounts &&
                         MountTable::covering(*context.mounts, context.physicalFolder)
                             .value_or(Mount{})
                             .local
                     ? Live
                     : Polling;
    if (m_loadedWatches)
        gatherChanges(std::exchange(m_loadedWatches->pending, {}));
    mountsChanged();
}

MountTable::Entries DirectoryModel::relevantMounts(const MountTable::Entries &mounts,
                                                   const Location &folder) {
    MountTable::Entries result;
    const auto covering = MountTable::covering(mounts, folder);
    if (covering)
        result.append(*covering);
    for (const auto &mount : mounts)
        if (Location::fromBytes(mount.path).parent() == folder)
            result.append(mount);
    return result;
}

void DirectoryModel::mountsChanged() {
    if (!m_watch || !m_loadedPath.valid() || !m_loadedMounts)
        return;
    const auto current = m_services->mounts->snapshot();
    if (relevantMounts(*current, m_physicalFolder) !=
            relevantMounts(*m_loadedMounts, m_physicalFolder) ||
        relevantMounts(*current, m_loadedPath) != relevantMounts(*m_loadedMounts, m_loadedPath))
        gatherChanges({{}, true, true});
}

void DirectoryModel::stopPolling() { stopWatchTimer(m_pollTimer); }

void DirectoryModel::schedulePolling() {
    if (m_watching != Polling || !m_watch || !m_loadedPath.valid() || m_scanRunning || m_pollTimer)
        return;
    startWatchTimer(m_pollTimer, this, "fioqml-poll", m_services->pollInterval,
                    [this] { pollExpired(); });
}

void DirectoryModel::pollExpired() {
    expireWatchTimer(m_pollTimer);
    pollFolder();
}

void DirectoryModel::pollFolder() {
    if (m_watching != Polling || !m_watch || !m_loadedPath.valid() || m_scanRunning)
        return;
    const auto route = readRoute(*m_services->mounts->snapshot(), m_loadedPath);
    if (!m_services->reads->stuck(route.key))
        refreshLoaded();
    else
        schedulePolling();
}

void DirectoryModel::setShowHidden(bool value) {
    if (m_settings.showHidden == value)
        return;
    m_settings.showHidden = value;
    settingsUpdated();
}

void DirectoryModel::setQueries(const QStringList &value) {
    if (m_settings.queries == value)
        return;
    m_settings.queries = value;
    settingsUpdated();
}

void DirectoryModel::setPrefix(const QString &value) {
    if (m_settings.prefix == value)
        return;
    m_settings.prefix = value;
    settingsUpdated();
}

void DirectoryModel::setTypeFilter(const QVariantList &value) {
    if (m_typeFilter == value)
        return;
    m_typeFilter = value;
    m_settings.typeRules = TypeRules::fromVariantList(value);
    settingsUpdated();
}

void DirectoryModel::setFoldersOnly(bool value) {
    if (m_settings.foldersOnly == value)
        return;
    m_settings.foldersOnly = value;
    settingsUpdated();
}

void DirectoryModel::setSortBy(SortBy value) {
    if (value < Name || value > Modified || sortBy() == value)
        return;
    m_settings.sortKey = ProjectionSettings::SortKey(value);
    settingsUpdated();
}

void DirectoryModel::setDescending(bool value) {
    if (m_settings.descending == value)
        return;
    m_settings.descending = value;
    settingsUpdated();
}

void DirectoryModel::settingsUpdated() {
    requestProjection();
    emit settingsChanged();
}

int DirectoryModel::indexOf(const QVariant &value) const {
    const auto location = value.metaType() == QMetaType::fromType<Entry>()
                              ? value.value<Entry>().location()
                              : Location::fromVariant(value);
    if (!location.valid() || location.parent() != m_loadedPath)
        return -1;
    if (m_indexDirty)
        rebuildIndex();
    const auto bytes = location.bytes();
    return m_index.value(bytes.mid(bytes.lastIndexOf('/') + 1), -1);
}

QVariant DirectoryModel::get(int row) const {
    if (row < 0 || row >= count())
        return {};
    QVariantMap result;
    const auto roles = roleNames();
    for (auto i = roles.cbegin(); i != roles.cend(); ++i)
        result.insert(QString::fromLatin1(i.value()), data(index(row), i.key()));
    return result;
}

QVariantMap DirectoryModel::errorMap(const ScanError &error) {
    if (error.code.isEmpty())
        return {};
    return {{"code", QString::fromLatin1(error.code)},
            {"location", QVariant::fromValue(error.location)},
            {"nearestExisting", QVariant::fromValue(error.nearestExisting)}};
}

void DirectoryModel::setPath(const QVariant &value) {
    const auto requested = Location::fromVariant(value);
    const bool empty =
        !value.isValid() ||
        (value.metaType() == QMetaType::fromType<QString>() && value.toString().isEmpty()) ||
        (value.metaType() == QMetaType::fromType<QByteArray>() && value.toByteArray().isEmpty());
    const auto effectivePath = m_pendingPath ? *m_pendingPath : m_path;
    if ((requested.valid() && requested == Location::fromVariant(effectivePath)) ||
        value == effectivePath)
        return;
    ++m_visit;
    completeRechecks(true);
    if (m_applying) {
        // Finish the current Qt begin/end pair before changing folders.
        m_pendingPath = value;
        return;
    }
    m_applying = true;
    changePath(value, requested, empty);
    m_applying = false;
    applyPendingPath();
}

void DirectoryModel::applyPendingPath() {
    if (m_pendingPath) {
        const auto path = *std::exchange(m_pendingPath, {});
        const auto visit = m_visit;
        setPath(path);
        if (visit == m_visit)
            repeatDroppedReads();
    }
}

void DirectoryModel::repeatDroppedReads() {
    // Away and back while rows were applied: the path is the same, but answers
    // still on their way belong to the visit that ended.
    const bool factsMissing = std::any_of(m_entries.cbegin(), m_entries.cend(),
                                          [](const auto &entry) { return entry.data()->pending; });
    if (m_publishScan || (!m_scanRunning && !factsMissing))
        return;
    m_scanRunning = false;
    // This also replaces a recheck's own read, which knew the holds it may pass.
    for (auto &check : m_rechecks)
        check.scan = 0;
    if (m_status != Loading && m_loadedPath.valid())
        refreshLoaded();
    else
        refresh();
}

void DirectoryModel::restoreLoadedEntries() {
    m_sourcePath = m_loadedPath;
    m_entries = renamedLoadedEntries();
    m_sourceWatches = m_loadedWatches;
    m_sourceFolderFacts = m_folderFacts;
    m_sourcePhysicalFolder = m_physicalFolder;
    m_sourceMounts = m_loadedMounts;
}

QList<Entry> DirectoryModel::renamedLoadedEntries() const {
    auto entries = m_loadedEntries;
    for (const auto &[oldEntry, newEntry] : m_renames)
        for (auto &entry : entries)
            if (entry.data()->name == oldEntry.data()->name)
                entry = newEntry;
    return entries;
}

void DirectoryModel::changePath(const QVariant &value, const Location &requested, bool empty) {
    const auto visit = m_visit;
    cancelPendingWatches();
    m_path = value;
    m_requested = requested;
    m_scanRunning = false;
    m_refreshAgain = false;
    m_publishScan = false;
    m_projectionDirty = false;
    m_deferred.clear();
    m_deferredScans.clear();
    m_readNames.clear();
    m_readAllowedHolds.clear();
    m_refreshing = false;
    m_error.clear();
    restoreLoadedEntries();
    if (empty) {
        // Set first: signals from clearing must not find an empty listing ready.
        m_status = Empty;
        m_refreshError.clear();
        m_stale = false;
        clearListing();
        if (visit != m_visit) {
            updateArranging();
            return;
        }
    } else if (!requested.valid()) {
        m_error = errorMap({"invalid", requested, {}});
        m_status = Error;
        m_sourcePath = m_loadedPath;
    } else if (requested == m_loadedPath || requested == m_loadedRequest) {
        m_status = Ready;
        requestScan(m_loadedPath, true);
    } else {
        m_status = Loading;
        requestScan(requested, false);
    }
    if (!empty && m_status != Loading)
        requestProjection();
    emit pathChanged();
    if (visit == m_visit)
        emit stateChanged();
    updateArranging();
    if (visit == m_visit)
        schedulePolling();
}

void DirectoryModel::clearListing() {
    const auto visit = m_visit;
    ++m_listing;
    beginResetModel();
    m_entries.clear();
    m_loadedEntries.clear();
    m_rows.clear();
    m_index.clear();
    m_indexDirty = false;
    m_mimeTypes.clear();
    m_renames.clear();
    m_deferred.clear();
    m_deferredScans.clear();
    m_readNames.clear();
    m_readAllowedHolds.clear();
    m_publishScan = false;
    m_holds.clear();
    m_repeatHeldScan = false;
    m_loadedPath = {};
    m_loadedRequest = {};
    m_sourcePath = {};
    dropWatches();
    m_watching = Off;
    m_folderFacts.reset();
    m_loadedMounts.reset();
    m_loadedCanWrite = false;
    m_hiddenCount = 0;
    m_excludedCount = 0;
    endResetModel();
    completeRechecks(true);
    if (visit == m_visit)
        emit countsChanged();
}

void DirectoryModel::refresh() {
    if (!m_requested.valid())
        return;
    if (m_scanRunning) {
        m_refreshAgain = true;
        return;
    }
    if (m_status == Error || !m_loadedPath.valid() ||
        (m_requested != m_loadedRequest && m_requested != m_loadedPath)) {
        m_status = Loading;
        m_error.clear();
        requestScan(m_requested, false);
    } else {
        requestScan(m_loadedPath, true);
    }
    emit stateChanged();
}

void DirectoryModel::refreshLoaded() {
    if (!m_loadedPath.valid())
        return;
    if (m_scanRunning) {
        m_refreshAgain = true;
        return;
    }
    requestScan(m_loadedPath, true);
    emit stateChanged();
}

void DirectoryModel::requestScan(const Location &path, bool refresh) {
    stopPolling();
    const auto visit = m_visit;
    const auto listing = m_listing;
    const auto scan = ++m_scan;
    m_scanRunning = true;
    m_refreshing = refresh;
    m_deferred.clear();
    m_deferredScans.clear();
    m_readNames.clear();
    m_readAllowedHolds.clear();
    m_services->whenMountsReady(this, [this, visit, listing, scan, path, refresh](auto result) {
        if (!currentListing(visit, listing) || scan != m_scan)
            return;
        if (!result.error.isEmpty()) {
            scanFailed(path, refresh, {result.error, path, {}});
            return;
        }
        submitScan(visit, scan, path, refresh);
    });
}

void DirectoryModel::submitScan(quint64 visit, quint64 scan, Location path, bool refresh) {
    const auto mounts = m_services->mounts->snapshot();
    const auto route = readRoute(*mounts, path);
    const auto rename = m_rename;
    const auto listing = m_listing;
    const auto scanFolder = m_services->scan;
    ScanOptions options;
    options.names = m_readNames;
    options.expectedFolder = m_folderFacts;
    options.watch = m_watch && options.names.isEmpty();
    options.watches = options.watch ? createWatches() : nullptr;
    options.hub = m_services->hub;
    m_services->reads->submit(
        route.key, route.local, this,
        [path, mounts, scanFolder, options](const auto &progress) {
            auto current = options;
            current.progress = progress;
            auto result = scanFolder(path, *mounts, current);
            result.mounts = mounts;
            return ReadPool::Result{QVariant::fromValue(std::move(result)), {}};
        },
        [this, visit, listing, scan, rename, path, refresh](auto result) {
            if (!currentListing(visit, listing) || scan != m_scan)
                return;
            auto scanned = result.value.template value<ScanResult>();
            if (!result.error.isEmpty())
                scanned.error = {result.error, path, {}};
            scanFinished(visit, listing, scan, rename, path, refresh, std::move(scanned));
        });
}

void DirectoryModel::scanFinished(quint64 visit, quint64 listing, quint64 scan, quint64 rename,
                                  Location path, bool refresh, ScanResult result) {
    if (!currentListing(visit, listing) || scan != m_scan)
        return;
    if (rename != m_rename) {
        if (m_readNames.isEmpty())
            requestScan(path, refresh);
        else
            requestNamed(m_readNames);
        return;
    }
    if (!result.error.code.isEmpty()) {
        scanFailed(path, refresh, result.error);
        return;
    }
    if (result.rescan) {
        requestScan(path, refresh);
        return;
    }
    if (!m_readNames.isEmpty())
        result = mergeNamed(std::move(result));
    preserveHeldEntries(result);
    m_entries = result.folder == m_sourcePath ? preservePendingFacts(result.entries, m_entries)
                                              : std::move(result.entries);
    m_sourcePath = result.folder;
    m_sourceCanWrite = result.canWrite;
    m_sourceWatches = result.watches;
    m_sourceFolderFacts = result.folderFacts;
    m_sourcePhysicalFolder = result.physicalFolder;
    m_sourceMounts = result.mounts;
    m_deferred = std::move(result.deferred);
    m_publishScan = true;
    m_scanIsRefresh = refresh;
    m_scanRequest = path;
    requestProjection();
}

ScanResult DirectoryModel::mergeNamed(ScanResult result) {
    auto entries = preservePendingFacts(std::move(result.entries), m_entries);
    auto merged = m_entries;
    merged.removeIf([&](const auto &entry) { return m_readNames.contains(entry.data()->name); });
    merged.append(entries);
    result.entries = std::move(merged);
    result.watches = m_loadedWatches;
    return result;
}

QList<Entry> DirectoryModel::preservePendingFacts(QList<Entry> entries, const QList<Entry> &known) {
    QHash<QByteArray, Entry> previous;
    for (const auto &entry : known)
        previous.insert(entry.data()->name, entry);
    for (auto &entry : entries) {
        const auto old = previous.constFind(entry.data()->name);
        if (!entry.data()->pending || old == previous.cend())
            continue;
        auto data = *entry.data();
        const auto &before = *old->data();
        const bool sameOwn = data.own && before.own && data.own->device == before.own->device &&
                             data.own->inode == before.own->inode &&
                             data.own->type == before.own->type;
        // A mount placeholder intentionally has no own facts until its follow-up.
        const bool mountPlaceholder =
            data.mountFolder && !data.own && data.location == before.location;
        if ((!sameOwn && !mountPlaceholder) || data.linkText != before.linkText)
            continue;
        if (mountPlaceholder)
            data.own = before.own;
        data.target = before.target;
        data.broken = before.broken;
        entry = Entry::fromData(std::move(data));
    }
    return entries;
}

void DirectoryModel::scanFailed(Location path, bool refresh, ScanError error) {
    m_applying = true;
    applyScanFailure(path, refresh, std::move(error));
    m_applying = false;
    applyPendingPath();
}

void DirectoryModel::applyScanFailure(Location path, bool refresh, ScanError error) {
    const auto visit = m_visit;
    if (refresh) {
        m_refreshing = false;
        m_refreshError = errorMap(error);
        m_stale = true;
        if (error.code == "permission")
            m_loadedCanWrite = false;
        if (error.code == "missing" || error.code == "not-a-folder") {
            const bool requestedGone =
                m_requested == m_loadedRequest || m_requested == m_loadedPath;
            if (requestedGone) {
                m_status = Error;
                m_error = errorMap(error);
            }
            clearListing();
            if (visit != m_visit) {
                updateArranging();
                return;
            }
        }
    } else {
        m_error = errorMap(error);
        m_status = Error;
    }
    Q_UNUSED(path)
    // An unsuccessful navigation never changes the source behind the old rows.
    restoreLoadedEntries();
    m_publishScan = false;
    emit stateChanged();
    if (visit == m_visit) {
        finishScan();
        requestProjection();
    } else {
        updateArranging();
    }
}

void DirectoryModel::finishScan() {
    m_scanRunning = false;
    m_readAllowedHolds.clear();
    completeRechecks();
    dispatchRechecks();
    if (std::exchange(m_refreshAgain, false))
        refresh();
    dispatchChanges();
    schedulePolling();
}

QList<DeferredScan> DirectoryModel::currentDeferred(quint64 scan,
                                                    const QList<DeferredScan> &groups) {
    const auto held = heldNames();
    QList<DeferredScan> result;
    for (const auto &group : groups) {
        DeferredScan current{group.key, {}};
        for (const auto &entry : group.entries) {
            const auto &name = entry.entry.data()->name;
            if (m_deferredScans.value(name) != scan)
                continue;
            if (held.contains(name))
                m_repeatHeldScan = true;
            else
                current.entries.append(entry);
        }
        if (!current.entries.isEmpty())
            result.append(std::move(current));
    }
    return result;
}

void DirectoryModel::submitDeferred(quint64 visit, quint64 listing, quint64 scan,
                                    const QList<DeferredScan> &groups) {
    if (!currentListing(visit, listing))
        return;
    const auto mounts = m_services->mounts->snapshot();
    const auto scanDeferred = m_services->deferred;
    for (const auto &group : groups) {
        for (const auto &entry : group.entries)
            m_deferredScans.insert(entry.entry.data()->name, scan);
        const auto mount = MountTable::covering(*mounts, Location::fromBytes(group.key));
        m_services->reads->submit(
            group.key, mount && mount->local, this,
            [group, mounts, scanDeferred](const auto &progress) {
                return ReadPool::Result{QVariant::fromValue(scanDeferred(group, *mounts, progress)),
                                        {}};
            },
            [this, visit, listing, scan, group](auto result) {
                if (!currentListing(visit, listing))
                    return;
                const auto current = currentDeferred(scan, {group});
                if (current.isEmpty())
                    return;
                auto scanned = result.value.template value<ScanResult>();
                if (!result.error.isEmpty())
                    scanned = deferredTimedOut(current.first());
                deferredFinished(visit, listing, scan, current.first(), std::move(scanned));
            });
    }
}

ScanResult DirectoryModel::deferredTimedOut(const DeferredScan &group) const {
    // Keep known facts rather than restoring old placeholders. Index once for
    // the whole batch; one dead mount may have thousands of pending links.
    QHash<QByteArray, Entry> current;
    for (const auto &entry : m_entries)
        current.insert(entry.data()->name, entry);
    ScanResult result;
    for (const auto &pending : group.entries) {
        const auto entry = current.constFind(pending.entry.data()->name);
        if (entry == current.cend() || !entry->data()->pending)
            continue;
        auto data = *entry->data();
        data.pending = false;
        result.entries.append(Entry::fromData(std::move(data)));
    }
    return result;
}

void DirectoryModel::deferredFinished(quint64 visit, quint64 listing, quint64 scan,
                                      const DeferredScan &group, ScanResult result) {
    if (!currentListing(visit, listing))
        return;
    QSet<QByteArray> names;
    for (const auto &entry : group.entries)
        names.insert(entry.entry.data()->name);
    QHash<QByteArray, Entry> updates;
    for (const auto &entry : result.entries)
        updates.insert(entry.data()->name, entry);
    for (auto &entry : m_entries)
        if (auto update = updates.constFind(entry.data()->name);
            names.contains(entry.data()->name) && update != updates.cend())
            entry = *update;
    requestProjection();
    if (currentListing(visit, listing))
        submitDeferred(visit, listing, scan, currentDeferred(scan, result.deferred));
}

void DirectoryModel::requestProjection() {
    m_projectionDirty = true;
    if (!m_projectionRunning && m_sourcePath.valid())
        startProjection();
    updateArranging();
}

// Application code runs here and may change the model again.
void DirectoryModel::updateArranging() {
    const bool arranging = m_sourcePath.valid() && (m_projectionRunning || m_projectionDirty);
    if (std::exchange(m_arranging, arranging) != arranging)
        emit arrangingChanged();
}

void DirectoryModel::startProjection() {
    m_projectionRunning = true;
    m_projectionDirty = false;
    ProjectionInput input;
    input.entries = m_entries;
    input.settings = m_settings;
    if (m_sourcePath == m_loadedPath) {
        input.shown = m_rows;
        input.mimeTypes = m_mimeTypes;
        input.renames = m_renames;
    }
    input.context.visit = m_visit;
    input.context.listing = m_listing;
    input.context.scan = m_scan;
    input.context.rename = m_rename;
    input.context.completesScan = std::exchange(m_publishScan, false);
    input.context.refresh = m_scanIsRefresh;
    input.context.canWrite = m_sourceCanWrite;
    input.context.folder = m_sourcePath;
    input.context.request = m_scanRequest;
    input.context.entries = m_entries;
    input.context.deferred = m_deferred;
    input.context.renames = input.renames;
    input.context.folderFacts = m_sourceFolderFacts;
    input.context.physicalFolder = m_sourcePhysicalFolder;
    input.context.mounts = m_sourceMounts;
    input.context.watches = m_sourceWatches;
    input.context.named = !m_readNames.isEmpty();
    m_services->projections->submit(this, std::move(input),
                                    [this](auto result) { projectionFinished(std::move(result)); });
}

void DirectoryModel::projectionFinished(ProjectionOutput output) {
    // Keep the worker slot occupied while signals run application code.
    const bool current = currentListing(output.context.visit, output.context.listing);
    if (current && output.context.rename != m_rename) {
        m_publishScan |= output.context.completesScan && output.context.scan == m_scan;
        m_projectionDirty = true;
    } else if (current) {
        m_applying = true;
        applyProjection(std::move(output));
        m_applying = false;
        // A reentrant setter can cancel a pending navigation back to the current
        // path. Its no-op still needs to complete any interrupted row steps.
        if (m_pendingPath)
            m_projectionDirty = true;
    }
    m_projectionRunning = false;
    applyPendingPath();
    if (m_projectionDirty)
        requestProjection();
    else
        updateArranging();
}

void DirectoryModel::applyProjection(ProjectionOutput output) {
    const auto context = std::move(output.context);
    const auto visit = context.visit;
    const auto listing = context.listing;
    const auto scan = context.scan;
    const bool reset = m_loadedPath != context.folder;
    if (reset)
        clearGatheredChanges();
    m_loadedEntries = context.entries;
    if (reset) {
        beginResetModel();
        m_rows = output.projection.entries;
        m_loadedPath = context.folder;
        m_mimeTypes = std::move(output.mimeTypes);
        m_index = std::move(output.index);
        m_indexDirty = false;
        m_renames.clear();
        adoptProjectionState(context, int(output.projection.hiddenCount),
                             int(output.projection.excludedCount));
        endResetModel();
        completeRechecks(true);
        if (!currentListing(visit, listing))
            return;
    } else {
        for (const auto &rename : output.renamedRows)
            m_rows[rename.row] = rename.entry;
        m_indexDirty = true;
        m_mimeTypes = std::move(output.mimeTypes);
        if (!(output.bulk ? applyBulkSteps(output, visit, listing)
                          : applySmallSteps(output, visit, listing)))
            return;
        m_rows = std::move(output.projection.entries);
        m_index = std::move(output.index);
        m_indexDirty = false;
        adoptProjectionState(context, int(output.projection.hiddenCount),
                             int(output.projection.excludedCount));
        for (const auto &update : output.changes.updates) {
            emit dataChanged(index(int(update.row)), index(int(update.row)));
            if (!currentListing(visit, listing))
                return;
        }
        for (const auto &[oldEntry, newEntry] : context.renames) {
            Q_UNUSED(oldEntry)
            const auto row = m_index.value(newEntry.data()->name, -1);
            if (row >= 0)
                emit dataChanged(index(row), index(row));
            if (!currentListing(visit, listing))
                return;
        }
    }
    emit countsChanged();
    if (!currentListing(visit, listing))
        return;
    emit stateChanged();
    if (!currentListing(visit, listing))
        return;
    for (const auto &[oldEntry, newEntry] : context.renames) {
        if (!currentListing(visit, listing))
            return;
        // Forget only the rename whose announcement is about to run.
        m_renames.removeFirst();
        emit entryRenamed(oldEntry, newEntry);
        if (!currentListing(visit, listing))
            return;
    }
    if (!m_scanRunning)
        completeRechecks();
    if (!currentListing(visit, listing))
        return;
    if (context.completesScan) {
        if (context.refresh)
            emit refreshed();
        if (currentListing(visit, listing) && scan == m_scan) {
            submitDeferred(visit, listing, scan, context.deferred);
            finishScan();
        }
    }
}

void DirectoryModel::adoptProjectionState(const ProjectionContext &context, int hiddenCount,
                                          int excludedCount) {
    m_hiddenCount = hiddenCount;
    m_excludedCount = excludedCount;
    if (!context.completesScan)
        return;
    adoptWatches(context);
    m_loadedCanWrite = context.canWrite;
    m_loadedRequest = context.refresh ? m_loadedRequest : context.request;
    if (!context.refresh) {
        m_status = Ready;
        m_error.clear();
    }
    m_refreshing = false;
    m_stale = false;
    m_refreshError.clear();
}

bool DirectoryModel::currentListing(quint64 visit, quint64 listing) const {
    return visit == m_visit && listing == m_listing;
}

bool DirectoryModel::applySmallSteps(const ProjectionOutput &output, quint64 visit,
                                     quint64 listing) {
    for (const auto &range : output.changes.removals) {
        removeRange(int(range.first), int(range.last), [&] {
            m_rows.remove(range.first, range.last - range.first + 1);
            m_indexDirty = true;
        });
        if (!currentListing(visit, listing))
            return false;
    }
    for (const auto &move : output.moves) {
        beginMoveRows({}, move.from, move.from, {}, move.before);
        m_rows.move(move.from, move.from < move.before ? move.before - 1 : move.before);
        m_indexDirty = true;
        endMoveRows();
        if (!currentListing(visit, listing))
            return false;
    }
    for (const auto &insertion : output.changes.insertions) {
        insertRange(int(insertion.row), int(insertion.entries.size()), [&] {
            for (qsizetype i = 0; i < insertion.entries.size(); ++i)
                m_rows.insert(insertion.row + i, insertion.entries[i]);
            m_indexDirty = true;
        });
        if (!currentListing(visit, listing))
            return false;
    }
    return true;
}

bool DirectoryModel::applyBulkSteps(const ProjectionOutput &output, quint64 visit,
                                    quint64 listing) {
    if (!applyLayout(output.retainedLayout, visit, listing))
        return false;
    if (count() > output.retainedCount) {
        removeRange(output.retainedCount, count() - 1, [&] {
            m_rows.resize(output.retainedCount);
            m_indexDirty = true;
        });
        if (!currentListing(visit, listing))
            return false;
    }
    if (!output.appended.isEmpty()) {
        insertRange(count(), int(output.appended.size()), [&] {
            m_rows.append(output.appended);
            m_indexDirty = true;
        });
        if (!currentListing(visit, listing))
            return false;
    }
    return applyLayout(output.finalLayout, visit, listing);
}

bool DirectoryModel::applyLayout(const ListingLayout &layout, quint64 visit, quint64 listing) {
    if (!layout.needed)
        return currentListing(visit, listing);
    emit layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);
    if (!currentListing(visit, listing)) {
        emit layoutChanged({}, QAbstractItemModel::VerticalSortHint);
        return false;
    }
    const auto oldIndexes = persistentIndexList();
    m_rows = layout.rows;
    m_indexDirty = true;
    QModelIndexList newIndexes;
    for (const auto &old : oldIndexes)
        newIndexes.append(index(layout.destinations[old.row()]));
    changePersistentIndexList(oldIndexes, newIndexes);
    emit layoutChanged({}, QAbstractItemModel::VerticalSortHint);
    return currentListing(visit, listing);
}

void DirectoryModel::rebuildIndex() const {
    m_index.clear();
    for (int row = 0; row < count(); ++row)
        m_index.insert(m_rows[row].data()->name, row);
    m_indexDirty = false;
}

void DirectoryModel::applyEntryRenamed(const Entry &oldEntry, const Entry &newEntry) {
    if (!oldEntry.data() || !newEntry.data() || oldEntry.location().parent() != m_loadedPath ||
        newEntry.location().parent() != m_loadedPath)
        return;
    if (m_sourcePath == m_loadedPath)
        for (auto &entry : m_entries)
            if (entry.data()->name == oldEntry.data()->name) {
                entry = newEntry;
                break;
            }
    // The scan may already have observed the rename. Announcing the operation
    // belongs to its projection, not to whether the old name was still present.
    m_renames.append({oldEntry, newEntry});
    ++m_rename;
    requestProjection();
}

} // namespace Fio
