// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/entry.h"
#include "core/typerules.h"
#include <QLocale>

namespace Fio {

struct ProjectionSettings {
    enum SortKey { Name, Size, Type, Modified };
    bool showHidden = false;
    QStringList queries;
    QString prefix;
    TypeRules typeRules;
    bool foldersOnly = false;
    SortKey sortKey = Name;
    bool descending = false;
    QLocale locale;
};

struct Projection {
    QList<Entry> entries;
    qsizetype hiddenCount = 0;
    qsizetype excludedCount = 0;
};

// Pure calculation. The model dispatches this on its projection worker, never ReadPool.
Projection project(const QList<Entry> &entries, const ProjectionSettings &settings);

} // namespace Fio
