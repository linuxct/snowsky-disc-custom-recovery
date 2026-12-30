#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Only called from the verified RAM archive. Use the installed read-only
# drivers and libraries, but overlay the packaged UI, launcher and fonts.
# No SD mount, UBI attach, install requests or simulated device ioctls.
set -eu
cd /tmp
grep -q ' /tmp tmpfs ' /proc/mounts
if grep -q ' /usr/data ' /proc/mounts; then exit 1; fi
(cd /module_driver && sh driver_default_init_script.sh)
# Stock SquashFS lacks the individual SDCR mount points. Bind the existing
# parent directories and keep cmd_fb available for the failure screen.
mount -o bind /tmp/usr/share /usr/share
mkdir -p .build/recovery
./test_menu
cp -p /usr/bin/cmd_fb /tmp/usr/bin/
mount -o bind /tmp/usr/bin /usr/bin
# Only run the archived launcher, never the installed FiiO updater.
# The real binary must show Recovery locked / Userdata not mounted.
/tmp/etc/init.d/S98FIIO_recovery start
exit 1
