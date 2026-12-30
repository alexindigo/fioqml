// SPDX-License-Identifier: LGPL-3.0-or-later
#include "io/changepool.h"
#include "core/operationresult.h"
#include <QProcess>
#include <QScopeGuard>
#include <QTimer>
#include <QtTest>
#include <atomic>
#include <condition_variable>
#include <thread>

using namespace Fio;

struct ChangeGate {
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<int> entered = 0;
    bool released = false;
    QVariantMap wait(const ChangePool::Progress &) {
        std::unique_lock lock(mutex);
        ++entered;
        changed.wait(lock, [&] { return released; });
        return operationResult("done");
    }
    void release() {
        std::lock_guard lock(mutex);
        released = true;
        changed.notify_all();
    }
};
static ChangePool::Work blockedChange(const std::shared_ptr<ChangeGate> &gate) {
    return [gate](const auto &progress) { return gate->wait(progress); };
}
static std::shared_ptr<Task> changeTask() { return std::make_shared<Task>(Task::Kind::Change); }
static QVariantMap answerChange(const ChangePool::Progress &) { return operationResult("done"); }

class ChangePoolTest : public QObject {
    Q_OBJECT
private slots:
    void severalFoldersWaitInRequestOrder() {
        ChangePool pool;
        auto gate = std::make_shared<ChangeGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto first = changeTask(), bridge = changeTask(), later = changeTask();
        pool.submitFolders({"a", "b"}, first, blockedChange(gate));
        QTRY_COMPARE(gate->entered.load(), 1);
        std::atomic<int> sequence = 0, bridgeOrder = 0, laterOrder = 0;
        pool.submitFolders({"b", "c"}, bridge, [&](auto) {
            bridgeOrder = ++sequence;
            return operationResult("done");
        });
        pool.submitFolders({"c", "d"}, later, [&](auto) {
            laterOrder = ++sequence;
            return operationResult("done");
        });
        auto unrelated = changeTask();
        pool.submitFolders({"e", "f"}, unrelated, answerChange);
        QTRY_VERIFY(!unrelated->state().running);
        QVERIFY(!bridge->state().started);
        QVERIFY(!later->state().started);
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
        QCOMPARE(bridgeOrder.load(), 1);
        QCOMPARE(laterOrder.load(), 2);
        QCOMPARE(pool.running(), 0);
    }
    void severalFoldersCancellationReleasesOnlyItsDependencies() {
        ChangePool pool;
        auto gate = std::make_shared<ChangeGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto first = changeTask(), cancelled = changeTask(), later = changeTask();
        pool.submitFolders({"a"}, first, blockedChange(gate));
        QTRY_COMPARE(gate->entered.load(), 1);
        std::atomic<bool> called = false;
        pool.submitFolders({"a", "b"}, cancelled, [&](auto) {
            called = true;
            return operationResult("done");
        });
        pool.submitFolders({"b", "c"}, later, answerChange);
        QVERIFY(!later->state().started);
        cancelled->cancel();
        pool.poll();
        QTRY_VERIFY(!later->state().running);
        QVERIFY(first->state().running);
        QVERIFY(!called.load());
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
    }
    void oppositeFolderOrderHasNoDeadlock() {
        ChangePool pool;
        auto gate = std::make_shared<ChangeGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto first = changeTask(), second = changeTask();
        pool.submitFolders({"a", "b"}, first, blockedChange(gate));
        QTRY_COMPARE(gate->entered.load(), 1);
        pool.submitFolders({"b", "a"}, second, answerChange);
        QVERIFY(!second->state().started);
        gate->release();
        QTRY_VERIFY(!second->state().running);
        QTRY_COMPARE(pool.threads(), 0);
        QCOMPARE(first->state().result.value("status").toString(), "done");
        QCOMPARE(second->state().result.value("status").toString(), "done");
    }
    void queuedTasksEndWhenPoolGoes() {
        auto gate = std::make_shared<ChangeGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto pool = std::make_unique<ChangePool>();
        auto running = changeTask(), queued = changeTask();
        pool->submit("folder", running, blockedChange(gate));
        QTRY_COMPARE(gate->entered.load(), 1);
        std::atomic<bool> called = false;
        pool->submit("folder", queued, [&](auto) {
            called = true;
            return operationResult("done");
        });
        int ended = 0;
        auto raw = pool.get();
        queued->observe([&] {
            if (!queued->state().running) {
                QCOMPARE(raw->threads(), 1);
                ++ended;
            }
        });
        pool.reset();
        QVERIFY(!queued->state().running);
        QVERIFY(!queued->state().started);
        QCOMPARE(queued->state().result.value("status").toString(), "cancelled");
        QCOMPARE(ended, 1);
        QVERIFY(running->state().running);
        gate->release();
        QTRY_VERIFY(!running->state().running);
        QVERIFY(!called.load());
        QCOMPARE(ended, 1);
    }

