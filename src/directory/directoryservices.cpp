// SPDX-License-Identifier: LGPL-3.0-or-later
#include "directoryservices.h"
#include <QCoreApplication>

namespace Fio {

DirectoryServices::DirectoryServices(QObject *parent, ReadPool::Clock clock,
                                     ReadPool::Limits limits,
                                     std::shared_ptr<MountTable::Source> source,
                                     ProjectionWorker::Calculate calculate)
    : QObject(parent), mounts(std::make_shared<MountTable>(nullptr, std::move(source))),
      reads(clock ? new ReadPool(std::move(clock), limits, this) : new ReadPool(this)),
      changes(new ChangePool(this)), projections(new ProjectionWorker(this, std::move(calculate))),
      hub(std::make_shared<WatchHub>()), models(new ModelRegistry(this)) {
    changes->setCompletion(
        [this](const auto &touched, auto done) { models->recheck(touched, std::move(done)); });
}

DirectoryServices *DirectoryServices::instance() {
    auto app = QCoreApplication::instance();
    Q_ASSERT(app && app->thread() == QThread::currentThread());
    auto services =
        qobject_cast<DirectoryServices *>(app->property("_fioqml_services").value<QObject *>());
    if (!services) {
        services = new DirectoryServices(app);
        app->setProperty("_fioqml_services", QVariant::fromValue<QObject *>(services));
    }
    return services;
}

void DirectoryServices::whenMountsReady(QObject *requester, ReadPool::Finished finished) {
    if (mounts->loaded()) {
        finished({});
        return;
    }
    reads->submit(
        "fioqml:mount-table", true, requester,
        [table = mounts](const auto &) {
            return ReadPool::Result{{}, table->waitUntilLoaded() ? "" : "unavailable"};
        },
        std::move(finished));
}

} // namespace Fio
