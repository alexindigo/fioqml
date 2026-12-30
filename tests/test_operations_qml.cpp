// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys.h"
#include "directory/directorymodel.h"
#include "qml/files.h"
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QtTest>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace Fio;

// Plain calls, since QFile can't name every folder used here.
static bool put(const QByteArray &path, const QByteArray &bytes) {
    const int fd = ::open(path.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    const bool written =
        fd >= 0 && ::write(fd, bytes.constData(), size_t(bytes.size())) == ssize_t(bytes.size());
    return fd >= 0 && ::close(fd) == 0 && written;
}
static QByteArray get(const QByteArray &path) {
    const int fd = ::open(path.constData(), O_RDONLY | O_CLOEXEC);
    char bytes[4096];
    const auto count = fd < 0 ? 0 : ::read(fd, bytes, sizeof(bytes));
    if (fd >= 0)
        ::close(fd);
    return count > 0 ? QByteArray(bytes, count) : QByteArray();
}
static bool exists(const QByteArray &path) {
    struct stat facts{};
    return ::lstat(path.constData(), &facts) == 0;
}

// The example's own window over a folder of its own, driven as a person does.
struct Browser {
    QTemporaryDir temporary{qEnvironmentVariable("TMPDIR") + "/operations-XXXXXX"};
    QByteArray root = QFile::encodeName(temporary.path());
    QByteArray folder;
    QByteArray files = root + "/data/Trash/files", info = root + "/data/Trash/info";
    QByteArray home = qgetenv("HOME"), data = qgetenv("XDG_DATA_HOME");
    QQmlEngine engine;
    std::unique_ptr<QObject> object;
    QQuickWindow *window = nullptr;
    DirectoryModel *model = nullptr;
    QQuickItem *list = nullptr;
    QObject *operations = nullptr;

    explicit Browser(const QByteArray &name = "folder") : folder(root + "/" + name) {
        if (!temporary.isValid() || ::mkdir(folder.constData(), 0700))
            qFatal("Cannot create browser fixture");
        qputenv("HOME", root);
        qputenv("XDG_DATA_HOME", root + "/data");
        qputenv("FIO_TEST_UNLINK_ROOT", root);
    }
    ~Browser() {
        object.reset();
        qputenv("HOME", home);
        qputenv("XDG_DATA_HOME", data);
        qunsetenv("FIO_TEST_UNLINK_ROOT");
        // QTemporaryDir can't remove a name which isn't UTF-8.
        if (::fork() == 0) {
            ::execlp("rm", "rm", "-rf", "--", folder.constData(), nullptr);
            ::_exit(1);
        }
        int status = 0;
        if (::wait(&status) < 0 || status)
            qFatal("Cannot remove browser fixture");
    }
    bool open() {
        QQmlComponent component(&engine, QUrl("qrc:/browser/Main.qml"));
        object.reset(component.createWithInitialProperties(
            {{"initialPath", Location::fromBytes(folder).uri()}}));
        window = qobject_cast<QQuickWindow *>(object.get());
        if (!window) {
            qWarning().noquote() << component.errorString();
            return false;
        }
        model = object->findChild<DirectoryModel *>("directory");
        list = object->findChild<QQuickItem *>("files");
        operations = object->findChild<QObject *>("operations");
        return model && list && operations && QTest::qWaitForWindowExposed(window) &&
               QTest::qWaitFor([&] { return model->status() == DirectoryModel::Ready; }, 30000);
    }
    Location place(const QByteArray &name) const {
        return Location::fromBytes(folder + "/" + name);
    }
    int row(const QByteArray &name) const {
        return model->indexOf(QVariant::fromValue(place(name)));
    }
    QByteArray selected() const {
        const auto item = model->get(list->property("currentIndex").toInt()).toMap();
        return item.value("path").value<Location>().bytes();
    }
    QString message() const { return operations->property("message").toString(); }
    bool idle() const { return operations->property("running").isNull(); }
    QObject *dialog(const char *name) const { return object->findChild<QObject *>(name); }
    // A press on something hidden or disabled is a failure, as it is for a person.
    bool click(const char *name) {
        QQuickItem *item = nullptr;
        const bool ready = QTest::qWaitFor(
            [&] {
                item = window->findChild<QQuickItem *>(name);
                if (!item)
                    item = object->findChild<QQuickItem *>(name);
                return item && item->isVisible() && item->isEnabled() && item->width() > 0;
            },
            30000);
        return ready && click(item);
    }
    bool click(QQuickItem *item) {
        QTest::mouseClick(
            window, Qt::LeftButton, {},
            item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint());
        return true;
    }
    // Rows are laid out a little after the model changed.
    QQuickItem *settledRow(const QByteArray &name) const {
        const int index = row(name);
        QQuickItem *item = nullptr;
        if (index >= 0)
            QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, item),
                                      Q_ARG(int, index));
        return item && item->property("path").value<Location>() == place(name) &&
                       item->y() == index * item->height()
                   ? item
                   : nullptr;
    }
    bool choose(const QByteArray &name) {
        return QTest::qWaitFor([&] { return settledRow(name) != nullptr; }, 30000) &&
               click(settledRow(name)) &&
               QTest::qWaitFor([&] { return selected() == place(name).bytes(); }, 30000);
    }
    bool open(const char *name) {
        const auto wanted = dialog(name);
        return QTest::qWaitFor([&] { return wanted->property("opened").toBool(); }, 30000);
    }
    bool closed(const char *name) {
        const auto wanted = dialog(name);
        return QTest::qWaitFor([&] { return !wanted->property("visible").toBool(); }, 30000);
    }
    bool type(const QString &text) {
        const auto field = object->findChild<QObject *>("nameField");
        return open("nameDialog") && field && field->setProperty("text", text);
    }
};

