#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Synthetic sysfs, ordinary files in place of character nodes, and only the
# simulated privileged commands on PATH. No mounts or host device access.
set -euo pipefail
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
sed -e 's|/sys/|sys/|g' -e 's|/dev/|dev/|g' -e 's|/usr/data|usr/data|g' \
    -e 's/! -c /! -f /g' recovery/S21mount_ubifs >"$work/init"
cd "$work"
mkdir -p sys/class/{mtd/mtd7,ubi/ubi0} dev usr/data bin
for tool in cat mv; do ln -s "$(type -P "$tool")" bin/; done
cat >bin/command <<'SH'
#!/bin/sh
set -eu
case ${0##*/} in
    ls) echo 'crw------- 1 0 0 249, 1 Jan 1 00:00 node' ;;
    mountpoint) exit "${MOUNTPOINT:-1}" ;;
    mount) echo "mount $*" >>calls; exit "${MOUNT_ERROR:-0}" ;;
    ubiattach)
        echo "attach $*" >>calls
        [ "${ATTACH_ERROR:-0}" = 0 ] || exit 1
        mv attached/ubi1 attached/ubi1_0 sys/class/ubi/
        ;;
    usleep) exit 1 ;;
esac
SH
chmod +x bin/command
for tool in ls mountpoint mount ubiattach usleep; do ln -s command bin/"$tool"; done

mtd=sys/class/mtd/mtd7
ubi=sys/class/ubi/ubi1
vol=${ubi}_0
echo userdata >"$mtd/name"
echo 181403648 >"$mtd/offset"
echo 87031808 >"$mtd/size"
echo 131072 >"$mtd/erasesize"
echo 2048 >"$mtd/writesize"
echo 2 >sys/class/ubi/ubi0/mtd_num
mkdir "$ubi" "$vol"
echo 7 >"$ubi/mtd_num"
echo 1 >"$ubi/volumes_count"
echo 0 >"$ubi/ro_mode"
echo user_data >"$vol/name"
echo dynamic >"$vol/type"
echo 249:1 >"$vol/dev"
echo 0 >"$vol/upd_marker"
echo 0 >"$vol/corrupted"
touch dev/ubi_ctrl dev/ubi1_0

attempt() {
    local status=0
    : >calls
    PATH="$PWD/bin" /bin/sh init start || status=$?
    [[ $status == "$1" && $(<calls) == "$2" ]] || {
        echo "Unexpected init result ($status): $(<calls)" >&2
        exit 1
    }
}
reject_attribute() {
    local old
    old=$(<"$1")
    echo "$2" >"$1"
    attempt 1 ''
    echo "$old" >"$1"
}
mount='mount -o sync -t ubifs dev/ubi1_0 usr/data'
attach='attach -m 7 -d 1'
attempt 0 "$mount"
MOUNT_ERROR=1 attempt 1 "$mount"
MOUNTPOINT=0 attempt 1 ''
reject_attribute "$mtd/name" rootfs2
reject_attribute "$mtd/size" 0
reject_attribute "$ubi/volumes_count" 2
reject_attribute "$ubi/ro_mode" 1
rm "$ubi/ro_mode"
attempt 0 "$mount"
reject_attribute "$vol/dev" 250:1
reject_attribute "$vol/name" "sdcr-$(printf '%064d' 1)-user_data"
reject_attribute "$vol/name" other
reject_attribute "$vol/type" static
reject_attribute "$vol/upd_marker" 1
reject_attribute "$vol/corrupted" 1
reject_attribute sys/class/ubi/ubi0/mtd_num 7
mkdir attached
mv "$ubi" "$vol" attached/
ATTACH_ERROR=1 attempt 1 "$attach"
attempt 0 "$attach"$'\n'"$mount"
echo 'Non-destructive userdata startup passed'
