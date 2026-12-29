// SPDX-License-Identifier: LGPL-3.0-or-later
#include "directory/pathwatcher.h"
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

    void watchesFromQml() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/qml-watcher-XXXXXX");
        QVERIFY(folder.isValid());
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData("import Fio\nPathWatcher {}", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        auto watcher = qobject_cast<Fio::PathWatcher *>(object.get());
        QVERIFY(watcher);
        const auto path = folder.filePath("later");
        QVERIFY(object->setProperty("paths", QVariantList{path}));
        QTRY_VERIFY(watcher->ready());
        QCOMPARE(watcher->watching(), Fio::PathWatcher::Live);
        QSignalSpy changed(watcher, &Fio::PathWatcher::changed);
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("data"), qint64(4));
        file.close();
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.first().first().value<Fio::Location>(), Fio::Location(path));
    }
};

QTEST_GUILESS_MAIN(ModuleTest)
#include "test_module.moc"
