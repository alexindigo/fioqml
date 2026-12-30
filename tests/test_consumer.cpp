// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys.h"
#include "directory/directorymodel.h"
#include <QGuiApplication>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QtTest>
#include <algorithm>
#include <cstdio>
#include <limits>

using namespace Fio;

static QString fileName(int number) {
    return QString("file-%1.txt").arg(number, 5, 10, QLatin1Char('0'));
}

static bool writeFile(const QString &path, const QByteArray &data) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
}

// The pipe makes the mutations repeatable without sleeps or a speed assertion.
static int mutate(const QString &path) {
    QDir folder(path);
    for (int i = 0; i < 20000; ++i)
        if (!writeFile(folder.filePath(fileName(i)), "x"))
            return 10;
    std::puts("seeded");
    std::fflush(stdout);
    for (int round = 0; round < 4; ++round) {
        if (std::getchar() != '\n')
            return 11;
        if (!writeFile(folder.filePath(QString("a-added-%1.txt").arg(round)), "new") ||
            !QFile::remove(folder.filePath(fileName(round))) ||
            !QFile::rename(folder.filePath(fileName(100 + round)),
                           folder.filePath(QString("z-renamed-%1.txt").arg(round))) ||
            !writeFile(folder.filePath(fileName(10005)), QByteArray(10 + round, 'x')))
            return 12;
        std::printf("changed %d\n", round);
        std::fflush(stdout);
    }
    return std::getchar() == '\n' ? 0 : 13;
}

static QStringList rowNames(const DirectoryModel &model) {
    QStringList names;
    for (int row = 0; row < model.count(); ++row)
        names.append(model.data(model.index(row), DirectoryModel::NameRole).toString());
    return names;
}

static bool matchesFolder(const DirectoryModel &model, const QDir &folder) {
    auto names = rowNames(model);
    std::sort(names.begin(), names.end());
    if (names != folder.entryList(QDir::Files, QDir::Name))
        return false;
    for (int row = 0; row < model.count(); ++row) {
        const auto item = model.get(row).toMap();
        if (item.value("size").toULongLong() !=
            quint64(QFileInfo(folder.filePath(item.value("name").toString())).size()))
            return false;
    }
    return true;
}

static int topRow(QObject *view) {
    int result = -1;
    QMetaObject::invokeMethod(view, "indexAt", Q_RETURN_ARG(int, result),
                              Q_ARG(qreal, view->property("contentX").toReal() + 1),
                              Q_ARG(qreal, view->property("contentY").toReal() + 1));
    return result;
}

static Location currentPath(QObject *view) {
    const auto item = view->property("currentItem").value<QQuickItem *>();
    return item ? item->property("path").value<Location>() : Location{};
}

static QQuickItem *labelShowing(QQuickItem *item, const QString &text) {
    if (item->property("textFormat").isValid() && item->property("text").toString() == text)
        return item;
    for (const auto child : item->childItems())
        if (const auto found = labelShowing(child, text))
            return found;
    return nullptr;
}

static bool columnsFit(QQuickItem *row) {
    qreal previousRight = 0;
    for (const auto name : {"nameCell", "sizeCell", "dateCell"}) {
        const auto cell = row->findChild<QQuickItem *>(name);
        if (!cell)
            return false;
        const auto rect = cell->mapRectToItem(row, QRectF(0, 0, cell->width(), cell->height()));
        if (rect.left() < previousRight - 0.5 || rect.right() > row->width() + 0.5 ||
            cell->property("contentWidth").toReal() > cell->width() + 0.5 ||
            cell->property("paintedWidth").toReal() > cell->width() + 0.5)
            return false;
        previousRight = rect.right();
    }
    return true;
}

