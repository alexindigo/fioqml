# fioqml

A Linux QML module for live directory listings, path watching, file facts, reads and file operations.
No UI, KDE, Widgets or Quickshell dependency.
Requires C++20 and Qt 6.8 Core and Qml; tested with Qt 6.8.2 on Debian 13.
The example and consumer tests also need Quick and Quick Controls 2.
Tests need Qt Test, libfuse3, FUSE mount access, `unshare` with user namespaces, binutils and Ninja.
Mount tests also need dosfstools, btrfs-progs, nfs-utils, gio, gvfs, D-Bus and guest sudo.

## Build and install

On Arch Linux, install `qt6-fioqml` from the AUR. From source:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF \
  -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build
sudo cmake --install build
```

To develop it, build with tests and the example. Run this in the folder above the
checkout, which is named `src` here:

```sh
export TMPDIR="$PWD/tmp"
mkdir -p "$TMPDIR"
cmake -S src -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DBUILD_TESTING=ON -DFIO_BUILD_EXAMPLES=ON
cmake --build build/debug --parallel 4
ctest --test-dir build/debug --output-on-failure
cmake --install build/debug --prefix "$PWD/install"
QML_IMPORT_PATH="$PWD/install/lib/qt6/qml" \
  build/debug/examples/browser/fioqml-browser "$HOME"
```

The example has a path field, breadcrumbs, name filter and live list.
Double-click a folder to open it. Click an entry to rename it, move it to the
trash or delete it; new folders go into the folder shown. Delete names the entry
and asks first: it is permanent, also here. The selection follows a new or renamed
entry and is cleared by trash and delete. A result that isn't `done` appears in
plain words with the places to look; `Operations.qml` shows how it is made.
Set `QT_QPA_PLATFORM=offscreen` for headless tests, not for the interactive example.
`lib` follows `CMAKE_INSTALL_LIBDIR` if overridden.
Installation includes the library, `Fio` import, licenses and these documents.
There are no installed C++ headers or CMake package.

## DirectoryModel

```qml
import QtQuick
import Fio

