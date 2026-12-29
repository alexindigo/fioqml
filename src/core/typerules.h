// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <QStringList>
#include <QVariant>

namespace Fio {

struct TypeRule {
    enum Kind { Glob, Mime };
    Kind kind = Glob;
    QString pattern;
};

class TypeRules {
public:
    TypeRules() = default;
    explicit TypeRules(QList<TypeRule> rules);
    static TypeRules fromVariantList(const QVariantList &rules);
    bool matches(const QString &name) const;
    QStringList suffixes() const;
    static bool matchesGlob(const QString &name, const QString &pattern);
    static QString literalSuffix(const QString &pattern);

private:
    QList<TypeRule> m_rules;
};

} // namespace Fio
