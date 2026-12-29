// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/location.h"
#include "qml/files.h"
#include <QDirIterator>
#include <QFile>
#include <QSet>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QTemporaryDir>
#include <QtTest>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using Fio::Location;

class LocationTest : public QObject {
    Q_OBJECT
private slots:
    void paths() {
        const Location path("//a///../b//");
        QCOMPARE(path.bytes(), "/a/../b");
        QCOMPARE(path.text(), "/a/../b");
        QCOMPARE(path.toString(), path.text());
        QCOMPARE(path.name(), "b");
        QCOMPARE(path.parent().bytes(), "/a/..");
        const auto ancestors = path.ancestors();
        QCOMPARE(ancestors.size(), 3);
        QCOMPARE(ancestors.first().value<Location>().bytes(), "/");
        QCOMPARE(ancestors.last().value<Location>().bytes(), "/a/..");
        const Location root("/");
        QVERIFY(root.isRoot());
        QCOMPARE(root.parent(), root);
        QVERIFY(root.ancestors().isEmpty());
        QVERIFY(root.name().isEmpty());
        const Location invalid;
        QVERIFY(!invalid.valid());
        QVERIFY(!invalid.isRoot());
        QVERIFY(!invalid.parent().valid());
        QVERIFY(invalid.ancestors().isEmpty());
        QVERIFY(invalid.uri().isEmpty());
    }

    void uri() {
        QCOMPARE(Location("file:///a%23%3F%25%0A").bytes(), "/a#?%\n");
        QCOMPARE(Location("file:/a").bytes(), "/a");
        QCOMPARE(Location("FILE://LOCALHOST/a").bytes(), "/a");
        QCOMPARE(Location("file:///a%2520").bytes(), "/a%20");
        QCOMPARE(Location("/a#?%\n").uri(), "file:///a%23%3F%25%0A");
        QCOMPARE(Location("/a-._~09Az").uri(), "file:///a-._~09Az");
    }

    void refused_data() {
        QTest::addColumn<QString>("input");
        const QStringList inputs = {"",
                                    "relative",
                                    "https://localhost/a",
                                    "file://server/a",
                                    "file://localhost",
                                    "file:///a?x",
                                    "file:///a#x",
                                    "file:///a%",
                                    "file:///a%0",
                                    "file:///a%xx",
                                    "file:///a%00",
                                    "file:relative"};
        for (const auto &input : inputs)
            QTest::newRow(qPrintable(input)) << input;
        QTest::newRow("text-nul") << QString::fromLatin1("/a\0", 3);
    }

    void refused() {
        QFETCH(QString, input);
        QVERIFY(!Location(input).valid());
    }

    void portalAndBytes() {
        QCOMPARE(Location::fromBytes(QByteArray("/a\0", 3)).bytes(), "/a");
        QVERIFY(!Location::fromBytes(QByteArray("/a\0\0", 4)).valid());
        QVERIFY(!Location::fromBytes(QByteArray("/a\0b", 4)).valid());
        QVERIFY(!Location::fromBytes("a").valid());
        QByteArray all("/");
        for (int byte = 1; byte <= 255; ++byte) {
            QByteArray bytes("/");
            bytes += char(byte);
            bytes += "x";
            const auto path = Location::fromBytes(bytes);
            QVERIFY(path.valid());
            QCOMPARE(Location(path.uri()), path);
            all += char(byte);
        }
        QCOMPARE(Location(Location::fromBytes(all).uri()), Location::fromBytes(all));
        const auto a = Location::fromBytes(QByteArray("/\xff", 2));
        const auto b = Location::fromBytes(QByteArray("/\xfe", 2));
        QCOMPARE(a.text(), b.text());
        QVERIFY(a != b);
        QCOMPARE(QSet<Location>({a, b, a}).size(), 2);
        QCOMPARE(Location::fromBytes("/" + QByteArray(255, 'x')).name().size(), 255);
    }

