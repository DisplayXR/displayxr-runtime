#!/usr/bin/env bash
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
#
# Replay the per-weave scan-out prediction trace of the Android present-owner
# weave route (setprop debug.dxr.weave_pf_trace 1) from a saved log: the scores
# the device had, the scores this checkout's predictors get on the same weaves,
# and how the landings were ordered.
#
#   adb logcat -d > weave.log && scripts/weave_pf_replay.sh weave.log
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
"${CXX:-c++}" -std=c++17 -O1 -I "$root/src/xrt/compositor" -o "$out/weave_pf_replay" "$root/tests/weave_pf_replay.cpp"
"$out/weave_pf_replay" "$@"
