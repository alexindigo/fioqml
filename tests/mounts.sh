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
    local loop=$1 image=$2
    [[ $(losetup --noheadings -O BACK-FILE "$loop") == "$image" ]] ||
        fail "Loop device is not this fixture"
}

check_image_mount() {
    local path=$1 type=$2 loop
    loop=$(findmnt -rn -M "$path" -o SOURCE)
    [[ $(findmnt -rn -M "$path" -o FSTYPE) == "$type" ]] || fail "Not the $type fixture"
    check_loop "$loop" "$path.img"
}

image_up() {
    local path=$1 type=$2 size=$3 options=$4
    [[ ! -L $path && ! -L $path.img ]] || fail "Linked fixture"
    mkdir -p -- "$path"
    if mountpoint -q -- "$path"; then
        check_image_mount "$path" "$type"
        return
    fi
    [[ -z $(find "$path" -mindepth 1 -print -quit) ]] || fail "Nonempty mount point"
    [[ ! -e $path.img || -f $path.img ]] || fail "Not a fixture image"
    truncate -s "$size" -- "$path.img"
    case $type in
    vfat) mkfs.vfat -F 16 "$path.img" ;;
    ext4) mkfs.ext4 -F "$path.img" ;;
    btrfs) mkfs.btrfs -f "$path.img" ;;
    esac
    mount -t "$type" -o "loop,nodev,nosuid,noexec$options" "$path.img" "$path"
    check_image_mount "$path" "$type"
    if [[ $type != vfat ]]; then
        chown --reference="$workspace" -- "$path"
    fi
}

bind_up() {
    check_directory "$bind_source"
    check_directory "$bind"
    chown --reference="$workspace" -- "$bind_source"
    if ! mountpoint -q -- "$bind"; then
        [[ -z $(find "$bind" -mindepth 1 -print -quit) ]] || fail "Nonempty bind mount point"
        mount --bind "$bind_source" "$bind"
    fi
    check_bind
}

check_bind() {
    [[ $(stat -c '%d:%i' "$bind") == "$(stat -c '%d:%i' "$bind_source")" ]] ||
        fail "Not the bind fixture"
}

mounts_up() {
    [[ ! -L $root ]] || fail "Linked fixture root"
    mkdir -p -- "$root"
    if [[ ! -e $root/owner ]]; then
        [[ -z $(find "$root" -mindepth 1 -print -quit) ]] || fail "Unowned mount fixtures"
        printf '%s\n' 'fioqml test mounts v1' >"$root/owner"
    fi
    check_owner
    local uid gid
    uid=$(stat -c %u "$workspace")
    gid=$(stat -c %g "$workspace")
    image_up "$fat" vfat 32M ",uid=$uid,gid=$gid,fmask=0022,dmask=0022"
    image_up "$fat_open" vfat 32M ",uid=$uid,gid=$gid,fmask=0000,dmask=0000"
    image_up "$ext4" ext4 32M ""
    image_up "$btrfs" btrfs 128M ""
    if [[ ! -d $btrfs/nested ]]; then
        btrfs subvolume create "$btrfs/nested"
        chown --reference="$workspace" -- "$btrfs/nested"
    fi
    bind_up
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
    exportfs -i -o rw,async,no_subtree_check,no_root_squash,insecure "127.0.0.1:$export"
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

# "findmnt -R" starts at a mount, so it misses one below a plain folder.
check_unmounted() {
    local targets target
    targets=$(findmnt -nl -o TARGET) || fail "Cannot read mounts"
    while IFS= read -r target; do
        [[ $target != "$1" && $target != "$1/"* ]] || fail "Fixture still mounted"
    done <<<"$targets"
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
            check_unmounted "$directory"
            rm -rf -- "$directory"
        fi
    done
}

image_down() {
    local path=$1 type=$2 line loop
    [[ ! -L $path && ! -L $path.img ]] || fail "Linked fixture"
    if mountpoint -q -- "$path"; then
        check_image_mount "$path" "$type"
        umount -- "$path"
    fi
    while IFS= read -r line; do
        [[ -n $line ]] || continue
        loop=${line%%:*}
        check_loop "$loop" "$path.img"
        if findmnt -rn -S "$loop" >/dev/null; then
            fail "Fixture loop is mounted elsewhere"
        fi
        losetup -d "$loop"
    done < <(losetup -j "$path.img")
    rm -f -- "$path.img"
    if [[ -d $path ]]; then
        rmdir -- "$path"
    fi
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
    if mountpoint -q -- "$bind"; then
        check_bind
        umount -- "$bind"
    fi
    local directory
    for directory in "$bind" "$bind_source"; do
        [[ ! -L $directory ]] || fail "Linked fixture"
        if [[ -d $directory ]]; then
            check_unmounted "$directory"
            rm -rf -- "$directory"
        fi
    done
    image_down "$btrfs" btrfs
    image_down "$ext4" ext4
    image_down "$fat_open" vfat
    image_down "$fat" vfat
    rm -- "$root/owner"
    rmdir -- "$root"
}

workspace=$(workspace_path)
root=$workspace/test-mounts
fat=$root/fat
fat_open=$root/fat-open
ext4=$root/ext4
btrfs=$root/btrfs
bind=$root/bind
bind_source=$root/bind-source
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
