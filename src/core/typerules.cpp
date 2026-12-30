// SPDX-License-Identifier: LGPL-3.0-or-later
#include "typerules.h"
#include <QMimeDatabase>
#include <QMimeType>
#include <QSet>
#include <optional>

namespace Fio {
namespace {

struct GlobToken {
    enum Kind { Literal, Any, Star, Class };
    Kind kind = Literal;
    char32_t value = 0;
    bool negated = false;
    QList<std::pair<char32_t, char32_t>> ranges;
};

QList<GlobToken> globTokens(const QString &pattern) {
    const auto chars = pattern.toUcs4();
    QList<GlobToken> result;
    for (qsizetype i = 0; i < chars.size(); ++i) {
        GlobToken token;
        token.value = chars[i];
        if (chars[i] == '*')
            token.kind = GlobToken::Star;
        else if (chars[i] == '?')
            token.kind = GlobToken::Any;
        else if (chars[i] == '[') {
            auto first = i + 1;
            token.negated = first < chars.size() && chars[first] == '!';
            if (token.negated)
                ++first;
            auto end = first;
            while (end < chars.size() && chars[end] != ']')
                ++end;
            if (end < chars.size() && end > first) {
                token.kind = GlobToken::Class;
                for (auto j = first; j < end; ++j) {
                    const auto low = chars[j];
                    auto high = low;
                    if (j + 2 < end && chars[j + 1] == '-') {
                        high = chars[j + 2];
                        j += 2;
                    }
                    token.ranges.append({low, high});
                }
                i = end;
            }
        }
        result.append(std::move(token));
    }
    return result;
}

bool tokenMatches(const GlobToken &token, char32_t value) {
    if (token.kind == GlobToken::Any)
        return true;
    if (token.kind == GlobToken::Literal)
        return value == token.value;
    bool found = false;
    for (const auto &[low, high] : token.ranges)
        found = found || (value >= low && value <= high);
    return token.kind == GlobToken::Class && (found != token.negated);
}

bool mimeNameMatches(const QMimeType &type, const QString &pattern) {
    if (TypeRules::matchesGlob(type.name(), pattern))
        return true;
    for (const auto &alias : type.aliases())
        if (TypeRules::matchesGlob(alias, pattern))
            return true;
    return false;
}

bool mimeMatches(const QMimeType &type, const QString &pattern, const QMimeDatabase &database) {
    if (mimeNameMatches(type, pattern))
        return true;
    for (const auto &parent : type.allAncestors())
        if (mimeNameMatches(database.mimeTypeForName(parent), pattern))
            return true;
    return false;
}

bool suffixCharacter(QChar ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
           ch == '_' || ch == '+' || ch == '-';
}

} // namespace

TypeRules::TypeRules(QList<TypeRule> rules) : m_rules(std::move(rules)) {}

TypeRules TypeRules::fromVariantList(const QVariantList &rules) {
    QList<TypeRule> result;
    for (const auto &value : rules) {
        const auto rule = value.toMap();
        if (rule.contains("glob"))
            result.append({TypeRule::Glob, rule.value("glob").toString()});
        else if (rule.contains("mime"))
            result.append({TypeRule::Mime, rule.value("mime").toString()});
    }
    return TypeRules(std::move(result));
}

bool TypeRules::matchesGlob(const QString &name, const QString &pattern) {
    const auto tokens = globTokens(pattern);
    const auto chars = name.toUcs4();
    qsizetype text = 0, rule = 0, star = -1, retry = 0;
    while (text < chars.size()) {
        if (rule < tokens.size() && tokens[rule].kind == GlobToken::Star) {
            star = rule++;
            retry = text;
        } else if (rule < tokens.size() && tokenMatches(tokens[rule], chars[text])) {
            ++rule;
            ++text;
        } else if (star >= 0) {
            rule = star + 1;
            text = ++retry;
        } else {
            return false;
        }
    }
    while (rule < tokens.size() && tokens[rule].kind == GlobToken::Star)
        ++rule;
    return rule == tokens.size();
}

bool TypeRules::matches(const QString &name) const {
    if (m_rules.isEmpty())
        return true;
    QMimeDatabase database;
    std::optional<QList<QMimeType>> types;
    for (const auto &rule : m_rules) {
        if (rule.kind == TypeRule::Glob) {
            if (matchesGlob(name, rule.pattern))
                return true;
        } else {
            if (!types)
                types = database.mimeTypesForFileName(name);
            for (const auto &type : *types)
                if (mimeMatches(type, rule.pattern, database))
                    return true;
        }
    }
    return false;
}

QString TypeRules::literalSuffix(const QString &pattern) {
    if (!pattern.startsWith("*."))
        return {};
    QString text;
    for (qsizetype i = 2; i < pattern.size(); ++i) {
        if (pattern[i] != '[') {
            text += pattern[i];
            continue;
        }
        const auto end = pattern.indexOf(']', i + 1);
        if (end <= i + 1)
            return {};
        const auto letters = pattern.mid(i + 1, end - i - 1).toLower();
        for (const auto ch : letters)
            if (ch != letters[0])
                return {};
        text += letters[0];
        i = end;
    }
    bool segment = false;
    for (const auto ch : text) {
        if (ch == '.') {
            if (!segment)
                return {};
            segment = false;
        } else if (suffixCharacter(ch)) {
            segment = true;
        } else {
            return {};
        }
    }
    return segment ? text : QString();
}

QStringList TypeRules::suffixes() const {
    QStringList result;
    QSet<QString> seen;
    QMimeDatabase database;
    for (const auto &rule : m_rules) {
        QStringList patterns;
        if (rule.kind == TypeRule::Glob)
            patterns.append(rule.pattern);
        else if (!rule.pattern.contains('*') && !rule.pattern.contains('?'))
            patterns = database.mimeTypeForName(rule.pattern).globPatterns();
        for (const auto &pattern : patterns) {
            const auto suffix = literalSuffix(pattern);
            const auto folded = suffix.toLower();
            if (!suffix.isEmpty() && !seen.contains(folded)) {
                seen.insert(folded);
                result.append(suffix);
            }
        }
    }
    return result;
}

} // namespace Fio
