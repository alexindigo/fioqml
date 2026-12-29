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
    else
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
    fi
    nfs_up
    fuse_up
}

check_directory() {
    [[ ! -L $1 ]] || fail "Linked fixture directory"
    mkdir -p -- "$1"
}

nfs_up() {
    check_directory "$export"
    check_directory "$nfs"
    chown --reference="$workspace" -- "$export"
    if ! systemctl is-active --quiet nfs-server; then
        touch "$root/nfs-server-owned"
        local unit
        for unit in "${nfs_units[@]}"; do
            if ! systemctl is-active --quiet "$unit"; then
                touch "$root/owned-$unit"
            fi
        done
        for unit in nfs-server.service "${nfs_units[@]}"; do
            if systemctl is-failed --quiet "$unit"; then
                systemctl reset-failed "$unit"
            fi
        done
        systemctl start nfs-server
    fi
    # Record intent first, so down also undoes a command that failed after effect.
    touch "$root/export-owned"
    exportfs -i -o rw,sync,no_subtree_check,no_root_squash,insecure "127.0.0.1:$export"
    if ! mountpoint -q -- "$nfs"; then
        [[ -z $(find "$nfs" -mindepth 1 -print -quit) ]] || fail "Nonempty NFS mount point"
        mount -t nfs -o vers=4.2,proto=tcp,port=2049,acdirmin=60,acdirmax=60,nodev,nosuid,noexec \
            "127.0.0.1:$export" "$nfs"
    fi
    check_nfs
}

check_nfs() {
    [[ $(findmnt -rn -M "$nfs" -o SOURCE) == "127.0.0.1:$export" &&
        $(findmnt -rn -M "$nfs" -o FSTYPE) == nfs4 ]] || fail "Not the NFS fixture"
}

fuse_up() {
    check_directory "$fuse"
    check_directory "$backing"
    chown --reference="$workspace" -- "$backing"
    if ! mountpoint -q -- "$fuse"; then
        [[ -z $(find "$fuse" -mindepth 1 -print -quit) ]] || fail "Nonempty FUSE mount point"
        "${FIO_TEST_NOLINKSFS:?FIO_TEST_NOLINKSFS is required}" "$backing" "$fuse" "$root/fuse.pid"
    fi
    check_fuse
}

check_fuse() {
    [[ $(findmnt -rn -M "$fuse" -o SOURCE) == fioqml-nolinks &&
        $(findmnt -rn -M "$fuse" -o FSTYPE) == fuse.fioqml-nolinks ]] ||
        fail "Not the FUSE fixture"
}

is_exported() {
    local listing
    listing=$(exportfs -s) || fail "Cannot read exports"
    awk -v path="$export" '$1 == path && $2 ~ /^127\.0\.0\.1\(/ { found = 1 }
        END { exit !found }' <<<"$listing"
}

extra_down() {
    if mountpoint -q -- "$fuse"; then
        check_fuse
        umount -- "$fuse"
    fi
    if [[ -f $root/fuse.pid ]]; then
        local pid
        pid=$(cat "$root/fuse.pid")
        [[ $pid =~ ^[0-9]+$ ]] || fail "Invalid fixture PID"
        # Unmount asks libfuse to leave its loop. Do not kill unrelated processes.
        local name
        while name=$(cat "/proc/$pid/comm" 2>/dev/null) && [[ $name == nolinksfs ]]; do
            sleep 0.01
        done
        rm -- "$root/fuse.pid"
    fi
    if mountpoint -q -- "$nfs"; then
        check_nfs
        umount -- "$nfs"
    fi
    if [[ -f $root/export-owned ]]; then
        if is_exported; then
            exportfs -u "127.0.0.1:$export"
        fi
        rm -- "$root/export-owned"
    fi
    if [[ -f $root/nfs-server-owned ]]; then
        systemctl stop nfs-server
        rm -- "$root/nfs-server-owned"
    fi
    local unit owned=()
    for unit in "${nfs_units[@]}"; do
        if [[ -f $root/owned-$unit ]]; then
            owned+=("$unit")
        fi
    done
    if ((${#owned[@]})); then
        systemctl stop "${owned[@]}"
        for unit in "${owned[@]}"; do
            rm -- "$root/owned-$unit"
        done
    fi
    local directory
    for directory in "$backing" "$export" "$fuse" "$nfs"; do
        [[ ! -L $directory ]] || fail "Linked fixture directory"
        if [[ -d $directory ]]; then
            [[ -z $(findmnt -rn -R "$directory" -o TARGET) ]] || fail "Fixture still mounted"
            rm -rf -- "$directory"
        fi
    done
}

mounts_down() {
    [[ ! -L $root ]] || fail "Linked fixture root"
    [[ -e $root ]] || return 0
    if [[ ! -e $root/owner ]]; then
        rmdir -- "$root"
        return
    fi
    check_owner
    extra_down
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
nfs=$root/nfs
export=$root/export
fuse=$root/nolinks
backing=$root/backing
nfs_units=(nfs-mountd.service nfs-idmapd.service nfsdcld.service rpc-statd.service
    rpc-statd-notify.service rpcbind.service rpcbind.socket rpcbind.target
    rpc_pipefs.target var-lib-nfs-rpc_pipefs.mount proc-fs-nfsd.mount)
case ${1-} in
up) mounts_up ;;
down) mounts_down ;;
*) fail "Usage: mounts.sh up|down" ;;
esac
