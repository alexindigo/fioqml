// SPDX-License-Identifier: LGPL-3.0-or-later
#include "modelregistry.h"
#include "directorymodel.h"
#include <QPointer>
#include <utility>

namespace Fio {

struct ModelRegistry::Pending {
    int remaining = 1;
    std::function<void()> done;
    void finish() {
        if (auto callback = std::exchange(done, {}))
            callback();
    }
    void applied() {
        if (!--remaining)
            finish();
    }
};

ModelRegistry::ModelRegistry(QObject *parent) : QObject(parent) {}
ModelRegistry::~ModelRegistry() {
    for (const auto &weak : std::as_const(m_pending))
        if (auto pending = weak.lock())
            pending->finish();
}
void ModelRegistry::add(DirectoryModel *model) { m_models.insert(model); }
void ModelRegistry::remove(DirectoryModel *model) { m_models.remove(model); }
void ModelRegistry::recheck(const QList<FolderChange> &changes, std::function<void()> done) {
    auto pending = std::make_shared<Pending>();
    pending->done = std::move(done);
    m_pending.removeIf([](const auto &weak) { return weak.expired(); });
    m_pending.append(pending);
    // Snapshot before any model callback can navigate or destroy another model.
    QList<QPointer<DirectoryModel>> models;
    for (auto model : std::as_const(m_models))
        models.append(model);
    for (const auto &model : models) {
        if (!model)
            continue;
        QSet<QByteArray> names;
        for (const auto &change : changes)
            if (model->showsFolder(change.folder))
                names.unite(change.names);
        if (names.isEmpty())
            continue;
        ++pending->remaining;
        model->recheck(std::move(names), [pending] { pending->applied(); });
    }
    pending->applied();
}

} // namespace Fio