    void completionWaitDoesNotHoldFolderQueue() {
        ChangePool pool;
        std::function<void()> applied;
        pool.setCompletion([&](const auto &changes, auto done) {
            QCOMPARE(QThread::currentThread(), thread());
            QCOMPARE(changes.size(), 1);
            applied = std::move(done);
        });
        auto first = changeTask();
        pool.submit("a", first, [](auto) {
            ChangeResult result(operationResult("done"));
            result.touched.append({{}, {"name"}, {}});
            return result;
        });
        QTRY_VERIFY(bool(applied));
        auto second = changeTask();
        pool.submit("a", second, answerChange);
        QTRY_VERIFY(!second->state().running);
        QCOMPARE(pool.threads(), 0);
        QCOMPARE(pool.running(), 1);
        QVERIFY(first->state().running);
        applied();
        QVERIFY(!first->state().running);
        QCOMPARE(pool.running(), 0);
        applied();
        QCOMPARE(pool.running(), 0);
        applied = {};
        QTRY_VERIFY(!pool.findChild<QTimer *>()->isActive());
    }
    void queuedCompletionSettlesWhenPoolGoes() {
        auto pool = std::make_unique<ChangePool>();
        auto task = changeTask();
        pool->submit("a", task, [](auto) {
            ChangeResult result(operationResult("done"));
            result.touched.append({{}, {"name"}, {}});
            return result;
        });
        // Do not dispatch the queued completion before destroying its receiver.
        while (pool->threads())
            std::this_thread::yield();
        QVERIFY(task->state().running);
        pool.reset();
        QVERIFY(!task->state().running);
        QCOMPARE(task->state().result.value("status").toString(), "done");
    }
    void idleAndStuckDoNotRunTimer() {
        auto now = std::make_shared<std::atomic<qint64>>(0);
        ChangePool pool([now] { return now->load(); }, {});
        auto timer = pool.findChild<QTimer *>();
        QVERIFY(timer);
        QVERIFY(!timer->isActive());
        auto gate = std::make_shared<ChangeGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto task = changeTask();
        pool.submit("folder", task, blockedChange(gate));
        QTRY_COMPARE(gate->entered.load(), 1);
        QTRY_VERIFY(timer->isActive());
        QCOMPARE(pool.running(), 1);
        auto queued = changeTask();
        pool.submit("folder", queued, answerChange);
        *now = 5000;
        pool.poll();
        QTRY_VERIFY(!timer->isActive());
        QVERIFY(task->state().running);
        queued->cancel();
        QTRY_COMPARE(pool.running(), 1);
        QVERIFY(!queued->state().started);
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
        QCOMPARE(pool.running(), 0);
        QVERIFY(!task->state().running);
        QVERIFY(!timer->isActive());
    }
    void folderOrderAndQueuedCancellation() {
        ChangePool pool;
        auto gate = std::make_shared<ChangeGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto first = changeTask();
        pool.submit("a", first, blockedChange(gate));
        QTRY_COMPARE(gate->entered.load(), 1);
        auto cancelled = changeTask();
        std::atomic<int> sequence = 0;
        std::atomic<int> secondOrder = 0;
        std::atomic<int> thirdOrder = 0;
        pool.submit("a", cancelled, [&](auto) {
            ++sequence;
            return operationResult("failed");
        });
        auto second = changeTask();
        auto third = changeTask();
        pool.submit("a", second, [&](auto) {
            secondOrder = ++sequence;
            return operationResult("done");
        });
        pool.submit("a", third, [&](auto) {
            thirdOrder = ++sequence;
            return operationResult("done");
        });
        auto unrelated = changeTask();
        pool.submit("b", unrelated, answerChange);
        QTRY_VERIFY(!unrelated->state().running);
        cancelled->cancel();
        QCOMPARE(cancelled->state().result.value("status").toString(), "cancelled");
        QVERIFY(!cancelled->state().started);
        pool.poll();
        QCOMPARE(sequence.load(), 0);
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
        QCOMPARE(secondOrder.load(), 1);
        QCOMPARE(thirdOrder.load(), 2);
        QCOMPARE(pool.running(), 0);
        QCOMPARE(first->state().result.value("status").toString(), "done");
    }
    void activeAndPhysicalLimits() {
        auto now = std::make_shared<std::atomic<qint64>>(0);
        ChangePool pool([now] { return now->load(); }, {});
        auto gate = std::make_shared<ChangeGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        QList<std::shared_ptr<Task>> tasks;
        for (int i = 0; i < 5; ++i) {
            tasks.append(changeTask());
            pool.submit(QByteArray::number(i), tasks.last(), blockedChange(gate));
        }
        QTRY_COMPARE(gate->entered.load(), 4);
        QCOMPARE(pool.threads(), 4);
        *now = 5000;
        pool.poll();
        QTRY_COMPARE(gate->entered.load(), 5);
        auto later = changeTask();
        pool.submit("later", later, answerChange);
        QTRY_VERIFY(!later->state().running);
        for (int i = 5; i < 16; ++i) {
            tasks.append(changeTask());
            pool.submit(QByteArray::number(i), tasks.last(), blockedChange(gate));
            if ((i + 1) % 4 == 0) {
                QTRY_COMPARE(gate->entered.load(), i + 1);
                *now += 5000;
                pool.poll();
            }
        }
        QTRY_COMPARE(gate->entered.load(), 16);
        QCOMPARE(pool.threads(), 16);
        auto rejected = changeTask();
        pool.submit("limit", rejected, answerChange);
        QCOMPARE(rejected->state().result.value("code").toString(), "busy");
        QVERIFY(!rejected->state().started);
        for (const auto &task : tasks)
            QVERIFY(task->state().running);
        QCOMPARE(pool.running(), 16);
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
        QCOMPARE(pool.running(), 0);
        for (const auto &task : tasks)
            QCOMPARE(task->state().result.value("status").toString(), "done");
    }
    void progressAndRecovery() {
        auto now = std::make_shared<std::atomic<qint64>>(0);
        ChangePool pool([now] { return now->load(); }, {1, 2});
        auto gate = std::make_shared<ChangeGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        std::mutex mutex;
        ChangePool::Progress report;
        auto first = changeTask();
        pool.submit("a", first, [gate, &mutex, &report](const auto &progress) {
            {
                std::lock_guard lock(mutex);
                report = progress;
            }
            return gate->wait(progress);
        });
        QTRY_COMPARE(gate->entered.load(), 1);
        *now = 4000;
        {
            std::lock_guard lock(mutex);
            report();
        }
        auto second = changeTask();
        pool.submit("b", second, answerChange);
        *now = 5000;
        pool.poll();
        QVERIFY(!second->state().started);
        *now = 9000;
        pool.poll();
        QTRY_VERIFY(!second->state().running);
        {
            std::lock_guard lock(mutex);
            report();
        }
        QTRY_VERIFY(pool.findChild<QTimer *>()->isActive());
        gate->release();
        QTRY_COMPARE(pool.threads(), 0);
        report = {};
        QTRY_VERIFY(!pool.findChild<QTimer *>()->isActive());
    }
    void countBeforeEndAndSingleFinish() {
        ChangePool pool;
        auto task = changeTask();
        std::atomic<int> countAtEnd = -1;
        task->observe([&] {
            if (!task->state().running)
                countAtEnd = pool.running();
        });
        pool.submit("a", task, answerChange);
        QTRY_COMPARE(countAtEnd.load(), 0);
        QVERIFY(!task->finish(operationResult("failed")));
        QCOMPARE(pool.running(), 0);
        QTRY_COMPARE(pool.threads(), 0);
        task->observe({});
        auto ended = changeTask();
        ended->cancel();
        pool.submit("a", ended, answerChange);
        QCOMPARE(pool.running(), 0);
        QVERIFY(!ended->state().started);
    }
    void poolGoneDoesNotStopRunningChange() {
        auto gate = std::make_shared<ChangeGate>();
        const auto release = qScopeGuard([&] { gate->release(); });
        auto task = changeTask();
        auto pool = std::make_unique<ChangePool>();
        pool->submit("a", task, blockedChange(gate));
        QTRY_COMPARE(gate->entered.load(), 1);
        pool.reset();
        gate->release();
        QTRY_VERIFY(!task->state().running);
        QCOMPARE(task->state().result.value("status").toString(), "done");
    }
    void exitWithStuckChange() {
        QProcess child;
        child.start(QCoreApplication::applicationFilePath(), {"--stuck-child"});
        QVERIFY(child.waitForFinished(10000));
        QCOMPARE(child.exitStatus(), QProcess::NormalExit);
        QCOMPARE(child.exitCode(), 0);
        QVERIFY(child.readAllStandardOutput().contains("entered"));
    }
};

static int stuckChild() {
    ChangePool pool;
    auto gate = std::make_shared<ChangeGate>();
    pool.submit("a", changeTask(), blockedChange(gate));
    while (!gate->entered.load())
        std::this_thread::yield();
    puts("entered");
    return 0;
}
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().contains("--stuck-child"))
        return stuckChild();
    ChangePoolTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_changepool.moc"
