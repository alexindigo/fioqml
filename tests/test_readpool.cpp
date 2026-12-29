// SPDX-License-Identifier: LGPL-3.0-or-later
#include "io/keyedqueue.h"
#include "io/readpool.h"
#include <QProcess>
#include <QTimer>
#include <QtTest>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace Fio;

struct Gate {
    std::mutex mutex;
    std::condition_variable condition;
    std::atomic<int> entered = 0;
    bool released = false;

    ReadPool::Result wait(const ReadPool::Progress &) {
        std::unique_lock lock(mutex);
        ++entered;
        condition.wait(lock, [&] { return released; });
        return {42, {}};
    }
    void release() {
        std::lock_guard lock(mutex);
        released = true;
        condition.notify_all();
    }
};

static ReadPool::Work blocked(const std::shared_ptr<Gate> &gate) {
    return [gate](const ReadPool::Progress &progress) { return gate->wait(progress); };
}

static ReadPool::Result answer(const ReadPool::Progress &) { return {7, {}}; }

class ReadPoolTest : public QObject {
    Q_OBJECT
private slots:
    void timerOnlyWhileNeeded() {
        auto now = std::make_shared<std::atomic<qint64>>(0);
        ReadPool pool([now] { return now->load(); }, {});
        auto timer = pool.findChild<QTimer *>();
        QVERIFY(timer);
        QVERIFY(!timer->isActive());
        auto gate = std::make_shared<Gate>();
        pool.submit("a", true, this, blocked(gate), [](auto) {});
        QTRY_COMPARE(gate->entered.load(), 1);
        QTRY_VERIFY(timer->isActive());
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
        QTRY_VERIFY(!timer->isActive());
        auto stuck = std::make_shared<Gate>();
        pool.submit("stuck", true, this, blocked(stuck), [](auto) {});
        QTRY_COMPARE(stuck->entered.load(), 1);
        QTRY_VERIFY(timer->isActive());
        *now = 5000;
        pool.poll();
        QTRY_VERIFY(!timer->isActive());
        stuck->release();
        QTRY_COMPARE(pool.threads(), 0);
    }

    void linesOfferOnlyTheirFirstJob() {
        KeyedQueue<int> queue;
        using Answer = KeyedQueue<int>::Answer;
        QVERIFY(queue.isEmpty());
        const QByteArrayList keys{"a", "b", "a", "c", "b", "a"};
        for (int i = 0; i < keys.size(); ++i)
            queue.append(keys[i], i);
        QList<int> offered;
        queue.visitFirst([&](int job) {
            offered.append(job);
            return Answer::Keep;
        });
        QCOMPARE(offered, (QList<int>{0, 1, 3}));
        offered.clear();
        queue.visitFirst([&](int job) {
            offered.append(job);
            return job == 1 ? Answer::Stop : Answer::Take;
        });
        // Job 2 is now the first of its line, but younger than 1.
        QCOMPARE(offered, (QList<int>{0, 1}));
        offered.clear();
        queue.visitFirst([&](int job) {
            offered.append(job);
            return Answer::Keep;
        });
        QCOMPARE(offered, (QList<int>{1, 2, 3}));
        QCOMPARE(queue.takeIf([](int job) { return job % 2 == 1; }), (std::vector<int>{1, 5, 3}));
        QCOMPARE(queue.takeLine("a"), std::vector<int>{2});
        QVERIFY(queue.takeLine("a").empty());
        offered.clear();
        queue.visitFirst([&](int job) {
            offered.append(job);
            return Answer::Take;
        });
        QCOMPARE(offered, QList<int>{4});
        QVERIFY(queue.isEmpty());
        queue.append("a", 7);
        queue.clear();
        QVERIFY(queue.isEmpty());
    }