class OperationsQmlTest : public QObject {
    Q_OBJECT
private slots:
    void createRenameTrashDelete_data() {
        QTest::addColumn<QByteArray>("folder");
        QTest::newRow("plain") << QByteArray("folder");
        QTest::newRow("not-utf8") << QByteArray("folder-\xff\xfe");
    }
    void createRenameTrashDelete() {
        QFETCH(QByteArray, folder);
        Browser b(folder);
        for (const auto &name : {"b-file", "d-file", "e-guard"})
            QVERIFY(put(b.folder + "/" + name, QByteArray(name) + " bytes"));
        QVERIFY(b.open());
        QCOMPARE(b.model->count(), 3);
        QSignalSpy resets(b.model, &DirectoryModel::modelReset);
        Sys::resetUiThreadCalls();

        QVERIFY(b.click("newFolder"));
        QVERIFY(b.type("new #1"));
        QVERIFY(b.click("nameAccept"));
        QTRY_COMPARE(b.selected(), b.folder + "/new #1");
        QTRY_VERIFY(b.idle());
        QCOMPARE(b.message(), QString());
        struct stat made{};
        QVERIFY(::lstat((b.folder + "/new #1").constData(), &made) == 0 && S_ISDIR(made.st_mode));
        QCOMPARE(b.row("new #1"), 0);
        QVERIFY(b.closed("nameDialog"));

        // The selected row moves to the end of the list, and stays the selected one.
        QVERIFY(b.choose("b-file"));
        QCOMPARE(b.row("b-file"), 1);
        QVERIFY(b.click("rename"));
        QVERIFY(b.open("nameDialog"));
        QCOMPARE(b.object->findChild<QObject *>("nameField")->property("text").toString(),
                 QString("b-file"));
        QVERIFY(b.type("z-file"));
        QVERIFY(b.click("nameAccept"));
        QTRY_COMPARE(b.selected(), b.folder + "/z-file");
        QTRY_VERIFY(b.idle());
        QCOMPARE(b.list->property("currentIndex").toInt(), 3);
        QCOMPARE(b.row("b-file"), -1);
        QCOMPARE(get(b.folder + "/z-file"), "b-file bytes");
        QVERIFY(b.closed("nameDialog"));

        QVERIFY(b.choose("d-file"));
        QVERIFY(b.click("trash"));
        QTRY_COMPARE(b.row("d-file"), -1);
        QTRY_VERIFY(b.idle());
        QCOMPARE(b.message(), QString());
        QCOMPARE(b.list->property("currentIndex").toInt(), -1);
        QCOMPARE(get(b.files + "/d-file"), "d-file bytes");
        QVERIFY(get(b.info + "/d-file.trashinfo")
                    .contains("\nPath=" + b.place("d-file").uri().toLatin1().mid(7) + "\n"));

        QVERIFY(b.choose("z-file"));
        QVERIFY(b.click("delete"));
        QVERIFY(b.open("deleteDialog"));
        const auto question =
            b.object->findChild<QObject *>("deleteQuestion")->property("text").toString();
        QVERIFY2(question.contains("Delete \"z-file\" permanently?"), qPrintable(question));
        QVERIFY(question.contains(b.place("z-file").text()));
        QVERIFY(b.click("deleteCancel"));
        QVERIFY(b.closed("deleteDialog"));
        QVERIFY(b.idle());
        QCOMPARE(get(b.folder + "/z-file"), "b-file bytes");
        QCOMPARE(b.selected(), b.folder + "/z-file");
        QVERIFY(b.click("delete"));
        QVERIFY(b.open("deleteDialog"));
        QVERIFY(b.click("deleteAccept"));
        QTRY_COMPARE(b.row("z-file"), -1);
        QTRY_VERIFY(b.idle());
        QCOMPARE(b.message(), QString());
        QVERIFY(!exists(b.folder + "/z-file"));
        QCOMPARE(b.list->property("currentIndex").toInt(), -1);

        QCOMPARE(b.model->count(), 2);
        QCOMPARE(get(b.folder + "/e-guard"), "e-guard bytes");
        QCOMPARE(resets.size(), 0);
        QCOMPARE(Sys::uiThreadCalls(), quint64(0));
    }