ListView {
    width: 640; height: 480
    model: DirectoryModel { path: "/home/me"; queries: ["photo"] }
    delegate: Text { required property string name; text: name }
}
```

| # | Property | Meaning / default |
|---|---|---|
| 1 | `path` | Requested absolute string, file URI or location; empty initially |
| 2 | `loadedPath` (read-only) | Location to which the displayed rows belong |
| 3 | `status` (read-only) | `Empty`, `Loading`, `Ready`, `Error` |
| 4 | `error` (read-only) | Requested-path error: `{code, location, nearestExisting}`, else `{}` |
| 5 | `refreshing` (read-only) | Re-reading the loaded folder |
| 6 | `stale` (read-only) | The last re-read failed |
| 7 | `refreshError` (read-only) | Re-read error, same shape as `error` |
| 8 | `canWrite` (read-only) | Loaded folder allows write and search; false during navigation and after a re-read failed with `permission` |
| 9 | `watch` | Keep current; `true` |
| 10 | `watching` (read-only) | `Live`, `Polling`, `Off` |
| 11 | `count` (read-only) | Visible rows |
| 12 | `hiddenCount` (read-only) | Dot names omitted by `showHidden` |
| 13 | `excludedCount` (read-only) | Other entries omitted by filters |
| 14 | `showHidden` | Include dot names; `false` |
| 15 | `queries` | Name contains every string, case-insensitive; `[]` |
| 16 | `prefix` | Name starts with this, case-insensitive; `""` |
| 17 | `typeFilter` | Ordered `{glob: "*.png"}` / `{mime: "image/*"}` rules; `[]` |
| 18 | `foldersOnly` | Omit non-folders; `false` |
| 19 | `sortBy` | `Name` (default), `Size`, `Type` (extension), `Modified` |
| 20 | `descending` | Reverse within folders/files; `false` |
| 21 | `arranging` (read-only) | Rows for the newest settings or entries are still being prepared |

Filters and sorting are applied in the background. `arranging` is true before a
setter that changes something returns; with no folder loaded, a setter doesn't
make it true. `status === DirectoryModel.Ready &&
!arranging` means rows, counts and `indexOf` show what was asked for.

Folders sort first, even descending, and pass `typeFilter`.
An empty rule list accepts everything; non-empty lists accept any matching rule.
Globs are case-sensitive (`*`, `?`, `[...]`, `[!...]`).
MIME rules include parent types and use only names, never file contents.
An alias matches only when the rule is exactly that alias, never by a wildcard.
Name order is locale-aware, numeric and case-insensitive, then exact bytes.
Equal size/type/date sorts fall back to that name order.

| # | Role | Value |
|---|---|---|
| 1 | `entry` | Opaque immutable entry; carries the properties below except `mimeType` |
| 2 | `name` | Display text |
| 3 | `path` | Byte-exact location |
| 4 | `isFolder` | Folder, including a link to one |
| 5 | `isLink` | Symbolic link |
| 6 | `isBroken` | Broken symbolic link |
| 7 | `isNetwork` | Known network filesystem |
| 8 | `size` | Bytes, or `undefined` when unavailable |
| 9 | `modified` | Date, invalid when unavailable |
| 10 | `mimeType` | MIME name from the filename |
| 11 | `kind` | `file`, `folder`, `link` or `other` (socket, pipe, device), as in `stat` |
| 12 | `targetKind` | What a link leads to, same values; empty for a broken link and anything else |

For links, folder/size/date describe the target; identity is the link itself.
Broken links have no target facts. `kind` and `targetKind` are empty until known;
a mount that hasn't answered is a `folder`. Where either is `other`, the entry is
or leads to a special file. Unanswered mounts/links appear without facts
until they arrive; later refreshes retain known facts while waiting.

| # | Function | Result |
|---|---|---|
| 1 | `get(row)` | Object with all roles, or `undefined` for a bad row |
| 2 | `indexOf(entryOrLocation)` | Current row, or `-1`; also accepts path strings |
| 3 | `refresh()` | Retry a failed requested path, otherwise re-read the loaded folder |

| # | Signal | When |
|---|---|---|
| 1 | `pathChanged()` | Requested path changed |
| 2 | `stateChanged()` | Loaded state, errors, write access or watching changed |
| 3 | `countsChanged()` | Counts may have changed |
| 4 | `settingsChanged()` | A filter or sort setting changed |
| 5 | `watchChanged()` | `watch` changed |
| 6 | `refreshed()` | A successful refresh has been applied |
| 7 | `arrangingChanged()` | `arranging` changed; false comes after the signals of the last change |
| 8 | `entryRenamed(oldEntry, newEntry)` | Library rename applied, after rows change and before `finished`, even when filtered out |

Navigating keeps the old rows until the new folder opens. A failed navigation
keeps the old folder watched; setting `path` back restores `Ready` immediately.
An invalid path gives `invalid`; an empty path clears the model.
If the loaded folder disappears, its rows clear. Other re-read failures keep
the rows and set `stale`. Refreshes use granular or persistent-index-preserving
bulk updates rather than resets. The same folder/name is the same row.

Error codes: `missing`, `permission`, `not-a-folder`, `link-loop`,
`name-too-long`, `not-responding`, `invalid`, `unavailable`.
A folder that can be read but not searched is refused with `permission`.
`Live` requires a known local filesystem and complete watches; otherwise
`Polling` re-reads every 5 seconds, after the previous read ends.
Network, FUSE and virtiofs folders are only re-read, never watched.
A parent folder that may not be read is not watched: the listing stays `Live`,
but renaming something inside that parent can go unnoticed.
`watch: false` disables both. Changes to a link's target in another folder
are only noticed on a re-read.
Disk access and sorting run off the UI thread. Reads with no progress for
5 seconds report `not-responding`; stuck calls cannot block unrelated folders.

## Locations and Files

```qml
import QtQml
import Fio