    void queuedPerKey() {
        ReadPool pool;
        auto gate = std::make_shared<Gate>();
        QList<int> results;
        pool.submit("a", true, this, blocked(gate),
                    [&](auto result) { results.append(result.value.toInt()); });
        QTRY_COMPARE(gate->entered.load(), 1);
        pool.submit("a", true, this, answer,
                    [&](auto result) { results.append(result.value.toInt()); });
        QCOMPARE(pool.threads(), 1);
        pool.submit("b", true, this, answer,
                    [&](auto result) { results.append(result.value.toInt()); });
        QTRY_COMPARE(results, QList<int>{7});
        gate->release();
        QTRY_COMPARE(results, (QList<int>{7, 42, 7}));
        QTRY_COMPARE(pool.threads(), 0);
    }

    void timeoutAndRecovery() {
        auto now = std::make_shared<std::atomic<qint64>>(0);
        ReadPool pool([now] { return now->load(); }, {});
        auto gate = std::make_shared<Gate>();
        QList<QByteArray> errors;
        const auto done = [&](auto result) { errors.append(result.error); };
        pool.submit("a", false, this, blocked(gate), done);
        QTRY_COMPARE(gate->entered.load(), 1);
        pool.submit("a", false, this, answer, done);
        *now = 5000;
        pool.poll();
        QVERIFY(pool.stuck("a"));
        QTRY_COMPARE(errors, (QList<QByteArray>{"not-responding", "not-responding"}));
        pool.submit("a", false, this, answer, done);
        QTRY_COMPARE(errors.size(), 3);
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
        QVERIFY(!pool.stuck("a"));
        pool.submit("a", false, this, answer, done);
        QTRY_COMPARE(errors.size(), 4);
        QVERIFY(errors.last().isEmpty());
        QCOMPARE(errors.count("not-responding"), 3);
    }

    void progressRestartsDeadline() {
        auto now = std::make_shared<std::atomic<qint64>>(0);
        ReadPool pool([now] { return now->load(); }, {});
        auto gate = std::make_shared<Gate>();
        std::mutex mutex;
        ReadPool::Progress report;
        pool.submit(
            "a", true, this,
            [gate, &mutex, &report](const auto &progress) {
                {
                    std::lock_guard lock(mutex);
                    report = progress;
                }
                return gate->wait(progress);
            },
            [](auto) {});
        QTRY_COMPARE(gate->entered.load(), 1);
        *now = 4000;
        {
            std::lock_guard lock(mutex);
            report();
        }
        *now = 5000;
        pool.poll();
        QVERIFY(!pool.stuck("a"));
        *now = 9000;
        pool.poll();
        QVERIFY(pool.stuck("a"));
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
        report = {};
    }

    void reservedLocalThreads() {
        auto now = std::make_shared<std::atomic<qint64>>(0);
        ReadPool pool([now] { return now->load(); }, {});
        auto gate = std::make_shared<Gate>();
        int rejected = 0;
        int local = 0;
        for (int i = 0; i < 7; ++i)
            pool.submit(QByteArray::number(i), false, this, blocked(gate), [&](auto result) {
                if (result.error == "not-responding")
                    ++rejected;
            });
        QTRY_COMPARE(gate->entered.load(), 6);
        QCOMPARE(pool.threads(), 6);
        pool.submit("local", true, this, answer, [&](auto result) {
            QCOMPARE(result.value.toInt(), 7);
            ++local;
        });
        QTRY_COMPARE(local, 1);
        *now = 5000;
        pool.poll();
        QTRY_COMPARE(rejected, 7);
        pool.submit("another", false, this, answer, [&](auto result) {
            QCOMPARE(result.error, "not-responding");
            ++rejected;
        });
        QTRY_COMPARE(rejected, 8);
        pool.submit("local", true, this, answer, [&](auto) { ++local; });
        QTRY_COMPARE(local, 2);
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
    }

