#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Trusted CI builds only. Keep captures outside the Git tree.
set -euo pipefail
umask 077
dec="$RUNNER_TEMP/stock-20251219.bin"
mar="$RUNNER_TEMP/stock-20260327.bin"
jul="$RUNNER_TEMP/stock-20260724.bin"
printf %s "${FACTORY_SPL:?Missing December factory SPL}" | base64 -d | gzip -dc > "$dec"
printf %s "${FACTORY_SPL_JULY:?Missing July factory SPL}" | base64 -d | gzip -dc > "$jul"
# Issue #9. Pin both the archive and (via identities.py) the full image.
curl --retry 4 -fsSL --proto '=https' --max-filesize 11605 \
    https://github.com/user-attachments/files/37056034/spl-20260327.zip -o "$mar.zip"
echo "1ef40c1245cce04b4a61ea1b4ee2f2344f3708865c8ae9002115d10d1044c647  $mar.zip" | sha256sum -c -
unzip -p "$mar.zip" spl-20260327.bin > "$mar"
make .build/spl/custom-spl-patch.bin
python3 spl/identities.py "$dec" "$mar" "$jul"
printf 'SPL_STOCK_DEC=%s\nSPL_STOCK_MAR=%s\nSPL_STOCK=%s\n' "$dec" "$mar" "$jul" >> "$GITHUB_ENV"
