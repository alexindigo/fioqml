// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys.h"
#include "directory/listingdiff.h"
#include "directory/projection.h"
#include <QtTest>
#include <QHash>
#include <QSet>
#include <algorithm>
#include <future>
#include <limits>
#include <list>
#include <random>
#include <sys/stat.h>
#include <thread>

using namespace Fio;

template <typename Function> static auto onWorker(Function work) {
    std::packaged_task task(std::move(work));
    auto result = task.get_future();
    std::thread worker(std::move(task));
    worker.join();
    return result.get();
}

static Entry entry(const QByteArray &name, quint16 type = S_IFREG, std::optional<quint64> size = {},
                   std::optional<FileTime> modified = {}) {
    EntryData data;
    data.name = name;
    data.location = Location::fromBytes("/folder/" + name);
    data.own = EntryFacts{1, 2, type, {3, 4}, size, modified};
    return Entry::fromData(std::move(data));
}

static Entry changed(const Entry &value) {
    auto data = *value.data();
    ++data.own->changed.seconds;
    return Entry::fromData(std::move(data));
}

static QList<QByteArray> names(const QList<Entry> &entries) {
    QList<QByteArray> result;
    for (const auto &value : entries)
        result.append(value.data()->name);
    return result;
}

static Projection projected(const QList<Entry> &entries, const ProjectionSettings &settings = {}) {
    return onWorker([&] { return project(entries, settings); });
}

// A keyed linked-list consumer avoids hiding quadratic work in the large tests.
static QList<Entry> applied(const QList<Entry> &oldEntries, const ListingDiff &change) {
    std::list<Entry> rows(oldEntries.begin(), oldEntries.end());
    QHash<QByteArray, std::list<Entry>::iterator> byName;
    for (auto i = rows.begin(); i != rows.end(); ++i)
        byName.insert(i->data()->name, i);
    for (const auto &range : change.removals)
        for (auto i = range.first; i <= range.last; ++i) {
            const auto name = oldEntries[i].data()->name;
            rows.erase(byName.take(name));
        }
    for (const auto &move : change.moves) {
        const auto before = move.before.isEmpty() ? rows.end() : byName.value(move.before);
        rows.splice(before, rows, byName.value(move.name));
    }
    auto cursor = rows.begin();
    qsizetype position = 0;
    for (const auto &insertion : change.insertions) {
        std::advance(cursor, insertion.row - position);
        position = insertion.row;
        for (const auto &value : insertion.entries) {
            rows.insert(cursor, value);
            ++position;
        }
    }
    QList<Entry> result(rows.begin(), rows.end());
    for (const auto &update : change.updates)
        result[update.row] = update.entry;
    return result;
}

// Independent quadratic oracle, only for the small randomized cases.
static qsizetype minimumMoves(const QList<Entry> &oldEntries, const QList<Entry> &newEntries) {
    QHash<QByteArray, qsizetype> oldRows;
    for (qsizetype i = 0; i < oldEntries.size(); ++i)
        oldRows.insert(oldEntries[i].data()->name, i);
    QList<qsizetype> order;
    for (const auto &value : newEntries)
        if (oldRows.contains(value.data()->name))
            order.append(oldRows.value(value.data()->name));
    QList<qsizetype> lengths(order.size(), 1);
    qsizetype longest = 0;
    for (qsizetype i = 0; i < order.size(); ++i) {
        for (qsizetype j = 0; j < i; ++j)
            if (order[j] < order[i])
                lengths[i] = std::max(lengths[i], lengths[j] + 1);
        longest = std::max(longest, lengths[i]);
    }
    return order.size() - longest;
}

