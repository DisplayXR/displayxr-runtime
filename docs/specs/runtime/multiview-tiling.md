---
status: Active
owner: David Fattal
updated: 2026-04-22
issues: [77]
code-paths: [src/xrt/compositor/, src/xrt/include/xrt/xrt_compositor.h]
---

# Multiview Tiling & Swapchain Model

## Context

The current rendering mode system uses `view_scale_x/y` as an overloaded concept -- it sizes viewports, derives tile layout implicitly (`cols = round(1/scale_x)`), and determines swapchain dimensions via a "min scale across modes" hack. Swapchain sizing is hardcoded to `display_pixel_width / 2` for stereo. This won't generalize to N-view displays (Looking Glass: 45 views, lightfield: 4-8 views).

**Goal:** Replace the ad-hoc approach with an explicit tiling model where:
1. The device provides per-mode `view_count` and `view_scale_x/y` (fraction of display per view)
2. The runtime computes optimal tile layout, per-view pixel dims, and atlas (swapchain) size
3. The app receives everything it needs -- no implicit derivation
4. Swapchain is created once at init (worst-case across all modes), never reallocated
5. GPU texture limits respected (near-square atlas)

**Key invariant:** `hmd->view_count` is fixed at init to `max(mode.view_count)` across all modes. Never mutated at runtime.

---

## Terminology: Display, Window, Canvas

Five spatial concepts matter for view sizing:

| Term | Definition |
|------|-----------|
| **Display** | The physical screen (e.g., 2240×1400 px, 0.304m × 0.190m) |
| **Window** | The app's OS window on the display (may be fullscreen or smaller) |
| **Canvas** | The sub-rect within the window where 3D content appears |
| **Swapchain** | Runtime-allocated GPU texture, worst-case sized at init |
| **Atlas** | The per-frame content region within the swapchain (tile_columns × view_width × tile_rows × view_height) |

**Key invariant:** View dimensions and Kooima screen size must be based on **canvas** dimensions, not display or window dimensions. This ensures correct aspect ratio and perspective geometry.

### Canvas for Each App Class

| Class | Canvas definition |
|-------|------------------|
| `_handle` (handle) | Canvas = window client area. The app provides a window via `XR_EXT_*_window_binding`; the entire client area is 3D content. |
| `_texture` (texture) | Canvas = window client area (full), or one 3D zone via `XR_DXR_display_zones`. The legacy output-rect setter that confined the canvas to a sub-rect was removed (ADR-031). |
| `_hosted` (hosted) | Canvas = window. The runtime owns the window, so the full window is 3D content. |

For `_handle` and `_hosted` apps, canvas and window dimensions typically match (or are trivially derived). For `_texture` apps, the canvas can be arbitrarily smaller than both the window and the display — this is the case that requires special handling.

> **Current limitation:** `u_tiling_compute_mode()` always uses display dimensions (`D_w`, `D_h`) as the base for view sizing. For `_texture` apps, these should be canvas dimensions instead. Similarly, Kooima projection in sim_display uses full display physical size (`hmd->display_width_m / display_height_m`) — this should be canvas physical size for `_texture` apps. See the code fix tracking issue for details.

---

## The Tiling Algorithm

Given per mode: N views, `view_scale_x`, `view_scale_y`, display `D_w x D_h`:

```
V_w = D_w * scale_x          // per-view width in pixels
V_h = D_h * scale_y          // per-view height in pixels
C = ceil(sqrt(N * V_h / V_w)) // tile columns (prefer wider atlas for landscape)
if C < 1 then C = 1
if C > N then C = N
R = ceil(N / C)                // tile rows
S_w = C * V_w                 // atlas width for this mode
S_h = R * V_h                 // atlas height for this mode
```

System swapchain (once at init): `max(S_w) x max(S_h)` across all modes.

View i viewport: `x = (i % C) * V_w`, `y = (i / C) * V_h`, size `V_w x V_h`.

### view_scale semantics

`view_scale_x/y` is the **fraction of display resolution** occupied by one view:
- **2D**: `view_scale_x=1.0, view_scale_y=1.0` -- single full-resolution view
- **Stereo**: `view_scale_x=0.5, view_scale_y=0.5` -- each view is half-width, half-height (quarter of display pixels)
- **N-view lightfield**: e.g. `view_scale_x=0.1, view_scale_y=0.1` -- each view is 10% of display in each dimension

