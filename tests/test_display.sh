#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# The 2.73 Recovery kernel has no brightness attribute or /dev/input.
# Give QEMU only the packaged root, a backing file for fb0 and GPIO pins.
set -euo pipefail
build=$(realpath "$2")
tmp=$(mktemp -d "$build/replay.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
unsquashfs -no-progress -d "$tmp/root" "$1" lib usr/lib usr/share/disc-recovery usr/bin/recovery-ui >/dev/null
cd "$tmp"
mkdir -p root/{dev,proc,sys,tmp} dev proc sys/class/gpio work/.build/recovery
echo 'root=/dev/mtdblock_bbt_ro4 rootfstype=squashfs ro' >proc/cmdline
touch sys/class/gpio/{export,unexport}
for pin in 45 46 47 159; do
    gpio=sys/class/gpio/gpio$pin
    mkdir "$gpio"
    touch "$gpio/direction"
    echo 1 >"$gpio/value"
done
truncate -s 1555200 dev/fb0
run=(bwrap --die-with-parent --unshare-all --clearenv --ro-bind "$tmp/root" /
     --bind "$tmp/dev" /dev --bind "$tmp/sys" /sys --ro-bind "$tmp/proc" /proc
     --bind "$tmp/work" /tmp --chdir /tmp --ro-bind "$(command -v qemu-mipsel-static)" /tmp/qemu
     --ro-bind "$build/test_menu" /tmp/test_menu --ro-bind "$build/test_fb.so" /tmp/test_fb.so
     /tmp/qemu -cpu P5600 -E LD_PRELOAD=/tmp/test_fb.so)
echo 'QEMU linux-user: DISC Recovery framebuffer and GPIO replay (not a kernel boot)'
# The optional contact sheet also traverses every menu and saves each frame.
menu_timeout=20
if [[ ${3:-} == --review ]]; then menu_timeout=60; fi
timeout "$menu_timeout" "${run[@]}" /tmp/test_menu "${@:3}"
mv work/.build/recovery/*.bgra "$build/"
truncate -s 1036800 padding
cat work/.build/recovery/startup.raw padding >expected
first_frame() {
    truncate -s 0 dev/fb0
    truncate -s 1555200 dev/fb0
    timeout 20 "${run[@]}" -E STOP_AT_FRAME=1 /usr/bin/recovery-ui
    cmp expected dev/fb0
}
first_frame
# An unavailable key must display a lock screen instead of entering a job.
rm sys/class/gpio/gpio47/value
truncate -s 0 dev/fb0
truncate -s 1555200 dev/fb0
rc=0
timeout 20 "${run[@]}" /usr/bin/recovery-ui 2>buttons.log || rc=$?
[[ $rc == 1 ]] && grep -q 'Cannot initialize DISC recovery buttons' buttons.log || { cat buttons.log; exit 1; }
head -c 518400 dev/fb0 >"$build/buttons.raw"
if cmp -sn 518400 padding dev/fb0 || cmp -sn 518400 expected dev/fb0; then
    echo 'Missing-button warning was not rendered' >&2
    exit 1
fi
echo 1 >sys/class/gpio/gpio47/value
# Kernels that expose brightness may still allow the adjustment.
# An unavailable POWER pin must not lock the player out of the three main keys.
rm sys/class/gpio/gpio159/value
mkdir -p sys/class/backlight/backlight
touch sys/class/backlight/backlight/brightness
first_frame
[[ $(<sys/class/backlight/backlight/brightness) == 25 ]]
echo 'Packaged MIPS UI: exact first frame with and without backlight, button lockout, untouched inactive pages passed'
