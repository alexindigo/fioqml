// SPDX-License-Identifier: LGPL-3.0-or-later
#include "reading.h"
#include "core/operationresult.h"
#include "core/place.h"
#include "core/revision.h"
#include "core/sys.h"
#include "directory/directoryservices.h"
#include "directory/watchsupport.h"
#include <QJSValue>
#include <QStringDecoder>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <fcntl.h>

namespace Fio {
namespace {

std::optional<quint64> readNumber(const QVariant &value, quint64 maximum) {
    if (value.metaType() == QMetaType::fromType<QJSValue>())
        return readNumber(value.value<QJSValue>().toVariant(), maximum);
    switch (value.typeId()) {
    case QMetaType::Int:
    case QMetaType::LongLong:
        if (value.toLongLong() < 0 || quint64(value.toLongLong()) > maximum)
            return {};
        return quint64(value.toLongLong());
    case QMetaType::UInt:
    case QMetaType::ULongLong:
        return value.toULongLong() <= maximum ? std::optional(value.toULongLong()) : std::nullopt;
    case QMetaType::Double:
    case QMetaType::Float:
        break;
    default:
        return {};
    }
    const double number = value.toDouble();
    if (!std::isfinite(number) || number < 0 || number > double(maximum) ||
        std::floor(number) != number)
        return {};
    return quint64(number);
}

// Only a valid, unfinished UTF-8 character may be dropped at a cut boundary.
qsizetype incompleteTail(QByteArrayView bytes) {
    if (bytes.isEmpty())
        return 0;
    auto start = bytes.size() - 1;
    while (start > 0 && (uchar(bytes[start]) & 0xc0) == 0x80 && bytes.size() - start < 4)
        --start;
    const auto lead = uchar(bytes[start]);
    const int length = lead >= 0xc2 && lead <= 0xdf   ? 2
                       : lead >= 0xe0 && lead <= 0xef ? 3
                       : lead >= 0xf0 && lead <= 0xf4 ? 4
                                                      : 0;
    const auto count = bytes.size() - start;
    if (!length || count >= length)
        return 0;
    for (auto i = start + 1; i < bytes.size(); ++i) {
        const auto byte = uchar(bytes[i]);
        if ((byte & 0xc0) != 0x80)
            return 0;
        if (i == start + 1 && ((lead == 0xe0 && byte < 0xa0) || (lead == 0xed && byte >= 0xa0) ||
                               (lead == 0xf0 && byte < 0x90) || (lead == 0xf4 && byte >= 0x90)))
            return 0;
    }
    return count;
}

template <typename Work> auto observed(const ReadPool::Progress &progress, Work work) {
    const auto result = work();
    const int error = errno;
    if (progress)
        progress();
    errno = error;
    return result;
}

QVariantMap readFailure(const ReadRequest &request, const QByteArray &code) {
    return operationResult("failed", code, request.path);
}

std::optional<struct statx> openedFacts(int fd, const ReadPool::Progress &progress) {
    return observed(progress, [&] {
        return freshFacts(fd, "", AT_EMPTY_PATH,
                          STATX_TYPE | STATX_INO | STATX_SIZE | STATX_MTIME | STATX_CTIME);
    });
}

struct Piece {
    QByteArray data;
    bool more = false;
    int error = 0;
    bool cancelled = false;
};

ssize_t readData(int fd, void *buffer, size_t size, const ReadPool::Progress &progress) {
    const auto count = Sys::read(fd, buffer, size);
    const int error = errno;
    if (count > 0 && progress)
        progress();
    errno = error;
    return count;
}

constexpr qsizetype firstUnknownPiece = 64 * 1024;

Piece readPiece(int fd, const ReadRequest &request, quint64 size, const std::shared_ptr<Task> &task,
                const ReadPool::Progress &progress) {
    Piece result;
    const auto remaining = request.offset < size ? size - request.offset : 0;
    // Files in /proc say size 0 whatever they hold: their buffer grows as they are read.
    const auto capacity =
        size ? qsizetype(std::min(quint64(request.maximum), remaining)) : request.maximum;
    result.data =
        QByteArray(size ? capacity : std::min(capacity, firstUnknownPiece), Qt::Uninitialized);
    qsizetype done = 0;
    while (done < capacity) {
        if (task->cancelled()) {
            result.cancelled = true;
            return result;
        }
        if (done == result.data.size())
            result.data.resizeForOverwrite(std::min(capacity, done * 2));
        const auto count =
            readData(fd, result.data.data() + done,
                     size_t(std::min<qsizetype>(result.data.size() - done, 1024 * 1024)), progress);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0) {
            result.error = errno;
            return result;
        }
        if (!count)
            break;
        done += count;
    }
    result.data.truncate(done);
    if (task->cancelled()) {
        result.cancelled = true;
        return result;
    }
    char extra;
    ssize_t count;
    do {
        count = readData(fd, &extra, 1, progress);
    } while (count < 0 && errno == EINTR && !task->cancelled());
    result.cancelled = task->cancelled();
    result.error = count < 0 ? errno : 0;
    result.more = count > 0;
    return result;
}

// False with an error. An offset no file can have is only the end of one that says size 0.
bool seekPiece(int fd, const ReadRequest &request, quint64 size, bool &pastEnd) {
    const auto offset = size ? std::min(request.offset, size) : request.offset;
    if (Sys::seek(fd, off_t(offset), SEEK_SET) >= 0)
        return true;
    pastEnd = !size && offset && errno == EINVAL;
    return pastEnd;
}

QVariantMap contentResult(const ReadRequest &request, const Piece &piece,
                          const Revision &revision) {
    QVariantMap fields{{"revision", QVariant::fromValue(revision)}};
    if (request.text) {
        const auto text = decodeText(piece.data, piece.more);
        if (!text)
            return readFailure(request, "not-text");
        fields.insert("text", *text);
        fields.insert("truncated", piece.more);
    } else {
        fields.insert("data", piece.data);
        fields.insert("atEnd", !piece.more);
    }
    return operationResult("done", {}, {}, std::move(fields));
}

} // namespace

