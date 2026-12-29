// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/mounttable.h"
#include "core/sys.h"
#include <QSignalSpy>
#include <QThread>
#include <QtTest>
#include <condition_variable>
#include <fcntl.h>
#include <mutex>
#include <thread>
#include <unistd.h>

using namespace Fio;

static QByteArray mountLine(qint64 id, const QByteArray &path, const QByteArray &type) {
    return QByteArray::number(id) + " 1 0:1 / " + path + " rw shared:1 - " + type + " src rw\n";
}

class ControlledSource : public MountTable::Source {
public:
    std::optional<QByteArray> read() override {
        std::lock_guard lock(m_mutex);
        ++reads;
        m_pending = false;
        return m_content;
    }
    bool waitForChange() override {
        std::unique_lock lock(m_mutex);
        m_condition.wait(lock, [this] { return m_pending || m_stopped; });
        return m_pending;
    }
    void interrupt() override {
        std::lock_guard lock(m_mutex);
        m_stopped = true;
        m_condition.notify_all();
    }
    void replace(std::optional<QByteArray> contents) {
        std::lock_guard lock(m_mutex);
        m_content = std::move(contents);
        m_pending = true;
        m_condition.notify_all();
    }
    std::atomic<int> reads = 0;

private:
    std::mutex m_mutex;
    std::condition_variable m_condition;
    std::optional<QByteArray> m_content = mountLine(1, "/", "ext4");
    bool m_pending = false;
    bool m_stopped = false;
};

class MountsTest : public QObject {
    Q_OBJECT
private slots:
    void parsing() {
        const auto table = MountTable::parse(
            mountLine(1, "/", "ext4") + mountLine(2, "/a\\040b\\011c\\012d\\134e\\377", "nfs4"));
        QCOMPARE(table.size(), 2);
        QCOMPARE(table[1].id, 2);
        QCOMPARE(table[1].path, QByteArray("/a b\tc\nd\\e\xff"));
        QCOMPARE(table[1].filesystem, "nfs4");
        QVERIFY(table[1].network);
        QVERIFY(!table[1].local);
        QVERIFY(table[0].local);
        QVERIFY(!table[0].network);
        const auto invalid = QByteArray("bad\n1 2 3 - x\n") + mountLine(0, "/", "ext4") +
                             mountLine(2, "relative", "ext4") + mountLine(3, "/a\\000", "ext4") +
                             mountLine(4, "/a\\777", "ext4") + mountLine(5, "/a\\08x", "ext4") +
                             mountLine(6, "/a\\0", "ext4");
        QVERIFY(MountTable::parse(invalid).isEmpty());
    }

    void prefixesAndStacking() {
        const auto table = MountTable::parse(
            mountLine(1, "/", "ext4") + mountLine(2, "/mnt/a", "nfs") +
            mountLine(3, "/mnt/ab", "tmpfs") + mountLine(4, "/mnt/a", "fuse.custom") +
            mountLine(5, "/mnt/a/deep", "cifs"));
        QCOMPARE(MountTable::covering(table, Location("/mnt/a"))->id, 4);
        QCOMPARE(MountTable::covering(table, Location("/mnt/a/child"))->id, 4);
        QCOMPARE(MountTable::covering(table, Location("/mnt/ab/child"))->id, 3);
        QCOMPARE(MountTable::covering(table, Location("/mnt/abc"))->id, 1);
        QCOMPARE(MountTable::covering(table, Location("/mnt/a/deep/file"))->id, 5);
        QCOMPARE(MountTable::covering(table, Location("/"))->id, 1);
        QVERIFY(!MountTable::covering(table, Location()));
        QVERIFY(!MountTable::covering({}, Location("/")));
        QVERIFY(
            !MountTable::covering(MountTable::parse(mountLine(1, "/a", "ext4")), Location("/b")));
    }

    void classifications() {
        for (const auto &type :
             QByteArray("ext2 ext3 ext4 btrfs xfs f2fs bcachefs zfs jfs "
                        "reiserfs vfat exfat ntfs3 fuseblk tmpfs overlay iso9660 udf")
                 .split(' ')) {
            QVERIFY(MountTable::isLocal(type));
            QVERIFY(!MountTable::isNetwork(type));
        }
        for (const auto &type : QByteArray("cifs smb smb3 nfs nfs4 sshfs sftp davfs davfs2 webdav "
                                           "fuse.sshfs fuse.rclone fuse.gvfsd-fuse ceph 9p afs")
                                    .split(' ')) {
            QVERIFY(MountTable::isNetwork(type));
            QVERIFY(!MountTable::isLocal(type));
        }
        for (const auto &type :
             {QByteArray("fuse.custom"), QByteArray("virtiofs"), QByteArray("EXT4")}) {
            QVERIFY(!MountTable::isNetwork(type));
            QVERIFY(!MountTable::isLocal(type));
        }
    }

