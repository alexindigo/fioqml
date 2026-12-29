#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
set -euo pipefail

check_down() {
    "$script" down
    [[ ! -e $workspace/test-mounts ]]
}

check_partial_up() {
    local fake command=$1
    fake=$(mktemp -d "$TMPDIR/mount-setup-XXXXXX")
    printf '%s\n' '#!/usr/bin/env bash' 'set -euo pipefail' >"$fake/$command"
    if [[ $command == mount ]]; then
        printf 'losetup --find --show %q\n' "$workspace/test-mounts/fat.img" >>"$fake/$command"
    fi
    printf '%s\n' 'exit 42' >>"$fake/$command"
    chmod 0755 "$fake/$command"
    local status=0
    PATH="$fake:$PATH" "$script" up || status=$?
    [[ $status == 42 ]]
    check_down
    [[ -z $(losetup -j "$workspace/test-mounts/fat.img") ]]
    rm -- "$fake/$command"
    rmdir -- "$fake"
}

workspace=$(realpath -- "${FIO_TEST_WORKSPACE:?FIO_TEST_WORKSPACE is required}")
[[ $(realpath -- "$0") == "$workspace/src/tests/test_mount_setup.sh" && $(id -u) == 0 ]]
[[ ${TMPDIR-} == "$workspace/"* && $TMPDIR != "$workspace/" ]]
script=$workspace/src/tests/mounts.sh
if env -u FIO_TEST_WORKSPACE "$script" up; then
    exit 1
fi
check_down
check_down
check_partial_up mkfs.vfat
check_partial_up mount
"$script" up
"$script" up
check_down
check_down
printf '%s\n' 'Mount setup: partial failure, repeated up/down and cleanup passed'