ReadRequest readRequest(const QVariant &item, const QVariant &offset, const QVariant &maximum,
                        bool text) {
    ReadRequest result;
    result.path = itemLocation(item);
    result.text = text;
    const auto start = readNumber(offset, quint64(1) << 53);
    const auto limit = readNumber(maximum, 64 * 1024 * 1024);
    result.valid = result.path.valid() && start && limit && *limit > 0;
    if (result.valid) {
        result.offset = *start;
        result.maximum = qsizetype(*limit);
    }
    return result;
}

std::optional<QString> decodeText(QByteArrayView bytes, bool truncated) {
    if (bytes.contains('\0'))
        return {};
    const auto tail = truncated ? incompleteTail(bytes) : 0;
    QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::ConvertInitialBom |
                                                     QStringDecoder::Flag::Stateless);
    QString result = decoder(bytes.first(bytes.size() - tail));
    return decoder.hasError() ? std::nullopt : std::optional(std::move(result));
}

QVariantMap readFile(const ReadRequest &request, const std::shared_ptr<Task> &task,
                     const ReadPool::Progress &progress) {
    if (!request.valid)
        return readFailure(request, "invalid");
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (task->cancelled())
            return operationResult("cancelled");
        // Opening a device can already act on it, so look at the item before opening it.
        const Descriptor item(observed(
            progress, [&] { return Sys::open(request.path.bytes(), O_PATH | O_CLOEXEC); }));
        if (item.get() < 0)
            return readFailure(request, fileErrorCode(errno));
        const auto before = openedFacts(item.get(), progress);
        if (!before)
            return readFailure(request, fileErrorCode(errno));
        if ((before->stx_mode & S_IFMT) != S_IFREG)
            return readFailure(request, "not-a-file");
        const Descriptor file(observed(progress, [&] {
            return Sys::open("/proc/self/fd/" + QByteArray::number(item.get()),
                             O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        }));
        if (file.get() < 0)
            return readFailure(request, fileErrorCode(errno));
        const auto revision = Revision::fromStat(*before);
        bool pastEnd = false;
        if (!observed(progress,
                      [&] { return seekPiece(file.get(), request, before->stx_size, pastEnd); }))
            return readFailure(request, fileErrorCode(errno));
        const auto piece =
            pastEnd ? Piece{} : readPiece(file.get(), request, before->stx_size, task, progress);
        if (piece.cancelled)
            return operationResult("cancelled");
        if (piece.error)
            return readFailure(request, fileErrorCode(piece.error));
        const auto after = openedFacts(file.get(), progress);
        if (!after)
            return readFailure(request, fileErrorCode(errno));
        if (revision == Revision::fromStat(*after))
            return contentResult(request, piece, *revision);
    }
    return readFailure(request, "changed");
}

Contents::Contents(DirectoryServices *services, std::shared_ptr<Task> task, ReadRequest request)
    : QObject(services), m_services(services), m_task(std::move(task)),
      m_request(std::move(request)) {
    m_services->whenMountsReady(this, [this](auto) { submit(); });
}

void Contents::submit() {
    if (m_task->cancelled()) {
        deleteLater();
        return;
    }
    if (!m_request.valid) {
        m_task->finish(readFailure(m_request, "invalid"));
        deleteLater();
        return;
    }
    m_task->progress(0, 1);
    const auto route = readRoute(*m_services->mounts->snapshot(), m_request.path);
    m_services->reads->submit(
        route.key, route.local, this,
        [task = m_task, request = m_request](const auto &progress) {
            if (!task->begin())
                return ReadPool::Result{};
            return ReadPool::Result{readFile(request, task, progress), {}};
        },
        [this](auto result) { receive(std::move(result)); });
}

void Contents::receive(ReadPool::Result result) {
    m_task->progress(1, 1);
    m_task->finish(result.error.isEmpty() ? result.value.toMap()
                                          : readFailure(m_request, result.error));
    deleteLater();
}

} // namespace Fio
