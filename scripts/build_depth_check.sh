#!/usr/bin/env bash
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
#
# Build displayxr-depth-check on its own, in a few seconds, without configuring
# the runtime: the tool is the runtime's reference code plus a command line, and
# all of it is plain C. The CMake target of the same name builds the same
# sources (src/xrt/targets/depth_check/CMakeLists.txt); keep the two lists equal.
#
#   ./scripts/build_depth_check.sh [output-dir]      # default: build-depth-check/
#
# Then: build-depth-check/displayxr-depth-check --help
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${1:-$ROOT/build-depth-check}"
CC="${CC:-cc}"
mkdir -p "$OUT"

SRC=(
	src/xrt/targets/depth_check/dc_main.c
	src/xrt/targets/depth_check/dc_io.c
	src/xrt/targets/depth_check/dc_mesh.c
	src/xrt/targets/depth_check/dc_vectors.c
	src/xrt/auxiliary/util/u_lift_autoconv.c
	src/xrt/auxiliary/util/u_stereo_auto.c
	src/xrt/auxiliary/util/u_stereo_comfort.c
	src/xrt/auxiliary/util/u_conv_viewsyn.c
	src/xrt/conversion/conv_policy.c
	src/external/cjson/cjson/cJSON.c
)

cd "$ROOT"
# conv_policy.c also holds the viewpoint policy, which needs the view-math
# library the CMake build fetches. The tool calls none of it, so the linker
# drops those functions instead of this script building that library.
case "$(uname -s)" in
Darwin) STRIP=(-Wl,-dead_strip) ;;
*) STRIP=(-ffunction-sections -Wl,--gc-sections) ;;
esac

"$CC" -std=c11 -O2 -Wall -Wextra -Wno-unused-parameter "${STRIP[@]}" \
	-Isrc/xrt/include -Isrc/xrt/auxiliary -Isrc/xrt/conversion \
	-Isrc/external/cjson -Isrc/external/stb \
	"${SRC[@]}" -lm -o "$OUT/displayxr-depth-check"

echo "$OUT/displayxr-depth-check"
"$OUT/displayxr-depth-check" vectors --check tests/vectors/depth_vectors.json
