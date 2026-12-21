#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Only called from the verified RAM archive. Use the installed read-only
# drivers and libraries, but overlay the packaged UI, launcher and fonts.
# No SD mount, UBI attach, install requests or simulated device ioctls.
set -eu
cd /tmp
[ -r /proc/mounts ] && ! grep -q ' /usr/data ' /proc/mounts || exit 1
(cd /module_driver && sh driver_default_init_script.sh)
for path in usr/bin/recovery-ui usr/share/disc-recovery etc/init.d/S98FIIO_recovery; do
    mount -o bind "/tmp/$path" "/$path"
done
mkdir -p .build/recovery
./test_menu
# The real binary must show Recovery locked / Userdata not mounted. There
# is no success exit: a return to the diagnostic shell is always a failure.
/etc/init.d/S98FIIO_recovery start
exit 1