The tiling algorithm uses `ceil` (not `round`) for the column count, which biases toward wider (more columns) layouts. This ensures stereo with 0.5x0.5 scale produces horizontal SBS (C=2, R=1) rather than vertical stacking.

### Worked examples

| Device | Mode | N | scale_x x scale_y | V_w x V_h | C x R | Atlas | Notes |
|--------|------|---|-------------------|---------|-------|-------|-------|
| sim_display (1920x1080) | 2D | 1 | 1.0x1.0 | 1920x1080 | 1x1 | 1920x1080 | |
| sim_display (1920x1080) | Stereo (anaglyph kind) | 2 | 0.5x0.5 | 960x540 | 2x1 | 1920x540 | SBS (horizontal) |
| sim_display (1920x1080) | Quad (quad kind) | 4 | 0.5x0.5 | 960x540 | 2x2 | 1920x1080 | 2x2 grid |
| Looking Glass (2560x1600) | Multi | 45 | 0.1x0.1 | 256x160 | 6x8 | 1536x1280 | Near-square, well under 4096 |
| Looking Glass (2560x1600) | 2D | 1 | 1.0x1.0 | 2560x1600 | 1x1 | 2560x1600 | |
| 4K 3D display (3840x2160) | 2D | 1 | 1.0x1.0 | 3840x2160 | 1x1 | 3840x2160 | |
| 4K 3D display (3840x2160) | Stereo | 2 | 0.5x0.5 | 1920x1080 | 2x1 | 3840x1080 | SBS (horizontal) |

