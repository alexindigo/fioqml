// SPDX-License-Identifier: LGPL-3.0-or-later
#include "remove.h"
#include "trashfolders.h"
#include "core/kio_stat.h"
#include "core/operationresult.h"
#include "core/reconcile.h"
#include "core/sys.h"
#include <QSet>
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <vector>

namespace Fio {
namespace {

struct RemoveName {
    int folder;
    QByteArray name;
};
struct CheckedRemove {
    Place place;
    Descriptor item;
    std::optional<EntryFacts> own;
    QByteArray code;
    RemovePresence presence = RemovePresence::Present;
};
struct RemoveContext {
    const QList<Entry> &entries;
    const std::shared_ptr<Task> &task;
    const ChangePool::Progress &progress;
    QList<EntryFacts> &expected;
    QSet<qsizetype> &changed;
    const RemoveLinkIndex &links;
    qsizetype index = 0;
    qint64 done = 0;
    qint64 total = -1;
    bool refuseMounts = false;
};
struct RemoveOutcome {
    RemovePresence presence = RemovePresence::Present;
    QByteArray code;
    bool removed = false;
};
struct RemoveFrame {
    EntryFacts own;
    EntryFacts parent;
    QByteArray name;
    QList<QByteArray> names;
    QSet<QByteArray> failed;
    qsizetype next = 0;
    int newPasses = 0;
    bool listed = false;
    bool passRemoved = false;
    bool finished = false;
    bool blocked = false;
};

QByteArray removeError(int error) {
    return error == ESTALE                      ? QByteArray("changed")
           : error == ENOSYS || error == EINVAL ? QByteArray("unsupported")
                                                : fileErrorCode(error);
}

Location removeFrameLocation(const RemoveEntryState &state, const std::vector<RemoveFrame> &stack,
                             const QByteArray &child = {}) {
    QList<QByteArray> names;
    for (size_t i = 1; i < stack.size(); ++i)
        names.append(stack[i].name);
    return removeLocation(state.path, names, child);
}

// The walk reports each name once. Only a listed failure gets its path built and kept.
template <typename Path>
void countRemoveFailure(RemoveEntryState &state, const QByteArray &code, Path path) {
    if (code.isEmpty())
        return;
    if (state.code.isEmpty())
        state.code = code;
    ++state.failed;
    if (state.failures.size() < 100)
        state.failures.append(QVariantMap{{"location", QVariant::fromValue(path())},
                                          {"code", QString::fromLatin1(code)}});
}

void removeFailure(RemoveEntryState &state, const Location &path, const QByteArray &code) {
    countRemoveFailure(state, code, [&] { return path; });
}

void removeWalkFailure(RemoveEntryState &state, const std::vector<RemoveFrame> &stack,
                       const QByteArray &child, const QByteArray &code) {
    countRemoveFailure(state, code, [&] { return removeFrameLocation(state, stack, child); });
}

std::optional<EntryFacts> removeIdentity(const RemoveName &name) {
    constexpr unsigned mask = STATX_TYPE | STATX_INO | STATX_CTIME;
    if (!freshFacts(name.folder, "", AT_EMPTY_PATH, mask))
        return {};
    const auto facts = freshFacts(name.folder, name.name, AT_SYMLINK_NOFOLLOW, mask);
    return facts ? std::optional(Kio::entryFacts(*facts)) : std::nullopt;
}

// The mounts are read anew each time, like trash does: a snapshot could miss the newest.
QByteArray refusedMount(const Place &place, const ChangePool::Progress &progress) {
    const auto parent = descriptorLocation(place.folder.get());
    const auto mounts = trashMounts(progress);
    if (!parent.valid() || !mounts)
        return "unavailable";
    return hasMountInside(*mounts, appendName(parent, place.name)) ? "mounted" : QByteArray();
}

CheckedRemove checkRemoveEntry(const Entry &entry, const EntryFacts &expected,
                               const RemoveContext &context) {
    CheckedRemove result;
    result.place = Place::open(entry.location());
    if (!result.place.valid()) {
        result.code = fileErrorCode(result.place.error);
        if (result.place.error == ENOENT)
            result.presence = RemovePresence::Missing;
        return result;
    }
    result.item = Descriptor(
        Sys::openAt(result.place.folder.get(), result.place.name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (result.item.get() < 0) {
        result.code = fileErrorCode(errno);
        if (errno == ENOENT)
            result.presence = RemovePresence::Missing;
        return result;
    }
    result.own = identity(result.place);
    if (!result.own) {
        result.code = fileErrorCode(errno);
        if (errno == ENOENT)
            result.presence = RemovePresence::Missing;
        return result;
    }
    if (!sameFile(*result.own, expected))
        result.presence = RemovePresence::Foreign;
    const auto pinned = openedIdentity(result.item.get());
    if (!pinned) {
        result.code = fileErrorCode(errno);
        return result;
    }
    if (!unchanged(*result.own, expected) || !unchanged(*pinned, expected)) {
        result.code = "changed";
        return result;
    }
    const auto parentMount = descriptorMount(result.place.folder.get());
    if (!parentMount) {
        result.code = fileErrorCode(errno);
        return result;
    }
    const auto itemMount = descriptorMount(result.item.get());
    if (!itemMount)
        result.code = fileErrorCode(errno);
    else if (*parentMount != *itemMount)
        result.code = "mounted";
    else if (context.refuseMounts && result.own->type == S_IFDIR)
        result.code = refusedMount(result.place, context.progress);
    return result;
}

// A change inside a listed folder tells its list nothing. The models look at a refused
// entry again, so that the next try has the current facts.
void recordRefusal(ChangeResult &change, const Place &place, const QByteArray &code) {
    if (place.valid() && (code == "changed" || code == "missing"))
        recordChange(&change.touched, place.folder.get(), place.name);
}

bool preflightRemove(const QList<Entry> &entries, QList<RemoveEntryState> &states,
                     ChangeResult &change, const RemoveContext &context) {
    bool ready = true;
    // One pinned item at a time is also safe with a low RLIMIT_NOFILE.
    for (qsizetype i = 0; i < entries.size(); ++i) {
        if (context.task->cancelled())
            return false;
        const auto checked = checkRemoveEntry(entries[i], *entries[i].data()->own, context);
        states[i].presence = checked.presence;
        removeFailure(states[i], entries[i].location(), checked.code);
        recordRefusal(change, checked.place, checked.code);
        ready &= checked.code.isEmpty();
        if (context.progress)
            context.progress();
    }
    return ready;
}

Descriptor stepRemoveFolder(int folder, const QByteArray &name, const EntryFacts &expected) {
    Descriptor next(Sys::openFolderInside(folder, name));
    if (next.get() < 0)
        return Descriptor();
    const auto own = openedIdentity(next.get());
    if (!own || !sameFile(*own, expected)) {
        const int error = own ? ESTALE : errno;
        next = Descriptor();
        errno = error;
        return Descriptor();
    }
    return next;
}

std::optional<QList<QByteArray>> readRemoveNames(int folder) {
    Descriptor readable(Sys::openAt(folder, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (readable.get() < 0)
        return {};
    DIR *stream = Sys::openDirectory(readable.get());
    if (!stream)
        return {};
    readable.release();
    QList<QByteArray> names;
    int error = 0;
    for (;;) {
        errno = 0;
        const auto item = Sys::readDirectory(stream);
        if (!item) {
            error = errno;
            break;
        }
        const QByteArray name(item->d_name);
        if (name != "." && name != "..")
            names.append(name);
    }
    if (Sys::closeDirectory(stream) < 0 && !error)
        error = errno;
    if (error) {
        errno = error;
        return {};
    }
    return names;
}

bool canObserveRemoval(int folder, int error) {
    if (namespaceObservationTrusted({}, error))
        return true;
    struct statfs facts{};
    const auto magic = Sys::filesystem(folder, &facts) == 0
                           ? std::optional<quint64>(quint32(facts.f_type))
                           : std::nullopt;
    return namespaceObservationTrusted(magic, error);
}

RemoveOutcome observeRemoval(const RemoveName &name, const EntryFacts &own, int error) {
    if (!canObserveRemoval(name.folder, error))
        return {RemovePresence::Unknown, "unknown"};
    const auto current = removeIdentity(name);
    if (!current) {
        if (errno == ENOENT)
            return {RemovePresence::Gone, {}, true};
        return {RemovePresence::Unknown, "unknown"};
    }
    if (!sameFile(*current, own))
        return {RemovePresence::Foreign, {}, true};
    return {RemovePresence::Present, fileErrorCode(error)};
}

std::optional<struct statx> removeLinkFacts(int fd);
bool hasLaterLink(const RemoveContext &context, const EntryFacts &own);
void updateRemovedLinks(RemoveContext &context, const EntryFacts &own,
                        const std::optional<struct statx> &before,
                        const std::optional<struct statx> &after);

// The next confirmed entry of the same file, held by its own name while this one goes.
Descriptor openLaterLink(const RemoveContext &context, const EntryFacts &own) {
    const auto found = context.links.constFind({own.device, own.inode});
    const auto next = *std::upper_bound(found->cbegin(), found->cend(), context.index);
    auto later = checkRemoveEntry(context.entries[next], context.expected[next], context);
    return later.code.isEmpty() ? std::move(later.item) : Descriptor();
}

// A file is not held by the name that goes: NFS would keep it as ".nfs..." instead.
RemoveOutcome removeName(const RemoveName &name, const EntryFacts &own, Descriptor &pinned,
                         bool confirmed, RemoveContext &context) {
    const bool folder = own.type == S_IFDIR;
    const bool links = !folder && hasLaterLink(context, own);
    const auto later = links ? openLaterLink(context, own) : Descriptor();
    const auto before = later.get() >= 0 ? removeLinkFacts(later.get()) : std::nullopt;
    const auto current = removeIdentity(name);
    if (!current)
        return {errno == ENOENT ? RemovePresence::Missing : RemovePresence::Present,
                errno == ENOENT && !confirmed ? QByteArray() : fileErrorCode(errno)};
    if (!(confirmed ? unchanged(*current, own) : sameFile(*current, own)))
        return {sameFile(*current, own) ? RemovePresence::Present : RemovePresence::Foreign,
                "changed"};
    if (context.task->cancelled())
        return {};
    if (!folder)
        pinned = Descriptor();
    const int result = Sys::unlinkAt(name.folder, name.name, folder ? AT_REMOVEDIR : 0);
    const int error = result < 0 ? errno : 0;
    auto outcome =
        error ? observeRemoval(name, own, error) : RemoveOutcome{RemovePresence::Gone, {}, true};
    if (outcome.removed) {
        if (links)
            updateRemovedLinks(context, own, before,
                               before ? removeLinkFacts(later.get()) : std::nullopt);
        ++context.done;
        context.task->progress(context.done, context.total);
    }
    if (context.progress)
        context.progress();
    return outcome;
}

void applyRemoval(RemoveEntryState &state, const Location &path, const RemoveOutcome &outcome,
                  bool root = false) {
    state.removed += outcome.removed;
    removeFailure(state, path, outcome.code);
    if (root)
        state.presence = outcome.removed ? RemovePresence::Gone : outcome.presence;
}

bool loadRemoveFrame(std::vector<RemoveFrame> &stack, int folder, RemoveEntryState &state,
                     const RemoveContext &context) {
    auto &frame = stack.back();
    if (context.task->cancelled())
        return false;
    const auto names = readRemoveNames(folder);
    const int error = names ? 0 : errno;
    if (context.progress)
        context.progress();
    if (!names) {
        removeWalkFailure(state, stack, {}, fileErrorCode(error));
        frame.finished = true;
        frame.blocked = true;
        return true;
    }
    QList<QByteArray> eligible;
    for (const auto &name : *names)
        if (!frame.failed.contains(name))
            eligible.append(name);
    if (frame.listed && !eligible.isEmpty() && ++frame.newPasses > 4) {
        removeWalkFailure(state, stack, {}, "not-empty");
        frame.finished = true;
        frame.blocked = true;
        return true;
    }
    frame.names = eligible;
    frame.next = 0;
    frame.passRemoved = false;
    frame.listed = true;
    frame.finished = eligible.isEmpty();
    return true;
}

void walkRemoveFolder(const CheckedRemove &checked, RemoveEntryState &state,
                      RemoveContext &context) {
    const auto parent = openedIdentity(checked.place.folder.get());
    if (!parent) {
        removeFailure(state, state.path, fileErrorCode(errno));
        return;
    }
    auto current = stepRemoveFolder(checked.place.folder.get(), checked.place.name, *checked.own);
    if (current.get() < 0) {
        const int error = errno;
        if (error == ESTALE || error == ENOENT || error == ENOTDIR || error == ELOOP)
            state.presence = RemovePresence::Foreign;
        removeFailure(state, state.path, removeError(error));
        return;
    }
    std::vector<RemoveFrame> stack;
    stack.push_back({*checked.own, *parent, checked.place.name, {}, {}});
    while (!stack.empty() && !context.task->cancelled()) {
        auto &frame = stack.back();
        if (!frame.listed) {
            if (!loadRemoveFrame(stack, current.get(), state, context))
                return;
        }
        if (!frame.finished && frame.next < frame.names.size()) {
            const auto name = frame.names[frame.next++];
            const RemoveName child{current.get(), name};
            const auto facts = removeIdentity(child);
            if (!facts) {
                if (errno != ENOENT) {
                    removeWalkFailure(state, stack, name, fileErrorCode(errno));
                    frame.failed.insert(name);
                }
                continue;
            }
            if (facts->type == S_IFDIR) {
                auto next = stepRemoveFolder(current.get(), name, *facts);
                if (next.get() < 0) {
                    if (errno != ENOENT) {
                        removeWalkFailure(state, stack, name, removeError(errno));
                        frame.failed.insert(name);
                    }
                    continue;
                }
                const auto own = frame.own;
                current = std::move(next);
                stack.push_back({*facts, own, name, {}, {}});
                continue;
            }
            Descriptor pinned(Sys::openAt(current.get(), name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
            const auto own = pinned.get() >= 0 ? openedIdentity(pinned.get()) : std::nullopt;
            if (!own || !sameFile(*own, *facts)) {
                if (own || errno != ENOENT) {
                    removeWalkFailure(state, stack, name,
                                      own ? QByteArray("changed") : fileErrorCode(errno));
                    frame.failed.insert(name);
                }
                continue;
            }
            const auto outcome = removeName(child, *own, pinned, false, context);
            state.removed += outcome.removed;
            removeWalkFailure(state, stack, name, outcome.code);
            frame.passRemoved |= outcome.removed;
            if (!outcome.removed && !context.task->cancelled())
                frame.failed.insert(name);
            continue;
        }
        if (!frame.finished && frame.passRemoved) {
            if (!loadRemoveFrame(stack, current.get(), state, context))
                return;
            continue;
        }
        // Even the root returns through "..", rather than reopening a full path.
        auto above = stepRemoveFolder(current.get(), "..", frame.parent);
        if (above.get() < 0) {
            if (!frame.blocked)
                removeWalkFailure(state, stack, {}, removeError(errno));
            return;
        }
        const RemoveName name{above.get(), frame.name};
        auto outcome =
            frame.blocked ? RemoveOutcome{} : removeName(name, frame.own, current, false, context);
        // Inside a folder a name that has gone is fine; the confirmed one was moved away.
        if (stack.size() == 1 && outcome.presence == RemovePresence::Missing)
            outcome.code = "missing";
        state.removed += outcome.removed;
        removeWalkFailure(state, stack, {}, outcome.code);
        if (stack.size() == 1)
            state.presence = outcome.removed ? RemovePresence::Gone : outcome.presence;
        const auto base = frame.name;
        stack.pop_back();
        current = std::move(above);
        if (!stack.empty()) {
            stack.back().passRemoved |= outcome.removed;
            if (!outcome.removed)
                stack.back().failed.insert(base);
        }
    }
}

std::optional<struct statx> removeLinkFacts(int fd) {
    return freshFacts(fd, "", AT_EMPTY_PATH,
                      STATX_TYPE | STATX_INO | STATX_CTIME | STATX_SIZE | STATX_MTIME | STATX_MODE |
                          STATX_UID | STATX_GID | STATX_NLINK);
}

bool hasLaterLink(const RemoveContext &context, const EntryFacts &own) {
    const auto found = context.links.constFind({own.device, own.inode});
    return found != context.links.cend() && !found->isEmpty() && found->last() > context.index;
}

void updateRemovedLinks(RemoveContext &context, const EntryFacts &own,
                        const std::optional<struct statx> &before,
                        const std::optional<struct statx> &after) {
    const auto found = context.links.constFind({own.device, own.inode});
    if (found == context.links.cend())
        return;
    for (auto later = std::upper_bound(found->cbegin(), found->cend(), context.index);
         later != found->cend(); ++later) {
        const auto i = *later;
        if (sameFile(context.expected[i], own)) {
            const bool ours =
                before && after && onlyRemovedLink(*before, *after, context.expected[i]);
            if (ours)
                context.expected[i].changed = Kio::entryFacts(*after).changed;
            else
                context.changed.insert(i);
        }
    }
}

void removeEntry(const Entry &entry, QList<EntryFacts> &expected, QSet<qsizetype> &changed,
                 qsizetype index, RemoveEntryState &state, ChangeResult &change,
                 RemoveContext &context) {
    if (changed.contains(index)) {
        removeFailure(state, state.path, "changed");
        recordRefusal(change, Place::open(state.path), "changed");
        return;
    }
    auto checked = checkRemoveEntry(entry, expected[index], context);
    state.presence = checked.presence;
    if (!checked.code.isEmpty()) {
        removeFailure(state, state.path, checked.code);
        recordRefusal(change, checked.place, checked.code);
        return;
    }
    if (!recordChange(&change.touched, checked.place.folder.get(), checked.place.name)) {
        removeFailure(state, state.path, fileErrorCode(errno));
        return;
    }
    if (checked.own->type == S_IFDIR) {
        recordWholeFolderChange(change.touched, checked.own);
        walkRemoveFolder(checked, state, context);
        return;
    }
    const RemoveName name{checked.place.folder.get(), checked.place.name};
    const auto outcome = removeName(name, expected[index], checked.item, true, context);
    applyRemoval(state, state.path, outcome, true);
}

QVariantMap finishRemoveBatch(const QList<RemoveEntryState> &states, bool cancelled) {
    QVariantList items;
    for (const auto &state : states)
        items.append(finishRemoveEntry(state));
    auto result = batchResult(items, cancelled);
    for (const auto &value : items) {
        const auto failures = value.toMap().value("failures").toList();
        if (!failures.isEmpty()) {
            result["location"] = failures.first().toMap().value("location");
            break;
        }
    }
    return result;
}

} // namespace

std::optional<RemoveOptions> removeOptions(const QVariantMap &options) {
    RemoveOptions result;
    if (options.contains("refuseMounts")) {
        const auto refuse = unbox(options.value("refuseMounts"));
        if (refuse.typeId() != QMetaType::Bool)
            return {};
        result.refuseMounts = refuse.toBool();
    }
    return result;
}

QVariantMap finishRemoveEntry(const RemoveEntryState &state) {
    const bool absent = state.presence == RemovePresence::Gone ||
                        state.presence == RemovePresence::Foreign ||
                        state.presence == RemovePresence::Missing;
    const QString status = state.presence == RemovePresence::Unknown ? "unknown"
                           : state.presence == RemovePresence::Gone  ? "done"
                           : state.removed                           ? "partial"
                                                                     : "untouched";
    auto result = changedItemResult(state.path, status, {},
                                    absent ? QList<Location>{} : QList<Location>{state.path});
    const bool done = status == "done";
    result["code"] = done ? QString() : QString::fromLatin1(state.code);
    result["removed"] = state.removed;
    result["failed"] = done ? qint64(0) : state.failed;
    result["failures"] = done ? QVariantList() : state.failures;
    return result;
}

RemoveLinkIndex indexRemoveLinks(const QList<EntryFacts> &expected) {
    RemoveLinkIndex result;
    for (qsizetype i = 0; i < expected.size(); ++i)
        result[{expected[i].device, expected[i].inode}].append(i);
    return result;
}

Location removeLocation(const Location &root, const QList<QByteArray> &names,
                        const QByteArray &child) {
    QByteArray bytes = root.bytes();
    for (const auto &name : names) {
        if (!bytes.endsWith('/'))
            bytes += '/';
        bytes += name;
    }
    if (!child.isEmpty()) {
        if (!bytes.endsWith('/'))
            bytes += '/';
        bytes += child;
    }
    return Location::fromBytes(std::move(bytes));
}

bool onlyRemovedLink(const struct statx &before, const struct statx &after,
                     const EntryFacts &expected) {
    return unchanged(Kio::entryFacts(before), expected) &&
           sameFile(Kio::entryFacts(after), expected) && before.stx_size == after.stx_size &&
           before.stx_mtime.tv_sec == after.stx_mtime.tv_sec &&
           before.stx_mtime.tv_nsec == after.stx_mtime.tv_nsec &&
           before.stx_mode == after.stx_mode && before.stx_uid == after.stx_uid &&
           before.stx_gid == after.stx_gid && before.stx_nlink > 0 &&
           before.stx_nlink - 1 == after.stx_nlink;
}

ChangeResult removeEntries(const QList<Entry> &entries, const std::shared_ptr<Task> &task,
                           const ChangePool::Progress &progress,
                           const std::optional<RemoveOptions> &options) {
    ChangeResult change;
    if (!options || !validEntryBatch(entries)) {
        change.result = unstartedItemsResult(batchLocations(entries), "failed", "invalid");
        return change;
    }
    QList<RemoveEntryState> states;
    QList<EntryFacts> expected;
    bool folder = false;
    for (const auto &entry : entries) {
        states.append({entry.location(), RemovePresence::Present, 0, 0, {}, {}});
        expected.append(*entry.data()->own);
        folder |= entry.data()->own->type == S_IFDIR;
    }
    QSet<qsizetype> changed;
    const auto links = indexRemoveLinks(expected);
    RemoveContext context{
        entries, task, progress, expected, changed, links, 0, 0, folder ? -1 : entries.size()};
    context.refuseMounts = options->refuseMounts;
    task->progress(0, context.total);
    if (preflightRemove(entries, states, change, context)) {
        for (qsizetype i = 0; i < entries.size() && !task->cancelled(); ++i) {
            context.index = i;
            removeEntry(entries[i], expected, changed, i, states[i], change, context);
        }
    }
    change.result = finishRemoveBatch(states, task->cancelled());
    return change;
}

} // namespace Fio
