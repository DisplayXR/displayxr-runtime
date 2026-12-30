# tools/tracking_rig

Developer tools for viewer-tracking providers. Not shipped, not built by CMake.

| File | What it does |
|---|---|
| `rig_feed.py`, `provider_host.py`, `measure.py`, `tracking_accuracy.py` | A simulated viewer with known positions, and the accuracy score of a tracker against it (`scripts/tests/test_tracking_rig.py`) |
| `mirror_sim.py` | Simulated **mirror pattern calibration**: writes the observation files the solver (`displayxr-cli tracking calibrate mirror solve`) is tested against |
| `mirror_capture/` | macOS: one guided **mirror pattern calibration** run with the computer's own screen and built-in camera |
| `gen_mirror_markers.py` | Generates the marker set (`src/xrt/auxiliary/math/m_mirror_marker_table.h`); `--check` compares |
| `mirror_render.c`, `.h` | Ray-traced camera pictures of the pattern in a mirror, for the tests and `mirror_capture --dry-run` |

## mirror_sim.py

The mirror pattern calibration is specified in
[`docs/specs/runtime/tracking-provider-discovery.md`](../../docs/specs/runtime/tracking-provider-discovery.md)
§6, *Mirror pattern calibration*. This
tool writes observation files in the format that section defines, from a model that is
deliberately **not** the solver's:

- the mirror is **ray-traced** through a back-silvered glass plate (thickness and index, refraction
  in and out); the solver models a thin plane;
- the lens is Brown-Conrady with `k1, k2, k3, p1, p2` and `fx != fy`; the solver starts from
  `f, cx, cy, k1, k2`;
- corner noise; partial views (the mirror's edge, the picture's edge, random detector misses);
- a rolling shutter with hand tremor: each row is exposed at its own time while the mirror wobbles;
- a reported panel size that differs from the true one (`--panel-error`).

Every default value (panel, camera pose, lens, glass, noise, tremor) is **made up** for the
simulation. None is a measurement of a real camera, display or machine.

Needs Python 3 and numpy (no OpenCV).

```bash
python3 tools/tracking_rig/mirror_sim.py --self-test
python3 tools/tracking_rig/mirror_sim.py --out obs.json                 # 17 guided views, those with 6+ markers kept
python3 tools/tracking_rig/mirror_sim.py --out obs.json --seed 7 --noise-px 0.3 --panel-error 0.015
python3 tools/tracking_rig/mirror_sim.py --out low.json --tilt-deg 2    # a set with too little tilt
python3 tools/tracking_rig/mirror_sim.py --glass-report                 # thick glass against the best thin plane
```

Other switches: `--near-m`, `--far-m` (mirror distances), `--glass-mm`, `--no-tremor`,
`--global-shutter`, `--wall-mirror` (labels the set and turns tremor off).

The file's `truth` block (camera pose, the full lens, the true panel size, each view's mirror
planes, the rolling-shutter motion per view) is for scoring only; a solver must never read it.

Solve a file (the solver opens no camera and stores nothing):

```bash
displayxr-cli tracking calibrate mirror solve --in obs.json          # exit 0 passed, 2 refused
displayxr-cli tracking calibrate mirror solve --in obs.json --json   # pose, intrinsics, every gate
```

The observation files of the solver's tests (`tests/fixtures/mirror_pose/`) come from this tool:
`python3 tests/fixtures/gen_mirror_pose_fixtures.py` rewrites them, byte for byte.

`--self-test` checks, without writing anything outside a temporary directory:

- the reflection has determinant −1, and the **sign invariant** of the spec: with the camera on the
  top bezel and a mirror square on, the display's +X lands left of `cx` in the raw picture and a
  point above the camera above `cy`; the provider's pixel → direction gives the direction to the
  reflected point; every marker of a mirror view winds the opposite way from the pattern, and a
  direct view does not;
- the ray tracer with zero glass equals the thin mirror of the spec's model, and thick glass at
  near-normal incidence equals a thin plane near the silver's paraxial depth;
- a rolling shutter on a still mirror changes nothing; the same seed gives the same file; views are
  partial; the reported panel size differs from the truth when asked;
- a file round-trips through write → read, and the validator refuses a view in another stream mode
  and a pattern marker wound the wrong way.

## mirror_capture (macOS)

Shows the marker pattern full screen, watches it in a mirror you hold, says how to turn the mirror,
writes an observation file and solves it. It is built with the tests (`BUILD_TESTING`) and never
installed.

```bash
cmake --build build --target mirror_capture cli
build/tools/tracking_rig/mirror_capture/mirror_capture --out <dir>          # the real run
build/tools/tracking_rig/mirror_capture/mirror_capture --dry-run            # rendered pictures, no camera
build/tools/tracking_rig/mirror_capture/mirror_capture --dry-run --no-window
build/tools/tracking_rig/mirror_capture/mirror_capture --self-test
```

What you need: a flat **glass** mirror, 15 cm or larger. Press Space to start and hold the mirror 20
to 35 cm from the camera so that the camera sees the screen. Views are taken by themselves when you
hold still. Esc stops at any time.

The camera:

- only the one built into the computer; a phone, an external or a virtual camera is refused, and the
  microphone is never used;
- only for a display that does not track its viewer itself. The tool asks `displayxr-cli status`
  (`--cli <path>` names another one); without an answer it does not run;
- on only after you press Space, with "CAMERA ON" on the screen, and off on Esc, at the end, on any
  error, when another program comes to the front, and after `--max-seconds` (default 300);
- pictures stay in memory. Only marker corners are written, and there is no option to keep a picture.

The tool turns Center Stage off for itself. If that fails, or with Portrait, Studio Light or a video
background on, it refuses to run: they change the picture. If macOS does not say whether the focus is fixed, the file says `unknown`.

The tool also prints how large one square should be. Measure one with a ruler; if it differs, run
again with `--square-mm <measured>`. An observation file of a real run is a measurement of your
computer: do not commit it.