class ConsumerTest : public QObject {
    Q_OBJECT
private slots:
    void exampleNavigationAndFilter() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/browser-XXXXXX");
        QVERIFY(folder.isValid());
        QVERIFY(QDir(folder.path()).mkdir("child"));
        QVERIFY(writeFile(folder.filePath("note.txt"), "note"));
        QQmlEngine engine;
        QQmlComponent component(&engine, QUrl("qrc:/browser/Main.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> root(
            component.createWithInitialProperties({{"initialPath", folder.path()}}));
        QVERIFY2(root, qPrintable(component.errorString()));
        const auto model = root->findChild<DirectoryModel *>("directory");
        const auto filter = root->findChild<QObject *>("filter");
        QVERIFY(model);
        QVERIFY(filter);
        QTRY_COMPARE(model->status(), DirectoryModel::Ready);
        QCOMPARE(model->count(), 2);
        QVERIFY(filter->setProperty("text", "note"));
        QTRY_COMPARE(model->count(), 1);
        QCOMPARE(model->get(0).toMap().value("name").toString(), QString("note.txt"));
        QVERIFY(QMetaObject::invokeMethod(root.get(), "navigateFolder",
                                          Q_ARG(QVariant, folder.filePath("note.txt")),
                                          Q_ARG(QVariant, false)));
        QCOMPARE(model->loadedPath(), Location(folder.path()));
        QVERIFY(filter->setProperty("text", ""));
        QVERIFY(QMetaObject::invokeMethod(root.get(), "navigateFolder",
                                          Q_ARG(QVariant, folder.filePath("child")),
                                          Q_ARG(QVariant, true)));
        QTRY_COMPARE(model->loadedPath(), Location(folder.filePath("child")));
        QCOMPARE(model->count(), 0);
    }

