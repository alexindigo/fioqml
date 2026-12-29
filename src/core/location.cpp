// SPDX-License-Identifier: LGPL-3.0-or-later
#include "location.h"

#include <QJSValue>

namespace Fio {
namespace {

int hexValue(char value) {
    if (value >= '0' && value <= '9')
        return value - '0';
    if (value >= 'a' && value <= 'f')
        return value - 'a' + 10;
    if (value >= 'A' && value <= 'F')
        return value - 'A' + 10;
    return -1;
}

QByteArray decodeUri(const QString &value) {
    if (!value.startsWith("file:", Qt::CaseInsensitive))
        return {};
    QByteArray path = value.mid(5).toUtf8();
    if (path.contains('?') || path.contains('#'))
        return {};
    if (path.startsWith("//")) {
        const auto slash = path.indexOf('/', 2);
        if (slash < 0)
            return {};
        const auto host = path.mid(2, slash - 2).toLower();
        if (!host.isEmpty() && host != "localhost")
            return {};
        path = path.mid(slash);
    }
    QByteArray decoded;
    for (qsizetype i = 0; i < path.size(); ++i) {
        if (path[i] != '%') {
            decoded += path[i];
            continue;
        }
        if (i + 2 >= path.size())
            return {};
        const int high = hexValue(path[i + 1]);
        const int low = hexValue(path[i + 2]);
        if (high < 0 || low < 0)
            return {};
        decoded += char((high << 4) | low);
        i += 2;
    }
    // Only the raw-byte portal input may have a trailing NUL.
    return decoded.contains('\0') ? QByteArray() : decoded;
}

bool isUriLiteral(unsigned char byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
           (byte >= '0' && byte <= '9') || byte == '-' || byte == '.' || byte == '_' ||
           byte == '~' || byte == '/';
}

} // namespace

Location::Location(const QString &value) {
    if (value.contains(QChar::Null))
        return;
    *this = fromBytes(value.startsWith('/') ? value.toUtf8() : decodeUri(value));
}

Location Location::fromBytes(QByteArray bytes) {
    if (bytes.endsWith('\0'))
        bytes.chop(1);
    if (!bytes.startsWith('/') || bytes.contains('\0'))
        return {};
    Location result;
    for (char byte : bytes) {
        if (byte != '/' || !result.m_bytes.endsWith('/'))
            result.m_bytes += byte;
    }
    if (result.m_bytes.size() > 1 && result.m_bytes.endsWith('/'))
        result.m_bytes.chop(1);
    return result;
}

Location Location::fromVariant(const QVariant &value) {
    if (value.metaType() == QMetaType::fromType<Location>())
        return value.value<Location>();
    if (value.metaType() == QMetaType::fromType<QString>())
        return Location(value.toString());
    if (value.metaType() == QMetaType::fromType<QByteArray>())
        return fromBytes(value.toByteArray());
    if (value.metaType() == QMetaType::fromType<QJSValue>())
        return fromVariant(value.value<QJSValue>().toVariant());
    return {};
}

const QByteArray &Location::bytes() const { return m_bytes; }

QString Location::uri() const {
    if (!valid())
        return {};
    QByteArray result("file://");
    constexpr char hex[] = "0123456789ABCDEF";
    for (unsigned char byte : m_bytes) {
        if (isUriLiteral(byte)) {
            result += char(byte);
        } else {
            result += '%';
            result += hex[byte >> 4];
            result += hex[byte & 15];
        }
    }
    return QString::fromLatin1(result);
}

QString Location::text() const { return QString::fromUtf8(m_bytes); }

QString Location::name() const {
    return QString::fromUtf8(m_bytes.mid(m_bytes.lastIndexOf('/') + 1));
}

Location Location::parent() const {
    if (!valid() || isRoot())
        return *this;
    const auto slash = m_bytes.lastIndexOf('/');
    return fromBytes(slash == 0 ? QByteArray("/") : m_bytes.first(slash));
}

QVariantList Location::ancestors() const {
    QVariantList result;
    for (auto next = parent(); next.valid() && next != *this; next = next.parent()) {
        result.prepend(QVariant::fromValue(next));
        if (next.isRoot())
            break;
    }
    return result;
}

bool Location::isRoot() const { return m_bytes == "/"; }

bool Location::valid() const { return !m_bytes.isEmpty(); }

Location Location::child(const QString &name) const {
    if (!valid() || name.isEmpty() || name == "." || name == ".." || name.contains('/') ||
        name.contains(QChar::Null))
        return {};
    return fromBytes(m_bytes + (isRoot() ? QByteArray() : QByteArray("/")) + name.toUtf8());
}

QString Location::toString() const { return text(); }

size_t qHash(const Location &location, size_t seed) { return ::qHash(location.bytes(), seed); }

} // namespace Fio
