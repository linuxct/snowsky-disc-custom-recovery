#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
stock=$1
out=$2
build=.build/recovery
sdk=.build/fiio-sdk/third_party
root=$(mktemp -d "$build/root.XXXXXXXX")
trap 'rm -rf "$root"; rm -f "$out.part"' EXIT
# Preserve the stock service, module, BusyBox and mount layout. Never call
# the original service automatically, not even if recovery-ui fails to load.
(umask 000; unsquashfs -no-progress -f -d "$root" "$stock" >/dev/null)
mv "$root/etc/init.d/S98FIIO_recovery" "$root/etc/fiio-recovery-stock"
install -m755 recovery/S98FIIO_recovery "$root/etc/init.d/"
install -m755 "$build/recovery-ui" "$root/usr/bin/"
share=$root/usr/share/disc-recovery
install -d "$share"
install -m644 "$build"/nunito/{Nunito-*.ttf,OFL.txt} "$sdk/freetype/FTL.TXT" "$share/"
install -m644 "$sdk/lvgl/LICENSE" "$share/LVGL.txt"
install -m644 "$sdk/lv_drivers/LICENSE" "$share/lv_drivers.txt"
install -m644 .build/engine/LICENSE "$share/AGPL-3.0.txt"
install -m644 .build/lzo-2.10/COPYING "$share/miniLZO.txt"
mksquashfs "$root" "$out.part" -comp lzo -b 131072 -noappend -no-progress -all-root \
    -root-mode 755 -pseudo-override -p 'run/dbus m 755 1001 1001' -p 'var/www m 755 33 33' \
    -p 'bin/busybox m 4755 0 0' -p 'usr/libexec/dbus-daemon-launch-helper m 4755 0 0' >/dev/null
[[ $(stat -c %s "$out.part") -le $((24 * 1024 * 1024)) ]] || { echo 'Recovery exceeds safe size' >&2; exit 1; }
for file in etc/init.d/S98FIIO_recovery usr/bin/recovery-ui usr/share/disc-recovery/Nunito-{550,750}.ttf; do
    unsquashfs -cat "$out.part" "$file" | cmp - "$root/$file"
done
mv "$out.part" "$out"
sha256sum "$out" | tee "$build/recovery.sha256"
