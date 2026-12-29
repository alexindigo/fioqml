/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 2006-2019 David Faure <faure@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/
#include "kio_modelnotifications.h"

namespace Fio::Kio {

// Adapted from KDirModelPrivate::_k_slotNewItems, kdirmodel.cpp 567-611.
void ModelNotifications::insertRange(int first, int count, const std::function<void()> &insert) {
    beginInsertRows({}, first, first + count - 1);
    insert();
    endInsertRows();
}

// Adapted from KDirModelPrivate::_k_slotDeleteItems, kdirmodel.cpp 668-717.
// The worker has already grouped ranges in descending old-row order.
void ModelNotifications::removeRange(int first, int last, const std::function<void()> &remove) {
    beginRemoveRows({}, first, last);
    remove();
    endRemoveRows();
}

} // namespace Fio::Kio