    void activeAndPhysicalLimits() {
        auto now = std::make_shared<std::atomic<qint64>>(0);
        ReadPool pool([now] { return now->load(); }, {});
        auto gate = std::make_shared<Gate>();
        int errors = 0;
        const auto done = [&](auto result) {
            if (result.error == "not-responding")
                ++errors;
        };
        for (int i = 0; i < 9; ++i)
            pool.submit(QByteArray::number(i), true, this, blocked(gate), done);
        QTRY_COMPARE(gate->entered.load(), 8);
        QCOMPARE(pool.threads(), 8);
        *now = 5000;
        pool.poll();
        QTRY_COMPARE(gate->entered.load(), 9);
        int later = 0;
        pool.submit("later", true, this, answer, [&](auto) { ++later; });
        QTRY_COMPARE(later, 1);
        for (int i = 9; i < 16; ++i)
            pool.submit(QByteArray::number(i), true, this, blocked(gate), done);
        QTRY_COMPARE(gate->entered.load(), 16);
        QCOMPARE(pool.threads(), 16);
        pool.submit("limit", true, this, answer, done);
        QTRY_COMPARE(errors, 9);
        *now = 10000;
        pool.poll();
        QTRY_COMPARE(errors, 17);
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
    }

    void fullPoolDoesNotWalkItsQueue_data() {
        QTest::addColumn<bool>("stuck");
        QTest::newRow("active") << false;
        QTest::newRow("physical") << true;
    }
    void fullPoolDoesNotWalkItsQueue() {
        QFETCH(bool, stuck);
        auto now = std::make_shared<std::atomic<qint64>>(0);
        ReadPool pool([now] { return now->load(); }, {2, 2, stuck ? 3 : 4});
        auto gate = std::make_shared<Gate>();
        auto last = std::make_shared<Gate>();
        int first = 0;
        for (int i = 0; i < 2; ++i)
            pool.submit(QByteArray::number(i), true, this, blocked(gate), [&](auto) { ++first; });
        QTRY_COMPARE(gate->entered.load(), 2);
        if (stuck) {
            *now = 5000;
            pool.poll();
            pool.submit("third", true, this, blocked(last), [&](auto) { ++first; });
            QTRY_COMPARE(last->entered.load(), 1);
        }
        const auto before = pool.queueSteps();
        QList<int> done;
        QList<QByteArray> errors;
        for (int i = 0; i < 100; ++i)
            pool.submit("waiting-" + QByteArray::number(i), true, this, answer,
                        [&, i](auto result) {
                            done.append(i);
                            errors.append(result.error);
                        });
        QCOMPARE(pool.queueSteps(), before);
        gate->release();
        last->release();
        QTRY_COMPARE(done.size(), 100);
        QTRY_COMPARE(first, stuck ? 3 : 2);
        QCOMPARE(errors.count(stuck ? "not-responding" : ""), 100);
        QTRY_COMPARE(pool.threads(), 0);
    }

    void oneLongLineIsNotWalked() {
        ReadPool pool;
        auto gate = std::make_shared<Gate>();
        QList<int> done;
        pool.submit("mount", false, this, blocked(gate), [&](auto) { done.append(-1); });
        QTRY_COMPARE(gate->entered.load(), 1);
        const auto before = pool.queueSteps();
        for (int i = 0; i < 200; ++i)
            pool.submit("mount", false, this, answer, [&, i](auto) { done.append(i); });
        // Threads are free, so every new job makes the pool look, but only at the first one.
        QCOMPARE(pool.queueSteps() - before, quint64(200));
        int other = 0;
        pool.submit("other", true, this, answer, [&](auto) { ++other; });
        QTRY_COMPARE(other, 1);
        QVERIFY(done.isEmpty());
        gate->release();
        QTRY_COMPARE(done.size(), 201);
        for (int i = 0; i < done.size(); ++i)
            QCOMPARE(done[i], i - 1);
        QTRY_COMPARE(pool.threads(), 0);
    }