    void reader() {
        auto source = std::make_shared<ControlledSource>();
        MountTable table(nullptr, source);
        QSignalSpy changes(&table, &MountTable::changed);
        QTRY_COMPARE(changes.count(), 1);
        auto oldSnapshot = table.snapshot();
        QCOMPARE(oldSnapshot->size(), 1);
        QCOMPARE(oldSnapshot->first().filesystem, "ext4");
        source->replace(mountLine(2, "/", "nfs"));
        QTRY_COMPARE(changes.count(), 2);
        QCOMPARE(table.snapshot()->first().filesystem, "nfs");
        QCOMPARE(oldSnapshot->first().filesystem, "ext4");
        source->replace(std::nullopt);
        QTRY_COMPARE(source->reads.load(), 3);
        QCOMPARE(changes.count(), 2);
        QCOMPARE(table.snapshot()->first().filesystem, "nfs");
        source->replace(mountLine(3, "/", "xfs"));
        QTRY_COMPARE(changes.count(), 3);
        QCOMPARE(table.snapshot()->first().filesystem, "xfs");
    }

    void procAndUiThread() {
        Sys::resetUiThreadCalls();
        MountTable table;
        QSignalSpy changes(&table, &MountTable::changed);
        QTRY_COMPARE(changes.count(), 1);
        QVERIFY(table.loaded());
        QVERIFY(!table.snapshot()->isEmpty());
        QVERIFY(MountTable::covering(*table.snapshot(), Location("/")));
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }

    void initialFailureAndRetry() {
        auto source = std::make_shared<ControlledSource>();
        source->replace(std::nullopt);
        MountTable table(nullptr, source);
        QTRY_COMPARE(source->reads.load(), 1);
        QVERIFY(!table.loaded());
        QVERIFY(table.snapshot()->isEmpty());
        QVERIFY(!table.waitUntilLoaded());
        QCOMPARE(source->reads.load(), 2);
        source->replace(mountLine(1, "/", "ext4"));
        QVERIFY(table.waitUntilLoaded());
        QVERIFY(table.loaded());
        QCOMPARE(table.snapshot()->first().filesystem, "ext4");
        QVERIFY(table.waitUntilLoaded());
        QCOMPARE(source->reads.load(), 3);
    }

    void syscallAccounting() {
        Sys::resetUiThreadCalls();
        const int fd = Sys::open("/dev/null", O_RDONLY | O_CLOEXEC);
        QVERIFY(fd >= 0);
        char byte;
        QCOMPARE(Sys::read(fd, &byte, 1), 0);
        QCOMPARE(Sys::seek(fd, 0, SEEK_SET), 0);
        pollfd descriptor{fd, POLLIN, 0};
        QCOMPARE(Sys::poll(&descriptor, 1, 0), 1);
        QCOMPARE(Sys::close(fd), 0);
        QCOMPARE(Sys::uiThreadCalls(), 5);
        Sys::resetUiThreadCalls();
        std::thread worker([] {
            const int file = Sys::open("/dev/null", O_RDONLY | O_CLOEXEC);
            Sys::close(file);
        });
        worker.join();
        QCOMPARE(Sys::uiThreadCalls(), 0);
    }

    void ownerGone() {
        auto source = std::make_shared<ControlledSource>();
        {
            MountTable table(nullptr, source);
            QSignalSpy changes(&table, &MountTable::changed);
            QTRY_COMPARE(changes.count(), 1);
        }
        // Its interrupt releases the reader even when no further changes arrive.
        QVERIFY(!source->waitForChange());
    }

    void procReaderEndsWithoutTimedWait() {
        auto source = MountTable::procSource();
        std::weak_ptr<MountTable::Source> lifetime = source;
        {
            MountTable table(nullptr, std::move(source));
            QSignalSpy changes(&table, &MountTable::changed);
            QTRY_COMPARE(changes.count(), 1);
            QTRY_COMPARE(Sys::lastPollTimeout(), -1);
        }
        QTRY_VERIFY(lifetime.expired());
    }
};

QTEST_GUILESS_MAIN(MountsTest)
#include "test_mounts.moc"
