// SPDX-License-Identifier: LGPL-3.0-or-later
#include "entry.h"
#include <sys/stat.h>

namespace Fio {
namespace {

QString fileKind(quint16 type) {
    switch (type) {
    case S_IFREG:
        return "file";
    case S_IFDIR:
        return "folder";
    case S_IFLNK:
        return "link";
    default:
        return "other";
    }
}

} // namespace

Entry Entry::fromData(EntryData data) {
    Entry result;
    result.m_data = std::make_shared<const EntryData>(std::move(data));
    return result;
}

const EntryData *Entry::data() const { return m_data.get(); }
Location Entry::location() const { return m_data ? m_data->location : Location(); }
QString Entry::name() const { return m_data ? QString::fromUtf8(m_data->name) : QString(); }
bool Entry::isLink() const { return m_data && m_data->own && m_data->own->type == S_IFLNK; }
bool Entry::isBroken() const { return m_data && m_data->broken; }
bool Entry::isNetwork() const { return m_data && m_data->network; }

QString Entry::kind() const {
    if (m_data && m_data->own)
        return fileKind(m_data->own->type);
    return m_data && m_data->mountFolder ? "folder" : QString();
}

QString Entry::targetKind() const {
    return isLink() && m_data->target ? fileKind(m_data->target->type) : QString();
}

const EntryFacts *Entry::visibleFacts() const {
    if (!m_data)
        return nullptr;
    const auto &facts = isLink() ? m_data->target : m_data->own;
    return facts ? &*facts : nullptr;
}

bool Entry::isFolder() const {
    const auto facts = visibleFacts();
    return (facts && facts->type == S_IFDIR) || (m_data && m_data->mountFolder);
}

QVariant Entry::size() const {
    const auto facts = visibleFacts();
    return facts && facts->size ? QVariant::fromValue(*facts->size) : QVariant();
}

QDateTime Entry::modified() const {
    const auto facts = visibleFacts();
    if (!facts || !facts->modified)
        return {};
    return QDateTime::fromMSecsSinceEpoch(facts->modified->seconds * 1000 +
                                          facts->modified->nanoseconds / 1000000);
}

bool operator==(const Entry &left, const Entry &right) {
    return left.m_data == right.m_data ||
           (left.m_data && right.m_data && *left.m_data == *right.m_data);
}

} // namespace Fio