    void saveTargetKeepsEveryByte() {
        Browser b("folder-\xff\xfe");
        QVERIFY(b.open());
        const auto files = b.engine.singletonInstance<Files *>("Fio", "Files");
        QVERIFY(files);
        b.engine.globalObject().setProperty("Files", b.engine.newQObject(files));
        b.engine.globalObject().setProperty("listing", b.engine.newQObject(b.model));
        QJSEngine::setObjectOwnership(b.model, QJSEngine::CppOwnership);
        auto uri = b.engine.evaluate("listing.loadedPath.child('caf\u00e9 #1.txt').uri");
        QVERIFY2(!uri.isError(), qPrintable(uri.toString()));
        const auto target = b.place("caf\xc3\xa9 #1.txt");
        QCOMPARE(uri.toString(), target.uri());
        QVERIFY(uri.toString().contains("/folder-%FF%FE/caf%C3%A9%20%231.txt"));
        // What the portal gets back leads to the same file.
        auto saved = b.engine.evaluate(
            "Files.writeAtomic(listing.loadedPath.child('caf\u00e9 #1.txt').uri, 'saved')");
        const auto operation = qobject_cast<FileOperation *>(saved.toQObject());
        QVERIFY(operation);
        QTRY_VERIFY(!operation->running());
        QCOMPARE(operation->result().value("status").toString(), "done");
        QCOMPARE(get(target.bytes()), "saved");
        QCOMPARE(b.row("caf\xc3\xa9 #1.txt"), 0);
    }