class ProjectionTest : public QObject {
    Q_OBJECT
private slots:
    void emptyAndFilters() {
        const auto empty = projected({});
        QVERIFY(empty.entries.isEmpty());
        QCOMPARE(empty.hiddenCount, 0);
        QCOMPARE(empty.excludedCount, 0);
        const QList<Entry> entries{entry("Alpha.txt"),       entry("item2.txt"),
                                   entry("item10.png"),      entry("folder", S_IFDIR),
                                   entry("empty", S_IFDIR),  entry(".hidden.txt"),
                                   entry(".secret", S_IFDIR)};
        ProjectionSettings settings;
        auto result = projected(entries, settings);
        QCOMPARE(names(result.entries),
                 (QList<QByteArray>{"empty", "folder", "Alpha.txt", "item2.txt", "item10.png"}));
        QCOMPARE(result.hiddenCount, 2);
        QCOMPARE(result.excludedCount, 0);
        settings.typeRules = TypeRules({{TypeRule::Glob, "*.txt"}});
        result = projected(entries, settings);
        QCOMPARE(names(result.entries),
                 (QList<QByteArray>{"empty", "folder", "Alpha.txt", "item2.txt"}));
        QCOMPARE(result.hiddenCount, 2);
        QCOMPARE(result.excludedCount, 1);
        settings.queries = {"ALP", ""};
        QCOMPARE(names(projected(entries, settings).entries), (QList<QByteArray>{"Alpha.txt"}));
        settings.queries = {"item", "10"};
        QCOMPARE(projected(entries, settings).entries.size(), 0);
        settings.typeRules = TypeRules({{TypeRule::Mime, "image/*"}});
        QCOMPARE(names(projected(entries, settings).entries), (QList<QByteArray>{"item10.png"}));
        settings.queries = {"fold"};
        settings.foldersOnly = true;
        QCOMPARE(names(projected(entries, settings).entries), (QList<QByteArray>{"folder"}));
        settings.queries = {"hidden"};
        QCOMPARE(projected(entries, settings).entries.size(), 0);
        settings.foldersOnly = false;
        settings.typeRules = {};
        settings.showHidden = true;
        result = projected(entries, settings);
        QCOMPARE(names(result.entries), (QList<QByteArray>{".hidden.txt"}));
        QCOMPARE(result.hiddenCount, 1); // .secret is still excluded by the query.
        QCOMPARE(result.excludedCount, 5);
        QCOMPARE(result.entries.size() + result.hiddenCount + result.excludedCount, entries.size());
        settings.queries.clear();
        settings.prefix = "ITeM2";
        QCOMPARE(names(projected(entries, settings).entries), (QList<QByteArray>{"item2.txt"}));
        settings.prefix = "older"; // Prefix is not a substring.
        QVERIFY(projected(entries, settings).entries.isEmpty());
    }

    void unicodeDisplayMatchingAndByteIdentity() {
        const auto upper = QByteArray("\xce\xa3") + "igma.txt";
        const auto finalSigma = QString::fromUtf8("\xcf\x82");
        const QList<Entry> entries{entry(upper), entry("\xfe"), entry("\xff")};
        ProjectionSettings settings;
        settings.queries = {finalSigma + "IGMA"};
        settings.prefix = finalSigma;
        QCOMPARE(names(projected(entries, settings).entries), QList<QByteArray>{upper});
        settings.queries = {QString(QChar::ReplacementCharacter)};
        settings.prefix = QString(QChar::ReplacementCharacter);
        QCOMPARE(names(projected(entries, settings).entries), (QList<QByteArray>{"\xfe", "\xff"}));
    }

    void sortKeys_data() {
        QTest::addColumn<int>("key");
        QTest::addColumn<bool>("descending");
        QTest::addColumn<QList<QByteArray>>("expected");
        for (int key = 0; key < 4; ++key)
            for (bool descending : {false, true}) {
                QList<QByteArray> expected;
                switch (key) {
                case ProjectionSettings::Name:
                    expected = {"a2.txt", "a10.png", "b.TXT", "z"};
                    break;
                case ProjectionSettings::Size:
                    expected = {"z", "a10.png", "a2.txt", "b.TXT"};
                    break;
                case ProjectionSettings::Type:
                    expected = {"z", "a10.png", "a2.txt", "b.TXT"};
                    break;
                case ProjectionSettings::Modified:
                    expected = {"z", "b.TXT", "a2.txt", "a10.png"};
                    break;
                }
                if (descending)
                    std::reverse(expected.begin(), expected.end());
                expected.prepend("folder");
                const auto label = QByteArray::number(key) + (descending ? "-down" : "-up");
                QTest::newRow(label.constData()) << key << descending << expected;
            }
    }