DirectoryModel {
    path: Files.location("file:///home/me").child("Pictures")
    typeFilter: [{glob: "*.png"}, {mime: "image/jpeg"}]
    Component.onCompleted: console.log(Files.suffixes(typeFilter),
                                     Files.matches("photo.png", typeFilter))
}
```

| # | `Files` function | Result |
|---|---|---|
| 1 | `location(value)` | From an absolute path, local `file:` URI, raw bytes or location |
| 2 | `suffixes(typeFilter)` | Literal suffixes without dots, in rule order, deduplicated ignoring case |
| 3 | `matches(name, typeFilter)` | Whether the name matches any rule; empty rules accept all |
| 4 | `stat(items, owner)` | Fresh facts for one item or a list, in input order, duplicates kept |
| 5 | `resolve(path, owner)` | Real location, existence, parent existence and nearest existing parent |
| 6 | `read(item, offset, maxBytes, owner)` | Byte piece as an ArrayBuffer, `atEnd` and `revision` |
| 7 | `readText(item, maxBytes, owner)` | Strict UTF-8 prefix, `truncated` and `revision` |
| 8 | `writeAtomic(path, data, options, owner)` | Save UTF-8 text or an ArrayBuffer; `revision`, `durable` |
| 9 | `makePath(path, owner)` | Create missing parent folders; `real` |
| 10 | `makeFolder(parent, name, owner)` | Create exactly one folder without replacing; fresh `entry` and per-item result |
| 11 | `rename(entry, newName, owner)` | Rename in the same folder without replacing; `entry` and per-item result |
| 12 | `trash(entries, owner)` | Move confirmed entries to Freedesktop trash, without copying or replacing |
| 13 | `remove(entries, options, owner)` | Permanently delete confirmed entries; no confirmation UI or undo |

An item is a path string, location or entry. The optional owner is a QObject:
destroying it drops a query without signals. Neither query touches disk on the
calling thread. `Files.absent` is the opaque revision for a missing file.
`Files.running` counts queued and working changes across all engines.
Destroying an owner or engine does not cancel a change.
Changes finish only after every open model of the touched folder has rechecked
the names, including models opened through another path and `watch: false` models.
Failed or timed-out model reads, navigation and destruction release that wait.
The next queued change can run while the previous result waits for models.
Models and path watchers can be destroyed after the process services at exit.

```qml
import QtQml
import Fio

