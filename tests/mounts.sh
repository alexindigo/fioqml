#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
set -euo pipefail

fail() {
    printf '%s\n' "$*" >&2
    exit 1
}

workspace_path() {
    local script workspace
    [[ -n ${FIO_TEST_WORKSPACE-} ]] || fail "FIO_TEST_WORKSPACE is required"
    script=$(realpath -- "$0")
    workspace=$(realpath -- "$FIO_TEST_WORKSPACE")
    [[ $workspace != / && $workspace == /* &&
        $script == "$workspace/src/tests/mounts.sh" ]] || fail "Not the assigned guest workspace"
    [[ $(id -u) == 0 ]] || fail "Guest sudo is required"
    printf '%s\n' "$workspace"
}

check_owner() {
    [[ -f $root/owner && ! -L $root/owner ]] || fail "Unowned mount fixtures"
    [[ $(cat "$root/owner") == 'fioqml test mounts v1' ]] || fail "Unowned mount fixtures"
}

check_loop() {
    local loop=$1
    [[ $(losetup --noheadings -O BACK-FILE "$loop") == "$image" ]] ||
        fail "Loop device is not this fixture"
}

check_mount() {
    local loop
    loop=$(findmnt -rn -M "$fat" -o SOURCE)
    [[ $(findmnt -rn -M "$fat" -o FSTYPE) == vfat ]] || fail "Not the FAT fixture"
    check_loop "$loop"
}

mounts_up() {
    [[ ! -L $root ]] || fail "Linked fixture root"
    mkdir -p -- "$root"
    if [[ ! -e $root/owner ]]; then
        [[ -z $(find "$root" -mindepth 1 -print -quit) ]] || fail "Unowned mount fixtures"
        printf '%s\n' 'fioqml test mounts v1' >"$root/owner"
    fi
    check_owner
    [[ ! -L $fat && ! -L $image ]] || fail "Linked fixture"
    mkdir -p -- "$fat"
    if mountpoint -q -- "$fat"; then
        check_mount
        return
    fi
    [[ -z $(find "$fat" -mindepth 1 -print -quit) ]] || fail "Nonempty mount point"
    [[ ! -e $image || -f $image ]] || fail "Not a fixture image"
    truncate -s 32M -- "$image"
    mkfs.vfat -F 16 "$image"
    local uid gid
    uid=$(stat -c %u "$workspace")
    gid=$(stat -c %g "$workspace")
    mount -t vfat -o "loop,uid=$uid,gid=$gid,fmask=0022,dmask=0022,nodev,nosuid,noexec" \
        "$image" "$fat"
    check_mount
}

mounts_down() {
    [[ ! -L $root ]] || fail "Linked fixture root"
    [[ -e $root ]] || return 0
    if [[ ! -e $root/owner ]]; then
        rmdir -- "$root"
        return
    fi
    check_owner
    [[ ! -L $fat && ! -L $image ]] || fail "Linked fixture"
    if mountpoint -q -- "$fat"; then
        check_mount
        umount -- "$fat"
    fi
    local line loop
    while IFS= read -r line; do
        [[ -n $line ]] || continue
        loop=${line%%:*}
        check_loop "$loop"
        if findmnt -rn -S "$loop" >/dev/null; then
            fail "Fixture loop is mounted elsewhere"
        fi
        losetup -d "$loop"
    done < <(losetup -j "$image")
    rm -f -- "$image"
    if [[ -d $fat ]]; then
        rmdir -- "$fat"
    fi
    rm -- "$root/owner"
    rmdir -- "$root"
}

workspace=$(workspace_path)
root=$workspace/test-mounts
fat=$root/fat
image=$root/fat.img
case ${1-} in
up) mounts_up ;;
down) mounts_down ;;
*) fail "Usage: mounts.sh up|down" ;;
esac