    void failuresSayWhyAndWhere() {
        Browser b;
        QVERIFY(put(b.folder + "/first", "first bytes"));
        QVERIFY(put(b.folder + "/second", "second bytes"));
        QCOMPARE(::mkdir((b.folder + "/locked").constData(), 0700), 0);
        QCOMPARE(::mkdir((b.folder + "/locked/inner").constData(), 0700), 0);
        QVERIFY(put(b.folder + "/locked/loose", "loose bytes"));
        QVERIFY(put(b.folder + "/locked/inner/kept", "kept bytes"));
        QCOMPARE(::chmod((b.folder + "/locked/inner").constData(), 0500), 0);
        const auto unlock =
            qScopeGuard([&] { ::chmod((b.folder + "/locked/inner").constData(), 0700); });
        QVERIFY(b.open());

        QVERIFY(b.choose("first"));
        QVERIFY(b.click("rename"));
        QVERIFY(b.type("second"));
        QVERIFY(b.click("nameAccept"));
        QTRY_VERIFY(!b.message().isEmpty());
        QCOMPARE(b.message(),
                 "Rename failed: the name is already taken. Look at " + b.place("first").text());
        QTRY_VERIFY(b.window->findChild<QQuickItem *>("message")->isVisible());
        QCOMPARE(b.selected(), b.folder + "/first");
        QCOMPARE(get(b.folder + "/first"), "first bytes");
        QCOMPARE(get(b.folder + "/second"), "second bytes");
        QVERIFY(b.closed("nameDialog"));

        QVERIFY(b.choose("locked"));
        QVERIFY(b.click("delete"));
        QVERIFY(b.open("deleteDialog"));
        QVERIFY(b.object->findChild<QObject *>("deleteQuestion")
                    ->property("text")
                    .toString()
                    .contains("Delete \"locked\" and everything in it permanently?"));
        QVERIFY(b.click("deleteAccept"));
        QTRY_VERIFY(b.idle() && b.message().startsWith("Delete"));
        QCOMPARE(b.message(), "Delete is only partly done: you may not change it. Look at " +
                                  b.place("locked").text() + " and " +
                                  b.place("locked/inner/kept").text());
        QCOMPARE(get(b.folder + "/locked/inner/kept"), "kept bytes");
        QVERIFY(!exists(b.folder + "/locked/loose"));
        QCOMPARE(b.selected(), b.folder + "/locked");
        QVERIFY(b.closed("deleteDialog"));

        // The next operation starts with a clean line.
        QVERIFY(b.choose("second"));
        QVERIFY(b.click("trash"));
        QTRY_VERIFY(b.idle() && b.row("second") < 0);
        QCOMPARE(b.message(), QString());
    }

    void selectionInAnotherFolderStays() {
        Browser b;
        QVERIFY(put(b.folder + "/file", "bytes"));
        QCOMPARE(::mkdir((b.folder + "/sub").constData(), 0700), 0);
        QVERIFY(put(b.folder + "/sub/other", "other bytes"));
        QVERIFY(b.open());
        QQmlComponent component(&b.engine);
        component.setData("import QtQml\nQtObject { signal finished(var result) }", QUrl());
        const std::unique_ptr<QObject> operation(component.create());
        QVERIFY(operation);
        const auto entry = b.model->get(b.row("file")).toMap().value("entry");
        QVERIFY(QMetaObject::invokeMethod(b.operations, "discard", Q_ARG(QVariant, "Delete"),
                                          Q_ARG(QVariant, entry),
                                          Q_ARG(QVariant, QVariant::fromValue(operation.get()))));
        QVERIFY(!b.idle());
        b.folder += "/sub";
        b.model->setPath(QVariant::fromValue(Location::fromBytes(b.folder)));
        QTRY_COMPARE(b.model->loadedPath(), Location::fromBytes(b.folder));
        QVERIFY(b.choose("other"));
        const QVariantMap result{{"status", "failed"},
                                 {"code", "changed"},
                                 {"location", QVariant::fromValue(Location())}};
        QVERIFY(QMetaObject::invokeMethod(operation.get(), "finished", Q_ARG(QVariant, result)));
        QVERIFY(b.idle());
        QCOMPARE(b.message(), QString("Delete failed: another program changed it"));
        QCOMPARE(b.selected(), b.folder + "/other");
    }

    void uneditedNameIsNotRenamed() {
        Browser b;
        const QByteArray name("raw-\xff");
        QVERIFY(::mkdir((b.folder + "/" + name).constData(), 0700) == 0);
        QVERIFY(b.open());
        QVERIFY(b.choose(name));
        QVERIFY(b.click("rename"));
        QVERIFY(b.open("nameDialog"));
        QVERIFY(b.click("nameAccept"));
        QVERIFY(b.closed("nameDialog"));
        QVERIFY(b.idle());
        QVERIFY(exists(b.folder + "/" + name));
        QCOMPARE(b.model->count(), 1);
    }