    void sortKeys() {
        QFETCH(int, key);
        QFETCH(bool, descending);
        QFETCH(QList<QByteArray>, expected);
        const QList<Entry> entries{entry("a10.png", S_IFREG, 1, FileTime{5, 0}),
                                   entry("a2.txt", S_IFREG, 2, FileTime{4, 2}),
                                   entry("b.TXT", S_IFREG, 2, FileTime{4, 1}), entry("z"),
                                   entry("folder", S_IFDIR, 999, FileTime{999, 0})};
        ProjectionSettings settings;
        settings.sortKey = ProjectionSettings::SortKey(key);
        settings.descending = descending;
        settings.locale = QLocale::c();
        QCOMPARE(names(projected(entries, settings).entries), expected);
    }

    void extensionAndNameTies() {
        ProjectionSettings settings;
        settings.showHidden = true;
        settings.sortKey = ProjectionSettings::Type;
        const QList<Entry> entries{entry("x.z"),       entry(".bashrc"),   entry("b."),
                                   entry("Alpha.txt"), entry("alpha.TXT"), entry("x.tar.gz")};
        QCOMPARE(names(projected(entries, settings).entries),
                 (QList<QByteArray>{".bashrc", "b.", "x.tar.gz", "Alpha.txt", "alpha.TXT", "x.z"}));
        settings.descending = true;
        QCOMPARE(names(projected(entries, settings).entries),
                 (QList<QByteArray>{"x.z", "alpha.TXT", "Alpha.txt", "x.tar.gz", "b.", ".bashrc"}));
        settings.sortKey = ProjectionSettings::Name;
        settings.descending = false;
        settings.locale = QLocale("sv_SE");
        QCOMPARE(names(projected({entry("\xc3\xa4"), entry("z")}, settings).entries),
                 (QList<QByteArray>{"z", "\xc3\xa4"}));
    }

    void pendingAndLinkFacts() {
        auto pendingData = *entry("a", S_IFREG, 999, FileTime{999, 0}).data();
        pendingData.pending = true;
        auto linkData = *entry("b", S_IFLNK, 1, FileTime{1, 0}).data();
        linkData.target = EntryFacts{2, 3, S_IFREG, {}, 8, FileTime{8, 0}};
        auto brokenData = *entry("c", S_IFLNK, 999, FileTime{999, 0}).data();
        brokenData.broken = true;
        const QList<Entry> entries{
            Entry::fromData(pendingData), Entry::fromData(linkData), Entry::fromData(brokenData),
            entry("d", S_IFREG, 9, FileTime{9, 0}),
            entry("e", S_IFREG, std::numeric_limits<quint64>::max(), FileTime{10, 0})};
        for (auto key : {ProjectionSettings::Size, ProjectionSettings::Modified}) {
            for (bool descending : {false, true}) {
                ProjectionSettings settings;
                settings.sortKey = key;
                settings.descending = descending;
                auto expected = key == ProjectionSettings::Size
                                    ? QList<QByteArray>{"c", "b", "d", "a", "e"}
                                    : QList<QByteArray>{"c", "b", "d", "e", "a"};
                if (descending)
                    std::reverse(expected.begin(), expected.end());
                // Every input permutation exercises both comparison directions.
                QList<int> order{0, 1, 2, 3, 4};
                do {
                    QList<Entry> input;
                    for (const auto i : order)
                        input.append(entries[i]);
                    QCOMPARE(names(projected(input, settings).entries), expected);
                } while (std::next_permutation(order.begin(), order.end()));
            }
        }
        auto folderData = pendingData;
        folderData.mountFolder = true;
        auto linkFolderData = linkData;
        linkFolderData.target->type = S_IFDIR;
        ProjectionSettings folders;
        folders.foldersOnly = true;
        QCOMPARE(projected({Entry::fromData(folderData), Entry::fromData(linkFolderData)}, folders)
                     .entries.size(),
                 2);
    }