    void listSelectsEntries() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/select-XXXXXX");
        QVERIFY(folder.isValid());
        for (const auto name : {"a", "b"})
            QVERIFY(writeFile(folder.filePath(name), name));
        DirectoryModel model;
        QQmlEngine engine;
        QQmlComponent component(&engine, QUrl("qrc:/tests/consumer.qml"));
        std::unique_ptr<QObject> root(
            component.createWithInitialProperties({{"directory", QVariant::fromValue(&model)}}));
        QVERIFY2(root, qPrintable(component.errorString()));
        const auto view = root->findChild<QQuickItem *>("files");
        model.setPath(folder.path());
        QTRY_COMPARE(model.count(), 2);
        const auto entry = [&] { return view->property("currentEntry").value<Entry>(); };
        const auto select = [&](const QVariant &value) {
            return QMetaObject::invokeMethod(view, "select", Q_ARG(QVariant, value));
        };
        QVERIFY(!entry().data());
        const auto wanted = model.get(1).toMap().value("entry");
        QVERIFY(select(wanted));
        QCOMPARE(view->property("currentIndex").toInt(), 1);
        QTRY_COMPARE(entry(), wanted.value<Entry>());
        QVERIFY(select(QVariant::fromValue(nullptr)));
        QCOMPARE(view->property("currentIndex").toInt(), -1);
        QTRY_VERIFY(!entry().data());
    }

    void exampleShowsNamesLiterally() {
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/browser-XXXXXX");
        QVERIFY(folder.isValid());
        const QString parent("<b>par&ent");
        const QString current("<b>current");
        const QString file("<b>file");
        QVERIFY(QDir(folder.path()).mkpath(parent + "/" + current));
        const auto path = folder.filePath(parent + "/" + current);
        QVERIFY(writeFile(path + "/" + file, "note"));
        QQmlEngine engine;
        QQmlComponent component(&engine, QUrl("qrc:/browser/Main.qml"));
        std::unique_ptr<QObject> root(
            component.createWithInitialProperties({{"initialPath", path}}));
        QVERIFY2(root, qPrintable(component.errorString()));
        const auto window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        for (const auto &name : {parent, current, file}) {
            QQuickItem *label = nullptr;
            QTRY_VERIFY2((label = labelShowing(window->contentItem(), name)), qPrintable(name));
            QCOMPARE(label->property("textFormat").toInt(), int(Qt::PlainText));
        }
    }

    void listPresentation() {
        DirectoryModel model;
        QQmlEngine engine;
        QQmlComponent component(&engine, QUrl("qrc:/browser/FileList.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> list(
            component.createWithInitialProperties({{"directory", QVariant::fromValue(&model)}}));
        QVERIFY(list);
        QVariant result;
        QVERIFY(QMetaObject::invokeMethod(list.get(), "displaySize", Q_RETURN_ARG(QVariant, result),
                                          Q_ARG(QVariant, QVariant{})));
        QCOMPARE(result.toString(), QString());
        QVERIFY(QMetaObject::invokeMethod(list.get(), "displaySize", Q_RETURN_ARG(QVariant, result),
                                          Q_ARG(QVariant, 123)));
        QCOMPARE(result.toString(), QString("123"));
        QVERIFY(QMetaObject::invokeMethod(list.get(), "displayModified",
                                          Q_RETURN_ARG(QVariant, result),
                                          Q_ARG(QVariant, QDateTime{})));
        QCOMPARE(result.toString(), QString());
        QVERIFY(QMetaObject::invokeMethod(list.get(), "displayModified",
                                          Q_RETURN_ARG(QVariant, result),
                                          Q_ARG(QVariant, QDateTime::fromSecsSinceEpoch(123456))));
        QCOMPARE(result.toString(),
                 QLocale().toString(QDateTime::fromSecsSinceEpoch(123456), QLocale::ShortFormat));
    }

    void listColumns_data() {
        QTest::addColumn<int>("width");
        QTest::addColumn<QString>("locale");
        QTest::newRow("620-en") << 620 << QString("en_US");
        QTest::newRow("400-en") << 400 << QString("en_US");
        QTest::newRow("620-de") << 620 << QString("de_DE");
        QTest::newRow("400-de") << 400 << QString("de_DE");
    }

    void listColumns() {
        QFETCH(int, width);
        QFETCH(QString, locale);
        const QLocale original;
        const auto restore = qScopeGuard([&] { QLocale::setDefault(original); });
        QLocale::setDefault(QLocale(locale));
        QTemporaryDir folder(qEnvironmentVariable("TMPDIR") + "/columns-XXXXXX");
        QVERIFY(folder.isValid());
        QVERIFY(writeFile(folder.filePath(QString(200, 'w') + ".txt"), "data"));
        DirectoryModel model;
        QQmlEngine engine;
        QQmlComponent component(&engine, QUrl("qrc:/tests/consumer.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> root(component.createWithInitialProperties(
            {{"directory", QVariant::fromValue(&model)}, {"width", width}}));
        QVERIFY(root);
        const auto window = qobject_cast<QQuickWindow *>(root.get());
        const auto view = root->findChild<QQuickItem *>("files");
        QVERIFY(window);
        QVERIFY(view);
        model.setPath(folder.path());
        QTRY_COMPARE(model.status(), DirectoryModel::Ready);
        QVERIFY(view->setProperty("currentIndex", 0));
        QTRY_VERIFY(view->property("currentItem").value<QQuickItem *>());
        const auto row = view->property("currentItem").value<QQuickItem *>();
        QVERIFY(row->setProperty("size", QVariant::fromValue(std::numeric_limits<quint64>::max())));
        window->requestUpdate();
        QTRY_COMPARE(row->width(), qreal(width));
        for (const auto name : {"nameCell", "sizeCell", "dateCell"}) {
            const auto cell = row->findChild<QQuickItem *>(name);
            QVERIFY(cell);
            QTRY_VERIFY(cell->width() > 0);
            QVERIFY(cell->clip());
            QCOMPARE(cell->property("elide").toInt(), int(Qt::ElideRight));
            qInfo() << name << "x" << cell->mapToItem(row, QPointF()).x() << "width"
                    << cell->width() << "content" << cell->property("contentWidth").toReal()
                    << "painted" << cell->property("paintedWidth").toReal();
        }
        QTRY_VERIFY(columnsFit(row));
    }

    void liveList() {
        QTemporaryDir temporary(qEnvironmentVariable("TMPDIR") + "/consumer-XXXXXX");
        QVERIFY(temporary.isValid());
        const QDir folder(temporary.path());
        QProcess writer;
        writer.start(QCoreApplication::applicationFilePath(), {"--mutate", folder.path()});
        const auto stop = qScopeGuard([&] {
            if (writer.state() != QProcess::NotRunning) {
                writer.kill();
                writer.waitForFinished();
            }
        });
        QTRY_VERIFY(writer.canReadLine());
        QCOMPARE(writer.readLine(), QByteArray("seeded\n"));

        Sys::resetUiThreadCalls();
        DirectoryModel model;
        QQmlEngine engine;
        QQmlComponent component(&engine, QUrl("qrc:/tests/consumer.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> root(
            component.createWithInitialProperties({{"directory", QVariant::fromValue(&model)}}));
        QVERIFY2(root, qPrintable(component.errorString()));
        const auto window = qobject_cast<QQuickWindow *>(root.get());
        QVERIFY(window);
        const auto view = root->findChild<QQuickItem *>("files");
        QVERIFY(view);
        model.setPath(folder.path());
        QTRY_COMPARE_WITH_TIMEOUT(model.status(), DirectoryModel::Ready, 30000);
        QCOMPARE(model.count(), 20000);
        QTRY_COMPARE(view->property("count").toInt(), 20000);
        QVERIFY(matchesFolder(model, folder));
        QCOMPARE(model.watching(), DirectoryModel::Live);

        const auto selected = Location(folder.filePath(fileName(10005)));
        const auto anchor = Location(folder.filePath(fileName(10000)));
        QVERIFY(view->setProperty("currentIndex", model.indexOf(QVariant::fromValue(selected))));
        QTRY_COMPARE(currentPath(view), selected);
        // ListView.Beginning = 0. This is the one user scroll, before any mutation.
        QVERIFY(QMetaObject::invokeMethod(view, "positionViewAtIndex",
                                          Q_ARG(int, model.indexOf(QVariant::fromValue(anchor))),
                                          Q_ARG(int, 0)));
        window->requestUpdate();
        QTRY_VERIFY(topRow(view) >= 0);
        QTRY_COMPARE(model.get(topRow(view)).toMap().value("path").value<Location>(), anchor);

        QStringList events;
        bool inRefresh = false;
        connect(&model, &DirectoryModel::stateChanged, &engine, [&] {
            if (!model.refreshing() || inRefresh)
                return;
            inRefresh = true;
            events.append("begin");
            QMetaObject::invokeMethod(
                &engine, [&] { events.append("queued"); }, Qt::QueuedConnection);
        });
        connect(&model, &DirectoryModel::refreshed, &engine, [&] {
            events.append("end");
            inRefresh = false;
        });
        for (int round = 0; round < 4; ++round) {
            const auto prior = events.size();
            QCOMPARE(writer.write("\n"), qint64(1));
            QTRY_VERIFY(writer.canReadLine());
            QCOMPARE(writer.readLine(), QString("changed %1\n").arg(round).toUtf8());
            QTRY_VERIFY(!model.refreshing() && matchesFolder(model, folder));
            QTRY_VERIFY(events.size() > prior && events.last() == "end");
            window->requestUpdate();
            QTRY_COMPARE(model.get(topRow(view)).toMap().value("path").value<Location>(), anchor);
            QTRY_COMPARE(currentPath(view), selected);
            QCOMPARE(view->property("currentIndex").toInt(),
                     model.indexOf(QVariant::fromValue(selected)));
            QCOMPARE(
                model.get(view->property("currentIndex").toInt()).toMap().value("size").toInt(),
                10 + round);
            QCOMPARE(Sys::uiThreadCalls(), quint64(0));
        }
        // Every async read answered a queued UI call before publishing its result.
        QVERIFY(!events.isEmpty());
        QCOMPARE(events.size() % 3, 0);
        for (qsizetype i = 0; i < events.size(); i += 3)
            QCOMPARE(events.mid(i, 3), (QStringList{"begin", "queued", "end"}));
        qInfo().noquote() << "Update order:" << events.join(", ");
        QCOMPARE(writer.write("\n"), qint64(1));
        QTRY_COMPARE(writer.state(), QProcess::NotRunning);
        QCOMPARE(writer.exitStatus(), QProcess::NormalExit);
        QCOMPARE(writer.exitCode(), 0);
        QVERIFY(matchesFolder(model, folder));
        QCOMPARE(Sys::uiThreadCalls(), quint64(0));
        model.setPath("");
    }
};

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    if (app.arguments().size() == 3 && app.arguments().at(1) == "--mutate")
        return mutate(app.arguments().at(2));
    ConsumerTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_consumer.moc"
