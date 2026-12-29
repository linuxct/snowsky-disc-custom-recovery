#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Trusted CI builds only. Neither input is copied into the Git tree.
set -euo pipefail
umask 077
dec="$RUNNER_TEMP/stock-20251219.bin"
jul="$RUNNER_TEMP/stock-20260724.bin"
printf %s "${FACTORY_SPL:?Missing December factory SPL}" | base64 -d | gzip -dc > "$dec"
printf %s "${FACTORY_SPL_JULY:?Missing July factory SPL}" | base64 -d | gzip -dc > "$jul"
make .build/spl/custom-spl-patch.bin
python3 spl/identities.py "$dec" "$jul"
printf 'SPL_STOCK_DEC=%s\nSPL_STOCK=%s\n' "$dec" "$jul" >> "$GITHUB_ENV"