    void factTiesAndFolderDirection() {
        const QList<Entry> entries{entry("folder10", S_IFDIR, 0, FileTime{-1, 2}),
                                   entry("file10", S_IFREG, 0, FileTime{-1, 2}),
                                   entry("folder2", S_IFDIR, 0, FileTime{-1, 2}),
                                   entry("file2", S_IFREG, 0, FileTime{-1, 2})};
        for (auto key : {ProjectionSettings::Size, ProjectionSettings::Modified}) {
            ProjectionSettings settings;
            settings.sortKey = key;
            QCOMPARE(names(projected(entries, settings).entries),
                     (QList<QByteArray>{"folder2", "folder10", "file2", "file10"}));
            settings.descending = true;
            QCOMPARE(names(projected(entries, settings).entries),
                     (QList<QByteArray>{"folder10", "folder2", "file10", "file2"}));
        }
    }

    void largeProjectionOnWorker() {
        QList<Entry> entries;
        for (int i = 19999; i >= 0; --i)
            entries.append(entry("item" + QByteArray::number(i)));
        Sys::resetUiThreadCalls();
        const auto result = projected(entries);
        QCOMPARE(result.entries.size(), 20000);
        for (int i = 0; i < 20000; ++i)
            QCOMPARE(result.entries[i].data()->name, "item" + QByteArray::number(i));
        QCOMPARE(result.hiddenCount, 0);
        QCOMPARE(result.excludedCount, 0);
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }

    void diffRangesMovesAndUpdates() {
        const QList<Entry> oldEntries{entry("a"), entry("remove1"), entry("remove2"), entry("b"),
                                      entry("c"), entry("remove3"), entry("d")};
        const QList<Entry> newEntries{entry("new1"), entry("new2"), changed(oldEntries[4]),
                                      oldEntries[0], entry("new3"), oldEntries[6],
                                      oldEntries[3]};
        const auto result = onWorker([&] { return diff(oldEntries, newEntries); });
        QCOMPARE(result.removals, (QList<RowRange>{{5, 5}, {1, 2}}));
        QCOMPARE(result.moves.size(), minimumMoves(oldEntries, newEntries));
        QCOMPARE(result.insertions.size(), 2);
        QCOMPARE(result.insertions[0].row, 0);
        QCOMPARE(names(result.insertions[0].entries), (QList<QByteArray>{"new1", "new2"}));
        QCOMPARE(result.insertions[1].row, 4);
        QCOMPARE(result.updates.size(), 1);
        QCOMPARE(result.updates[0].row, 2);
        QCOMPARE(result.updates[0].entry, newEntries[2]);
        QCOMPARE(applied(oldEntries, result), newEntries);
        const auto unchanged = diff(newEntries, newEntries);
        QVERIFY(unchanged.removals.isEmpty());
        QVERIFY(unchanged.moves.isEmpty());
        QVERIFY(unchanged.insertions.isEmpty());
        QVERIFY(unchanged.updates.isEmpty());
        const auto removed = diff(newEntries, {});
        QCOMPARE(removed.removals, (QList<RowRange>{{0, newEntries.size() - 1}}));
        QCOMPARE(applied(newEntries, removed), QList<Entry>{});
        const auto inserted = diff({}, newEntries);
        QCOMPARE(inserted.insertions.size(), 1);
        QCOMPARE(applied({}, inserted), newEntries);
        const auto empty = diff({}, {});
        QVERIFY(empty.removals.isEmpty() && empty.moves.isEmpty() && empty.insertions.isEmpty() &&
                empty.updates.isEmpty());
    }