QtObject {
    Component.onCompleted: {
        const operation = Files.stat(["/home/me/photo.png", "/home/me/missing"])
        operation.finished.connect(result => {
            for (const item of result.items)
                console.log(item.location.uri, item.exists, item.kind, item.code)
        })
    }
}
```

`stat` items have `entry`, `location`, `exists`, `isLink`, `isBroken`, `kind`,
`targetKind`, `size`, `modified`, `readable`, `writable`, `searchable`,
`isNetwork` and `code`. Kinds are `file`, `folder`, `link` or `other`.
Link size and date describe its target; a broken link exists but has neither.
Permissions use the real user's access rights, following links.
Missing last names have `exists: false` and no code. Missing intermediate
components or failed lookups carry an error code instead.
Queries use the item's own path or mount as their read key, so a stalled
mount point or link target does not stall its containing folder.

`resolve` results add `real`, `exists`, `parentExists`, `nearestExisting`.
It follows links, including a broken final link whose target folder exists.
For a missing last name, `real` is the real parent plus that name.
An earlier missing component, `missing/../x` or `file/../x` fails rather than
cleaning up the path text.

Reads open regular files only, including through links; pipes cannot block a
preview. `offset` is an integer from 0 through 2^53; `maxBytes` is an integer
from 1 through 64 MiB. Memory is bounded by that limit and the file's remaining
size, not its total size. Files that say size 0, as in `/proc`, are read in growing
steps up to that limit. Progress after each 1 MiB keeps working reads alive.
Each result describes the opened file's device, inode, size and change and
modification times in an opaque revision. Compare revisions between pieces
to detect replacement. If it changes during a read, the library retries once
and then reports `changed`.

Text rejects malformed UTF-8 and NUL with `not-text`. Only an unfinished final
character at a truncation boundary is dropped. A UTF-8 BOM is preserved.
Destroying the optional owner drops a read without delivery; cancellation is
checked between pieces. Reads never change `Files.running`.

Writes follow the final link, including a missing target with an existing parent.
Only regular files can be replaced. Existing permissions are kept; new files
use `options.mode` or 0600. Text with unpaired surrogates is rejected.
`options.ifRevision` requires the read revision, or `Files.absent` for a new file.
The revision is checked again before the swap; a mismatch reports `changed`.
`options.lockFile` holds a nonblocking `flock` lock during the check and write.
Lock waiting can be cancelled; the lock file is never removed.
Programs ignoring the lock can still race between the check and swap.

The temporary is synced and closed before the swap. A failed folder sync leaves
the new bytes visible and reports `done` with `durable: false`. Failed writes
leave the old bytes, except with code `unknown`: then the swap reported an error
and may have happened, so look at the target and `places` first. An unprovable or unremovable temporary is named in `places`;
crash leftovers (`.fio-` plus 16 hex digits) are not removed automatically.
New targets never replace an existing name, including on the hard-link fallback.
Without `ifRevision`, a file that appears before the swap is left alone and the write fails with `exists`.
Owner, hard links and extended attributes are not preserved.
Cancelling a write is checked until the swap, and cannot undo it afterwards.
`makePath` accepts existing folders and links to folders, creating one component
at a time; cancellation keeps already-created folders.
`makeFolder` never creates parents and reports `exists` for any taken name.
It uses mode 0777 with the user's umask. Once started it is not cancelled.
If creation reports an error but a folder is there, its item is `unknown`
and `places` names it; no uncertain folder is removed.

Changes run four at once and queue in order per requested parent path.
A change without progress for five seconds frees an active slot but keeps
running. At sixteen worker threads, new changes report `busy`.
No worker or timer runs while idle, and exit never waits for a stuck worker.

`rename` checks the entry's own identity, not a symbolic link's target.
Identical names are a no-op. It tries the kernel's never-replace call first.
Without it, files use a hard link to the pinned inode and are then held open by
the new name only, so NFS leaves no `.nfs` name; folders reserve an empty
destination and use trailing slashes to reject a source that becomes a file.
Folder reservations are pinned and checked before failed-rename cleanup.
Another program's empty replacement folder can be replaced or removed in that
instant. A case-only spelling change uses a temporary name and tries to restore
the original spelling on failure; leftover names are reported, never discarded.
Without both never-replace rename and hard links, a file rename is `unsupported`;
there is no copy-and-delete fallback. A pre-existing second hard link stays put.
The item's `places` lists its known location first, then leftovers; an uncertain
result lists the candidate names. Fresh result facts come from the pinned item,
or retain the original entry's facts if that read fails.

Models of the same opened folder, including aliases and `watch: false`, update
before completion. They hold the two names while the rename is active, so an
early watcher event cannot turn the rename into a removal and insertion.
After five seconds without progress the hold ends, not the operation; a later
completion still announces the rename and retains the old row if still present.

`trash` requires a nonempty batch of entries from a listing or `stat`, not paths.
An invalid entry, one whose path ends in `.` or `..`, a duplicate or an entry
inside another rejects the whole batch before disk changes. Each entry's
identity is checked again before moving it; a symbolic link itself moves and
its target stays untouched.

Trash uses `$XDG_DATA_HOME/Trash` (or `$HOME/.local/share/Trash`) on the same
mount, otherwise `.Trash/<uid>` under a sticky `.Trash`, or `.Trash-<uid>` at
the mount's top. Trash folders must belong to the user and, on filesystems
that keep permissions, must not be writable by others. Links are refused
inside the trash; the home trash path itself may follow links.
Missing or relative `HOME` disables home trash.

The `.trashinfo` record is written, synced and closed before moving the item.
Its path retains exact bytes, including percent signs and newlines. Taken
record or item names get a numbered suffix; long names are shortened at a
UTF-8 boundary to leave room for `.trashinfo`. Existing records and leftover
files are never replaced. Read-only regular files can be trashed.

A mount itself, a folder containing a mount, or an item already in trash is
refused with `mounted` or `in-trash`, including through a bind-mounted alias
of a trash folder. A newly appearing descendant mount
causes a never-replace move back; if that fails, the item stays in trash
with its record and a `partial` result. If no safe same-mount trash accepts
the rename, the item stays put with `no-trash`; there is no copy fallback.
The hard-link fallback has the same last-check/removal limit as rename:
a different file swapped under the old name at that instant can be removed.

Trash results contain one `items` entry per input: `location`, `status`
(`done`, `untouched`, `partial`, `unknown`), `code`, `places`, `removed`,
`failed` and `failures`. `places` names the item and any known leftovers,
or the candidate names when uncertain. Records are cleaned only when proven
ours. If no move was attempted, another tool's leftover at the trash name
does not prevent cleanup or change the item's result. After an attempted
move, cleanup requires the item known safe at its old name and the trash
name empty or holding another item after a known name collision. An
ambiguous failed move leaving a different item at the trash name keeps its
record and reports `unknown/changed`. A collision advances to the next name
only after record cleanup; failed cleanup reports the record and its error.
Our own empty fallback reservation instead reports `partial`, old then
trash, with the move's error and the record kept.
All exits, including a failed move back, check and repair a missing record
when something remains at the trash name. Failed repair reports its error
and any leftover record; leftover rollback reservations are reported too.
Cancellation is checked between items, leaving unstarted items untouched;
earlier successes remain done. Other failures do not stop later items.
Multi-folder batches queue behind earlier changes sharing any parent.
Source, trash-files and trash-info models recheck before `finished`;
trash removes a row and never emits `entryRenamed`.

`remove` takes the same nonempty entry batch, never paths. Every entry is
checked for the confirmed identity and change time before anything is
deleted; one failed check leaves the entire batch untouched. Each turn
checks again. A later change skips just that entry. On kernels before 6.13 an
edit within a few milliseconds of confirming can go unnoticed.
An entry refused as `changed` or `missing` is looked at again by the models that
show it before `finished`, so a second try uses the current facts. To be asked
only once, take a fresh entry with `stat` when asking for confirmation.

Links themselves are removed, never their targets. Folders are walked
iteratively without following links or entering another mount. Selected
mounts stop the whole batch; descendant mounts stay and are reported.
With `options.refuseMounts: true`, a mount anywhere inside a selected folder
also leaves the whole batch untouched and that folder says `mounted`, or
`unavailable` when the mounts can't be read. The check is repeated at each
folder's turn and then skips only that folder. A mount appearing later still
stays. A value that isn't a boolean is `invalid`.
Folder deletion requires Linux openat2 safety flags, with no fallback.
Nested btrfs subvolumes are folders, not mounts. Permissions are never
changed to make deletion work.

Results use the same per-item shape as trash. `removed` includes every
removed child and the entry itself; `failed` counts all failures, with the
first 100 full locations in `failures`. A surviving partly emptied folder
is `partial`; an uncertain failed removal is `unknown`. A different item
at the old name is never reported as ours or removed during recovery.
Progress counts removals, with unknown total (-1) for any folder batch.
Cancellation is checked before every removal and folder read; completed
work stays done. A continuously refilled folder stops with `not-empty`.

Deleting several hard links updates later confirmed change times only
when the open inode proves exactly one link was removed and size, mtime,
permissions and owner stayed equal. A concurrent write makes later links
`changed`. Limits: Linux removes names, not a specified inode, so a file
swapped in after the final check can be deleted. Attribute-only changes
during that hard-link accounting instant can go unnoticed. Folder
confirmation notices direct children changing, not deeper changes.
There is no 30-second deadline. Parent models update before completion;
an attempted delete, trash or rename of a folder also refreshes models of
that folder itself, including `watch: false` models and empty folders.
Remove never emits `entryRenamed`. A file is never held open by the name being
removed, so NFS deletes it at once. NFS files another program holds open can leave
client-generated `.nfs` names; their folder stays and reports a partial result.
On NFS the change time of a file can move for some milliseconds after a write;
an entry confirmed in that time is refused as `changed`.

## FileOperation

All asynchronous `Files` functions return a `FileOperation`.

| # | Property / function | Meaning |
|---|---|---|
| 1 | `running` | True until the result is delivered |
| 2 | `cancelling` | Cancellation was requested |
| 3 | `progress` | `{done, total}` in items; `total` is -1 until known |
| 4 | `result` | Empty until completion, then the result map |
| 5 | `cancel()` | Request cancellation; it does not undo work |

`finished(result)` comes once, after the requesting call returns and models
have applied the change or finished their failed recheck.
`Files.finished(operation, result)` follows it; the library retains the
operation through both signals. Afterwards JavaScript can collect it when
the app no longer holds it. Each engine has its own `Files` and views.
Destroying an engine detaches its views; workers never refer to QML.
C++ callers without an engine own and delete their views.

Every result has `status`, `code` and `location`. Status is `done`, `partial`,
`failed` or `cancelled`; code and location describe the first error.
For `stat`, no item errors means `done`, some means `partial`, all means
`failed`. An empty list is `done`. A missing last name is a successful answer.
Cancelling a query keeps completed items and marks unanswered items `unknown`.
`stateChanged()` reports property changes.

## Location values

| # | Location property / function | Meaning |
|---|---|---|
| 1 | `uri` | Lossless `file://` key; use for maps, sets and comparisons |
| 2 | `text`, `name` | Display only; never turn these back into paths from listed files |
| 3 | `parent` | Parent location; root is its own parent |
| 4 | `ancestors` | Parent locations, root first; excludes self |
| 5 | `isRoot`, `valid` | Root / accepted absolute local path |
| 6 | `child(name)` | Add a UTF-8 name; rejects empty, `.`, `..`, slash and NUL |
| 7 | `toString()` | Display text, also used by JavaScript string conversion |

