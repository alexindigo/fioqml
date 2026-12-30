# Changelog

## [0.1.0] - 2026-12-30

First release: folder listings and file operations for Qt 6/QML on Linux.

- `DirectoryModel`: sorted and filtered folder listings that follow changes on
  disk and keep selection and scroll position.
- `PathWatcher`: watches named files, also ones that don't exist yet.
- `Files`: `stat`, `resolve`, `read`, `readText`, `writeAtomic`, `makePath`,
  `makeFolder`, `rename`, `trash` and `remove`. Everything runs off the UI
  thread, never replaces another file unasked, and says what happened.
- `Location`: paths as exact bytes, so names that aren't UTF-8 work.

Known limits are in the README; open rare cases are in
[issue 3](https://github.com/alexindigo/fioqml/issues/3).