System swapchain for sim_display: apps see two slots, 2D and the screen's 3D mode, but the
worst case is taken over the driver's **full declared list**
(ADR-066 (design PR #2792) C1.5): Same as
2D (1920x1080), Anaglyph / Interlaced / Blend (1920x540), Cropped SBS (960x1080), Squeezed SBS
(1920x1080), and Quad (1920x1080) when it is declared — **1920x1080** whichever 3D mode is
selected, so every live switch fits the swapchain already allocated. Since `XR_DXR_display_info`
v28 the worst case is app-visible (`XrDisplayRenderingWorstCaseDXR` on `XrSystemProperties`) and
taken over **every claimed screen's** list (ADR-047 Amendment 10; see *The view size follows the
window's screen* below).
System swapchain for Looking Glass: max(2560,1536) x max(1600,1280) = **2560x1600** (display res).
System swapchain for the 3840x2160 display: max(3840,3840) x max(2160,1080) = **3840x2160** (display res).

In all of these examples the 2D mode (1 view at full display) dominates and the N-view modes
tile smaller views that fit within. **That is a property of these tables, not a rule.** A
multiview quilt whose tiles add up to more than the panel (e.g. a 3x3 quilt at 0.5x0.5 is
1.5x the panel in each dimension) makes the 3D mode the worst case. Because only 2D and the
whole declared list is sized for (ADR-066 C1, which restored the pre-ADR-065 rule), such a
driver's runtime-side allocation is the largest over every entry it declares, and v28 states it to
apps (`maxAtlasWidthPixels` / `maxAtlasHeightPixels`; `maxImageRect*` covers the largest view).
An entry the driver lists as start-up-only
(`XRT_RENDERING_MODE_FLAG_START_UP_ONLY`) is outside the envelope and cannot be switched to live
(`applies: restart_app`), unless it is the screen's stored 3D-mode choice when the instance starts:
then it is declared for that instance, sizes the envelope, and it and every other entry switch
live for the instance's life.

---

## Implementation Status -- All Phases Complete

### Phase A + C: Tiling utility + all compositors + all DP interfaces

Commit `fc5f82ff1` + follow-up fixes (`febd2fd05`, `c4cd31b1e`, `735e6dfa8`, `91d32aff5`):

**`u_tiling.h` created** -- header-only C utility with:
- `u_tiling_compute_layout(N, V_w, V_h)` -> `(C, R)`
- `u_tiling_compute_mode(mode, D_w, D_h)` -> fills tile_columns/rows, view/atlas pixel dims
- `u_tiling_compute_system_atlas(modes[], count)` -> `(max_atlas_w, max_atlas_h)`
- `u_tiling_view_origin(view_index, C, V_w, V_h)` -> `(x, y)`
- `u_tiling_can_zero_copy(view_count, rects, swapchain_dims, mode)` -- zero-copy eligibility check

**All display processor interfaces renamed `process_stereo` -> `process_atlas`** with generalized signatures:
- **Vulkan** (`xrt_display_processor`): `process_atlas(atlas_view, view_width, view_height, tile_columns, tile_rows, ...)`
- **D3D11** (`xrt_display_processor_d3d11`): `process_atlas(atlas_srv, view_width, view_height, tile_columns, tile_rows, ...)`
- **D3D12** (`xrt_display_processor_d3d12`): `process_atlas(atlas_texture_resource, atlas_srv_gpu_handle, ..., tile_columns, tile_rows, ...)`
- **OpenGL** (`xrt_display_processor_gl`): `process_atlas(atlas_texture, view_width, view_height, tile_columns, tile_rows, ...)`
- **Metal** (`xrt_display_processor_metal`): `process_atlas(atlas_texture, view_width, view_height, tile_columns, tile_rows, ...)`

**All compositors updated** (32 files, +1668 -1405 lines):
- Metal, GL, D3D11, D3D12, Vulkan native compositors: tile-aware viewport layout
- Multi-compositor: passes tile info through
- All sim_display and vendor display processor implementations: updated to `process_atlas` signature

### Phase B: Swapchain sizing

- `oxr_system.c`: `recommendedImageRectWidth = displayPixelWidth * view_scale_x`, `recommendedImageRectHeight = displayPixelHeight * view_scale_y`
- `recommended_view_scale_x = min(scaleX across all modes)` set in `target_instance.c` (the plug-in's own value wins when it reports one). It is the **display-level baseline** and is immutable after that: a mode change does not rewrite it — the active mode's scale is derived from `rendering_modes[active_rendering_mode_index]` via `xrt_device_get_active_mode_view_scale()`
- Apps compute swapchain size as `max(tileColumns[i] * scaleX[i] * displayPixelWidth)` across all modes for width, similar for height
- Legacy apps (no `XR_DXR_display_info`): max taken over modes 0 and 1 only; special compromise scale logic for `view_count == 2 && scaleX <= 0.5 && scaleY <= 0.5` -> uses 0.5x1.0
- Zero-copy passthrough: gated solely by `u_tiling_can_zero_copy()` — see [Zero-copy eligibility — the single rule](#zero-copy-eligibility--the-single-rule) for the normative contract

### Phase D: Extended `xrt_rendering_mode` struct

`xrt_rendering_mode` in `xrt_device.h` now has:
```c
// Driver-provided:
uint32_t tile_columns, tile_rows;
// Runtime-computed (u_tiling_compute_mode fills these):
uint32_t view_width_pixels, view_height_pixels;
uint32_t atlas_width_pixels, atlas_height_pixels;
```

### Phase E: Extension struct update

`XrDisplayRenderingModeInfoDXR` includes `tileColumns`, `tileRows`, `viewWidthPixels`, `viewHeightPixels`. Populated by `oxr_xrEnumerateDisplayRenderingModesDXR`.

### Phase F: Runtime init computation

In `target_instance.c`, after `display_pixel_width/height` are known:
```c
for (mi = 0; mi < head->rendering_mode_count; mi++)
    u_tiling_compute_mode(&head->rendering_modes[mi], display_pixel_width, display_pixel_height);
```

### Phase G: Test apps use tiling info

All test apps (macOS + Windows, handle/texture/hosted classes):
- Dynamic view count: `eyeCount = display3D ? modeViewCount : 1` (no cap at 2)
- Tile-aware viewports: `vpX = (eye % tileColumns) * renderW`, `vpY = (eye / tileColumns) * renderH`
- Dynamic `XrView` arrays (std::vector, not fixed [2])
- Swapchain sizing: `max(cols * scaleX * displayW)` across all modes
- HUD: dynamic `Eye[N]` display (replaces fixed "Eye L/R")
- `xrEndFrame` validation: accepts mode's view_count (not hardcoded 1-or-2)
- Direct mode keys gated for legacy apps (were 1/2/3; 0/1 since ADR-065, V toggles); HUD references removed

### Phase H: N=4 quad test mode

sim_display has a quad kind (4 views, 2x2 tiling; `OUTPUT=quad`, mode 1 since ADR-065). Verified working end-to-end with handle_metal_macos. `xrLocateViews` returns 4 views, apps render 4 viewports in 2x2 grid, display processor receives 2x2 atlas.

### Bug fixes during implementation

- **GL compositor 2D freeze**: zero-copy path skipped VAO binding (`glBindVertexArray`), causing `GL_INVALID_OPERATION` in OpenGL 3.3 core profile. Fixed by binding VAO before present section.
- **VK apps `XR_ERROR_SIZE_INSUFFICIENT`**: `XrView views[2]` too small for quad mode. Fixed to dynamic `std::vector<XrView>`.

---

## Verification

| Phase | Test | Status |
|-------|------|--------|
| A+C | All compositors render identically -- CI green | DONE |
| B | Swapchain sizes correct for all modes | DONE |
| D | Struct fields populated correctly at init | DONE |
| E | Extension enumeration returns new fields | DONE |
| F | Computed tiling logged at init | DONE |
| G | Test apps use new fields, correct visual output | DONE |
| H | N=4 mode renders 2x2 grid correctly | DONE |

## Current Code Patterns

All compositors use the general tiling model:
- **Atlas size**: `tile_columns * view_width` x `tile_rows * view_height`
- **Per-view X offset**: `(view_index % tile_columns) * view_width`
- **Per-view Y offset**: `(view_index / tile_columns) * view_height`
- **2D mode**: `tile_columns=1, tile_rows=1`, single view at full size
- **Stereo SBS**: `tile_columns=2, tile_rows=1` (from `view_scale 0.5x0.5` + ceil formula)
- **Quad**: `tile_columns=2, tile_rows=2` (from `view_scale 0.5x0.5`, 4 views)

No more stereo special case -- all view layouts handled through tiling.

### Tile origin: view 0 is the TOP-LEFT tile, as displayed (#1625)

The offsets above are **row-major from the top-left of the upright image** —
the picture as a human sees it on the panel or in a capture, not a texel
address in any one API:

> **View `i` occupies the tile at column `i % tile_columns` and row
> `i / tile_columns`, counting rows DOWNWARD from the TOP edge of the atlas
> as displayed. View 0 is the top-left tile. This holds on every backend and
> every platform.**

"As displayed" is the contract because it is the only statement that means the
same thing in five graphics APIs. D3D11, D3D12, Metal and Vulkan address texel
row 0 at the top, so for them the `Y offset` formula is literal: view `i`'s
tile starts at texel row `(i / tile_columns) * view_height`.

**OpenGL is the one API where it needs translating, and the translation is the
whole rule for a GL display processor.** A GL framebuffer's origin is the
**bottom**-left, so `v = 0` is the bottom of the atlas and rows run the other
way. Tile row `r` therefore occupies

```
v ∈ [1 − (r + 1)/tile_rows,  1 − r/tile_rows]
```

so a GL DP samples view `i` (row `r = i / tile_columns`) at

```
u = (local_u + (i % tile_columns)) / tile_columns
v = (local_v + (tile_rows − 1 − r)) / tile_rows
```

and the GL compositor places that tile with
`glViewport(x, (tile_rows − 1 − r) * view_height, …)`. Both halves are the
same statement and **must move together** — a GL compositor and a GL DP that
agree with each other but not with this rule look correct in isolation and
disagree with every other backend, which is exactly how #1625 went unnoticed
(everything is a no-op when `tile_rows == 1`, and no shipped vendor plug-in
publishes a mode with more than one tile row).

X never needs this treatment: no graphics API flips X, so
`(i % tile_columns) * view_width` is literal everywhere.

**Not covered by this rule: where the content region sits inside the
worst-case-sized swapchain.** "The content occupies the top-left corner of the
swapchain image"
([below](#per-frame-atlas-is-typically-smaller)) is an offset in each API's own
addressing — offset `(0, 0)` — which on GL is the geometric *bottom*-left. That
stays unobservable by construction: the compositor crops exactly that region
before the DP, and the atlas capture reads exactly that region, so no consumer
ever sees the padding. The tile order above is different precisely because a DP
*does* see it.

## Compositor-Side Contract: Swapchain → Crop → Display Processor

### Two Distinct Swapchains

The compositor sits between two separate swapchains — they are unrelated and serve different purposes:

| Swapchain | Created by | Size | Purpose |
|---|---|---|---|
| **App swapchain** | Runtime via `xrCreateSwapchain` | Fixed at init, worst-case across all modes | App renders atlas of tiled views into this |
| **Target swapchain** | Compositor at init (or app-provided window) | Window/display resolution | DP writes interlaced output here; compositor presents to display |

End-to-end pipeline:

```
App renders into app swapchain (fixed size, atlas of tiled views)
        ↓
Compositor reads atlas from app swapchain
Compositor crops to content dims (if smaller than swapchain)
        ↓
DP interlaces cropped atlas → target swapchain (window-sized)
        ↓
Compositor presents target swapchain to display
```

The app swapchain flows **into** the compositor; the target swapchain flows **out** to the display. They never share images.

### Swapchain images are worst-case sized

Swapchain images are runtime-allocated (via `xrCreateSwapchain`) and **fixed at init** to the worst-case dimensions across all rendering modes — the driver's full declared list, the envelope behind the two slots apps see (ADR-066 C1; nothing is ever rebuilt, ADR-010). Sizing call sites pass `u_device_rendering_modes_envelope_count(xdev)`, never `rendering_mode_count` (= 2):

```
swapchain_width  = max(tile_columns[i] * view_width[i])  across all modes i
swapchain_height = max(tile_rows[i] * view_height[i])    across all modes i
```

This is computed by `u_tiling_compute_system_atlas()`. On the shipping drivers the 2D mode (1 view at full display resolution) dominates, making the swapchain equal to the display resolution; a quilt larger than the panel would make the 3D mode the worst case instead (see the worked examples above).

The view size an app is told while it runs follows its window (`window × scale`), and is capped to what this swapchain holds in the active layout: a window larger than the display is advertised the mode's full-display view size, never more (`oxr_views_change_cap_to_swapchain()`).

### Per-frame atlas is typically smaller

Each frame, the app renders into a **content region** determined by the active rendering mode:

```
content_width  = tile_columns * view_width    (for active mode)
content_height = tile_rows * view_height      (for active mode)
```

In stereo mode (e.g., 2×1 tiles at half-height views), the content region is smaller than the swapchain. The content occupies the top-left corner of the swapchain image.

### Compositors must crop before passing to the DP (crop is the default; zero-copy is the exception)

The display processor (DP) has **no knowledge of swapchain dimensions** — it expects a texture whose dimensions match the content exactly. **Cropping to content is the mandatory default path; zero-copy is a narrow optimization, not the other way around.** Every compositor must:

1. Compute `content_w = tile_columns * view_width` and `content_h = tile_rows * view_height` for the **active** mode.
2. **Crop** the valid content region `(0, 0, content_w, content_h)` into a correctly-sized intermediate texture and pass that to the DP — **unless** the zero-copy predicate below is true.

This crop step is performed lazily — the intermediate texture is only created when content dims differ from the swapchain dims, and is recreated when content dims change (e.g., on mode switch).

#### Zero-copy eligibility — the single rule

Skipping the crop and handing the app's swapchain image straight to the DP is valid in **exactly one case**: the app's submitted layout **covers** the active mode's atlas **and** fills the swapchain. This is decided **solely** by the shared predicate `u_tiling_can_zero_copy()` (`auxiliary/util/u_tiling.h`), which requires **all** of:

- `submitted view_count >= mode->view_count` (the #542 divergence guard — a submission SHORTER than the mode must crop; zero-copy cannot re-tile it, and the per-view loops would read slots the app never wrote),
- `swapchain_w == mode->atlas_width_pixels && swapchain_h == mode->atlas_height_pixels`, and
- every **active** view's sub-rect matches its expected tile origin and size — the first `mode->view_count` of them.

**Why coverage, not equality (ADR-041).** The app's view count is fixed by the view configuration it began; the mode's tile count moves underneath it. A conformant app therefore submits its full located count and aliases the inactive tail `[active, located)` onto view 0's subimage. Those tail views carry no content the runtime reads, so they cannot disqualify the passthrough — and an equality test would have silently retired the *one shipping zero-copy case*: Windows Leia's worst-case-filling mode is the 1-view 2D one, which a `PRIMARY_STEREO` app now submits **two** views into. Requiring equality there would have moved full-screen 2D off zero-copy with no visible symptom other than the copy cost.

**No compositor may add its own zero-copy proxy** — not a view-count threshold, not coupling to the hardware 2D/3D flag, not a mode-index check. If the predicate is false, **crop**. A backend may bound-check that the layer carries at least `mode->view_count` views before reading them — that is a read bound, not an eligibility opinion. (Historically the D3D11 service path gated zero-copy on `proj_view_count > 1` coupled to `hardware_display_3d`; that ad-hoc proxy is the root of the #575 forced-IPC 2D left-shift and is removed in favour of this rule.)

##### Why it's a rare coincidence, and which mode triggers it

The swapchain is the **per-dimension worst case across all modes, assuming full-screen** (see [Swapchain images are worst-case sized](#swapchain-images-are-worst-case-sized)). So the per-frame content equals it **only when both** (a) the window is full-screen — a windowed app renders `view = window × scale`, strictly smaller than the `display × scale` envelope, so it *always* crops — **and** (b) the active mode hits the per-dim worst case in **both** width and height. Which mode (if any) qualifies is therefore **DP- and platform-specific**:

- **Windows Leia DP:** 2D = `1×1 @ 1.0×1.0`, 3D = `2×1 @ 0.5×0.5`. Envelope = `max(W, 2·0.5W) × max(H, 0.5H) = W × H`. The only mode filling it in both dims is **2D** (3D is half-height ⇒ `W × 0.5H`, always smaller ⇒ always crops). ⇒ zero-copy fires only for **full-screen 2D**.
- **Android Leia DP:** modes (e.g. 3D `0.75×0.75`) never reach the envelope ⇒ zero-copy **never** fires; it always crops.

See [ADR-030](../../adr/ADR-030-crop-before-dp-zero-copy-only-when-swapchain-equals-atlas.md) for the decision record.

### DP-side dimension guarantee

Because the compositor crops before calling the DP, **the atlas texture dimensions always match `tile_columns * view_width × tile_rows * view_height` exactly**. DP implementations can use `1.0 / tile_columns` and `1.0 / tile_rows` for UV scaling — there is no need to query actual texture dimensions or handle oversized textures.

### Why the DP can't just be told the content region

The DP's `process_atlas()` already receives `view_width`, `view_height`, `tile_columns`, `tile_rows` — but many DP implementations (e.g., a vendor's weaver) use the **texture dimensions** to set up their internal rendering pipeline. If the texture is larger than the content, the DP samples padding/garbage from the unused region.

---

## The view size follows the window's screen (ADR-047 Amendment 10)

Every claimed screen has its own rendering-mode table (`util/u_screen_modes.h`): the head device's
for the session screen, the owning plug-in's `get_rendering_modes_for_monitor` list for every other
one (a copy of the head's when the plug-in lists none), each with its own slot 1 picked by that
screen's 3D-mode choice. The registry is process-wide, published by the target layer on every
screen-table publish (`target_screen_modes_publish`) and re-read for choices at most once a second
(`u_screen_modes_refresh_choices`: the in-process `xrPollEvent`, the service's display worker, and
at once after `dp mode set`).

**The effective table** (`u_screen_modes_effective`, held per window by the segment manager in
`compositor/util/comp_segments_view_size.h`):

| window | what the app enumerates (per slot) |
|---|---|
| wholly on the session screen | the head device's table (the effective table is *invalid*) |
| wholly on screen S | S's entry: its view count, tiles, scale, name, lens state |
| straddling | layout (views, tiles, name, lens) of the covered entry with the most views the session can fill (majority breaks ties); scale = per-dimension max over the covered entries, in window axes (90°/270° screens swap their scales); clamped so `window × scale × tiles` fits the worst-case atlas |

A screen whose entry needs more views than one view set of the session carries counts as its 2D
entry (that screen shows the window flat). The covered set and the majority pass through
`u_screen_modes_dwell` first: a new set must hold 0.5 s; the majority moves only past a 20 %
margin of the window's on-screen area.

**The compositor follows the table it told the app.** vk_native and the Windows in-process D3D11 /
D3D12 / GL compositors overlay the effective slot's tiles and scale on the frame's mode
(`comp_segments_view_size_overlay_mode`), so the renderer's atlas layout and view size are the
app's; each **non-primary** segment's DP input is cropped as **its own screen's** entry for the
app's slot (`comp_segments_view_size_segment_grid`): a one-view entry gets the first view in one
tile, an entry the atlas cannot fill gets one tile and entry 0 (2D), otherwise the entry's own grid
filled with the session's first views. The DP is told which entry to draw through the
`set_output_entry` slot of its API's DP vtable (VK, D3D11, D3D12, GL; in its plug-in's per-monitor
numbering) before the `process_atlas` that hands it that grid. The primary segment keeps the session grid, which is the
head device's entry.

**Sizing over every screen.** The worst-case atlas and the largest per-view rect are the
per-dimension union over every sized screen's envelope (`u_screen_modes_union_atlas`), computed once
when the system's screens are first published and fixed for the instance (`xrt_system_compositor_info::atlas_width_pixels`
/ `worst_view_width_pixels`). `DXR_SIZE_EXCLUDE_SCREENS=<key>[;<key>...]` leaves screens out. A
screen claimed later that does not fit is clamped and resampled (`applies: restart_app`).

Built and verified for in-process Vulkan on desktop Linux (X11 and native Wayland). The D3D11,
D3D12, GL and Metal segment managers and the service weave engine still crop every segment as the
session's grid and report no effective table (the session screen's table stands).

## Multi-screen segments: a screen's lens wish follows coverage

A window spanning screens is cropped and woven per screen, one DP per screen (ADR-047,
`docs/architecture/comp-segments.md`). The 2D/3D wish each screen's DP is sent follows the
segment table, not the session alone (#2247): **a screen's DP wishes the session's mode
while the window covers that screen, and 2D once the window has been wholly off it for the
window-handle hand-off's dwell (0.5 s); covered again, the session's mode is re-sent at
once** — coverage is `comp_segments_screen_covered()`, the dead band
`comp_segments_cover_dwell` (a lens switch is a physical toggle, so a drag across a seam must
not flap it; the plug-in's own 2D dwell is the vendor's safety net, not this rule). That holds for
the session's own DP on the primary screen too (the in-process D3D11, D3D12, Vulkan and
OpenGL compositors and the #918 Vulkan/D3D12 split gate every request to it, and re-send the
session's mode when the window returns), and for a segment DP kept alive by the lifecycle's
hysteresis or by the window handle (ADR-047 Amendment 2) after the window left its screen.
An empty table carries no coverage and leaves every wish at the session's mode, and a window
wholly on one screen covers only that screen, so the single-screen path is unchanged. Not
yet: the service's shared panel DP and the multi-client union ("no 3D client covers this
screen"), and the Metal session DP — their segment DPs already follow the rule.

## Shell Mode: Two-Stage Atlas Pipeline

The single-stage pipeline above (app swapchain → crop → DP) describes the
in-process compositor case. **Shell mode adds a second stage** because
the multi-compositor must compose N per-client atlases into a single
combined display atlas with per-window slot rects:

```
App N renders into its app swapchain (fixed size, atlas of tiled views)
        ↓ Stage 1: per-client compositor_layer_commit
        ↓   - reads app's submitted sub.rect
        ↓   - blits into per-client atlas at slot stride =
        ↓     atlas_width / tile_columns (atlas-derived, NOT sys->view_width)
        ↓   - stamps content_view_w/h on the multi-comp slot
Per-client atlas N (atlas-derived-stride tiles, content top-left in each slot)
        ↓ Stage 2: multi_compositor_render
        ↓   - reads cvw bytes per tile from each per-client atlas
        ↓   - shader-blits to per-window slot rect in combined atlas
        ↓   - applies window pose, focus glow, chrome, layout transforms
Combined atlas (window-laid-out, tile_columns × tile_rows tile grid)
        ↓ Stage 3: service_crop_atlas_for_dp + DP
        ↓   - crops to active mode's content region
        ↓   - DP weaves to display
Display
```

### The coupled atlas-stride invariant

Three callsites have a **shared, coupled** stride invariant. All three
MUST use the SAME slot stride, derived the SAME way:

> **slot stride = `atlas_width / tile_columns`** (atlas-derived, NOT `sys->view_width`)

In non-shell mode the per-client atlas equals `sys->display_width ×
sys->display_height`, so atlas/tile_columns equals `sys->view_width`
trivially. **In shell mode the atlas is created at NATIVE display
pixel dims** (e.g. 3840×2160 for a 4K 3D display) **while `sys->view_width`
tracks the SCALED runtime view dim** (e.g. 960 for a 1920×1080 scaled
mode). They DIVERGE. Using `sys->view_width` as the stride forces a
downsample of any source larger than the scaled view but smaller than
the native slot — costing resolution and distorting aspect.

The three callsites:

| Callsite | Location | What it does with the stride |
|---|---|---|
| (a) write | Stage 1 (`compositor_layer_commit`, before per-tile blit) | Tile N destination origin = `(src_col × slot_w, src_row × slot_h)`. `needs_scale` fires when `src > slot_w/h`. |
| (b) clamp | Stage 1 (after per-tile blit, before stamping multi-comp slot) | `content_view_w/h ≤ slot_w/h`. |
| (c) read | Stage 2 (`multi_compositor_render`) | Per-tile source origin = `(src_col × slot_w_atlas, src_row × slot_h_atlas)`. Defensive `assert + clamp` on cvw/cvh. |

If (a) (b) and (c) ever use different stride formulas, the visible
artifacts are: tile-swap ("tile 0 covers the whole atlas, tile 1+ shows
black"), or aspect distortion + downsampling for handle apps in shell.
All three forms have shipped as bugs.

### Sizing implications for IPC clients

An IPC client (Chrome WebXR, sandboxed app) may submit content at
*headset-scale* dimensions per tile (e.g. 2160 px wide). If that
exceeds the slot stride (e.g. 1920 px when atlas is 3840 wide and
tile_columns is 2), Stage 1 **downscales** such oversized content to
the slot dim during the per-client blit; otherwise tile N would push
into tile N+1's slot. This downscale lives in `compositor_layer_commit`
as the `needs_scale` shader-blit path.

For handle apps with HWND-sized swapchains *smaller* than the slot
(e.g. 1539 px / tile vs a 1920 px slot), Stage 1 takes the raw-copy
path: content placed in the top-left of the slot, no downsample. The
multi-comp's window-aspect scaling at Stage 2 handles the final fit.

After whichever Stage 1 path runs, the content stamp is the
**actual** per-tile content extent, clamped to the slot:

```c
content_view_w = min(submitted_extent_w, slot_w_atlas);
content_view_h = min(submitted_extent_h, slot_h_atlas);
```

### Defensive read clamp in Stage 2

`multi_compositor_render` should defensively clamp the per-client
`content_view_w/h` it reads at the boundary, even though Stage 1
clamps on the write side:

```c
// In multi_compositor_render, when reading mc->clients[s]:
uint32_t slot_w_atlas = src_tex_w / sys->tile_columns;
uint32_t slot_h_atlas = src_tex_h / sys->tile_rows;
assert(cvw <= slot_w_atlas);
assert(cvh <= slot_h_atlas);
if (cvw > slot_w_atlas) cvw = slot_w_atlas;
if (cvh > slot_h_atlas) cvh = slot_h_atlas;
src_px_x = src_col * slot_w_atlas;
src_px_y = src_row * slot_h_atlas;
```

This catches future Stage 1 regressions at the boundary instead of as
visible tile-swap or aspect-distortion artifacts.

### Per-client atlas vs combined atlas

The two atlases serve different purposes and are sized differently:

| Atlas | Owner | Size | Purpose |
|---|---|---|---|
| Per-client atlas | Each client compositor (`d3d11_service_compositor`) | Shell mode: `sys->base.info.display_pixel_width × display_pixel_height` (native pixel dims). Non-shell: `sys->display_width × sys->display_height`. | Stage 1 destination. One per IPC client. |
| Combined atlas | Multi-compositor (`d3d11_multi_compositor`) | Display pixel size (`base.info.display_pixel_width × display_pixel_height`) | Stage 2 destination. Holds all windows laid out at their slot rects. Fed to Stage 3 / DP. |

In non-shell mode there is no Stage 2 and no combined atlas — the
per-client atlas is cropped directly and handed to the DP.

### Code-review red flags

- Any `if (sys->shell_mode)` branch around atlas dims, slot stride,
  `layout_vw`/`layout_vh`, `content_view_w/h`, or per-tile placement.
  There should be **zero** such branches.
- Any per-tile source-X/Y calculation in `comp_d3d11_service.cpp` that
  uses `sys->view_width`/`sys->view_height` directly. Use the
  atlas-derived `atlas_width / tile_columns` (and `_h / tile_rows`)
  pulled from `atlas_texture->GetDesc()` (or `src_tex_w/h` in
  multi-comp where the SRV's source dims are already known).
- Any new comment, log line, or variable name that bakes in stereo /
  left+right / two-tile terminology — DisplayXR is multiview-first.
