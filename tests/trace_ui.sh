#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Booted as a RAM-only diagnostic with no userdata, updater or SD scripts.
# The production lock must refuse installation without UBIFS. Keep all
# output in tmpfs until the UI has stopped; unmount before showing green.
set -u
cd /tmp || exit 1
f=/dev/fb0
color() {
    cmd_fb clear "$f" color="$1"
    cmd_fb display "$f"
}
cmd_fb enable "$f"
echo 25 >/sys/class/backlight/backlight/brightness
color ff182342
{
    echo 'Recovery startup: diagnostic boot, userdata deliberately offline'
    (cd /module_driver && sh driver_default_init_script.sh)
    cmd_fb info "$f"
    ls -l /dev/fb* /dev/input/* /dev/mmcblk* /dev/sd* /sys/class/backlight/*/brightness
    grep -E '^N:|^H:' /proc/bus/input/devices
    if grep -q ' /usr/data ' /proc/mounts; then
        echo 'Unexpected userdata mount; refusing to start'
    else
        LD_PRELOAD=/tmp/trace_ui.so /etc/init.d/S98FIIO_recovery start &
        pid=$!
        sleep 4
        if kill -0 "$pid" 2>/dev/null; then
            echo 'UI still running at 4s'
            kill -KILL "$pid"
        fi
        wait "$pid"
        echo "UI exit=$?"
    fi
    dmesg | grep -iE 'squashfs|framebuffer|gpio|fb0|input:|lcd|recovery-ui|fault|segmentation|unaligned|bus error|illegal instruction'
} >startup.log 2>&1
mkdir -p card
for card in /dev/mmcblk0p1 /dev/sda1; do
    [ -b "$card" ] || continue
    for fs in exfat vfat ext4 ntfs; do
        mount -t "$fs" -o nodev,nosuid,noexec "$card" card || continue
        out=$(mktemp card/disc-startup-XXXXXX) || { umount card; break; }
        if cat startup.log >"$out" && sync && cmp startup.log "$out" && umount card; then
            exit 0
        fi
        umount card || exit 1
        break
    done
done
exit 1
