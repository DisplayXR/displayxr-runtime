# weave_windows_d3d11_win

Several woven windows from one process and one session: the test client for the
`XR_DXR_weave` v27 window objects (ADR-067, #3059). It opens the windows, moves them by a
script, checks what each one reports and shows, and ends with an exit code. Nobody has to
be at the machine, but it needs a signed-in desktop.

## Running it

```bat
scripts\build_windows.bat test-apps

REM The service reads its own environment: stop it and start it with the feature on.
set DXR_WEAVE_MULTI_WINDOW=1
_package\bin\displayxr-service.exe

REM Another, non-elevated prompt:
set XR_RUNTIME_JSON=<repo>\build\Release\openxr_displayxr-dev.json
test_apps\build\bin\weave_windows_d3d11_win.exe --scenario=all --log=out.jsonl
echo %ERRORLEVEL%
```

Without a 3D display, use sim_display in 3D (`displayxr-cli dp set sim-display START_3D 1`
before the service starts). The client sets `XRT_FORCE_MODE=ipc` for itself when it is not set. `--help` lists the options.

| Exit code | Meaning |
|---|---|
| 0 | Every expectation held, in the mode `--expect` asked for (default `windows`). |
| 1 | An expectation failed: the `fail` lines say which window, in which step, and why. Also a lost session, or ESC. |
| 2 | No runtime, service or session, or bad arguments. |
| 3 | Everything passed, but in the other mode. Today's service gives this: `mode: fallback`. |

**Fallback.** When the runtime is older than v27 or `xrCreateWeaveWindowDXR` reports
`XR_ERROR_FEATURE_UNSUPPORTED`, the client logs `"event":"mode","mode":"fallback"`, binds
window 1 as the session's one implicit window and runs the same script. Window 1 has to be
woven wherever the script leaves it visible; the others have to stay flat. Use
`--expect=fallback` to make that a pass.

## The picture

The 3D area is white in the left view and black in the right one. Two patches are the same
in both views: the upper one has the window's colour and number, the lower one a colour that
changes with every step. The client reads its back buffer on a window's first frame, whenever
it changes between woven and flat, and at the end of every step. It fails when a window shows
another window's patch (wrong output), an earlier step's patch (old output), or, for a flat
window, anything but one view. A display processor that changes colours needs `--pixels=off`.

A window that is not `WOVEN` keeps its import of the woven output and does not show it: the
runtime hands the handles out once per allocation, not again after a flat spell.

## Scenarios

A step passes when every window has been in its expected state for `--hold-ms`, within
`--settle-ms`. A window that a step is not about must not change at all: not its state, not
its `geometryGeneration`.

| Scenario | Steps | Expected |
|---|---|---|
| `tile` | `--windows` windows side by side | all `WOVEN` |
| `move` | window 2 is dragged | 2 `WOVEN` with a new generation |
| `resize` | window 1 grows in a drag, then shrinks at once | 1 `WOVEN` at the new size, new generation |
| `overlap` | 2 half over 1; 2 covers 1; 2 away | `WOVEN`; 1 `FLAT_HIDDEN` (`WOVEN` passes with a note, unless `--strict-cover`); `WOVEN` |
| `minimise` | 1 minimised, restored | 1 `FLAT_HIDDEN`, then `WOVEN` |
| `reopen` | OS window 2 closed; its object destroyed; a new window 2 | `FLAT_GONE`; a submit for the old object reports `XR_ERROR_HANDLE_INVALID`; `WOVEN` |
| `empty` | 2 submits `rectCount` 0, then its 3D area again | `FLAT_EMPTY`, then `WOVEN` |
| `flat` | 2D strip in 1; all of 1 is 2D; sticky screen regions over 2; cleared | all `WOVEN`: 2D areas change the mask, never the pixels |
| `limit` | 8 windows; a ninth; one closed and the ninth tried again | the ninth create reports `XR_ERROR_LIMIT_REACHED` and it stays flat; then it is `WOVEN` |
| `close-first` | window 1, which the session was created with, closes | the others stay `WOVEN` |
| `hold` | tiled windows for `--seconds`, not part of `all` | for looking at a display |

The client cannot see the mask that the display processor gets, nor which eye sees what.

## The log

One JSON object per line, `event` first, `t_ms` in milliseconds since the start:
`start`, `mode`, `step`, `create`, `destroy`, `state` (every state change), `generation`,
`first_woven` (`ms_since_create`), `pixels`, `note`, `fail`, `step_window` (state, generation
and slowest submit of a window in a step), `step_end`, `window` (totals: submits, average and
slowest submit, frames per state) and `result`.

The script, the expectations and the pixel check are in `weave_windows_scenario.h`, without
any Windows code; `tests/tests_weave_windows_scenario.cpp` runs them on every platform
against a model of the service and against broken variants of it.
