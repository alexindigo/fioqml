// SPDX-License-Identifier: LGPL-3.0-or-later
#include <QQmlComponent>
#include <QQmlEngine>
#include <QtTest>

class ModuleTest : public QObject {
    Q_OBJECT
private slots:
    void loads() {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import QtQml\nimport Fio\nQtObject {}", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        QVERIFY(object);
    }
};

QTEST_GUILESS_MAIN(ModuleTest)
#include "test_module.moc"
