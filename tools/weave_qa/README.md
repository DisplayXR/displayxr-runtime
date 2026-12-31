# Weave QA

Checks that the 3D weave is right, as a viewer's two eyes would see it, with no person in
front of the panel. A stereo camera (Acer SpatialLabs Eyes) stands in for the viewer, Leia
SR's eye tracker is pointed at the camera's lenses instead of a face, and the panel shows
test patterns through DisplayXR. Each lens should see only its own view. The tool measures
how much of the other view leaks in (crosstalk), per lens and per colour, and whether the
eyes are swapped.

```
python tools/weave_qa/weave_qa.py --ffmpeg C:\path\to\ffmpeg.exe
python tools/weave_qa/weave_qa.py --positioner grbl:COM5 --grbl-axes x=X --home \
                                  --positions "x=-150;x=0;x=150"
```

Exit code 0 = pass, 1 = fail (crosstalk above `--max-crosstalk`, 15 % by default, eyes
swapped, or no separation), 2 = could not run. Everything is written under
`%TEMP%\weave_qa\<time>\`: the patterns, the camera frames per position, a `report.json`
per position and an overall `report.json`.

A live run writes about 44 GB of camera frames an hour, so for a rig that runs all day:
- `--keep-frames auto|all|failed|none` (live runs). `auto`, the default, keeps the frames of
  `--repeat`, `--distances-cm` and live runs of 300 s or more only when the run fails, and keeps
  them all for a single shorter run. The reports, charts and CSVs are kept in every case.
- `--keep-runs N` (default 30): at start, all but the newest N folders in `%TEMP%\weave_qa` are
  deleted, never one another weave_qa is still writing, or one changed in the last hour.
  `0` keeps everything.

## What a run does

1. `pattern.py` makes two side-by-side images, A and B. Each eye has ArUco markers in the
   corners (so the camera can find the screen) and four rows: lit for the left eye, black,
   lit for the right eye, lit for both (the reference). A swaps which rows are left and
   right in B.
2. `leiasr_target.py` sets `[Service] tracking_target = stereo_camera` with a
   `tracking_target_until` deadline in the device's `config\sr_config.ini`, then waits
   until `config\tracking_target.status` says the tracker has switched. At the end, even
   after an error, it puts those two keys back as they were (or removes them) and leaves
   anything else changed during the run alone. If this process dies, the tracker goes
   back to faces by itself at the deadline. A status file whose `pid` is not a running
   `SREyeTracker.exe` is left over from an older tracker and the run stops. With several SR
   devices it uses the one whose tracker is live; if it cannot tell, pass `--sr-device SERIAL`.
3. `cube_handle_d3d11_win` shows A and B in turn, full screen, one half per view
   (`DISPLAYXR_WEAVE_PATTERN`, `test_apps/common/weave_pattern_test.h`).
4. For each camera position, `positioner.py` moves the camera, then the run waits for the
   tracker and weave to settle, captures frames (`capture.py`) and analyses them
   (`analyse.py`). The analysis calibrates the camera from each frame's own reference row,
   so the camera's exposure and gamma do not matter.

## What the machine needs

- **Leia SR with live tracking-target switching**: LeiaInc/LeiaSR#948, and the system
  environment variable `LEIASR_LIVE_TRACKING_TARGET=1`, set once, then one restart of the
  SR Eye Tracker. Without it the tool stops with that message and changes nothing. Setting
  it up is the only step that needs admin rights; the runs themselves need none.
  On a tracker with independent targets (LeiaSR `feat/independent-tracking-targets`: its
  status file has `face=` / `stereo_camera=`), a run also sets `face_tracking = off` and
  `stereo_camera_tracking = on` for its duration, so "Track faces" in the Dashboard cannot
  make the tracker follow the operator; all of them are put back afterwards.
- **The stereo camera**, switched on and connected for data (DirectShow name
  `SpatialLabs Eyes`; `--camera` for another), facing the panel at about viewing distance.
- **ffmpeg** (`--ffmpeg`, `WEAVE_QA_FFMPEG` or PATH), Python 3 with `opencv-python` (4.7 or
  newer, for `cv2.aruco`), `numpy`, `matplotlib` and `Pillow`, and `pyserial` for a GRBL
  positioner.
- **Optional, for live runs: an NVIDIA GPU** with `pip install cupy-cuda12x
  nvidia-nvimgcodec-cu12`. The frame analysis then runs on the GPU (JPEG decode, marker
  tracking, warp and sums), about 10 ms a frame, so `--live` keeps up with the camera's
  30 fps. `--live` needs them: without them, or with `WEAVE_QA_GPU=0`, it stops at once
  with a message. `--sweep`
  (analysed after the recording) runs without them, or with `WEAVE_QA_GPU=0`, on the CPU.
- **Optional: `native\build.bat`** builds `wqa_native.dll` (MSVC) for the per-frame math
  that is left on the CPU. Without it a numpy fallback is used (`WEAVE_QA_NATIVE=0` forces
  the fallback).
- **The test app**: `scripts\build_windows.bat test-apps`. `--runtime-json` runs it against
  a dev runtime instead of the installed one.

## Moving the camera

Positions are in millimetres in the display's frame: x to the right, y up, z out of the
screen, with the origin at the screen centre. `positioner.py` is the Python API:
`move_to(x=, y=, z=)`, `home()`, `close()`.

| `--positioner` | moves the camera with |
|---|---|
| `none` | nothing: one position, wherever the camera is |
| `manual` | you: it prints where to put the camera and waits for Enter |
| `sim` | nothing: it logs the moves (dry runs) |
| `grbl:COM5` | a GRBL 1.1 controller over USB serial (an Arduino with a CNC shield drives most stepper rails and XY gantries). `--grbl-axes x=X,z=Y` maps display axes to machine axes; `--grbl-origin` gives the display position of machine zero; `--home` runs `$H` first |

A robot arm is one more `Positioner` subclass with the same three methods.

## Calibrating the camera (once per camera)

```
python tools/weave_qa/weave_qa.py --calibrate --ffmpeg C:\path\to\ffmpeg.exe
```

Without a calibration, positions come from a focal length guessed from each recording, with
the principal point assumed in the middle and no lens distortion; the SpatialLabs Eyes' lenses
then read about 43 mm apart instead of about 63, and distances, heights and the guide's grid
are off by the same factor. `--calibrate` shows a ChArUco board (a chessboard with markers) in
both views, so the weave does not matter, and spoken cues give 14 poses (straight on, left,
right, up, down, closer, further, rolled, and the screen at each edge of the picture: left,
right, top, bottom). Hold the camera still for a second or two at each: only held-still frames
are used. `calib.py` fits each lens's focal length, principal point and distortion. A run places
each lens against the panel by itself, so the spacing it checks is the one those per-view
placements give: the calibration measures it the same way, view by view. A good fit is saved to
`%LOCALAPPDATA%\DisplayXR\weave_qa\camera_calib.json` and every later sweep, live run and
report uses it (`--calib FILE` for another file, `--no-calib` for the old estimate). A fit
with problems is not saved: fit error over 1 px, too few views, a spacing outside 50-80 mm or
varying more than 1.5 mm view to view, or lenses disagreeing on distance by more than 4 %.

Two things warn without blocking. A stereo fit error over 1.5 px: the joint two-lens fit, which
a run never uses. A real SpatialLabs Eyes recording (12-07) gave 4 px there while the per-view
spacing held at 64.3 +/- 0.5 mm. And a screen that stayed near the middle of the picture (its
centre moved over less than 35 % of the width or 25 % of the height), which leaves the focal
length and distortion loosely pinned: record again with the screen right at each edge.

Each report says which it used. With a calibration, the lens spacing measured during the run
is checked against the calibrated one; a gap over 10 % means another camera or another panel
size than the one calibrated. `python tools/weave_qa/calib.py --selftest` renders a simulated
stereo camera with known lenses at the cued poses and checks they read back.

## Sweep: move the camera by hand while it records

```
python tools/weave_qa/weave_qa.py --sweep --ffmpeg C:\path\to\ffmpeg.exe
```

No positions to hit. After a beep the tool records (4 s by default: one pass right, one back, `--sweep SECONDS` for
another length) while someone moves the camera in front of the panel, about 50-60 cm away (a
left-to-right pass in about 2 s, then back); two beeps mean stop, and the panel and the
tracker are given back at once. The A/B patterns swap 4 times a second, so every 0.5 s window
has both, and `sweep.py` gives each window its crosstalk per lens. Where the camera was comes
from the pictures: the corner markers give each lens's pose relative to the screen
(`solvePnP`; the focal length is estimated from the recording itself), using the panel size
(`--panel-mm`, default 344.2x193.6) and the side-by-side squeeze (`--squeeze`, 2 for the
SpatialLabs Eyes). The measured lens separation (about 61 mm on the Eyes) is a free check
on that geometry.

Output in `<out>\sweep\`: `sweep_report.json` (every window: time, camera x/y/z in mm,
crosstalk L and R; the worst window; the x range covered) and `sweep.png` (crosstalk over
time and by camera position). Pass = the worst window is under `--max-crosstalk` and no
window has the eyes swapped. Moving too fast blurs frames and shows up as crosstalk; so
does a tracker that cannot keep up, which is the point of testing while moving.

`python tools/weave_qa/sweep.py --selftest` renders a simulated camera on a known path (with a
bad zone on the right) and checks that the path, the lens separation, the distance and the
bad zone read back.

## Browser windows: is every window right? (window_check.py)

```
python tools/weave_qa/window_check.py --browser "C:\...\chrome.exe" --ffmpeg C:\path\to\ffmpeg.exe
python tools/weave_qa/window_check.py --selftest     # no hardware
python tools/weave_qa/window_check.py --restore      # after a run that was killed
```

Opens 1, 2 and 4 windows of the DisplayXR Browser (`--windows`), in a throwaway profile, on a test
page that shows red to the left eye and blue to the right one. The left lens has to see red and the
right one blue in all parts of every window: placed, moved, resized, zoomed and after 35 s without
input. Each window has its own markers and colour swatches, so the camera finds it by itself and
nothing depends on the camera's exposure.

| Pass | Who draws red / blue | A failure means |
|---|---|---|
| content | the web page | page, browser, runtime or weave |
| pattern | LeiaSR (`[Weaver] pattern = 1`), over a grey page | weave, tracking or lens |

The run starts with three windows that are wrong on purpose (eyes swapped, same picture for both
eyes, no 3D) and a grey page without the pattern. If the camera does not report exactly those, the run
is INVALID (exit 2). It is also INVALID, and never a pass, when a window could not be judged: not found
by the camera, or too bright for it.

Before the first control the page is made as bright as the camera can take, and the level is in the
report. LeiaSR's pattern is always full red and blue. If that is too bright, the run stops and says so;
`--skip-pattern` then judges the page pass alone and says that too. Any key, mouse or touch during the
run makes it INVALID. `window_report.json` is written after every step.

- `--expect front`: for a browser that has only one window in 3D at a time. Each window comes to the
  front once; that one has to be right and the others flat.
- `--browser-arg=...` adds a switch to the browser; `--runtime-json` lets it use a runtime that is not
  installed. Settings of the DisplayXR service have to be in the service's own environment.
- `--warmup SECONDS`: wait after every page change, because the lens can show mixed views for a while
  after it switched to 3D. Every run also measures that start, from 60 s in 2D (`--rest`), and prints
  after how many seconds the picture was clean. Not clean within the warmup is INVALID.
  Older panels (the DS1 and the ConceptD 7 laptop) need 20 to 25 s to switch fully from 2D to 3D. That
  is the lens, not a fault in the weave: use `--warmup 30` there and judge nothing earlier. 10 s back in
  2D is enough to start it over; a lens that was on before the app opened shows a clean picture at once. Newer
  displays (such as the Odyssey 3D) don't have this: a mixed picture at the start there is a fault.
- `--gate COMMAND` runs before and after every capture and ends the run when it does not exit 0, for
  example a check that the tracker still follows the camera.

The pattern is a device-wide LeiaSR setting: every 3D app on the PC turns red / blue meanwhile. It
is put back at the end, or with `--restore`. `--screen-off` adds a screen-off step; do not use it on
a PC with Modern Standby. The verdict is about left, right and mixed views per part of a window. It
says nothing about comfort, picture quality, or delay while the head moves.

## Before a run: the pre-flight check

```
python tools/weave_qa/weave_qa.py --check --ffmpeg C:\path\to\ffmpeg.exe
```

Every past panel run that was wasted failed on something that takes seconds to check, but the
problem only showed up after the tracker switch, the app start and a full recording. So every
run with the real camera first checks, in about 5 s:

| check | fails when | what it says to do |
|---|---|---|
| the stereo camera streams | the Eyes are not connected, or send under 25 frames a second for 3 s | switch them on, replug, charge |
| SR and the runtime answer | `displayxr-cli selftest` fails, or does not answer in 20 s (SR hung) | reboot; restart the SR service after an install |
| the SR tracker's camera | `products\D1\ft_user.ini` is all zero bytes, or the newest Eye Tracker log says "No data arrived" | copy the ini back from the installer; restart the tracker |
| the 3D panel is the main display | the app would open on the laptop screen | make the panel the main display, or turn the laptop screen off |

`--check` runs these alone (exit 0 ready, 2 not). A failed check stops the run with exit 2
before the tracker is switched; `--no-preflight` skips them. In a `--repeat` or
`--distances-cm` series the camera and SR are checked again before each run, and the series
stops at the first failure instead of failing every run left. The check that failed is in
the run's `report.json` (`cannot_run`).

**The start gate (`--live`).** A live run does not start recording at once. The guide steers
the camera to `--target-cm`, at the screen's centre (within 6 cm of its height and 5 cm of
its middle). Recording starts when the camera has been there, reading 3D in both lenses, for
2 s; it then runs for the full `--live` seconds, and the frames before it are dropped. The
gate stops the run, with the reason, when:

- the screen is never seen for 8 s (a hung app, or the camera pointed elsewhere);
- the weave stays 2D for 15 s (the tracker is not following the camera);
- room light reflects on the screen in 40 % of lens frames for 3 s (`--mask-reflections`
  accepts it instead);
- the pattern is too dark to read for 6 s (it says `--levels normal`, or to close the blind);
- the camera is not in place within `--place-timeout` (60 s; it says where the camera was).

The gate is on with the real camera and off with `--sim` (`--start-gate on|off` to choose).

**What a run is on.** Every run's `report.json` has `context`: the runtime, LeiaSR plug-in
and SR tracker versions, the SR device serial, the panel's screen, `--panel-id` and `--note`
(e.g. `--note "blind closed, lamp off"`). It also has the pre-flight results and the start
gate's reading (how long placing took, the most reflection seen). The run page shows them in
one line under its title.

## Live runs and the guide

```
python tools/weave_qa/weave_qa.py --live 60 --guide --ffmpeg C:\path\to\ffmpeg.exe
```

`--live SECONDS` analyses the camera as it records (needs the GPU path above) and prints a
line every 0.25 s. `--guide` draws a short strip over the QA app, kept clear of the
pattern: crosstalk per lens for the last half second with bars against the limit, the
weave's state (3D ok, high crosstalk, 2D, eyes swapped), the camera's distance, the worst
reading so far, and a coverage grid (2 cm columns across, 5 cm rows near to far) that fills
in as the camera covers the space in front of the screen. Spoken cues ("closer", "go left",
"target done"; `--no-speak` to silence) lead the sweep until the target band
(`--target-cm`, 45 by default, where the SpatialLabs Eyes are sharp) is covered. A missing
number says why ("no clean read", "A only"), so a gap is never read as a bad weave.
`--guide-pass height|lag` runs the passes `measure.py` needs (below); `--guide-video` saves
the strips with the run. `--replay DIR` feeds recorded or simulated frames instead of the
camera (`--guide-no-windows --guide-dump DIR` for a dry run with no panel).

`--target d3d11|d3d12|vk|d3d11-ipc` picks which cube app shows the pattern (`--app-dir` for
the build folder, `--app` for any other pattern-mode app).

## Repeatability: the same sweep several times

```
python tools/weave_qa/weave_qa.py --live 60 --guide --repeat 5 --ffmpeg C:\path\to\ffmpeg.exe
```

`--repeat N` (with `--sweep` or `--live`) runs the same thing N times into one series folder,
with a spoken "run 2 of 5" and a pause between runs (`--repeat-gap`, 10 s) to get the camera
back to the start. `series.py` then writes `series.html` and `series.json`: every run's median
crosstalk per lens, a high reading (the 90th percentile of the worse lens over the half-second
windows, because the single worst window is one moment and jumps from run to run), the share
of time in 3D ok / high crosstalk / 2D / eyes swapped, pass or fail, and where the camera was.
The verdict is REPEATABLE when the medians stay within 3 points of each other, the high
readings within 6, the share of 2D within 15 % of the time, and every run gets the same pass
or fail. Runs at distances more than 60 mm apart get a note, because a spread may then come
from the distance and not the weave. `python tools/weave_qa/series.py RUN_DIR ...` summarises
any runs after the fact.

## Distances: near, design distance and far

```
python tools/weave_qa/weave_qa.py --live 45 --guide --distances-cm 35,55,80 --ffmpeg C:\path\to\ffmpeg.exe
```

`--distances-cm` (with `--sweep` or `--live`) runs the same thing at each distance, near to
far, each in its own `d_<cm>cm` folder. Before each one it says "distance 2 of 3: 55
centimetres" and pauses (`--repeat-gap`), and with `--guide` the live guide steers to that
distance (`--tolerance-cm` as usual). With `--repeat N` each distance gets N runs and its
own repeatability page. `distances.py` then writes `distances.html` and `distances.json`, with
one column per distance: median crosstalk per lens, the high reading, the share of time 3D ok,
too high, 2D or swapped, where the camera really was, and pass or fail. The verdict is PASS
when every distance passed and every run's median camera distance was within the tolerance;
FAIL names the distances that failed; INCOMPLETE means a run was off its distance, so its
numbers belong to another distance. A worse-lens median that changes by more than 3 points
across distances gets a note. `python tools/weave_qa/distances.py ROOT` summarises after the
fact. `--baseline` does not combine with it yet.

## Brightness stability: the white from frame to frame

Every sweep also reports how much the white changes from one camera frame to the next, per
lens: the frame-to-frame rms of the reference row's light (the row lit in both views, so it is
the white), with its 95th percentile, largest step, and the rms per half second by camera
position on the run page. It shows a correction that pumps brightness as the head moves.

The camera's response curve is unknown and its exposure cannot be locked, so the number does
not trust either. Each frame's reference greys and black row calibrate the camera, and the next
frame's reference row is read through that calibration: under a camera that did not change in
1/30 s, a panel that got 2 % brighter reads as +2 %. Auto-exposure moves slowly, so it shows as
drift, not as frame-to-frame steps. Frames more than 1.5 frame times apart are not paired.

It is shown, not judged: no limit is agreed yet. It is in the verdict line (`white frame to
frame rms L x % R y %`), on the run page, and as a row of the repeatability and distances
pages. On the simulated camera a steady panel reads 0.13-0.14 % (the noise floor); a 4 % ripple
with position (`sim.py selftest pump`) reads 0.96 % against a true 0.98 %. A weave that leaks
also changes the white (the other view adds its copy of the row), so crossing a bad zone shows
here too.

## Reports and optional filters

Every `--sweep` and `--live` run ends with `report.html` in its folder (problem frames with
the tracking overlay, the overlay video, crosstalk against time, position and speed, a
drawing of the screen from above and the front coloured by what the weave did, and the
camera positions on the same drawing), and an `index.html` across runs. `--no-report`
skips it.

Two filters are off by default. With either on, the run is reported twice (`report\` and
`report_filtered\`, plus `compare.html`), so a filter can never hide a result:

- `--reject-blur [0.25]` drops frames whose markers are smeared by fast motion. On the runs
  so far, blur did not drive crosstalk; it only costs readings.
- `--mask-reflections` corrects a pattern segment where a room light reflects on the black
  row (the reflection lifts black and hides crosstalk). The correction depends on how the
  black level is fitted; a run with the room light off is the check.

Without `--mask-reflections`, a run where at least 40 % of lens frames show a reflection ends
its summary with a WARNING (the verdict is unchanged): crosstalk reads low there. On the
simulated camera a lit room read 0.2 % for a true 2.5 % and passed. Turn the light off, or
rerun with `--mask-reflections`.

## Room light on / off: checking the reflection correction

```
python tools/weave_qa/weave_qa.py --live 60 --guide --light-pair --ffmpeg C:\path\to\ffmpeg.exe
```

`--light-pair` runs the same sweep twice: first with the room light on, then off. It asks for
the switch, by voice and in the terminal, and waits for Enter. With the light off there is no
reflection to correct, so that run is the reference. `lightpair.py` reads both runs raw and
with the reflection correction and writes `light.html` / `light.json`. Per lens it says
whether the correction lands on the reference (RIGHT), helps but not fully, or makes it worse
(WRONG), and whether it changes the light-off run, which would mean it corrects reflections
that are not there. Readings are compared in 40 mm camera-x bins both runs covered. The black
row's level confirms the light really changed (ON / OFF of at least 1.25); otherwise the
result says so. `python tools/weave_qa/lightpair.py --selftest` checks a simulated pair with a
known leak.

## Regression baseline: did a new build make it worse?

```
python tools/weave_qa/weave_qa.py --live 60 --guide --repeat 5 --save-baseline sr-1.39 --ffmpeg ...
python tools/weave_qa/weave_qa.py --live 60 --guide --repeat 5 --baseline sr-1.39 --ffmpeg ...
```

`--save-baseline NAME` stores a run or a `--repeat` series in
`%LOCALAPPDATA%\DisplayXR\weave_qa\baselines\NAME.json`. It records the measures from
`series.py` and what made them: the DisplayXR runtime version (or the dev runtime's JSON), the
display plug-in's version, the SR eye tracker's version, the test target and the camera
calibration. `--baseline NAME` compares a new run or series with it and writes
`baseline_NAME.html` / `.json` next to the run. Each measure (median crosstalk per lens, the
high reading, time in 3D ok / 2D / eyes swapped) is judged worse, same or better against a
tolerance that is never below run-to-run noise: the repeatability rule's allowed spread, or the
spread actually seen on either side when it was a series. A run at another camera distance,
another target, or with calibration on one side only gets a note. The exit code is 1 when a
measure got worse. `python tools/weave_qa/baseline.py save|compare|list` works on finished
runs.

## Compare any two runs (compare.py)

```
python tools/weave_qa/compare.py RUN_BEFORE RUN_AFTER [--out DIR]
```

The baseline comparison without saving a baseline first, for bisecting builds: the same
measures, tolerances and notes, and each side's versions, panel and note from its own run
record. Either side may be a `--repeat` series. Writes `compare_<A>_vs_<B>.html` / `.json`;
the exit code is 1 when a measure got worse.

## Raw numbers as CSV (export.py)

Every sweep and live run now also writes, next to `sweep_report.json`:

| File | One row per |
|---|---|
| `sweep_windows.csv` | half-second window: time, camera position (display mm), how far it moved, the window's state (ok / high / 2d / swapped / unread), crosstalk per lens, the white's frame-to-frame rms, and crosstalk per grey step and colour for each lens |
| `sweep_positions.csv` | camera place: X in 50 mm bands by distance in 100 mm bands, median and 90th percentile per lens, windows (crosstalk windows only) |
| `sweep_segments.csv` | grey step or colour: median and 90th percentile per lens over the run |

The per-step numbers are also in the report as `by_segment`, so a correction tuned at one
grey level that misses another shows up. `python tools/weave_qa/export.py RUN` rebuilds the
CSVs for any recorded run.

## Saved settings (settings.py)

```
python tools/weave_qa/weave_qa.py --live 60 --guide --ffmpeg C:\tools\ffmpeg.exe --panel-id p15-a --save-settings desk
python tools/weave_qa/weave_qa.py --settings desk            # same flags; anything typed still wins
python tools/weave_qa/settings.py list | show NAME | delete NAME
```

Only flags that differ from the defaults are kept, never the per-run ones (`--out`, `--note`,
`--replay`, `--baseline`, ...). They live in `%LOCALAPPDATA%\DisplayXR\weave_qa\settings\`.

## Old against new correction (paired.py)

```
python tools/weave_qa/paired.py RUN [--states "0:old,5:new,10:old"] [--settle-s 0.5] [--match-mm 25]
```

For one run with the correction toggled old / new while it records (the hot key). Each new
window is paired with the old window nearest to it in camera position, the windows within
`--settle-s` of a switch are left out, and the per-pair difference (new - old, per lens and per
grey step and colour) gets a 95 % interval taken over switch periods, not single pairs
(neighbouring windows overlap and drift together; at least 10 pairs from 2 periods). The
`state_log.json` must say which clock its times are on (`"clock": "analysed" | "recording" |
"epoch"`). A noise floor (the larger of
`--floor-pp` and what old-against-old pairs from different old periods move by) separates
"no change" from a real one: better / worse / no change / not sure. The timeline comes from
`--states`, a `state_log.json` in the run, or a simulated run's truth. Writes `paired.html` /
`.json`. The simulator has `correction-half` (the leak halves while "new" is on) and
`correction-none` (the null check) to try it without the hot key.

## More measurements (measure.py)

Every run's report ends with five more findings, worked out from the same frames
(`measure.py`, no picture work). Each one says when the run cannot answer it, and which pass
would:

| # | Finding | What it needs |
|---|---|---|
| 1 | **Tracking lag**: how far the weave trails a moving camera (ms), with a resampled range, and the eye error that causes at the run's typical speed. | Quick sideways moves and holds: `--guide --guide-pass lag` (cues "quick move" / "hold", 12 stops). A smooth hand sweep cannot tell lags apart and is reported as not measurable. |
| 2 | **Sweet spot**: extra crosstalk against eye error (mm), and the crosstalk with the camera still. Unsigned: a two-view weave leaks the same whichever way the eye drifts. | A well-measured lag (pass 1). Which side the weave sits on needs the tracked position nudged on purpose. |
| 3 | **Where 3D works in space**: a side view (distance x height), and per distance and height band the x range that stayed 3D. | Height: `--guide-pass height` (grid across x height, cues "now higher" / "now lower"). Distance: `--guide-rows all`. |
| 4 | **2D <-> 3D switches**: each stretch of 2D, how long it lasted, how fast the change was, and how long the camera had been still before 3D came back. | Any run with 2D in it. |
| 5 | **Across the screen**: crosstalk per grey step (left to right) and per row (upper vs lower middle). | Left/right: `--levels dim-mix` (the same greys in an order unrelated to position; with `dim` they brighten left to right, so position and brightness cannot be told apart). |

## No hardware: the simulated camera (sim.py)

```
python tools/weave_qa/sim.py list
python tools/weave_qa/sim.py selftest                       # good, bad-right, flat, swapped
python tools/weave_qa/sim.py selftest good bad-right lag flat swapped still pump calib repeat distances light-pair baseline
python tools/weave_qa/weave_qa.py --sim bad-right --sweep 16 --no-report    # one run, by hand
python tools/weave_qa/sim.py check <run folder>
```

`sim.py` renders what the SpatialLabs Eyes would send (both lenses side by side, 3840x2160
MJPEG at 30 fps) for a known camera path and a known weave, and writes the truth next to the
video (`<video>.truth.json`). Scenarios: a clean weave, a bad zone, a weave that lags the
camera, a stretch of 2D, swapped eyes, panel brightness that pumps with position, room light on / off, a still camera, and the
calibration board at the cued poses. `weave_qa.py --sim SCENARIO` plays it as the camera
through the real pipeline: no app, no tracker switch, no sound. `--calibrate`, `--repeat`
(each run its own camera noise, no wait), `--light-pair` (light-on, then light-off, no Enter)
and `--save-baseline` / `--baseline` (kept apart, under `baselines\sim\`) all run on it.
`--sim-switch` keeps the real tracker switch around the simulated capture: the installed
SR tracker goes to the camera alone for the run and back, which tests a new LeiaSR build's
switching with no camera (`sim.py selftest tracker-switch` checks the status during the run,
the return to faces, and that `sr_config.ini` is byte-identical afterwards). The
`follows-face` scenario shows what a run reports when the tracker follows a face instead of
the camera (crosstalk rising away from the face). `sim.py check` compares what the run
reported with the truth. `selftest` runs the list, checks
each run, and writes `selftest.html` (`sim_report.py`): per case the checks, the key numbers, the
measured crosstalk against the truth, and a rendered frame.

## Tests

- `python3 scripts/tests/test_weave_qa.py`: the ini edit, the switch against a fake
  tracker, GRBL G-code against a fake serial port, and (when numpy and OpenCV are
  installed; skipped otherwise, as on the lint runner) sweep geometry, the live guide, the
  native math, the reflection fit, the measurements, the camera calibration, repeatability,
  the light on/off check and the baseline comparison.
- `python tools/weave_qa/analyse.py --selftest [--levels dim|normal]`: a fake camera with
  known leaks (none, 10 %, 2D, swapped) must be read back correctly.