Locations retain exact path bytes. Repeated slashes merge and trailing slashes
drop except at root; `..` is retained. URIs allow no host or `localhost`,
no query or fragment, and decode percent escapes once. A single trailing NUL
is accepted only for raw bytes; embedded NULs are refused.
When opening a path containing `..`, `loadedPath` becomes its real location;
otherwise its links are kept.

## PathWatcher

```qml
import Fio

PathWatcher {
    paths: ["/home/me/.config/example/settings.json"]
    onChanged: path => console.log("Changed:", path.uri)
}
```

| # | Property | Meaning |
|---|---|---|
| 1 | `paths` | List of strings/locations; invalid entries ignored, duplicates removed |
| 2 | `ready` (read-only) | Initial stamps and watches have finished; true for an empty list |
| 3 | `watching` (read-only) | `Live` if all paths have complete local watches; else `Polling`, or `Off` when empty |

| # | Signal | When |
|---|---|---|
| 1 | `changed(path)` | Identity, size or times differ, or a file appears/disappears |
| 2 | `pathsChanged()` | Accepted path list changed |
| 3 | `readyChanged()` | Readiness changed |
| 4 | `watchingChanged()` | Watching mode changed |

No extra functions. Watches follow replaced parents and redirected links,
including paths that do not exist yet. The first stamp emits no change.
`ready` stays true during rechecks. A failed read retains the previous stamp.
It is meant for named files: their folders are watched, not the file itself, so
a write through a hard link elsewhere is missed. Folders, paths with `.` or `..`
parts, and paths below a folder that may not be read are polled; use
`DirectoryModel` for a folder's contents.
Polling and stalled reads follow the same rules as `DirectoryModel`.

