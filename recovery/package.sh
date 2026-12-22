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
# Extract and rebuild in one fakeroot session to preserve this OTA's owners,
# modes and special files rather than recreating a list from an older image.
(umask 000; unsquashfs -no-progress -strict-errors -f -d "$root" "$stock" >/dev/null)
for dir in bin dev tmp etc etc/init.d usr usr/bin usr/share; do
    [[ -d $root/$dir && ! -L $root/$dir ]] || { echo "Unsafe Recovery directory: $dir" >&2; exit 1; }
done
for dest in .oldroot .sdcr-ram etc/fiio-recovery-stock usr/bin/recovery-ui usr/share/disc-recovery; do
    [[ ! -e $root/$dest && ! -L $root/$dest ]] || { echo "Not stock Recovery: $dest already exists" >&2; exit 1; }
done
# Only replace a recognized BusyBox startup hook. A missing or second
# updater could leave the device running the vendor updater alongside us.
hook=$root/etc/init.d/S98FIIO_recovery
for file in "$root"/etc/{inittab,init.d/rcS,init.d/S??*} "$root/usr/bin/recovery"; do
    [[ -f $file && ! -L $file ]] || { echo "Unsupported startup file: $file" >&2; exit 1; }
done
if [[ $(readlink "$root/linuxrc") != bin/busybox || $(readlink "$root/bin/cp") != busybox ||
      ! -x $root/bin/busybox || ! -f $root/bin/busybox || -L $root/bin/busybox ||
      ! -f $root/etc/init.d/S21mount_ubifs ||
      ! -x $hook || ! -x $root/usr/bin/recovery || ! -x $root/etc/init.d/rcS ]] ||
    ! grep -Eq '^::sysinit:/etc/init.d/rcS[[:space:]]*$' "$root/etc/inittab" ||
    ! grep -Fq '/etc/init.d/S??*' "$root/etc/init.d/rcS" ||
    [[ $(grep -El '^[[:space:]]*(exec[[:space:]]+)?(/usr/bin/)?recovery([[:space:]]|$)' "$root"/etc/init.d/S??*) != "$hook" ]]; then
    echo 'Unsupported Recovery startup layout' >&2
    exit 1
fi
rm "$root/linuxrc"
install -m755 "$build/linuxrc" "$root/linuxrc"
mv "$hook" "$root/etc/fiio-recovery-stock"
install -m755 recovery/S21mount_ubifs recovery/S98FIIO_recovery "$root/etc/init.d/"
install -m755 "$build/recovery-ui" "$root/usr/bin/"
share=$root/usr/share/disc-recovery
install -d "$share"
install -m644 "$build"/nunito/{Nunito-*.ttf,OFL.txt} "$sdk/freetype/FTL.TXT" "$share/"
install -m644 "$sdk/lvgl/LICENSE" "$share/LVGL.txt"
install -m644 "$sdk/lv_drivers/LICENSE" "$share/lv_drivers.txt"
install -m644 .build/engine/LICENSE "$share/AGPL-3.0.txt"
install -m644 .build/lzo-2.10/COPYING "$share/miniLZO.txt"
mksquashfs "$root" "$out.part" -comp lzo -b 131072 -noappend -no-progress >/dev/null
[[ $(stat -c %s "$out.part") -le $((24 * 1024 * 1024)) ]] || { echo 'Recovery exceeds safe size' >&2; exit 1; }
for file in linuxrc etc/init.d/{S21mount_ubifs,S98FIIO_recovery} etc/fiio-recovery-stock usr/bin/recovery-ui usr/share/disc-recovery/Nunito-{550,750}.ttf; do
    unsquashfs -cat "$out.part" "$file" | cmp - "$root/$file"
done
mv "$out.part" "$out"
sha256sum "$out" | tee "$build/recovery.sha256"
