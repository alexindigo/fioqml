# Upstream provenance

KIO extracts are pinned to v6.30.0,
`9e623578249516599d6f5373bb7f4daefe2d59ac`. Only LGPL-2.0-or-later
files are used. Extracts keep their original notices in separate files.

| # | Our files | KIO source and lines | Adaptation |
|---|---|---|---|
| 1 | `src/core/kio_readlink.{h,cpp}` | `src/kioworkers/file/file_unix.cpp` 142-172 | Descriptor-relative readlink, optional error result, bounded initial allocation and overflow check; no logging |
| 2 | `src/core/kio_stat.{h,cpp}` | `src/kioworkers/file/stat_unix.h` 30-71, 90-105, 134-140 | Fixed listing mask, added ctime; immutable facts, optional fields; no KIO flags or platform fallbacks |
| 3 | `src/directory/kio_names.{h,cpp}` | `src/core/kcoredirlister.cpp` 1203-1212 | Byte-name set for a single complete scan, also omit dot entries; no cache or logging |
| 4 | `src/directory/kio_modelnotifications.{h,cpp}` | `src/widgets/kdirmodel.cpp` 567-611, 668-717 | Flat-model begin/mutate/end insertion and removal; ranges already grouped by worker, no nodes, URLs or tree expansion |
| 5 | `src/operations/kio_trash.{h,cpp}` | `src/kioworkers/trash/trashimpl.cpp` 304-316 | Trash Info fields, local deletion date, absolute/home or mount-relative path; byte-exact URI encoding. Placement/collision design from 269-292 and 1072-1143 is implemented anew with checked descriptors, mount IDs, short names and never-replace rename |

The build and QML module structure was informed by imvqml, without copying
its source. Hook and container setup follow configqml; license texts are
copied from configqml.
