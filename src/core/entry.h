// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "location.h"
#include <QDateTime>
#include <memory>
#include <optional>

namespace Fio {

struct FileTime {
    qint64 seconds = 0;
    quint32 nanoseconds = 0;
    friend bool operator==(const FileTime &, const FileTime &) = default;
};

struct EntryFacts {
    quint64 device = 0;
    quint64 inode = 0;
    quint16 type = 0;
    FileTime changed;
    std::optional<quint64> size;
    std::optional<FileTime> modified;
    friend bool operator==(const EntryFacts &, const EntryFacts &) = default;
};

struct EntryData {
    Location location;
    QByteArray name;
    std::optional<EntryFacts> own;
    std::optional<EntryFacts> target;
    std::optional<QByteArray> linkText;
    bool broken = false;
    bool network = false;
    bool mountFolder = false;
    bool pending = false;
    friend bool operator==(const EntryData &, const EntryData &) = default;
};

class Entry {
    Q_GADGET
    QML_VALUE_TYPE(entry)
    Q_PROPERTY(Fio::Location path READ location CONSTANT)
    Q_PROPERTY(QString name READ name CONSTANT)
    Q_PROPERTY(bool isFolder READ isFolder CONSTANT)
    Q_PROPERTY(bool isLink READ isLink CONSTANT)
    Q_PROPERTY(bool isBroken READ isBroken CONSTANT)
    Q_PROPERTY(bool isNetwork READ isNetwork CONSTANT)
    Q_PROPERTY(QString kind READ kind CONSTANT)
    Q_PROPERTY(QString targetKind READ targetKind CONSTANT)
    Q_PROPERTY(QVariant size READ size CONSTANT)
    Q_PROPERTY(QDateTime modified READ modified CONSTANT)
public:
    Entry() = default;
    static Entry fromData(EntryData data);
    const EntryData *data() const;
    Location location() const;
    QString name() const;
    bool isFolder() const;
    bool isLink() const;
    bool isBroken() const;
    bool isNetwork() const;
    // What the name itself is; empty until its facts are known.
    QString kind() const;
    QString targetKind() const;
    QVariant size() const;
    QDateTime modified() const;
    friend bool operator==(const Entry &left, const Entry &right);

private:
    const EntryFacts *visibleFacts() const;
    std::shared_ptr<const EntryData> m_data;
};

} // namespace Fio

Q_DECLARE_METATYPE(Fio::Entry)
