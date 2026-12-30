/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 2006-2019 David Faure <faure@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/
#pragma once
#include <QAbstractListModel>
#include <functional>

namespace Fio::Kio {

class ModelNotifications : public QAbstractListModel {
    Q_OBJECT
public:
    using QAbstractListModel::QAbstractListModel;

protected:
    void insertRange(int first, int count, const std::function<void()> &insert);
    void removeRange(int first, int last, const std::function<void()> &remove);
};

} // namespace Fio::Kio