    void childrenAndConversion() {
        const Location root("/");
        QCOMPARE(root.child("a").bytes(), "/a");
        QCOMPARE(Location("/a").child(QString::fromUtf8("\xc3\xa9")).bytes(), "/a/\xc3\xa9");
        for (const auto &name :
             {QString(), QString("."), QString(".."), QString("a/b"), QString(QChar::Null)})
            QVERIFY(!root.child(name).valid());
        QVERIFY(!Location().child("a").valid());
        Fio::Files files;
        QCOMPARE(files.location(QString("/a")), Location("/a"));
        QCOMPARE(files.location(QByteArray("/a")), Location("/a"));
        QCOMPARE(files.location(QVariant::fromValue(root)), root);
        QVERIFY(!files.location(123).valid());
    }

    void qml() {
        QQmlEngine engine;
        engine.rootContext()->setContextProperty("portalBytes", QByteArray("/a\xff\0", 4));
        QQmlComponent component(&engine);
        component.setData("import QtQml\nimport Fio\nQtObject {\n"
                          "property location constructed: \"/a//b\"\n"
                          "property var path: Files.location(\"file:///a%FF\")\n"
                          "property string display: path.toString()\n"
                          "property string childUri: path.child(\"new\").uri\n"
                          "property string parentUri: path.parent.uri\n"
                          "property string sameUri: Files.location(path).uri\n"
                          "property string portalUri: Files.location(portalBytes).uri\n"
                          "property string coerced: String(path)\n"
                          "property bool invalid: Files.location(3).valid\n}",
                          QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        QVERIFY2(object, qPrintable(component.errorString()));
        QCOMPARE(object->property("constructed").value<Location>().bytes(), "/a/b");
        QCOMPARE(object->property("path").value<Location>().bytes(), QByteArray("/a\xff", 3));
        QCOMPARE(object->property("display").toString(), QString::fromUtf8("/a\xff"));
        QCOMPARE(object->property("childUri").toString(), "file:///a%FF/new");
        QCOMPARE(object->property("parentUri").toString(), "file:///");
        QCOMPARE(object->property("sameUri").toString(), "file:///a%FF");
        QCOMPARE(object->property("portalUri").toString(), "file:///a%FF");
        QCOMPARE(object->property("coerced").toString(), object->property("display").toString());
        QVERIFY(!object->property("invalid").toBool());
    }

    void rawFolder() {
        QTemporaryDir temporary;
        QVERIFY(temporary.isValid());
        QByteArray name;
        for (int byte = 1; byte <= 255; ++byte) {
            if (byte != '/')
                name += char(byte);
        }
        const auto parent = Location(temporary.path());
        const auto folder = Location::fromBytes(parent.bytes() + "/" + name);
        QVERIFY(::mkdir(folder.bytes().constData(), 0700) == 0);
        const auto returned = Location(folder.uri());
        const int fd = ::open(returned.bytes().constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        QVERIFY(fd >= 0);
        QVERIFY(::close(fd) == 0);
        QCOMPARE(returned.parent(), parent);
        QCOMPARE(Location(returned.child("save#?%").uri()).bytes(), folder.bytes() + "/save#?%");
        QVERIFY(::rmdir(folder.bytes().constData()) == 0);
    }

    void noLossyPathApis() {
        QDirIterator files(FIO_SOURCE_DIR, {"*.cpp", "*.h"}, QDir::Files,
                           QDirIterator::Subdirectories);
        const QList<QByteArray> forbidden = {"QFile::decodeName", "QFile::encodeName",
                                             "QUrl::toLocalFile", "QFileInfo"};
        while (files.hasNext()) {
            QFile file(files.next());
            QVERIFY(file.open(QIODevice::ReadOnly));
            const auto source = file.readAll();
            for (const auto &api : forbidden)
                QVERIFY2(!source.contains(api), qPrintable(file.fileName() + ": " + api));
        }
    }
};

QTEST_GUILESS_MAIN(LocationTest)
#include "test_location.moc"