    void diffRawNamesAndIdentity() {
        const QList<Entry> oldEntries{entry("\xfe"), entry("\xff"), entry("same")};
        auto replacement = *oldEntries[2].data();
        replacement.own->inode = 42;
        const QList<Entry> newEntries{oldEntries[1], Entry::fromData(replacement), oldEntries[0]};
        const auto result = diff(oldEntries, newEntries);
        QVERIFY(result.removals.isEmpty());
        QVERIFY(result.insertions.isEmpty());
        QCOMPARE(result.updates.size(), 1);
        QCOMPARE(result.updates[0].row, 1);
        QCOMPARE(result.moves.size(), minimumMoves(oldEntries, newEntries));
        QCOMPARE(applied(oldEntries, result), newEntries);
    }

    void randomDiffs_data() {
        QTest::addColumn<quint32>("seed");
        for (quint32 seed : {1u, 42u, 77123u, 0xdeadbeefu}) {
            const auto label = QByteArray::number(seed);
            QTest::newRow(label.constData()) << seed;
        }
    }

    void randomDiffs() {
        QFETCH(quint32, seed);
        std::mt19937 random(seed);
        for (int trial = 0; trial < 100; ++trial) {
            QList<Entry> oldEntries, newEntries;
            for (int i = 0; i < 80; ++i) {
                const auto value = entry(i == 0   ? QByteArray("\xfe")
                                         : i == 1 ? QByteArray("\xff")
                                                  : "item" + QByteArray::number(i));
                if (random() % 3)
                    oldEntries.append(value);
                if (random() % 3)
                    newEntries.append(random() % 3 ? value : changed(value));
            }
            std::shuffle(oldEntries.begin(), oldEntries.end(), random);
            std::shuffle(newEntries.begin(), newEntries.end(), random);
            const auto result = onWorker([&] { return diff(oldEntries, newEntries); });
            QCOMPARE(applied(oldEntries, result), newEntries);
            QCOMPARE(result.moves.size(), minimumMoves(oldEntries, newEntries));
            for (const auto &update : result.updates)
                QCOMPARE(update.entry, newEntries[update.row]);
            QVERIFY(result.steps < 40 * quint64(oldEntries.size() + newEntries.size()));
        }
    }

    void nearLinearLargeDiffs() {
        QList<Entry> oldEntries;
        for (int i = 0; i < 20000; ++i)
            oldEntries.append(entry("item" + QByteArray::number(i)));
        auto sparse = oldEntries;
        sparse.removeAt(17000);
        sparse.removeAt(100);
        sparse[1000] = changed(sparse[1000]);
        sparse.move(16000, 2);
        sparse.insert(6000, entry("new"));
        const auto few = onWorker([&] { return diff(oldEntries, sparse); });
        QCOMPARE(applied(oldEntries, few), sparse);
        QCOMPARE(few.moves.size(), 1);
        QCOMPARE(few.updates.size(), 1);
        QCOMPARE(few.removals.size(), 2);
        QCOMPARE(few.insertions.size(), 1);
        auto reversed = oldEntries;
        std::reverse(reversed.begin(), reversed.end());
        const auto all = onWorker([&] { return diff(oldEntries, reversed); });
        QCOMPARE(applied(oldEntries, all), reversed);
        QCOMPARE(all.moves.size(), 19999);
        QVERIFY(all.removals.isEmpty() && all.insertions.isEmpty() && all.updates.isEmpty());
        // Count work, not time: O(n log n) with ample constant headroom, not O(n^2).
        const quint64 bound = 40 * quint64(oldEntries.size() + reversed.size());
        QVERIFY2(few.steps < bound, qPrintable(QString::number(few.steps)));
        QVERIFY2(all.steps < bound, qPrintable(QString::number(all.steps)));
    }
};

QTEST_GUILESS_MAIN(ProjectionTest)
#include "test_projection.moc"