## Development

The hook checks C++ formatting and shell scripts in resource-limited Podman.
All builds and tests run in the assigned VM, not the development host.
For `-DFIO_MOUNT_TESTS=ON`, run `src/tests/mounts.sh up` with guest sudo,
`FIO_TEST_WORKSPACE="$PWD"` and `FIO_TEST_NOLINKSFS="$PWD/build/debug/tests/nolinksfs"`.
It prepares two FAT images (0755 and 0777), ext4, btrfs with a nested subvolume,
a bind mount, loopback NFS and a FUSE filesystem without hard links or
never-replace rename. For `ctest`, export these paths inside the guest:

```sh
export FIO_TEST_WORKSPACE="$PWD"
export FIO_TEST_FAT_ROOT="$PWD/test-mounts/fat"
export FIO_TEST_FAT_OPEN_ROOT="$PWD/test-mounts/fat-open"
export FIO_TEST_EXT4_ROOT="$PWD/test-mounts/ext4"
export FIO_TEST_BTRFS_ROOT="$PWD/test-mounts/btrfs"
export FIO_TEST_SUBVOLUME_ROOT="$PWD/test-mounts/btrfs/nested"
export FIO_TEST_BIND_ROOT="$PWD/test-mounts/bind"
export FIO_TEST_NFS_ROOT="$PWD/test-mounts/nfs"
export FIO_TEST_NFS_EXPORT="$PWD/test-mounts/export"
export FIO_TEST_FUSE_ROOT="$PWD/test-mounts/nolinks"
```

Always run `src/tests/mounts.sh down` with guest sudo and the same workspace,
including after failure. Keep `HOME`, `XDG_DATA_HOME` and `TMPDIR` inside
that workspace. Gio tests start a private session bus and trash backend.
The scripts refuse an unset workspace. `tests/test_mount_setup.sh` tests partial setup cleanup.
The `consumer` test uses the example's actual list over 20,000 changing files.
The `operations_qml` test clicks through the example's four operations, also in a
folder whose name isn't UTF-8.
The `install` test builds a separate QML app, hides the build-tree module,
then checks installed imports, the four operations, ELF dependencies and the live
process's libraries.
Thumbnails and drive management are not included yet.

## License

LGPL-3.0-or-later. See `COPYING` and `COPYING.LESSER`.
Extracted upstream routines retain their original notices; `UPSTREAM.md`
records their provenance.
