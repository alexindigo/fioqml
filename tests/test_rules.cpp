// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/nameorder.h"
#include "core/typerules.h"
#include "qml/files.h"
#include <QMimeDatabase>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QtTest>
#include <algorithm>
#include <future>
#include <thread>

using namespace Fio;

// The real names of a type and its parents, without aliases.
static bool inMimeGroup(const QMimeType &type, const QString &group) {
    if (type.name().startsWith(group))
        return true;
    QMimeDatabase database;
    for (const auto &parent : type.allAncestors())
        if (database.mimeTypeForName(parent).name().startsWith(group))
            return true;
    return false;
}

class RulesTest : public QObject {
    Q_OBJECT
private slots:
    void globs_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("pattern");
        QTest::addColumn<bool>("matches");
        QTest::newRow("empty") << "" << "" << true;
        QTest::newRow("empty-star") << "" << "**" << true;
        QTest::newRow("missing") << "" << "?" << false;
        QTest::newRow("case") << "PHOTO.PNG" << "*.png" << false;
        QTest::newRow("star") << "photo.png" << "*.png" << true;
        QTest::newRow("anchored") << "xphoto.pngx" << "photo.png" << false;
        QTest::newRow("range") << "photo1.png" << "photo[0-9].png" << true;
        QTest::newRow("negated") << "photoA.png" << "photo[!0-9].png" << true;
        QTest::newRow("excluded") << "photo1.png" << "photo[!0-9].png" << false;
        QTest::newRow("literal-hyphen") << "-" << "[-a]" << true;
        QTest::newRow("unclosed") << "a[" << "a[" << true;
        QTest::newRow("empty-class") << "[]" << "[]" << true;
        QTest::newRow("metacharacters") << "a.+($)^{}|\n" << "a.+($)^{}|?" << true;
        QTest::newRow("newline-star") << "a\nb" << "a*b" << true;
        QTest::newRow("backtrack") << "abacabac" << "*ab*ac" << true;
        QTest::newRow("backtrack-fails") << "abacabac" << "*ab*d" << false;
        QTest::newRow("unicode-point") << QString::fromUtf8("\xf0\x9f\x98\x80") << "?" << true;
        QTest::newRow("unicode-class")
            << QString::fromUtf8("\xc3\xa9") << QString::fromUtf8("[\xc3\xa8-\xc3\xaa]") << true;
    }

    void globs() {
        QFETCH(QString, name);
        QFETCH(QString, pattern);
        QFETCH(bool, matches);
        QCOMPARE(TypeRules::matchesGlob(name, pattern), matches);
    }

    void literalSuffixes_data() {
        QTest::addColumn<QString>("pattern");
        QTest::addColumn<QString>("suffix");
        QTest::newRow("literal") << "*.tar.gz" << "tar.gz";
        QTest::newRow("case-classes") << "*.[pP][nN][gG]" << "png";
        QTest::newRow("case-kept") << "*.PNG" << "PNG";
        QTest::newRow("punctuation") << "*.c++" << "c++";
        QTest::newRow("characters") << "*.a_1+-" << "a_1+-";
        QTest::newRow("range") << "*.[a-z]" << "";
        QTest::newRow("alternatives") << "*.[ab]" << "";
        QTest::newRow("negated") << "*.[!a]" << "";
        QTest::newRow("star") << "*.*" << "";
        QTest::newRow("question") << "*.t?t" << "";
        QTest::newRow("no-prefix") << "x.txt" << "";
        QTest::newRow("empty") << "*." << "";
        QTest::newRow("empty-segment") << "*.tar..gz" << "";
        QTest::newRow("trailing-dot") << "*.txt." << "";
        QTest::newRow("unclosed") << "*.[a" << "";
        QTest::newRow("empty-class") << "*.[]" << "";
        QTest::newRow("non-ascii") << QString::fromUtf8("*.\xc3\xa9") << "";
    }

    void literalSuffixes() {
        QFETCH(QString, pattern);
        QFETCH(QString, suffix);
        QCOMPARE(TypeRules::literalSuffix(pattern), suffix);
    }

    void orderedRulesAndMime() {
        QVERIFY(TypeRules().matches("anything"));
        const TypeRules alternatives({{TypeRule::Glob, "*.txt"}, {TypeRule::Glob, "*.png"}});
        QVERIFY(alternatives.matches("Alpha.txt"));
        QVERIFY(alternatives.matches("item10.png"));
        QVERIFY(!alternatives.matches("item.pdf"));
        QVERIFY(!alternatives.matches("item.TXT"));
        QVERIFY(TypeRules({{TypeRule::Mime, "text/plain"}}).matches("main.py"));
        QVERIFY(TypeRules({{TypeRule::Mime, "image/*"}}).matches("photo.webp"));
        QVERIFY(TypeRules({{TypeRule::Mime, "application/*"}}).matches("report.pdf"));
        QVERIFY(TypeRules({{TypeRule::Mime, "image/pjpeg"}}).matches("photo.jpg"));
        QVERIFY(!TypeRules({{TypeRule::Mime, "image/p*"}}).matches("photo.jpg"));
        QVERIFY(!TypeRules({{TypeRule::Mime, "text/*"}}).matches("photo.png"));
        // Every candidate, its ancestors and their aliases count, not only the first type.
        QMimeDatabase database;
        const auto candidates = database.mimeTypesForFileName("ambiguous.ts");
        QVERIFY(!candidates.isEmpty());
        for (const auto &type : candidates) {
            QVERIFY(TypeRules({{TypeRule::Mime, type.name()}}).matches("ambiguous.ts"));
            for (const auto &ancestor : type.allAncestors()) {
                QVERIFY(TypeRules({{TypeRule::Mime, ancestor}}).matches("ambiguous.ts"));
                for (const auto &alias : database.mimeTypeForName(ancestor).aliases())
                    QVERIFY(TypeRules({{TypeRule::Mime, alias}}).matches("ambiguous.ts"));
            }
        }
        const TypeRules ordered({{TypeRule::Glob, "*.JPG"},
                                 {TypeRule::Glob, "*.tar.gz"},
                                 {TypeRule::Glob, "*.[jJ][pP][gG]"},
                                 {TypeRule::Mime, "image/png"},
                                 {TypeRule::Glob, "*.PNG"},
                                 {TypeRule::Mime, "image/*"},
                                 {TypeRule::Glob, "*.last"}});
        QCOMPARE(ordered.suffixes(), (QStringList{"JPG", "tar.gz", "png", "last"}));
        const auto gzipSuffixes = TypeRules({{TypeRule::Mime, "application/x-gzip"}}).suffixes();
        QVERIFY(!gzipSuffixes.isEmpty());
        QCOMPARE(gzipSuffixes, TypeRules({{TypeRule::Mime, "application/gzip"}}).suffixes());
        QVERIFY(TypeRules({{TypeRule::Mime, "not/a-mime"}}).suffixes().isEmpty());
    }

    void pdfIsNoImage_data() {
        QTest::addColumn<QString>("pattern");
        QTest::addColumn<bool>("matches");
        QTest::newRow("wildcard") << "image/*" << false;
        QTest::newRow("alias") << "image/pdf" << true;
        QTest::newRow("name") << "application/pdf" << true;
    }
    void pdfIsNoImage() {
        QFETCH(QString, pattern);
        QFETCH(bool, matches);
        QCOMPARE(TypeRules({{TypeRule::Mime, pattern}}).matches("report.pdf"), matches);
    }

    void wildcardsIgnoreAliasesOfOtherGroups() {
        QMimeDatabase database;
        QStringList checked, wrong;
        for (const QString group : {"image/", "text/", "audio/", "video/"})
            for (const auto &type : database.allMimeTypes()) {
                QStringList aliases;
                for (const auto &alias : type.aliases())
                    if (alias.startsWith(group))
                        aliases.append(alias);
                if (aliases.isEmpty())
                    continue;
                for (const auto &glob : type.globPatterns()) {
                    const auto suffix = TypeRules::literalSuffix(glob);
                    const auto name = "name." + suffix;
                    const auto candidates = database.mimeTypesForFileName(name);
                    // A suffix can belong to several types; one of them may be in the group.
                    if (suffix.isEmpty() || !candidates.contains(type) ||
                        std::any_of(candidates.cbegin(), candidates.cend(),
                                    [&](const auto &other) { return inMimeGroup(other, group); }))
                        continue;
                    checked.append(type.name());
                    if (TypeRules({{TypeRule::Mime, group + "*"}}).matches(name))
                        wrong.append(group + "* " + name);
                    for (const auto &alias : aliases)
                        if (!TypeRules({{TypeRule::Mime, alias}}).matches(name))
                            wrong.append(alias + " " + name);
                }
            }
        QVERIFY(checked.contains("application/pdf"));
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(", ")));
    }

    void valueConversionAndFiles() {
        const QVariantList rules{QVariantMap{{"glob", "*.png"}},
                                 QVariantMap{{"mime", "text/plain"}}};
        const auto parsed = TypeRules::fromVariantList(rules);
        QVERIFY(parsed.matches("x.png"));
        QVERIFY(parsed.matches("main.py"));
        QVERIFY(!parsed.matches("x.pdf"));
        Files files;
        QCOMPARE(files.suffixes(rules), parsed.suffixes());
        QCOMPARE(files.matches("x.png", rules), true);
        QCOMPARE(files.matches("x.pdf", rules), false);
        const auto malformed = TypeRules::fromVariantList({42, QVariantMap{{"other", "x"}}});
        QVERIFY(malformed.matches("x"));
        QVERIFY(malformed.suffixes().isEmpty());
    }

    void qmlSurface() {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQml
            import Fio
            QtObject {
                property bool matched: Files.matches("photo1.png", [{glob: "photo[0-9].png"}])
                property bool rejected: Files.matches("photo.PNG", [{glob: "*.png"}])
                property var suffixes: Files.suffixes([{glob: "*.tar.gz"}, {mime: "image/png"}])
            })",
                          QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        QVERIFY(object);
        QVERIFY(object->property("matched").toBool());
        QVERIFY(!object->property("rejected").toBool());
        QCOMPARE(object->property("suffixes").toStringList(), (QStringList{"tar.gz", "png"}));
    }

    void nameKeys() {
        // Ordering is run off the caller/UI thread, as the later projection will be.
        std::packaged_task<bool()> task([] {
            const NameOrder order(QLocale::c());
            if (NameOrder::compare(order.key("item2"), order.key("item10")) >= 0)
                return false;
            if (NameOrder::compare(order.key("Alpha"), order.key("alpha")) >= 0)
                return false;
            if (NameOrder::compare(order.key("\xfe"), order.key("\xff")) >= 0)
                return false;
            if (NameOrder::compare(order.key("same"), order.key("same")) != 0)
                return false;
            const NameOrder swedish(QLocale("sv_SE"));
            return NameOrder::compare(swedish.key("z"), swedish.key("\xc3\xa4")) < 0 &&
                   NameOrder::compare(order.key("z"), order.key("\xc3\xa4")) > 0;
        });
        auto result = task.get_future();
        std::thread worker(std::move(task));
        worker.join();
        QVERIFY(result.get());
    }
};

QTEST_GUILESS_MAIN(RulesTest)
#include "test_rules.moc"
