# fioqml

A Linux QML module for live directory listings and path watching.
No UI, KDE, Widgets or Quickshell dependency. Version 0.1.0 is unreleased.
Requires C++20 and Qt 6.8 Core and Qml; Qt 6.8 itself has not yet been tested.
The example and consumer tests also need Quick and Quick Controls 2.
Tests need Qt Test, libfuse3, FUSE mount access, binutils and Ninja.

## Build and install

Run inside the assigned project VM, from its disk-backed workspace.
The checkout below is `src`; keep temporary files on that workspace's disk.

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
Double-click a folder to open it. Set `QT_QPA_PLATFORM=offscreen` for
headless tests, not for the interactive example.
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
| 8 | `canWrite` (read-only) | Loaded folder allows write and search; false during navigation |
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

Folders sort first, even descending, and pass `typeFilter`.
An empty rule list accepts everything; non-empty lists accept any matching rule.
Globs are case-sensitive (`*`, `?`, `[...]`, `[!...]`).
MIME rules include aliases and parent types and use only names, never file contents.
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

For links, folder/size/date describe the target; identity is the link itself.
Broken links have no target facts. Unanswered mounts/links appear without facts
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
| 7 | `entryRenamed(oldEntry, newEntry)` | Internal rename applied; no public rename operation exists yet |

Navigating keeps the old rows until the new folder opens. A failed navigation
keeps the old folder watched; setting `path` back restores `Ready` immediately.
An invalid path gives `invalid`; an empty path clears the model.
If the loaded folder disappears, its rows clear. Other re-read failures keep
the rows and set `stale`. Refreshes use granular or persistent-index-preserving
bulk updates rather than resets. The same folder/name is the same row.

Error codes: `missing`, `permission`, `not-a-folder`, `link-loop`,
`name-too-long`, `not-responding`, `invalid`, `unavailable`.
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
The `consumer` test uses the example's actual list over 20,000 changing files.
The `install` test builds a separate QML app, hides the build-tree module,
then checks installed imports, ELF dependencies and the live process's libraries.
File contents, file operations, thumbnails and drive management are not included.

## License

LGPL-3.0-or-later. See `COPYING` and `COPYING.LESSER`.
Extracted upstream routines retain their original notices; `UPSTREAM.md`
records their provenance.
