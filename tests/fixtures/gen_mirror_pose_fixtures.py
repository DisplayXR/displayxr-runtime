#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Regenerate tests/fixtures/mirror_pose/*.json for tests_mirror_pose.

    python3 tests/fixtures/gen_mirror_pose_fixtures.py

The files are observation files of the mirror pattern calibration
(docs/specs/runtime/tracking-provider-discovery.md section 6), written by the
ray-tracing simulator tools/tracking_rig/mirror_sim.py. Every value in them is
made up for the simulation; none is a measurement of a real camera or display.
The simulator is seeded, so this script rewrites the same bytes (numpy's
default_rng is stable across the versions tried, 1.26 and 2.x; if a newer one
changes the stream, the tests' tolerances still hold but the files change).

Each file keeps a short "truth" block for the test to score against. The
solver and the reader never read it (a test strips it and compares).

Needs numpy.
"""

import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools", "tracking_rig"))

import mirror_sim as ms  # noqa: E402

OUT = os.path.join(HERE, "mirror_pose")


def ideal_rig():
    """The solver's own model: thin mirror, radial k1 only, no noise, everything seen that is in view."""
    rig = ms.default_rig()
    rig["lens"].update(fx=985.0, fy=985.0, cx=640.0, cy=360.0, k=[0.071, 0.0, 0.0], p=[0.0, 0.0])
    rig["mirror"]["thickness_m"] = 0.0
    rig["noise_px"] = 0.0
    rig["miss_prob"] = 0.0
    rig["tremor"]["enabled"] = False
    rig["rolling_shutter"]["enabled"] = False
    return rig


def rich_rig(noise_px=None, glass_mm=None, panel_error=0.0):
    """The simulator's default: thick glass, Brown-Conrady lens, tremor, rolling shutter, misses."""
    rig = ms.default_rig()
    if noise_px is not None:
        rig["noise_px"] = noise_px
    if glass_mm is not None:
        rig["mirror"]["thickness_m"] = glass_mm * 1e-3
    rig["panel_error"] = panel_error
    return rig


def write(name, doc, command):
    ms.validate(doc)
    doc = dict(doc)
    doc["generator"] = "tests/fixtures/gen_mirror_pose_fixtures.py: " + command
    t = doc["truth"]
    doc["truth"] = {"note": t["note"], "camera_pose": t["camera_pose"], "intrinsics": t["intrinsics"],
                    "display": t["display"], "glass": t["glass"], "noise_px": t["noise_px"]}
    views = doc.pop("views")
    truth = doc.pop("truth")
    lines = [json.dumps(doc, separators=(",", ":"))[:-1] + ',"views":[']
    lines += [json.dumps(v, separators=(",", ":")) + ("," if i + 1 < len(views) else "") for i, v in enumerate(views)]
    lines.append('],"truth":' + json.dumps(truth, separators=(",", ":")) + "}")
    path = os.path.join(OUT, name)
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")
    with open(path) as f:
        ms.validate(json.load(f))
    print("%-22s %2d views, %6d bytes" % (name, len(views), os.path.getsize(path)))


def main():
    os.makedirs(OUT, exist_ok=True)
    write("ideal.json", ms.simulate(ideal_rig(), seed=1), "ideal_rig(), seed=1")
    write("default_seed1.json", ms.simulate(rich_rig(), seed=1),
          "rich_rig(), seed=1 (= mirror_sim.py --out f --seed 1)")
    write("noisy_glass_panel.json", ms.simulate(rich_rig(noise_px=0.3, glass_mm=5.0, panel_error=0.015), seed=7),
          "rich_rig(noise_px=0.3, glass_mm=5, panel_error=0.015), seed=7 "
          "(= mirror_sim.py --out f --seed 7 --noise-px 0.3 --glass-mm 5 --panel-error 0.015)")
    write("low_tilt.json", ms.simulate(rich_rig(), seed=1, tilt_deg=2.0),
          "rich_rig(), seed=1, tilt_deg=2 (= mirror_sim.py --out f --seed 1 --tilt-deg 2)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
