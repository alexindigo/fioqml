// SPDX-License-Identifier: LGPL-3.0-or-later
#include "projectionworker.h"
#include <QMimeDatabase>
#include <QMimeType>
#include <algorithm>
#include <memory>
#include <mutex>

namespace Fio {
namespace {

struct ProjectionDelivery {
    std::mutex mutex;
    QObject *receiver = nullptr;
};

class ProjectionReceiver final : public QObject {
public:
    ProjectionReceiver(QObject *parent, const std::shared_ptr<ProjectionDelivery> &delivery)
        : QObject(parent), m_delivery(delivery) {
        m_delivery->receiver = this;
    }
    ~ProjectionReceiver() override {
        std::lock_guard lock(m_delivery->mutex);
        m_delivery->receiver = nullptr;
    }

private:
    std::shared_ptr<ProjectionDelivery> m_delivery;
};

void deliverProjection(const std::shared_ptr<ProjectionDelivery> &delivery, ProjectionOutput output,
                       ProjectionWorker::Finished finished) {
    std::lock_guard lock(delivery->mutex);
    if (auto receiver = delivery->receiver)
        QMetaObject::invokeMethod(
            receiver,
            [receiver, output = std::move(output), finished = std::move(finished)]() mutable {
                receiver->deleteLater();
                finished(std::move(output));
            },
            Qt::QueuedConnection);
}

void loadMimeDatabase() { QMimeDatabase().allMimeTypes(); }

QHash<QByteArray, int> rowIndex(const QList<Entry> &rows) {
    QHash<QByteArray, int> result;
    result.reserve(rows.size());
    for (int row = 0; row < rows.size(); ++row)
        result.insert(rows[row].data()->name, row);
    return result;
}

ListingLayout prepareLayout(const QList<Entry> &before, QList<Entry> after) {
    ListingLayout result;
    const auto positions = rowIndex(after);
    for (int row = 0; row < before.size(); ++row) {
        const int destination = positions.value(before[row].data()->name);
        result.destinations.append(destination);
        result.needed |= destination != row;
    }
    result.rows = std::move(after);
    return result;
}

void prepareBulkSteps(ProjectionOutput &result, const QList<Entry> &shown) {
    const auto oldIndex = rowIndex(shown);
    QList<Entry> retained;
    for (const auto &entry : result.projection.entries) {
        const auto old = oldIndex.constFind(entry.data()->name);
        if (old == oldIndex.cend())
            result.appended.append(entry);
        else
            retained.append(shown[*old]);
    }
    result.retainedCount = int(retained.size());
    auto first = retained;
    for (const auto &entry : shown)
        if (!result.index.contains(entry.data()->name))
            first.append(entry);
    result.retainedLayout = prepareLayout(shown, std::move(first));
    retained.append(result.appended);
    result.finalLayout = prepareLayout(retained, result.projection.entries);
}

void prepareSmallMoves(ProjectionOutput &result, QList<Entry> shown) {
    for (const auto &range : result.changes.removals)
        shown.remove(range.first, range.last - range.first + 1);
    auto positions = rowIndex(shown);
    for (const auto &move : result.changes.moves) {
        const int from = positions.value(move.name);
        const int before = move.before.isEmpty() ? int(shown.size()) : positions.value(move.before);
        const int to = from < before ? before - 1 : before;
        if (from == to)
            continue;
        result.moves.append({from, before});
        shown.move(from, to);
        positions = rowIndex(shown);
    }
}

void prepareSteps(ProjectionOutput &result, QList<Entry> shown,
                  const QList<QPair<Entry, Entry>> &renames) {
    auto positions = rowIndex(shown);
    for (const auto &[oldEntry, newEntry] : renames) {
        const auto row = positions.constFind(oldEntry.data()->name);
        if (row != positions.cend()) {
            const int number = *row;
            shown[number] = newEntry;
            result.renamedRows.append({number, newEntry});
            positions.remove(oldEntry.data()->name);
            positions.insert(newEntry.data()->name, number);
        }
    }
    result.index = rowIndex(result.projection.entries);
    result.changes = diff(shown, result.projection.entries);
    result.bulk = result.changes.removals.size() + result.changes.moves.size() +
                      result.changes.insertions.size() >
                  64;
    if (result.bulk)
        prepareBulkSteps(result, shown);
    else
        prepareSmallMoves(result, std::move(shown));
}

QHash<QByteArray, QString> prepareMimeTypes(const ProjectionInput &input,
                                            const QList<Entry> &visible) {
    QHash<QByteArray, QString> result;
    for (const auto &entry : input.entries) {
        const auto found = input.mimeTypes.constFind(entry.data()->name);
        if (found != input.mimeTypes.cend())
            result.insert(found.key(), *found);
    }
    QMimeDatabase database;
    for (const auto &entry : visible)
        if (!result.contains(entry.data()->name))
            result.insert(
                entry.data()->name,
                database.mimeTypeForFile(entry.name(), QMimeDatabase::MatchExtension).name());
    return result;
}

} // namespace

ProjectionWorker::ProjectionWorker(QObject *parent, Calculate calculate)
    : QObject(parent), m_worker(new QObject), m_calculate(std::move(calculate)) {
    m_worker->moveToThread(&m_thread);
    m_thread.start();
}

ProjectionWorker::~ProjectionWorker() {
    m_thread.quit();
    m_thread.wait();
    // Application children die after Qt has disabled deferred deletion.
    // The event loop is stopped; no callback can race this deletion.
    delete m_worker;
}

void ProjectionWorker::submit(QObject *requester, ProjectionInput input, Finished finished) {
    auto delivery = std::make_shared<ProjectionDelivery>();
    new ProjectionReceiver(requester, delivery);
    QMetaObject::invokeMethod(
        m_worker,
        [delivery, input = std::move(input), calculate = m_calculate,
         finished = std::move(finished)]() mutable {
            deliverProjection(delivery, calculate(std::move(input)), std::move(finished));
        },
        Qt::QueuedConnection);
}

void ProjectionWorker::warmMimeDatabase() {
    if (std::exchange(m_mimeWarmed, true))
        return;
    QMetaObject::invokeMethod(m_worker, loadMimeDatabase, Qt::QueuedConnection);
}

ProjectionOutput ProjectionWorker::calculateListing(ProjectionInput input) {
    ProjectionOutput result;
    result.projection = project(input.entries, input.settings);
    result.mimeTypes = prepareMimeTypes(input, result.projection.entries);
    prepareSteps(result, std::move(input.shown), input.renames);
    result.context = std::move(input.context);
    return result;
}

} // namespace Fio
