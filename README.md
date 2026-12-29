# fioqml

A Linux Qt/QML file library without UI or KDE dependencies.

Version 0.1.0 is unreleased. Requires C++20 and Qt 6.8 Core and Qml.
Tests also use Qt Test. The QML module is `Fio`.

Build in the assigned project VM:

```sh
cmake -S src -B build/debug -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build/debug --parallel 4
ctest --test-dir build/debug --output-on-failure
```

The source checkout is `src` in the VM workspace. Set `TMPDIR` to its
disk-backed `tmp` directory. Source editing does not require a VM.
Install the commit hook with `git config core.hooksPath .githooks`.
The hook checks formatting and shell scripts in resource-limited Podman.

## License

LGPL-3.0-or-later. See `COPYING` and `COPYING.LESSER`.
Extracted upstream routines retain their original notices; `UPSTREAM.md`
records their provenance.