    void firstJobsStartOldestFirst() {
        ReadPool pool([] { return qint64(0); }, {1, 1, 2});
        auto gate = std::make_shared<Gate>();
        QByteArrayList started;
        pool.submit("busy", true, this, blocked(gate), [](auto) {});
        QTRY_COMPARE(gate->entered.load(), 1);
        std::mutex mutex;
        const QByteArrayList keys{"b", "a", "b", "c", "a"};
        int done = 0;
        for (const auto &key : keys)
            pool.submit(
                key, true, this,
                [&, key](const auto &) {
                    std::lock_guard lock(mutex);
                    started.append(key);
                    return ReadPool::Result{};
                },
                [&](auto) { ++done; });
        gate->release();
        QTRY_COMPARE(done, keys.size());
        QTRY_COMPARE(pool.threads(), 0);
        QCOMPARE(started, keys);
    }

    void requesterGoneAndQueuedDelivery() {
        ReadPool pool;
        auto gate = std::make_shared<Gate>();
        bool called = false;
        auto requester = new QObject;
        pool.submit("a", true, requester, blocked(gate), [&](auto) { called = true; });
        QTRY_COMPARE(gate->entered.load(), 1);
        delete requester;
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
        QCoreApplication::processEvents();
        QVERIFY(!called);
        pool.submit("a", true, this, answer, [&](auto) {
            QCOMPARE(QThread::currentThread(), thread());
            called = true;
        });
        QVERIFY(!called);
        QTRY_VERIFY(called);
    }

    void injectedLimitsAndPoolGone() {
        auto gate = std::make_shared<Gate>();
        auto now = std::make_shared<std::atomic<qint64>>(0);
        auto pool =
            std::make_unique<ReadPool>([now] { return now->load(); }, ReadPool::Limits{1, 1, 2});
        bool called = false;
        pool->submit("a", true, this, blocked(gate), [&](auto) { called = true; });
        QTRY_COMPARE(gate->entered.load(), 1);
        pool->submit("b", true, this, answer, [&](auto) { called = true; });
        QCOMPARE(pool->threads(), 1);
        pool.reset();
        gate->release();
        QCoreApplication::processEvents();
        QVERIFY(!called);
    }

    void requesterDestroyedInCallback() {
        ReadPool pool;
        auto requester = new QObject;
        bool called = false;
        pool.submit("a", true, requester, answer, [&](auto) {
            delete requester;
            called = true;
        });
        QTRY_VERIFY(called);
        QTRY_COMPARE(pool.threads(), 0);
    }

    void queuedReceiverGone() {
        ReadPool pool;
        auto requester = new QObject;
        bool called = false;
        pool.submit("a", true, requester, answer, [&](auto) { called = true; });
        // No event loop delivery until after the receiver has gone.
        while (pool.threads())
            std::this_thread::yield();
        delete requester;
        QCoreApplication::processEvents();
        QVERIFY(!called);
    }

    void requesterThread() {
        ReadPool pool;
        QThread worker;
        auto requester = new QObject;
        requester->moveToThread(&worker);
        connect(&worker, &QThread::finished, requester, &QObject::deleteLater);
        std::atomic<bool> delivered = false;
        worker.start();
        QMetaObject::invokeMethod(
            requester,
            [&] {
                pool.submit("a", true, requester, answer,
                            [&](auto) { delivered = QThread::currentThread() == &worker; });
            },
            Qt::QueuedConnection);
        QTRY_VERIFY(delivered.load());
        worker.quit();
        QVERIFY(worker.wait(10000));
        QTRY_COMPARE(pool.threads(), 0);
    }

    void processExitWithStuckThread() {
        QProcess child;
        child.setProcessEnvironment(QProcessEnvironment::systemEnvironment());
        child.start(QCoreApplication::applicationFilePath(), {"--stuck-child"});
        QVERIFY(child.waitForFinished(10000));
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        QCOMPARE(child.exitCode(), 0);
        QVERIFY(child.readAllStandardOutput().contains("entered"));
    }
};

static int stuckChild() {
    ReadPool pool;
    auto gate = std::make_shared<Gate>();
    pool.submit("stuck", true, &pool, blocked(gate), [](auto) {});
    while (!gate->entered.load())
        std::this_thread::yield();
    puts("entered");
    return 0;
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().contains("--stuck-child"))
        return stuckChild();
    ReadPoolTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_readpool.moc"
