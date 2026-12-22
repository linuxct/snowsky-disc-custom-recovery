#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
exec python3 -I -B "$(dirname "$0")/rescue.py" "$@"