    void buttonsNeedSomethingToActOn() {
        Browser b;
        QVERIFY(put(b.folder + "/file", "bytes"));
        QVERIFY(b.open());
        const auto enabled = [&](const char *name) {
            return b.window->findChild<QQuickItem *>(name)->isEnabled();
        };
        QTRY_VERIFY(enabled("newFolder"));
        for (const auto name : {"rename", "trash", "delete"})
            QVERIFY(!enabled(name));
        QVERIFY(b.choose("file"));
        for (const auto name : {"rename", "trash", "delete"})
            QVERIFY(enabled(name));
        QCOMPARE(::chmod(b.folder.constData(), 0500), 0);
        b.model->refresh();
        QTRY_VERIFY(!enabled("newFolder"));
        QCOMPARE(::chmod(b.folder.constData(), 0700), 0);
    }

    void namesAreNeverMarkup() {
        Browser b;
        const QByteArray name("<b>bold<b>");
        QVERIFY(put(b.folder + "/" + name, "bytes"));
        QVERIFY(b.open());
        QVERIFY(b.choose(name));
        const auto cell = b.list->property("currentItem")
                              .value<QQuickItem *>()
                              ->findChild<QQuickItem *>("nameCell");
        QCOMPARE(cell->property("textFormat").toInt(), int(Qt::PlainText));
        QCOMPARE(cell->property("text").toString(), QString(name));
        QVERIFY(b.click("delete"));
        QVERIFY(b.open("deleteDialog"));
        const auto question = b.object->findChild<QObject *>("deleteQuestion");
        QCOMPARE(question->property("textFormat").toInt(), int(Qt::PlainText));
        QVERIFY(question->property("text").toString().contains("\"" + name + "\""));
        QVERIFY(b.click("deleteCancel"));
        QVERIFY(b.closed("deleteDialog"));
        QCOMPARE(get(b.folder + "/" + name), "bytes");
    }

    void resultText_data() {
        QTest::addColumn<QString>("status");
        QTest::addColumn<QString>("code");
        QTest::addColumn<QStringList>("places");
        QTest::addColumn<QString>("location");
        QTest::addColumn<QString>("text");
        QTest::newRow("done") << "done" << "" << QStringList{"/a"} << "" << "";
        QTest::newRow("untouched") << "failed" << "no-trash" << QStringList{"/a"} << "/a"
                                   << "Act failed: this disk has no usable trash. Look at /a";
        QTest::newRow("unknown") << "failed" << "unknown" << QStringList{"/a", "/b"} << "/a"
                                 << "Act failed: it isn't clear what happened. Look at /a and /b";
        QTest::newRow("partial") << "partial" << "permission" << QStringList{"/a"} << "/a/b"
                                 << "Act is only partly done: you may not change it. "
                                    "Look at /a and /a/b";
        QTest::newRow("other-code") << "failed" << "unavailable" << QStringList{} << ""
                                    << "Act failed: the disk reports an error";
    }
    void resultText() {
        QFETCH(QString, status);
        QFETCH(QString, code);
        QFETCH(QStringList, places);
        QFETCH(QString, location);
        QFETCH(QString, text);
        Browser b;
        QVERIFY(b.open());
        QVariantList values;
        for (const auto &place : places)
            values.append(QVariant::fromValue(Location(place)));
        const QVariantMap result{{"status", status},
                                 {"code", code},
                                 {"location", QVariant::fromValue(Location(location))},
                                 {"items", QVariantList{QVariantMap{{"places", values}}}}};
        QVariant answer;
        QVERIFY(QMetaObject::invokeMethod(b.operations, "resultText",
                                          Q_RETURN_ARG(QVariant, answer), Q_ARG(QVariant, "Act"),
                                          Q_ARG(QVariant, result)));
        QCOMPARE(answer.toString(), text);
    }
};

QTEST_MAIN(OperationsQmlTest)
#include "test_operations_qml.moc"
