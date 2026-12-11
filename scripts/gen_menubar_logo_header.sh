#!/usr/bin/env bash
# Copyright 2026, DisplayXR
# SPDX-License-Identifier: BSL-1.0
#
# Regenerate src/xrt/ipc/server/displayxr_logo_white_png.h, the macOS menu-bar
# status-item icon (#61), from assets/displayxr_white.png: downscale to 44 px
# tall (22 pt @2x) with sips, then embed the PNG bytes with xxd -i.
#
# macOS only (sips). Run from anywhere after the brand mark changes:
#   ./scripts/gen_menubar_logo_header.sh
#
# (The D3D11 service's logo, displayxr_logo_data.h, needs no step like this:
# its byte array is generated at build time by embed_binary.cmake.)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/assets/displayxr_white.png"
OUT="$ROOT/src/xrt/ipc/server/displayxr_logo_white_png.h"
SYM=displayxr_logo_white_png

command -v sips >/dev/null || { echo "error: sips not found (macOS only)" >&2; exit 1; }
command -v xxd >/dev/null || { echo "error: xxd not found" >&2; exit 1; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
sips --resampleHeight 44 "$SRC" --out "$WORK/$SYM.png" >/dev/null

{
	cat <<'EOF'
// Copyright 2026, DisplayXR
// SPDX-License-Identifier: BSL-1.0
// Generated from assets/displayxr_white.png (downscaled to 44px tall for the
// macOS menu-bar status item, #61) by scripts/gen_menubar_logo_header.sh.
// Do not edit by hand: change the asset and rerun the script.
#pragma once
EOF
	(cd "$WORK" && xxd -i -n "$SYM" "$SYM.png") |
		sed -e 's/^unsigned char /static const unsigned char /' \
		    -e 's/^unsigned int /static const unsigned int /'
} >"$OUT"

echo "wrote $OUT ($(stat -f %z "$WORK/$SYM.png") bytes PNG)"
