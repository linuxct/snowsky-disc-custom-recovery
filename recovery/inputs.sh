#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail

checkout() {
    local dest=$1 repo=$2 rev=$3
    if [[ ! -d $dest/.git ]]; then
        git init -q "$dest"
        git -C "$dest" remote add origin "https://github.com/$repo.git"
    fi
    if [[ $(git -C "$dest" rev-parse --verify HEAD 2>/dev/null || :) != "$rev" ]]; then
        git -C "$dest" fetch -q --depth=1 origin "$rev"
        git -C "$dest" checkout -q --detach "$rev"
    fi
    git -C "$dest" diff --quiet HEAD -- || { echo "Modified dependency: $dest" >&2; exit 1; }
}

checkout .build/fiio-sdk GoldMinerFangFish/snowsky_disc_third_party_application 6289c1dde513f51773eb4c9e9f6382515e772755
# Pin the archive's manifest parser and chunk verifier, not its firmware.
checkout .build/firmware-archive linuxct/snowsky-disc-firmware-archive 74e5a396e4f9549690f649af49b3f7007b913ab1
# Export only the non-graphical transaction engine. No working tree dependency.
engine=c93ba7c1116e319a62e290a0f5a0bf74de455f50
checkout .build/installer-source linuxct/snowsky-disc-custom-firmware-installer-applet "$engine"
mkdir -p .build/engine
git -C .build/installer-source archive "$engine" -- LICENSE session.{c,h} nand.{c,h} device.{c,h} \
    gpio.{c,h} squash.c image.h tests | tar xf - -C .build/engine
# The standalone installer supplies its own per-build stock identity.
sed -i 's/Not stock recovery 18/Stock Recovery mismatch/;s/stock_v18=/stock_match=/' .build/engine/session.c

# Both Linux environments use the same physical SPL reader and SFC profile
# checks. Don't pull in the applet's UI or change the transaction engine.
readers=e4993b37ad9590e6b08427256486b825f25cc1b5
if ! git -C .build/installer-source cat-file -e "$readers^{commit}" 2>/dev/null; then
    git -C .build/installer-source fetch -q --depth=1 origin "$readers"
fi
git -C .build/installer-source archive "$readers" -- src/{spl-read,nand-profile}.h |
    tar xf - --strip-components=1 -C .build/engine

fonts=ba5b6e57f9ba58c967fbe54dafb5eaa12fcc77c9
mkdir -p .build/recovery/nunito
cd .build/recovery/nunito
while read -r sha name remote; do
    if [[ ! -f $name ]]; then
        curl -fsSL "https://raw.githubusercontent.com/google/fonts/$fonts/ofl/nunito/$remote" -o "$name.part"
        echo "$sha  $name.part" | sha256sum -c -
        mv "$name.part" "$name"
    fi
    echo "$sha  $name" | sha256sum -c -
done <<'FONTS'
bb55a5ca5c2042335b3991af27c4d0705d0ef41cac6164ac737fd8f2a1e85207 Nunito.ttf Nunito%5Bwght%5D.ttf
580df76c95a1ec5ab878ceb25bb3d85c6a076804e9c970c8c6972aea775fdf65 OFL.txt OFL.txt
FONTS
for w in 550 750; do
    fonttools varLib.instancer Nunito.ttf wght=$w --no-recalc-timestamp -q -o "Nunito-$w.ttf"
done
