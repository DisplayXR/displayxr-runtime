# Conversion-Provider Discovery Contract

> **Status: Implemented — ADR-053 (Accepted). The P1a conversion core landed in #1994 / #2015 and ships from v2.42.0 (core, loader, `dp-lift`, the sim provider); P1b and P2 (the satellite host) are implemented; §3.8 is the installer contract from P3.** Open follow-ups: live re-select of `Enabled` / `PreferredProvider` in a running core (#2051) and the shared options contract (#2050) under the N3 epic #2047. **ADR-057 S1 + S2** ([ADR-057](../../adr/ADR-057-image-to-splat-providers.md), image → splat providers) add the splat result's facts (§2.6), the per-model pack `url` + `auth` (§5.5), and the generic remote provider `DisplayXR-RemoteConversion` (§6.3).
> Header: [`src/xrt/include/xrt/xrt_conversion_plugin.h`](../../../src/xrt/include/xrt/xrt_conversion_plugin.h) (design record, kept for history: [`conversion-providers-headers-draft.md`](../../roadmap/conversion-providers-headers-draft.md) §1). Writing a provider: [`vendor-plugin-onboarding.md` §9](../../guides/vendor-plugin-onboarding.md#9-conversion-providers--the-third-plug-in-type) and the `displayxr-conversion-template` starter kit.

**Audience:** integrators shipping a conversion-provider plug-in (a DLL / dylib / so that turns 2D images into depth, views or Gaussian splats for the runtime), and runtime engineers maintaining the conversion core, its loader and its host.

This spec deliberately mirrors the display-processor contract ([`plugin-discovery.md`](plugin-discovery.md)) and the input-provider contract ([`input-provider-discovery.md`](input-provider-discovery.md)). Where a rule is not restated here, the display-processor rule applies unchanged. Rationale lives in [ADR-053](../../adr/ADR-053-conversion-providers.md); this document is the contract.

`file:line` references point at `main` @ `ec6aee48b` and mark the code each rule replaces or reuses.

---

## 1. What a conversion provider is

A conversion provider is the **third plug-in type**, next to display processors (ADR-019, ADR-020) and input providers (ADR-034). It turns 2D into 3D: depth from one image or a video, disparity from a rectified stereo pair, N views from one image (or from an image plus depth), and Gaussian splats from a photo or a stereo pair. A conversion vendor is not necessarily a display vendor, so the type has its own header, entry symbol, ABI constant, discovery root and release cadence (ADR-053 decision 1).

The runtime owns every thread, queue, policy and app-facing API. The provider does **units and pixels only**.

### 1.1 Tasks

A provider exposes a fixed vocabulary of **tasks** as **capabilities**. One capability is one (task × model × backend × device). Task values are stable ABI (`XRT_CONV_TASK_*`).

| Value | Task | In → out | Lane |
|---|---|---|---|
| 1 | `DEPTH_MONO` | one image → depth (stateless) | stream, job |
| 2 | `DEPTH_VIDEO` | frames → depth; temporal, reset on cut / seek | stream |
| 3 | `DISPARITY_STEREO` | rectified pair + calibration → disparity (+ confidence) | stream, job |
| 4 | `VIEWS_MONO` | image → N ≥ 2 views (+ same-inference aux depth) | stream |
| 5 | `VIEWS_FROM_DEPTH` | image + depth → N views (DIBR + inpaint) | stream |
| 6 | `SPLATS_MONO` | photo → 3DGS blob | job |
| 7 | `SPLATS_STEREO` | pair + calibration → metric 3DGS blob | job |
| 8 | `SPLATS_VIDEO` | **reserved**: value only, no code in v1 | — |
| 9 | `INPAINT` | **reserved**: value only, no code in v1 | — |
| 10..63 | reserved | | |

**Not provider tasks:** convergence summaries, auto-convergence, the depth budget and the cursor. Those are runtime policy (§1.5).

**Pipelines are composed by the runtime** (ADR-053 decision 3). A depth-only provider still yields views: the runtime chains its depth capability into the runtime's reference view-synthesis stage (§6.2). A provider never calls another provider.

### 1.2 Two lanes

| Lane | Shape | Provider slot |
|---|---|---|
| **Stream** | per-frame, latest-wins mailbox, priority classes, per-stream temporal state, `source_time` echoed | `stream_create` / `stream_convert` / `stream_destroy` |
| **Job** | one-shot, decoded pixels in, blobs out, progress + cancel, seconds to minutes | `job_execute` (one blocking call) |

Both lanes are scoped to the client connection. The app-facing job API is submit / poll / cancel / collect; the runtime builds it on top of the single blocking `job_execute`, on its own job worker. Whether a job may overlap that provider's streams is the provider's declaration (§2.3). Jobs take **decoded pixels** (a CPU or GPU image), never a file path; the service never decodes media. Clients downscale to `maxInputExtent` before submitting; a CPU job input is capped at 256 MiB (ADR-053 decision 3).

### 1.3 Hosting-agnostic

The same provider binary runs **inside the service** or inside a supervised **conversion-host satellite** (`displayxr-conversion-host`, ADR-035 D4/D5 shape), unchanged. The provider never receives a runtime graphics device and never exports memory: every image is runtime-allocated and arrives as an OS shareable handle or as CPU memory (`xrt_conv_image`). §2.4 makes the rules normative (ADR-053 decision 5).

### 1.4 Naming: "conversion" inside, "lift" outside

Inside the runtime — headers, loader, registry, CLI, ADR — the word is **conversion** (`xrt_conversion_plugin.h`, `ConversionProviders`, `displayxr-cli conv`). App-facing, it stays **lift**: apps reach providers through `XR_DXR_lift` spec 4 and 5 (ADR-053 decision 8). There is no `XR_DXR_conversion` extension. Apps never see, name or select a provider; provider id, backend and version strings are diagnostics only (CLI and status snapshot). A browser exposes only a coarsened waiting / ready / unavailable state to pages.

### 1.5 What a provider must NOT contain

| Not in a provider | Owned by |
|---|---|
| Viewpoint / app-rig policy | runtime (ADR-048); the provider renders exactly `params.viewpoints_xyz` |
| Convergence policy | runtime (rt#1978). A provider may only *suggest* (`suggested_convergence`, `suggested_strength`); ignored unless corpus-validated |
| Depth budget | runtime (ADR-040 plus a new budget stage using the per-frame range) |
| Cursor relief | runtime (ADR-046 A1); the provider reports the generic `relief_*` field |
| OpenXR types | the state tracker. The header is self-contained: `xrt_results.h` + `<stdint.h>` / `<stddef.h>` / `<stdbool.h>` |
| Windows (top-level or hidden on a non-pumping thread) | nobody (§2.4) |
| Network on the convert path | the host fetches model bytes; network only inside `warm` (§2.4). The one exception is a capability flagged `XRT_CONV_CAP_REMOTE`, whose `job_execute` IS a network call (§6.3), consent-gated |

---

## 2. C ABI

Full header: [`conversion-providers-headers-draft.md` §1](../../roadmap/conversion-providers-headers-draft.md). Reference: `docs/reference/xrt_conversion_plugin_iface.md` (lands with P1).

### 2.1 Entry symbol and version

```c
xrt_result_t
xrtConversionPluginNegotiate(uint32_t runtime_api_version,
                             const struct xrt_conversion_plugin_host_iface *host,
                             struct xrt_conversion_plugin_iface **out_iface,
                             uint32_t *out_plugin_api_version);
```

- `XRT_CONVERSION_PLUGIN_ENTRYPOINT_NAME` = `"xrtConversionPluginNegotiate"`.
- ABI constant `XRT_CONVERSION_PLUGIN_API_VERSION_CURRENT` = **1**, independent of `XRT_PLUGIN_API_VERSION_CURRENT` and `XRT_INPUT_PLUGIN_API_VERSION_CURRENT`. Same major is compatible; a different major is rejected by the loader before any dispatch (ADR-020 rule 3).
- The provider instance returned by `probe` **is** the module container. There is no `create_module`: capabilities are addressed by a provider-chosen non-zero `cap_id`, stable for the instance's life, and `get_state` / `warm` / `evict` take a `cap_id`.
- **`describe_cap(inst, index, out)` returns one capability per call**; `out == NULL` returns the count. There is no array out-parameter, so a runtime and a provider built with different `sizeof(capability)` never mis-stride.

### 2.2 Struct rules (ADR-020, plus)

- **`struct_size` on every top-level struct, set by the caller.** For an out-struct the owner (the runtime, for `describe_cap`, `get_state` and results) pre-sizes and zero-fills it, and the provider writes only within it (the rule at `xrt_dp_lift.h:22-24`).
- **Embedded structs are frozen.** `xrt_conv_sync`, `xrt_conv_image`, `xrt_conv_depth_info`, `xrt_conv_views_info`, `xrt_conv_splat_info` and `xrt_conv_stereo_calibration` carry no `struct_size`, never grow, and are pinned by `sizeof` / `offsetof` asserts on x64 and arm64 (and armv7 if the APK ships it). Growth happens only at the tail of a top-level struct or through a new iface slot.
- **Append-only, forever.** The iface vtable, the host iface and every top-level struct grow only at the end. Each appended iface slot gets an `XRT_CONVERSION_PLUGIN_HAS_<X>` macro, so the downstream `features` repin gate sees it. Host-iface slots are carved from `reserved[10]` without a major bump.
- **Whole-field coverage.** `XRT_CONV_COVERS(ptr, TYPE, FIELD)` and `XRT_CONV_IFACE_HAS(iface, FIELD)` mirror `XRT_INPUT_PLUGIN_IFACE_HAS` (`xrt_input_plugin.h:119-122`).
- **Flat out-structs.** Strings are fixed-size `char[]`; no pointer in an out-struct outlives the call (the iface's `id` / `display_name` / `vendor` / `version` excepted). Images never cross a process boundary as bytes: the satellite proxy re-materialises them per hosting.
- **Enumerations are `uint32_t` + `#define`s**, never a C `enum` (implementation-defined size; crosses IPC).
- **One set of values.** `XRT_CONV_STATE_0..7` are numerically identical to `XRT_DP_LIFT_MODULE_*` (`xrt_dp_lift.h:130-137`); 8..10 (`INSTALLED`, `DOWNLOADING`, `EVICTED`) are new. The plug-in values are canonical: the spec-4 app enums for state, depth kind, measure, pixel format, views layout, licence class and blob format use the same numbers. `oxr_plugin_stub.c` asserts every pair.
- **Ceilings.** `XRT_CONV_MAX_VIEWS` = 8, equal to `XR_DXR_lift`. `XRT_CONV_VIEWS_ATLAS` is reserved; the runtime picks ARRAY (or ATLAS once defined) when `N × width` exceeds the texture limit. Raising the ceiling is a later slot. `XRT_CONV_MAX_CAPABILITIES` = 32 per provider; `XRT_CONV_MAX_FRAME_IMAGES` = 4.
- **Runtime-allocated images**, inputs **and** outputs. The provider imports and never exports. In satellite mode the host process, which is runtime code, allocates outputs on the capability's `device_luid` and the service pulls the handles (§4.4), so "runtime-allocated" holds in both hostings.

### 2.3 Threading contract (normative)

**Default: one call in flight per provider.** Four read-only slots are exempt: they stay concurrent with everything and answer from memory. Everything else is serialised per provider unless a capability opts in.

| Slot | Caller thread | May block | Concurrency | Budget |
|---|---|---|---|---|
| `xrtConversionPluginNegotiate` | the loader | no | once per process | ≤ 100 ms |
| `get_provider_status` | ANY, no instance | no | **concurrent** | ≤ 100 ms (ADR-045, `xrt_plugin.h:1268-1278`) |
| `describe_cap`, `get_generation` | ANY | no | **concurrent** | ≤ 100 ms |
| `get_state` | ANY | **never** | **concurrent** | µs; allocation-free |
| `stream_get_output_desc` | ANY | no | **concurrent**, pure | µs |
| `probe` | CTRL | no | once | ≤ 100 ms; no model load, no network |
| `warm`, `evict` | CTRL | yes | serialised; `warm` overlaps converts only with `WARM_CONCURRENT` | `warm` unbounded; polls `is_cancelled` ≤ 250 ms |
| `stream_create`, `stream_destroy` | SW (the stream's worker) | briefly | serialised | ≤ 500 ms |
| `stream_convert` | SW | one inference | serialised; up to `max_concurrent` per cap when declared | bracketed by the stall watchdog on every call |
| `job_execute` | JW (one per provider) | minutes | serialised; overlaps streams only with `LANES_CONCURRENT` | polls `is_cancelled` ≤ 250 ms |
| `destroy` | CTRL | yes | **may never be called** | — |
| host callbacks | any provider thread | no | thread-safe | non-blocking |

**ANY** = any runtime thread; **CTRL** = the per-provider control thread; **SW** = a stream worker; **JW** = the per-provider job worker.

- **Opt-ins**, per capability: `max_concurrent` lets converts overlap; **`XRT_CONV_CAP_LANES_CONCURRENT`** (bit 7) lets a job overlap streams; **`XRT_CONV_CAP_WARM_CONCURRENT`** lets `warm` overlap converts. Without them the runtime serialises, and the stall is reported in the stream's stats (`blocked_by_job`, `blocked_by_warm`) with an event. A job on a provider without `LANES_CONCURRENT` is routed to another provider of the task when one exists.
- **Cancel is a callback**, `bool (*is_cancelled)(void *ctx)`, in `xrt_conv_job_control` and as a `warm` parameter. `warm` and `job_execute` block on **runtime-owned** threads; there are no provider-owned activation threads.
- **Runtime obligations.** No slot is ever called from a render, compositor or IPC-dispatch thread, or with `render_mutex` or any conversion lock held. Eye positions reach the provider through `params`, read from the eyes snapshot of the display processor that owns the stream's rect — one snapshot per live display processor, published from its eye listener or a timer, with a generation counter. The per-conversion `render_mutex` take through `eyes_fn` (`comp_d3d11_service.cpp:~30896`) is retired.
- **Aux depth is an output of `stream_convert`**, not a separate slot: the runtime allocates every requested target and the provider fills each one in the same inference.

### 2.4 Hosting-agnosticism rules (normative)

Each rule must hold in both hostings.

| Area | Rule |
|---|---|
| Devices | MUST NOT expect a runtime device or context. Creates its own (D3D11/12, Vulkan, Metal, an inference session) on the adapter `get_adapter_hint` names — by default the service's ingest adapter — and reports it in `capability.device_luid`. Cross-adapter hosting is cut from v1: a capability on another adapter is served through CPU staging (`CONV_CPU_STAGING`). |
| Memory | MUST import only, never export. Caches imports by `import_key`; drops an entry on `stream_destroy` or when unseen for 64 frames. MUST NOT hold a handle past a call unless it duplicated it. |
| CPU path | Every capability MUST import `XRT_CONV_MEM_CPU`, at least on the job lane (GL / Metal apps, CI on WARP, remote hosts). |
| Threads | MAY create internal threads. MUST NOT require the caller's thread to pump messages. Initialises COM only on its own threads. |
| Windows | MUST NOT create a top-level or hidden window on a non-pumping thread. A dependency that needs one gets `HWND_MESSAGE`, or a thread that pumps at ≤ 250 ms (Restart Manager and logoff hang otherwise, `service-architecture.md:247`). |
| Process state | MUST NOT call `SetDllDirectory`, `SetCurrentDirectory`, `SetUnhandledExceptionFilter`, `timeBeginPeriod`, change DPI awareness, `putenv`, `exit` / `abort`, or install signal handlers. Errors are returned. |
| DLL loading | Dependencies load by absolute path (`LoadLibraryExW` + `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR`, backslashes), never via `PATH`. MUST NOT statically import the vendor conversion runtime: the provider DLL loads without it (ADR-045 rule 1, `plugin-discovery.md` §4.1). |
| Files | Holds files open only while needed. Writes only to `XRT_CONV_PATH_SCRATCH`, atomically (temp + rename). MUST NOT write the model store; the host does. |
| Lifetime | MAY be killed at any instant without `destroy`, or live for weeks. No per-frame leaks. |
| Elevation | Medium integrity, interactive user session. Licence activation MUST work non-elevated. |
| Network | Only inside `warm`, only on caps flagged `NEEDS_NETWORK_TO_WARM`. **Never** in `stream_convert` / `job_execute`, except on a capability flagged **`XRT_CONV_CAP_REMOTE`** (ADR-057): its `job_execute` sends the job to a remote endpoint, and it is DISABLED until the user grants that provider off-box consent (§6.3). Model bytes come through `model_request`. |
| Configuration | Only through `host->get_setting`, never the provider's own `getenv` (in a satellite the environment is the host's). The host resolves a key from `Settings\<KEY>` (§3.1), overridable by `DXR_CONV_<ID>_<KEY>` in the service's environment (§3.2). |
| Logging | ADR-019 aux surface (`u_log*`), exported by both hosts. |
| GPU loss | Return the DEVICE_LOST class. The runtime marks the cap `FAILED(DEVICE_LOST, retryable)` and re-warms on CTRL. No silent retry inside a convert. |
| Latency | `get_state`, `describe_cap` and `stream_get_output_desc` answer from memory; IPC replies sit on them. |

**The runtime guarantees in return:** the §2.3 threads and never a render thread; a fence on every GPU image, or `SYNC_NONE` meaning the producer finished before hand-over; keyed mutexes only on the client → service input import (as today), never service ↔ host; stable `import_key`s; targets sized exactly per `stream_get_output_desc`; a CPU copy for any memory kind the provider cannot import; a stall watchdog that names provider + slot on every call.

### 2.5 Semantics the header cannot carry

- **Honesty.** Unknown means zero or the sentinel — never an invented intrinsic, baseline, focal or scale. `ASSUMED` intrinsics are legal only when labelled.
- **Viewpoints.** Every `VIEWS_*` capability MUST set `EXPLICIT_VIEWPOINTS`; selection refuses one that does not. `viewpoints_xyz` is authoritative; the provider never reads a tracker.
- **Convergence.** `params.convergence_mode == DECODED` hands the provider the zero-parallax plane in the **decoded units of its own depth output** (the mirror of `depth_info.convergence_value`; polarity follows the depth kind), and also means "provider auto-convergence off"; the provider never normalises it again. `AUTO` means no plane was given. The runtime maps an app's [0,1] "relative depth at glass" onto decoded units with the last result's range, so the runtime's estimator and the provider agree on what the value means. A provider's own estimates go in `suggested_convergence` / `suggested_strength` (declared by `CAP_SUGGESTS_CONVERGENCE`); **policy ignores them unless the provider is validated against the stereo ground-truth corpus** (a vendor module's own auto-convergence measured about twice the error of the runtime rule on that corpus). **A provider that runs its own auto-convergence declares `XRT_CONV_CAP_AUTO_CONVERGENCE` (bit 11)**, and then it owns convergence whenever the app leaves it AUTO: a stream bound to it (provider-produced views, not composed) gets no runtime observer and no hint, and the provider receives `AUTO` every frame. The runtime does not judge which method is better; the provider the user installed decides. An app-set plane still arrives as `DECODED`. The runtime's observer runs only for providers that do not declare the flag (ADR-053 Amendment 1). Whoever owns AUTO, the stream keeps the last valid content range across frames whose S6 had no CPU samples, so one frame without range data can never flip the convergence source.
- **Strength.** `params.strength` is relative, 1 = the default amount. For affine depth it is the app's strength (× a corpus-validated `suggested_strength`). For METRIC / METRIC_INVERSE depth the runtime's budget rule derives the amount from the scene's real range, so `strength` = natural / default (capped at 2) × the app's strength: the scene's metric range is already in it. **A provider that turns metric depth into relief itself declares `XRT_CONV_CAP_OWN_METRIC_BUDGET` (bit 12, announced by `XRT_CONVERSION_PLUGIN_HAS_OWN_METRIC_BUDGET`)**, and then receives the app's strength as is for metric streams (1 when the app set none), as a legacy-units provider always did; otherwise it would apply the scene's range twice (leia-conversion#66, rt#3136 item 2). The runtime still computes its budget for its logs and for views it composes itself.
- **Temporal state is per stream.** A provider whose library shares temporal state across streams resets it at stream boundaries, or declares `max_streams = 1` on its `TEMPORAL` caps.
- **Stream limits** are the selected provider's `max_streams` per task; spec-3 `maxStreams` reports `VIEWS_MONO`'s.
- **A process-wide model choice** is one capability whose variant follows `qualityHint`, not a set of capabilities that exclude each other.
- **`XRT_CONV_INPUT_ENCODED`** is reserved.

### 2.6 Splat jobs: facts, suggestions, intent (ADR-057 S1)

A splat result carries three kinds of information with three owners (ADR-057 §3). **Facts** — what the provider measured: the intrinsics of the grid it unprojected through, the coordinate convention, `metric` + `baseline_m` + the fit statistics or a refusal, near / far, splat and layer counts, the build stamp — are the provider's, never invented, absent = unknown. **Suggestions** — a focus point, a subject distance — are the provider's too, labelled with their source, and an author may discard them. **Intent** — the rig, the rest pose, the chosen focus (= pivot = convergence), the `dxr.*` factors — is the author's. **The runtime never writes or rewrites an authored camera block**: it returns the blob and the facts as typed fields; the app or SDK that saves the content writes the block. Display-time behaviour (convergence and depth budget on *this* panel) stays runtime policy and reads the author's intent; it never changes the file.

**A provider may author the block in a container it produces (ADR-057 Amendment 2026-11-25).** A provider that encodes the splat container itself (a SOG) MAY write the camera block into it; it never has to. When it does, the block is camera block v2 in the shape the convenience writer below and `XR_DXR_lift` §5.2 document (`intrinsics` = the focal actually unprojected through, in the pixels of the image the provider was handed; `stereo.baseline_m` only when metric), its `focus` follows the nearest-substantial-clump rule (the `NEAREST_CLUMP` focus suggestion; no clump = no `focus` key), and it carries **no top-level `"source": "auto"`**, so every runtime path treats it as authored. The provider still returns every fact, and facts and block carry the same numbers. Provider-side spec: [`displayxr-conversion-open` `docs/sog-camera-block.md`](https://github.com/DisplayXR/displayxr-conversion-open/blob/main/docs/sog-camera-block.md). The runtime's side, by case: a **PLY + facts** result gets a block built by the runtime (the GAUSSIANS lift path, which asks for PLY); an **authored** block (a provider's or a person's) is never rewritten in the file — the convenience writer reports `kept-authored` — and the lift path returns it as authored, except that when the runtime downscaled the photo its `intrinsics` are re-expressed in the caller's pixels with exactly the scale the `facts` get, so the two agree (a view of the file, not the file; #2836); only an **`auto`** block is replaced. When both exist, the provider-authored block wins and the runtime never merges its own estimate into it; the runtime keeps authority over an `auto` block's suggestion.

**`struct xrt_conv_splat_result`** (`xrt_conversion_plugin.h`, `XRT_CONVERSION_PLUGIN_HAS_SPLAT_RESULT`). A new **top-level** struct (`struct_size`, append-only, flat, no hidden padding, 568 bytes) reached through **`xrt_conv_job_out::splat_result`**, a pointer appended at the job result's tail. Why a chained struct and not more fields: `xrt_conv_splat_info` is embedded by value in `xrt_conv_job_out` and is therefore **frozen** (§2.2); growth goes into a new top-level struct, and a pointer at the tail of the top-level out-struct is the one place an older provider never writes (its `struct_size` check stops before it). The runtime zero-fills it, sets its `struct_size` and points to it for every `SPLATS_*` job (NULL otherwise); a provider writes through it only when `XRT_CONV_COVERS(out, struct xrt_conv_job_out, splat_result)` and it is non-NULL, and only within its `struct_size`.

| Group (`valid` bit) | Fields |
|---|---|
| build stamp (`BUILD`) | `build_provider`, `build_model_id`, `build_model_sha256`, `build_runtime`, `build_runtime_version`, `build_host_id`, `host_kind` (`LOCAL` / `REMOTE`). Returned with **every** result: a changed stamp is the "superseded by build X" signal; consumers key caches on input hash + parameters + stamp, because providers promise identical geometry, not identical bytes |
| refusal (always) | `refusal_code` (`NONE`, `METRIC_FIT_REFUSED`, `BASELINE_MISSING`, `INPUT_TOO_LARGE`, `UNRECTIFIED_PAIR`, `UNSUPPORTED_INPUT`, `REMOTE_ERROR`; append-only) + `refusal_reason` |
| metric fit (`METRIC_FIT`) | `metric_scale`, `metric_source` (`STEREO`, `MODEL`, `OTHER`), `metric_inlier_fraction`, `metric_mad_log`, `principal_point_shift_px` (deconvergence as a `cx` offset) |
| layers (`LAYERS`) | `layer_count` (≤ 8) + per layer `VISIBLE` / `INPAINTED` |
| focus suggestion (`FOCUS`) | `focus_point[3]` (the splat's own coordinates), `focus_subject_m`, `focus_near_m`, `focus_far_m`, `focus_source` (`NEAREST_CLUMP`, `CONVERGENCE`, `OTHER`) |

**Refusals.** A refused **metric fit** still returns the non-metric splat: the job SUCCEEDS with `splat_info.metric = 0` and `refusal_code = METRIC_FIT_REFUSED`. Every other code fails the job with no blob; the core reports it as **`XRT_CONV_FAIL_INPUT`** (11, new; `REMOTE_ERROR` maps to `NETWORK`), never as a load failure, and the capability stays READY (it was the input's fault). The facts of a FAILED job stay readable (`conv_core_job_splat_result`).

**Job inputs** (appended to `xrt_conv_job_in`, read only when its `struct_size` covers them):

| Field | Meaning |
|---|---|
| `job_flags` `XRT_CONV_JOB_PAIR_RECTIFIED` / `XRT_CONV_JOB_PAIR_RAW` | a pair is **declared** rectified or raw. Neither = undeclared, and a provider that needs to know refuses with `UNRECTIFIED_PAIR`; it never guesses. Both at once is refused at submit |
| `job_flags` `XRT_CONV_JOB_FOCAL_GIVEN` | `params.focal_px` was given by the caller: it wins over EXIF and over any estimate |
| `max_input_long_side` | px; the knob that bounds splat count (the model's grid follows the input). 0 = the provider's own. Cap the input, never thin the Gaussians |
| `params.stereo.baseline_m` (existing) | **validated** at submit: finite and 0 ≤ b ≤ `XRT_CONV_MAX_BASELINE_M` (10 m), else `XRT_ERROR_INPUT_UNSUPPORTED`. 0 = unknown: no metric result. Never defaulted |

**Where it travels.** In service: the in-process host passes the pointer through. Satellite: `conv_host_wire_job_submit` carries the two job inputs at its tail (288 bytes, was 280) and `conv_host_wire_job_done` a byte-equal twin of the splat result (936, was 368; sent for a failed job too; `struct_size` 0 = none, which is what an older host sends). The service-side core keeps it per job (`conv_core_job_splat_result`). The app wire `xrt_conv_wire_job_desc` carries the job inputs (640 bytes, was 632). **`XR_DXR_lift` is not bumped in S1:** the app-facing job API (spec 5) does not yet run over IPC, so no app can receive the facts today; carrying them in the extension's job result is a follow-up with that work, not a spec bump now.

**The convenience camera-block writer** (`conversion/conv_camera_block.{h,c}`; `displayxr-cli conv run --camera-block auto`, `conv camera-block`) turns facts + suggestions into a SOG `meta.json` `camera` block, v2 shape: `convention`, `rig` (`"camera"`, the auto writer's default), `rest` (identity), `intrinsics`, `stereo.baseline_m` **only for a metric result**, `metric` (the fit), `focus` (the suggestion, `source: "auto"`), `dxr` (neutral factors) — the whole block marked **`"source": "auto"`**. It never overwrites a block it did not write: an existing `camera` whose `source` is not `"auto"` is the author's and the file is left byte-for-byte untouched (`kept-authored`); an earlier auto block is replaced. A bundled `.sog` is rewritten entry by entry (every other entry keeps its compressed bytes; `meta.json` written stored, inserted after `count`, ≤ 64 KiB); an unbundled `meta.json` or its directory is edited in place, atomically.

### 2.7 Host paths: `get_path` (#2194)

`host->get_path(kind, buf, buf_size)` is answered by **both** hosts with the same values
(`src/xrt/conversion/conv_host_paths.{h,c}`; the in-service host binds it per provider slot like
`get_setting`, the satellite answers for its one provider). The satellite is started with the
service's environment, so it resolves the same directories. A failure writes `""` and returns
false, never a truncated path. `displayxr-cli conv run`, which hosts one provider for real in the
CLI (§7.1), answers it the way the satellite does (`target_conv_store_headless_host`): the scratch
directory and the model-store root from the CLI's environment, no log directory, and
`model_resolve` / `model_request` over the CLI process's own store, configured with that
provider's packs under the run's policy. The store stays read-only to the provider; the CLI is the
store's writer for that run, as the satellite is. The describe-only headless pass (`conv list`,
`selftest`) still answers none of them.

| `kind` | Answer |
|---|---|
| `XRT_CONV_PATH_SCRATCH` | The provider's **own** writable directory, created on the first request (and any missing parent): macOS `~/Library/Caches/DisplayXR/Conversion/<id>`, Linux `$XDG_CACHE_HOME/displayxr/conversion/<id>` (default `~/.cache`; a relative `XDG_CACHE_HOME` is ignored), Windows `%LOCALAPPDATA%\DisplayXR\Conversion\<id>`. Owner-only (`0700`) on POSIX; the profile's inherited ACL on Windows. False when the id is not one path component (`[A-Za-z0-9._-]`, ≤ 63 bytes, not `.` / `..`), no root resolves (no `HOME` / `LOCALAPPDATA`), or the directory cannot be created. `DXR_CONV_SCRATCH_ROOT` in the hosting process's environment replaces the root (`<root>/<id>`): tests and dev boxes only |
| `XRT_CONV_PATH_MODEL_STORE` | The process model store's root (§5.4), read-only to providers. It may not exist yet: the store creates it with its first blob |
| `XRT_CONV_PATH_LOGS` | The directory of the host's log file (informational). Unanswered where the host has no log file (the service on POSIX logs to stderr) |

**Scratch is a cache.** The runtime or the user may delete it at any time, with no provider
running or while one is; a provider must survive that and rebuild what it kept (compiled
models, tuned kernels). It writes there only, atomically (temp + rename, or temp directory +
completion stamp + rename for a tree), and never assumes another provider's directory. The
reason it exists: an inference runtime that compiles a model on first load (a Core ML or
TensorRT style execution provider) otherwise recompiles on every warm-up, which can take a
minute where a cached load takes seconds, and the runtime warms after prewarm, eviction and
every `FAILED(DEVICE_LOST)`. `sim-conversion`'s `SCRATCH_TOUCH` setting exercises the path
(`tests_conv_host_satellite`); `tests_conv_store` covers the per-platform roots and refusals.

---

## 3. Discovery

### 3.1 Windows — registry

**Root:** `HKLM\Software\DisplayXR\ConversionProviders` (64-bit view; NSIS `SetRegView 64`). One subkey per provider, `<id>`.

| Subkey value | Type | Req | Meaning |
|---|---|---|---|
| `Binary` | REG_SZ | yes | absolute DLL path |
| `DisplayName` | REG_SZ | yes | |
| `Vendor`, `Version`, `UninstallString` | REG_SZ | no | informational, as in `plugin-discovery.md` §2. Installers write `Version` **last** (§3.8) |
| `ProbeOrder` | DWORD | no | default 100; bands in §3.3 |
| `Enabled` | DWORD | no | 0 disables (input-provider precedent) |
| `Hosting` | REG_SZ | no | `auto` (default) / `in-service` / `satellite`, for plug-in providers. P1 honours `in-service` only; from P2, `auto` = satellite for every out-of-tree DLL. The legacy adapter is always in-service (§4.5) |
| `Supersedes` | REG_SZ | no | `dp-lift` hides the legacy adapter row (§4.5). Hides only the named id; never affects selection among other providers, so a vendor provider whose module is absent still falls through to the next candidate |
| `Packs` | REG_MULTI_SZ | no | absolute paths of the provider's model-pack manifests (§5) |
| `Settings\*` | REG_SZ | no | read through `host->get_setting`; replaces per-vendor ad-hoc knob keys and sidesteps the logon-environment trap. Since N3c the machine tier of the one options contract (§3.9): a per-user HKCU `Settings\<KEY>` overrides it (`conv set <id> <KEY> <value>`), `DXR_CONV_<ID>_<KEY>` (§3.2) overrides both |

**Root values** (on `ConversionProviders`). **HKCU overrides HKLM** where noted, unless HKLM `Policy\Lock` = 1, which makes every HKLM value win (kiosks, IT policy).

| Root value | Type | Default | Meaning |
|---|---|---|---|
| `PreferredProvider\<task>` | REG_SZ | — | `"<provider-id>[/<cap_id or model_id>]"`, task names as `views-mono`, `depth-video`, … Written by `displayxr-cli conv use` to HKCU (per user, no admin, as `dp use`); `--machine` writes HKLM. |
| `AllowResearchOnly` | DWORD | 0 | 1 lets selection consider `RESEARCH_ONLY` and `UNKNOWN` licence classes, and lets the model store fetch and hand out a non-commercial model (§5.4). HKCU or HKLM; `displayxr-cli conv research on\|off [--machine]` writes it. POSIX: a per-user file (§3.5). **Signed installers never write it**, and never pre-fetch a non-commercial blob. Not needed for a capability flagged `XRT_CONV_CAP_LICENSED_LOCAL_INSTALL` (below). |
| `Prewarm\<task>` | DWORD | 1 for `views-mono` and `depth-video`; else 0 | which tasks are prewarmed (§4.2); 0 opts out |
| `PrewarmOn` | REG_SZ | `interest` on mains power / desktop; `first-create` on battery | `interest` / `first-create` / `start` (kiosk opt-in); §4.2 |
| `KeepAliveSec` | DWORD | **0 = never** | idle eviction of prewarm-task models. Job-only models evict after **600 s** idle. Nothing is evicted while a stream or job is bound. A reload is always reported WARMING with progress |
| `Policy\Lock` | DWORD | 0 | HKLM only; 1 makes HKLM win over HKCU for every value above |

### 3.2 Kill switches and overrides

Read in the **service's own environment** (and the host's, for a satellite). The service auto-starts from the logon environment, so a variable set on a client never reaches it — the trap in `CLAUDE.md` § *The service reads its OWN environment*.

| Variable | Effect |
|---|---|
| `DXR_CONV=0` | No conversion service. `DXR_LIFT=0` (`d3d11_lift.cpp:780-786`) stays as an alias. |
| `DXR_CONV_PROVIDERS=0` | Load no plug-in providers; only the built-in legacy adapter remains. |
| `DXR_CONV_EXCLUSIVE=<id>` | Load only `<id>` (CTS, CI). Mirrors `DXR_PLUGIN_EXCLUSIVE` (`plugin-discovery.md` §2.2). |
| `DXR_CONV_<ID>_<KEY>` | Overrides provider setting `<KEY>`; `<ID>` is the provider id upper-cased with `-` → `_` (e.g. `DXR_CONV_SIM_CONVERSION_ENABLE`). |

### 3.3 ProbeOrder bands

One convention across plug-in types (ADR-034 *Amendment 3*): lower wins.

| Band | Use |
|---|---|
| 0 | reserved |
| 50 | vendor providers |
| 100 | default when missing |
| 150 | legacy `dp-lift` adapter (synthetic row) |
| 200 | the open-model provider |
| 250 | `DisplayXR-SimConversion` (FALLBACK) |

The reference view synthesis is a pipeline stage, not a row (§6.2).

### 3.4 Selection (deterministic)

Selection runs per task, at stream / job create (ADR-053 decision 2).

1. **Candidates.** Every capability with the task, from providers that are enabled, negotiated at ABI 1 and probed OK, and whose provider status is not `PLATFORM_ABSENT` or `INCOMPATIBLE` — plus every runtime-composable pipeline (e.g. `VIEWS_MONO` = a depth capability + the reference view-synthesis stage).
2. **Filter.** Licence gate (`AllowResearchOnly`; skipped for the grandfathered `dp-lift` adapter and for a capability flagged `XRT_CONV_CAP_LICENSED_LOCAL_INSTALL`), then input kind, lane, `min_views ≤ view_count ≤ max_views`, and `EXPLICIT_VIEWPOINTS` for `VIEWS_*`.
3. **Order.**
   - `PreferredProvider\<task>`: HKCU, then HKLM (HKLM only under `Policy\Lock`).
   - ProbeOrder ascending.
   - A direct capability before a composed pipeline.
   - Provider-id `strcmp` tie-break, with one WARN (the #1466 rule).
   - `cap_id` within a provider.
   - FALLBACK providers sort last within the ProbeOrder step; an explicit per-task preference (step 1) still wins.
   - **Per-create hint (lift spec 5, #2178).** A stream / job created with a preference hint (`XrLiftProviderPreferenceDXR`, `conv run --provider`) moves the first **non-terminal** candidate the hint matches (same `<id>[/<cap or model>]` grammar as `PreferredProvider`) to the front of *that* selection; nothing else moves. A hint that matches nothing, only filtered rows (step 2) or only terminal ones falls through to this ordering, with one INFO line. The hint is kept with the stream for its own rebinds (rule 5) and is never written to `PreferredProvider\<task>` (ADR-054 decision 8: apps express preferences, never policy). `conv_select` rule 3a; `conv_candidates.c` is the shared ranking.
4. **Readiness never reorders.** The first candidate is selected while it is `INSTALLED`, `DOWNLOADING`, `WARMING` or `EVICTED`, and consumers wait. Every other state — `ABSENT`, `INCOMPATIBLE`, `UNLICENSED`, `DISABLED` and **any** `FAILED`, retryable or not — falls through to the next candidate for new creates, logged as a WARN. The preferred capability is selected again at the next create once it recovers. A READY lower-ranked capability never pre-empts a warming preferred one; that would rebuild the session-long-fallback bug inside the runtime.
5. **One rebinding rule.** A live stream never moves, except on a terminal failure of its provider or a host binary drain (§4.1). A move is signalled by the result's `discontinuity` flag plus the task-state event; there is no per-stream provider-changed event. A preference change applies to the next create.
   **Live policy change (ADR-054 N3d, #2051).** A `PreferredProvider\<task>`, `AllowResearchOnly` or per-user `Enabled` write reaches the running core without a restart: the service re-reads the policy, hands the preferences to the core (`conv_core_set_policy` — the core keeps its own copy of the policy, so a re-read alone changes nothing) and re-applies every row's effective `Enabled` (HKLM with the HKCU override, the same resolution the headless `conv list` prints). The next stream / job create then selects under the new policy; `conv_gen` moves, so `conv status --watch` prints a line. The trigger is the DIAG call `system_request_component_reselect(conversion)` the CLI makes after `conv use|reset|enable|disable`, or the service's component-policy watch on the root for an edit made without the CLI (§4.1).
6. **`requiredOutputs`** is checked against the capability's describe-time declared outputs, which may be provisional. A create is refused (`FEATURE_UNSUPPORTED`) only when the capability is READY and still lacks the output; there is no silent re-selection. An **optional** output the runtime adds itself (the depth its observers read) never costs a stream its views: the provider stream is opened with the outputs of the latest describe, and a refused `stream_create` is not final. The runtime keeps the frame, retries on a backoff (100 ms doubling up to 30 s, for as long as a frame waits), drops the optional depth after four refusals in a row, and starts the backoff over when the provider's describe, a row state or its host changes, or when the producer resumes after a pause.
7. **Visibility.** `displayxr-cli conv list` prints the full ordering with a `selected` column and the reason each row was kept or dropped. An app sees the kept rows, one per provider, through `xrEnumerateLiftTaskCandidatesDXR` (lift spec 5); `displayxr-cli conv candidates <task>` prints exactly that list over the same IPC call.

### 3.5 POSIX — JSON manifests

Manifest name: `NNN-<id>-conversion-provider.json`, in the shared roots from `target_plugin_build_discovery_roots` (`target_plugin_loader.h:348`). The schema is the DP manifest plus optional `enabled`, `hosting`, `supersedes`, `packs[]` and a `settings` object. Per-user manifests shadow system ones by `id`.

The suffix is the router, so all three plug-in types share one directory:

| Loader | Rule |
|---|---|
| DP loader | skips `-conversion-provider.json`, beside its input skip (`target_plugin_loader.c:2511-2517`) |
| Input loader | already *requires* `-input-provider.json` (`target_input_plugin_loader.c:807-808`); a unit test pins that conversion manifests stay invisible to it |
| Conversion loader | requires `-conversion-provider.json` |
| Every loader | skips `<pack>.models.json` — a model pack (§ model store) is not a manifest. Packs ship beside the provider that lists them in `packs[]`, i.e. in this same directory; before this rule the DP loader read each one as a malformed DP manifest (`target_plugin_classify_manifest`, `target_component_loader.c`) |

Preferred provider: `DXR_CONV_PREFERRED_<TASK>` in the environment, or a `conversion-preferred.json` in the per-user dir (the `plugin-discovery.md` §3.3 pattern).

**`AllowResearchOnly` on POSIX** (the §3.1 root value): the file `conversion-allow-research-only` in the per-user manifest dir (`target_component_user_dir`: `$XDG_DATA_HOME/DisplayXR/DisplayProcessors`, default `~/.local/share/…`; macOS `~/Library/Application Support/DisplayXR/DisplayProcessors`), beside `force_qwerty` / `emulated_controllers` and with their one-byte convention, except that it is an **opt-in**: on only when the first byte is `1`; absent, empty or anything else is off. `displayxr-cli conv research on` writes `1`, `off` removes it; `--machine` is refused. There is **no machine tier and no lock** on POSIX: a package never writes a user's home directory, so no installer can turn it on (the §3.1 rule holds by construction). The service's per-user dir poll (§4.1) covers the file, so a write re-reads the policy live. Every reader of the policy honours it — selection, the model store (fetch and hand-out, §5.4), `conv run`, `conv models fetch`, `conv list`'s `policy.allow_research_only`. The other root values (`PreferredProvider`, `AllowDownloads`, prewarm) have no POSIX store yet beyond the environment variables named above.

### 3.6 Android — `libdxrc<NNN>_<id>.so` and the `:conversion` process

Providers ship **inside the runtime APK** (`jniLibs/<ABI>/`, the ADR-038 shape) as `libdxrc<NNN>_<id>.so` — "c" for conversion. `libdxrp` stays the DP prefix (`target_plugin_loader.c:1856-1857`, sweep at `:2005`); the 7-byte prefixes differ, so neither loader can claim the other's file. The filename parse (`:1850-1880`) is factored to take the prefix. ProbeOrder stays in the filename, because `jniLibs` JSON is unreadable at load time (`plugin-discovery.md` §3.2).

The conversion core and every provider live in **one dedicated `:conversion` bound service** of the runtime APK (ADR-053 decision 5), an exported service guarded by a signature permission. Per-client `:dxrN` satellites and in-process apps connect to it (binder bootstrap, then a socketpair); `:dxrN` binds with importance inheritance so `:conversion` stays foreground while lifted content is visible. If `:conversion` is frozen or killed mid-inference, the call counts against the stall watchdog like any other: the stream keeps its last published result and the task reports `WARMING(restarting)`. Hosting the core in each `:dxrN` would load one model per app, the shape ADR-049 rejected. The app-side runtime never maps a `libdxrc` file. On Android the in-service / satellite distinction collapses: `:conversion` *is* the host. Providers in a separate vendor APK are deferred.

### 3.7 Combined display + conversion DLL

The ABI allows one DLL to export both `xrtPluginNegotiate` and `xrtConversionPluginNegotiate`. It is registered twice — one row under `DisplayProcessors\<id>`, one under `ConversionProviders\<id>`, same `Binary` (ADR-053 decision 1).

- `plugin-discovery.md` §4's "exactly one export" (`:611`) becomes **exactly one export per plug-in type implemented**, from {`xrtPluginNegotiate`, `xrtInputPluginNegotiate`, `xrtConversionPluginNegotiate`}, and nothing else. CI checks the exact parsed export set per DLL (`build-windows.yml:316-333`); POSIX gets `conversion_plugin_exports.version` plus a two-symbol variant.
- A satellite host loads **only** the conversion negotiate symbol of a combined DLL. It never calls the display negotiate and never probes the display half.
- In-service, both loaders map the same file; the OS refcounts it. The two vtables run on disjoint threads, so shared mutable state needs the DLL's own locking.
- **A combined DLL keeps the vendor files locked in the service** (the display half is mapped there), which is exactly what satellite hosting is meant to end. **Separate DLLs are the recommended shape**, and the vendor onboarding guide says so plainly.

### 3.8 Registration lifetime and the installer contract

[`plugin-discovery.md` §5](plugin-discovery.md#5-registration-lifetime-no-cascade-uninstall) applies verbatim: no cascade uninstall; vendor rows survive the runtime; a provider may be installed before the runtime; Restart Manager instead of kill; start through `explorer.exe`, never elevated. A provider's installer owns its `ConversionProviders\<id>` subkey (or its POSIX manifest) the way a display plug-in owns its `DisplayProcessors\<id>` subkey, and touches nothing else.

**Close the host, never the service.** A separate conversion-provider DLL is satellite-hosted (`Hosting` absent or `auto`, §3.1), so the only process that maps it is that provider's `displayxr-conversion-host.exe`; the service never loads a satellite provider's DLL. Restart Manager therefore lists the host, and closing the host costs no client session and no stream.

**The update sequence** (normative for an installer that replaces or removes the provider's files):

| Step | Installer | Runtime |
|---|---|---|
| 1 | Create and **own** the named mutex **`Global\DisplayXR-ConvMaintenance-<id>`** (`CreateMutexW(NULL, TRUE, …)`; `<id>` = the registry subkey and `iface->id`). Hold it until step 6 | The service polls the name about once a second. "Held" means it exists and cannot be acquired, **or** it exists and the service cannot open it (an elevated installer's default DACL). While it is held the supervisor spawns no host for `<id>`: no first spawn, no backoff respawn, no update respawn |
| 2 | `RmStartSession`, `RmRegisterResources` on the provider's files, `RmGetList` | `RmGetList` names `displayxr-conversion-host.exe` (one process per provider binary), never `displayxr-service.exe` — unless the files are also mapped by a display plug-in (§3.7) or by an in-service hosting (`Hosting=in-service`) |
| 3 | `RmShutdown` (graceful first; `RmForceShutdown` only if that fails) | The host's hidden top-level window takes `WM_QUERYENDSESSION` carrying `ENDSESSION_CLOSEAPP` (also `WM_ENDSESSION`, `WM_CLOSE`) and the host exits **20**, "closed for update"; a 3 s backstop exits 20 even if teardown stalls. Exit 20 is neither a crash nor a backoff step. The provider's tasks report `WARMING` with detail `updating`; streams keep their handles and their last result. A forced kill (any other exit code) takes the crash path instead, `WARMING(restarting)`, and that respawn also waits for the mutex |
| 4 | Replace or delete the files; write or delete the registry row with **`Version` last** (the "row complete" marker). POSIX: write the manifest atomically (temp + rename) | Nothing respawns on a timer. The host never calls `RegisterApplicationRestart`, so `RmRestart` restarts nothing for it |
| 5 | `RmEndSession`. **Do not start the host, and do not start or stop the service** | — |
| 6 | Release and close the mutex | With the mutex free, the supervisor respawns the host when there is demand (a bound task, a stream, a job or a prewarm), or when the row or manifest changes; the core re-describes, re-warms and re-opens every provider stream (one result flagged `discontinuity`). Tasks go `WARMING` → `READY` with no client action |

Code: the mutex poll and spawn gate are `conv_host_proxy.c` + `conv_supervisor.c` (`conv_supervisor_set_maintenance`; the per-spawn row check is `registration_allows_spawn` + `conv_supervisor_spawn_withheld`, answered by `service_conversion.c` `sat_registration_current`); the session-end window and the 3 s backstop are `conv_host_os_win.c` (POSIX: `SIGTERM`, `conv_host_os_posix.c`); the exit codes are `conv_host_wire.h`; the `WARMING(updating)` report is `conv_core.c` / `conv_readiness.c`; what the service does with a changed row is §3.8.1 (`service_conversion.c` `rescan` → `rebind_entry`).

- **Exit codes** the supervisor reads are in §4.4. Codes 10–14 are terminal (`FAILED` with a matching reason) until the row changes or a retry; 20 is the update path above; anything unlisted is a crash.
- **Uninstall** is the same sequence without a respawn: the row is gone, the running service stops listing the provider (§3.8.1), and its tasks fall through to the next candidate at the next create (§3.4). A live stream on the removed provider moves once, flagged `discontinuity` (§3.4 rule 5).
- **Old installers that close the service** keep working at the old cost (every session is lost). Nothing in the runtime depends on the mutex being taken; it only prevents a respawn into a half-written install.
- **A combined display + conversion DLL** stays mapped in the service by its display half (§3.7), so for it the service is still what Restart Manager lists. Separate DLLs are the recommended shape for exactly this reason.
- **Lift that still runs through display-plug-in slots** (`dp-lift`, §4.5) stays in the service. Until a vendor ships its separate provider with `Supersedes = dp-lift`, that vendor's display-plug-in installer keeps closing the service.
- **POSIX** has no Restart Manager and no maintenance mutex (the supervisor reads it as always free). A package manager replaces files by rename under a running host, which keeps the old mapping until its next restart; a host asked to exit for an update (`SIGTERM`) exits 20 as on Windows.

**As built and measured (#2056).** What the runtime does at each step above, beyond the table:

- **Mutex probe.** Once a second while the host runs, and on every supervisor pass while the host is down with a respawn due, so a spawn never acts on a stale answer (the host's exit 20 follows the installer's `CreateMutexW` within milliseconds).
- **`RmGetList`** (measured on Windows with the shipping host and a provider DLL): one entry per host process, `ApplicationType = RmOtherWindow` (its hidden session-end window), `bRestartable = FALSE`; never the service process.
- **Graceful close.** `RmShutdown(0)` succeeds: the host logs `WM_QUERYENDSESSION … ENDSESSION_CLOSEAPP` and exits 20. It closes its control channel just before it exits; the supervisor gives that exit 2 s to land before it treats a closed channel as a fault, so the code stays 20 and is never overwritten by a kill's 30.
- **`WARMING(updating)`.** The provider's READY, WARMING and FAILED rows move (detail `updating` in `displayxr-cli conv` and the status snapshot); INSTALLED, EVICTED, `FAILED(RESOURCES)` and the other terminal rows are untouched. A FAILED row follows because the update may replace what failed, and because a warm cut short by the closing host replies (a failure) before the host's exit is seen: left FAILED, that row had no retry and selection fell through for good. A FAILED row drops its backoff and, after a crash loop, its crash history. No crash record, no backoff, no crash-loop accounting. The frame in flight when the host exits is its one casualty.
- **No waits on a host that is down** (backoff, update, mutex held, killed, failed): the proxy refuses commands at once (measured well under 1 ms) instead of queueing them; the stream lane takes no frame from the mailbox meanwhile, so frames stay pending, latest-wins, exactly as while any task is WARMING, and are never counted failed. A refusal still counts as demand.
- **Respawn.** Owed when the closed host had an open stream, a call in flight or a warmed model; otherwise the next demand spawns it. A changed `Version` / `Binary` clears the update state, and the spawn still waits for the mutex. The fresh host is described, the core re-warms the `updating` rows, and every provider stream re-opens on it (an implicit reset).
- **Forced kill.** Measured: `RmShutdown(RmForceShutdown)` against a host that owns a non-pumping window returned `ERROR_SUCCESS` after 35.2 s, and the exit code Windows reported for the killed host was **0**. The core follows the supervisor's classification, never the raw code: an exit 0 the service did not ask for is abnormal, so the tasks go `WARMING(restarting)` with backoff and crash-loop accounting, and the respawn waits for the mutex.
- **POSIX:** `SIGTERM` to the host is the close-for-update request (exit 20, same 3 s backstop); the service never sends it (it closes the host over the channel, or `SIGKILL`s it). With no mutex, the respawn follows demand alone, which is why the manifest and the binary are replaced by rename.

Tests: `tests_conv_proxy` "exit 20 = WARMING(updating); no respawn while the maintenance mutex is held" (every OS, scripted host; includes the sub-millisecond refusal), "RmForceShutdown of a host that cannot answer is the crash path" (Windows), "update flow on the real host" (the shipping host + the sim provider DLL under a real Restart Manager session on Windows, `SIGTERM` on POSIX); `tests_conv_readiness` "host closed for update"; `tests_conv_lanes` "a FAILED row follows its host's close for update".

#### 3.8.1 The running service follows the row (the rebind rule)

The service is not restarted by an install, an update or an uninstall, so it must follow a provider's registration row (or POSIX manifest) by itself. The rule:

**Whenever the service re-reads the registrations (the watch of §4.1) and a provider's row differs from the one it holds, it re-reads the whole row and acts on it, once the provider's maintenance mutex is free.**

"Differs" means one of four things, and each has one outcome:

| What changed | What the service does | What `displayxr-cli conv list` shows afterwards |
|---|---|---|
| **A new row** | Registers the provider (as at start): satellite proxy or in-service load, describe cache or a describe spawn | The provider, listed |
| **`Binary` and / or `Version` changed** (an update, or another package taking the row over at a new path) | **Rebinds**: the held row is replaced by the fresh one (name, vendor, version, binary, settings, packs); the capability table takes the new binary path, size and mtime plus `ProbeOrder` and `Supersedes`; the provider's host is spawned from the **new** binary from now on, and a host still running the old binary is closed the closed-for-update way (exit 20 shape, `WARMING(updating)`, no crash accounting) so it is never reused. The new binary is described at its first spawn; a provider that had failed on the old binary is retried | The new `binary` and `version` together; `provenance` classified for the new file; the task selected again once the host is up |
| **The row is gone** (an uninstall) | Marks the provider **gone**: its capability rows are dropped, it is disabled, it is never a selection candidate, its `Supersedes` hides nothing any more (so `dp-lift` or the next provider serves), and the describe cache forgets it | The provider is **not listed**, exactly as on a box where it was never installed |
| **A row that was gone is back** (a reinstall) | Clears the mark, rebinds as above, re-applies `Enabled`, re-describes | The provider, listed and selectable again |

Rules that go with it:

- **Maintenance mutex first.** While `Global\DisplayXR-ConvMaintenance-<id>` is held, a changed row for `<id>` is **not acted on at all**: nothing is rebound, added, removed or re-described, and the held row is left as it was. An installer mid-update may already have written `Binary` while the file is not there yet. The service checks the mutex about once a second and applies the change when it is released; an installer need not touch the registry again to trigger that. A row that did **not** change is never delayed by the mutex.
- **The row is read again for every host spawn.** A satellite's supervisor polls the mutex itself, so it sees a release before the watch has re-read anything. Before it starts a host it asks the service for the provider's row once more (one registry read per host start); if the row is gone or its `Binary` / `Version` differ from the row the service holds, the spawn is taken back — no host is started on the binary that is leaving, and nothing is counted as an exit or a crash — the watch is woken, and the next spawn waits until the row was re-read: at once on the new binary after a rebind, never for a provider that is gone (until it is back).
- **No mutex taken** (an older installer, a hand edit, POSIX): the change is acted on at the next watch wake (500 ms debounce on Windows). If the binary was not in place yet, the spawn fails, the tasks read `FAILED` until the next row change, and the write of `Version` — last, by contract — is that change.
- **Provenance** (ADR-054 N4b) is never cached across a rebind. The service does not map a satellite provider's binary, so the trust decision is made where it always is: by the host process's load gate at the next spawn, and by the status reader from the `binary` the snapshot now reports. A rebound row therefore reads `signed` / `allowlisted` / `unverified` for the **new** file.
- **Live sessions and streams.** A rebind closes at most the provider's own host. Streams keep their handles and their last result, read `WARMING(updating)`, and continue on the new host with one result flagged `discontinuity` — the same cost as the update sequence above, never a client error. A removal moves each live stream on that provider once to the next candidate (§3.4 rule 5).
- **The describe cache** is keyed on (binary path, size, mtime), so the rows of the old binary are never saved under the new binary's key; until the new binary answers, the old rows stay selectable in memory only.
- **POSIX** runs the same rule on manifests (`version` and `binary_path`), with the mutex always free. A package manager that renames a new file over the same path while a host runs is covered by the size / mtime half of the key: the host on the old file is closed and respawned. A replaced binary whose manifest `version` and path are both unchanged is **not** noticed (nothing in the row changed); bump the version. **What wakes the re-read is narrower than on Windows:** the POSIX watch polls the per-user manifest directory only (§4.1), so a manifest replaced in a *system* root (a `.deb`) is followed at the next wake from anything else — a per-user manifest or policy edit, or a CLI policy write (`conv enable` / `disable` / `set`, which ask the service to re-read) — not within seconds of the package operation. Widening that watch to the system roots is not part of this rule.

Limits, by design:

- **The core cannot remove a provider.** Lanes, hosts and stream bindings are indexed by provider slot, so an uninstalled provider keeps its slot (and its idle satellite proxy) until the service restarts; it is marked gone, which is what every reader sees: `conv list` and the status snapshot do not report the slot.
- **A provider loaded *in the service*** (`Hosting=in-service`, or a satellite that could not be hosted) keeps the binary it mapped until the service restarts (§4.1 "No live swap"): the row's new `Version` / `Binary` are recorded and one log line says a restart is needed. A provider the service never managed to load (untrusted, ABI reject, failed negotiate) is loaded again from its new binary.
- **A changed `Hosting`** takes effect at the next service start.
- Only `Binary` and `Version` count as "the row changed". `Enabled`, `ProbeOrder`-only edits, settings and the policy keys keep their own live paths (§3.4 rule 5, §3.9) — a `ProbeOrder` or `Supersedes` edit is picked up with the next `Version` write.

Code: `service_conversion.c` (`rescan`, `rebind_entry`, the deferred-change wait `maint_wait_main`); the decision is `conv_registration_action` and the table updates are `conv_registry_rebind` / `conv_registry_set_registered` (`conv_registry.c`), reached through `conv_core_rebind_provider` / `conv_core_set_provider_registered`; the host side is `conv_host_proxy_rebind`. Tests: `tests_conv_registry` ("a rebound registration …", "a removed registration is gone …", "… under a held maintenance mutex is deferred"), `tests_conv_snapshot` ("the live rows follow a rebound and a removed registration"), `tests_conv_proxy` ("a registration rebind makes the next host load the new binary; the old host is not reused").

**Does the service ever map the files? (roadmap §11.2, answered 2026-10-13.)** No *weaving* path does: per-window display processors never call the lift slots; the only caller is the lift thread's dedicated lift DP (`d3d11_lift.cpp`, created through `create_dp_d3d11_lift` or the NULL-window factory), which is the `dp-lift` adapter's backend (§4.5). But that adapter **does** load the vendor module into the service: the shipping display plug-in loads its conversion module (and the module's inference runtime) on the first `lift_get_caps`, into process-global state, and never unloads it. So:

- **While `dp-lift` serves** — once anything has activated it in this service process (a warm, a stream create, a v3 stream through the adapter) — `RmGetList` on the module's files **lists `displayxr-service.exe`**, and keeps listing it until the service restarts, even after a provider with `Supersedes = dp-lift` is installed.
- **Once a provider with `Supersedes = dp-lift` is registered when the service starts**, the adapter is hidden, never selected, never warmed, and the module is never mapped into the service: only the host is listed. (#2056 removed the last side door: a v3 `lift_get_properties` used to activate the legacy lift DP to look for the GAUSSIANS mode even when `dp-lift` was hidden; it now only peeks at an already-activated module.)
- **A combined display + conversion DLL** (§3.7) is always listed under the service, because its display half is mapped there.

**What a vendor installer must do.** Hold the mutex, register *every* file it will replace (the provider DLL, the conversion module, the module's runtime), and act on what `RmGetList` reports. If only `displayxr-conversion-host.exe` is listed, the update costs nothing (above). If **`displayxr-service.exe` is listed** — the first install of a separate provider on a box where `dp-lift` already loaded the module, an older plug-in, or a combined DLL — follow the service's own Restart Manager contract ([`service-architecture.md` §1.5](../../architecture/service-architecture.md#15-restart-manager--the-contract-for-third-party-installers-windows)): `RmShutdown(RmForceShutdown)` (the module's non-pumping window makes `0` fail), replace, `RmRestart` (the service comes back non-elevated with `--rm-restart`), at the old cost (every session `XR_ERROR_INSTANCE_LOST`). The same session handles both cases; the installer never `taskkill`s either process.

The runtime packages **ship and register `sim-conversion`** (ADR-054 §2 clause 3 — every class ships its reference): the Windows installer writes the `sim-conversion` row (ProbeOrder 250, `Packs` = its fake pack, Version last) and allowlists the DLL, the `.deb` and tarball ship `DisplayXR-SimConversion.so` with `250-sim-conversion-conversion-provider.json`, the macOS `.pkg` likewise. It stays inert until `ENABLE` = 1 (FALLBACK, setting-gated, §6.1), so a user install gains a listed-but-disabled row and nothing else; `register_dev_plugin.bat conv sim` repoints that row at a dev build.

---

### 3.9 Component settings — the one options contract (ADR-054 decision 7, N3c)

Every component class — display processors (plugin-discovery.md §2.3), input
providers (input-provider-discovery.md § *Component settings*), conversion
providers — carries its per-component settings the same way, and a provider
reads them **only through its host iface**, never from its own environment
(§2.4; `xrt_conversion_plugin_host_iface::get_setting(key, buf, cap)` keeps
its keyless v1 shape — the host binds the provider — and the shared store
behind it is `xrt/xrt_component_settings.h`'s). This section is the
conversion wording of the contract the §3.1 `Settings\*` row and §3.2
`DXR_CONV_<ID>_<KEY>` already described; what N3c adds is the **per-user tier**
and the verbs.

| Tier | Where | Wins over |
|---|---|---|
| 1 — environment | `DXR_CONV_<ID>_<KEY>` in the **hosting** process's environment (the service's, or the satellite host's; §3.2); `<ID>` = the id upper-cased, `-` → `_` (`DXR_CONV_SIM_CONVERSION_ENABLE`). Android: the `debug.xrt.` system property of the same name. A set-but-empty variable is unset. | everything — the `u_setting` rule |
| 2 — user | Windows: `HKCU\Software\DisplayXR\ConversionProviders\<id>\Settings\<KEY>` (`REG_SZ` or `REG_DWORD`). POSIX: `<id>.settings.json` in the per-user manifest dir (a flat object `{"KEY": "value"}`). | tier 3 — unless HKLM `ConversionProviders\Policy\Lock` = 1 (§3.1), which hides the user tier (never the environment) |
| 3 — machine / manifest | Windows: `HKLM\…\ConversionProviders\<id>\Settings\<KEY>` (64-bit view, §3.1). POSIX: the manifest's `settings` object (§3.5). | the provider's compiled default |

Values are strings; the provider parses. Keys are `[A-Za-z0-9_]`, not
digit-first, matched case-insensitively and conventionally upper-case.
**Only `Settings\*` is ever read from HKCU / the per-user file**: a per-user
store can change what a registered provider is *told*, never which binary
loads. `u_setting_is_managed`'s allow-list is a different store this contract
never touches.

**Verbs** — one spelling across `dp` / `input` / `conv`
(`cli_component_options.c`; §7.1):

| Verb | What |
|---|---|
| `displayxr-cli conv options <id> [--json]` | Every key the provider declares (`xrt_conversion_plugin_iface::describe_settings`, appended past `destroy`, `XRT_CONVERSION_PLUGIN_HAS_DESCRIBE_SETTINGS`; or the POSIX manifest's `settings_schema` array `[{"key","type","default","help"}, …]`) unioned with every key the stores hold: key, type, default, effective value and its source (`environment` / `user` / `machine` / `manifest` / `absent`). Loads + negotiates the registered binary (no probe, no `describe_cap`) to ask it; the built-in `dp-lift` adapter has no row and no settings. |
| `conv set <id> <KEY> <value> [--machine]` | Writes the per-user store (no admin) or, with `--machine`, the HKLM 64-bit view (admin). Refused on POSIX with `--machine` — the manifest's `settings` object is the machine store there and is edited by hand. An unregistered id or an invalid key is refused with nothing written. After the write the CLI reads the key back and prints *Effective now:* the value the provider will actually see and why — including when the environment or `Policy\Lock` overrides what was just written. |
| `conv unset <id> <KEY> [--machine]` | Removes it from that store; absent is success. |

**When it applies.** The running service re-describes on its registry watch
(§4.1), re-reading tiers 1 and 2 live through its per-provider host, so a
`conv set` reaches the next re-describe / next stream or job create; a live
stream never moves. (Display processors and input providers read at init
instead: next session / service start.)

**Reference implementation.** `sim-conversion`'s `ENABLE` (§6.1): `conv set
sim-conversion ENABLE 1` makes `conv list` negotiate and select it; with
`DXR_CONV_SIM_CONVERSION_ENABLE=0` in the service's environment `conv
options` reports `source: environment` and the provider declines again.

## 4. Lifetime and hosting

### 4.1 Loading policy

- **Every registered provider is negotiated, probed and described** once per hosting process (the service, or the provider's own host). Descriptions fill the service's capability table — one row per provider × capability — **before any model load**, so a create is validated against what a provider *can* do while it is still cold.
- **Persisted describe cache.** The service stores the last describe result per (binary path, size, mtime) and reloads it at start, so the table is never empty after the first run and hosts **spawn lazily**: on first demand, on a cache miss, or on a re-describe trigger.
- **In-process apps never load conversion providers.** They reach the service over the ADR-049 lift link, generalised to every graphics API. One model per machine. This is a deliberate asymmetry with display processors and input providers. With no service, in-process sessions report the task absent; the headless CLI may host a provider in-process for `conv probe` and selftest only.
- **Re-describe triggers:** `notify_changed(0)`; a `get_generation` change; a change under the HKLM or HKCU root — delivered by the service's **one** component-policy watch thread shared with the display and input classes (`service_component_watch.c`: `RegNotifyChangeKeyValue` on every class root, debounced 500 ms; a 2 s mtime poll of the per-user manifest dir on POSIX — not inotify / FSEvents, see the file comment); the DIAG reselect call; a model download completing; a 30 s safety poll. A root change also re-reads the policy and applies it live (§3.4 rule 5), and re-reads every registration row: a row that changed, appeared or disappeared is followed without a service restart (§3.8.1).
- **No live swap** (ADR-045). A capability with live streams is never replaced. A new preference applies to the next stream create. A changed binary on a satellite is drained to a fresh host at a frame boundary (the one move §3.4 rule 5 allows; the fresh host loads the binary the row names **now**, §3.8.1); in-service it is adopted at the next service restart (handles are leaked by design) and logged once.

### 4.2 Prewarm and keep-alive

- **Trigger:** a **`conv_hint_interest(tasks)`** message the client sends when an instance enables `XR_DXR_lift` — IPC sessions at `xrCreateInstance`, in-process sessions when the lift link opens. The `PrewarmOn` policy (§3.1) decides what the service does with it: `interest` prewarms on the hint (default on mains power / desktop), `first-create` waits for the first stream or job create (default on battery), `start` prewarms at service start (kiosk opt-in). Meanwhile readiness is honest: apps see ACTIVATING, never UNAVAILABLE.
- **What:** CTRL calls `warm` on the *selected* capability of each `Prewarm\<task>` (default `views-mono`, `depth-video`). When a row goes terminal (failed, absent, unlicensed, disabled), CTRL applies the policy again, so the capability selection now falls through to is warmed too: a client that waits for READY before its first create (the DisplayXR Browser) is never left at ACTIVATING on a cold fallback, and the rebind (§3.4 rule 5) only moves streams that exist. Once every candidate is terminal, nothing is selected and nothing is warmed, so this cannot loop. The same holds for a provider added later and for rows a registry change brought back. Each follows the policy once its trigger has fired: at service start for `start`, after the hint for `interest`, after the first create for `first-create` (never before it).
- **Keep-alive:** a prewarm-task model is never evicted on idle (`KeepAliveSec=0`); a job-only model evicts after 600 s idle; nothing evicts while bound. There is no VRAM-pressure eviction in v1. On Linux the socket-activated service exits after its last client (`service-architecture.md` §1.1), which bounds keep-alive: the first client after that cold-warms.
- **Backoff:** `FAILED` + retryable backs off from 15 s, doubling to 10 min. A network failure blocks nothing and shows its reason in the tray.

### 4.3 Readiness

Readiness is per (provider, capability). The runtime keeps the FSM; the provider answers `get_state` from memory (ADR-053 decision 6).

| State | Value | Meaning | Selection |
|---|---|---|---|
| `UNKNOWN` | 0 | not yet described | — |
| `READY` | 1 | resident; converts now | selectable |
| `WARMING` | 2 | load / licence / compile / restart; progress valid | **waited for** |
| `ABSENT` | 3 | dependency or model not installed, or its download forbidden by policy | falls through |
| `INCOMPATIBLE` | 4 | installed but unusable (version / OS / GPU / driver) | falls through |
| `UNLICENSED` | 5 | | falls through |
| `FAILED` | 6 | `failure_reason` says which; `retryable` says whether a later `warm` may succeed | falls through for new creates |
| `DISABLED` | 7 | configuration | falls through |
| `INSTALLED` | 8 | present and cold; `warm` makes it READY | waited for |
| `DOWNLOADING` | 9 | model bytes in flight (host-side); progress valid | waited for |
| `EVICTED` | 10 | was READY; unloaded on idle | waited for |

**Non-terminal** below means one of the four waited-for states.

**Transitions.**

| From | Event | To |
|---|---|---|
| — | described, task declared | `INSTALLED` |
| — | binary missing / ABI rejected | `ABSENT` (reason) |
| `INSTALLED` / `EVICTED` | warm requested (prewarm, create, `conv warm`), model blobs missing | `DOWNLOADING` |
| `INSTALLED` / `EVICTED` | download forbidden by policy | `ABSENT(policy)` |
| `INSTALLED` / `EVICTED` / download done | model present | `WARMING` |
| `INSTALLED` / `EVICTED` | model estimate exceeds the adapter's memory | `FAILED(RESOURCES)`, not retried until the budget changes |
| `WARMING` | provider ready | `READY` |
| `READY` | idle past keep-alive (§4.2) | `EVICTED` — never while a stream or job is bound |
| `READY` / `WARMING` | host crash or watchdog kill | `WARMING` (`restarting`, attempt n); streams survive |
| any | crash-loop cutoff (5 abnormal exits in 10 min) | `FAILED(crash_loop)` |
| `WARMING` | licence / platform / network failure | `FAILED(reason)` |
| `WARMING` | the provider's inference runtime is present but older than the provider's floor | `FAILED(VERSION)`, never `FAILED(MODEL)`: the dashboard must say "too old", not "missing" |
| any | `conv disable` / `Enabled=0` | `DISABLED` |

**Retry triggers.** A registry change; `displayxr-cli conv warm`; an app's warm (`xrRequestLiftTaskWarmDXR`, `conv_request_warm`) on a task no selectable row serves, for its rows in `FAILED` with `retryable` set only (a composed task: the depth rows it is composed from; not a crash loop, not `ABSENT` or a non-retryable `FAILED`, which only `conv warm` retries), with one WARN `app warm <task>: retrying a retryable failure`, and like `conv warm` it restarts the row's backoff; a create for a task whose only candidates failed more than 30 s ago; the backoff timer for network-class failures; 30 min after a crash-loop cutoff; the provider's host closing for an update (§3.8, `WARMING(updating)`); the provider reading retryable again.

**The provider reading retryable again.** A failure recorded as not retryable has no timer. CTRL keeps polling `get_state` for such a row (a cached answer for a satellite host, so the poll costs nothing), and when the provider answers `FAILED` or `ABSENT` with `retryable = 1` it arms the ordinary backoff (15 s, doubling to 10 min): the row stays `FAILED` with its reason, reads retryable, and the timer re-warms it. One WARN per failure says so (`the provider reads retryable: retrying in N s`). The case it closes: a host respawned while the provider's inference runtime was being installed reads it absent (retryable), and the row the install's close failed never tried again. Not polled: a host that is down (its cached answer is the old process's), a host that failed terminally (below), a provider being retried for a registry change, and `FAILED(RESOURCES)`, which waits for a budget change; an `ABSENT` answer for `POLICY` arms nothing. While a warm that retries the row's failure runs (the timer's, `conv warm`'s on a `FAILED` row, a create's retry), a `FAILED` answer is not taken as that warm's: a satellite's cached state moves only when its host reports, so right after a retry submits its warm it can still read the failure being retried. Taking it would fail the row again and ignore the warm's READY until the next timer. The warm's completion reads the state afresh and reports the result. A first warm is not held this way: a `WARMING` row whose own warm is still queued behind a sibling's follows a provider that reports `FAILED` at once, so selection moves on without waiting for that warm (#2834). A **cold** row of a provider its platform made unusable (describe read PLATFORM_ABSENT or INCOMPATIBLE, #2828) gets the same timer when its capability reads `ABSENT`, retryable: selection drops an unusable provider, so nothing would warm the row, and only a warm re-checks the platform. The case: a registry change returned the FAILED rows to `INSTALLED` (dropping their timer) and re-described through a host that had probed mid-install, so the provider stayed off until a service restart. A satellite proxy re-reads the provider status (`GET_PROVIDER_STATUS`) before every re-describe, not only at bring-up: the warm that finds the platform bumps the provider's generation, and the re-describe that follows must see the new status, or the registry would keep dropping a provider whose capabilities read READY. A cold `ABSENT` row of a usable provider is a model to fetch at warm (§5.4) and is never failed. One WARN: `platform unavailable, the provider reads retryable: re-checking with a warm in N s`.

**No latch.** The `activated` flag that leaves lift unavailable until a service restart (`d3d11_lift.cpp:847-858`) is gone. State is always the provider's current answer. "Nothing available" is a state with a reason and a retry trigger, never a terminal latch.

**Consumer rule.** A non-terminal state means wait or poll; the runtime never answers "unavailable" for a state that will become READY. Every transition bumps a generation, pushes a state-change event to bound connections, and logs one WARN.

**Spec-3 mapping** — the only coarse mapping; the header carries no coarse-state helper. `XrLiftPropertiesDXR` reports:

| Spec-3 state | When |
|---|---|
| `READY` | any advertised mode's backing task is READY |
| `ACTIVATING` | otherwise, while discovery has not settled (some registered provider neither described nor terminal) **or** any backing task is non-terminal — even before any mode bit is set |
| `UNAVAILABLE` | otherwise |

Golden test: properties queried on a cold boot before the first describe return ACTIVATING.

A provider whose host failed terminally (the satellite supervisor latched FAILED: a declined probe / negotiate failure — e.g. the opt-in `sim-conversion` with `ENABLE` unset —, an ABI reject, a licence or device refusal) counts as terminal for discovery, and every task it backs goes `FAILED(<host reason>)`, not retryable — the cold `INSTALLED` rows from the describe cache included, since nothing can serve them — so a spec-3 caller reads UNAVAILABLE instead of ACTIVATING forever (#2279). Tasks another live provider backs are unaffected. A configuration change (`conv set` / `conv enable`, a registry edit) clears the latch: the rows go back to `INSTALLED` (ACTIVATING) and warm to READY.

### 4.3a Licence state: the user's entitlement (ADR-054 N5)

Three things in this class are called "licence", and they answer different
questions:

| What | Question | Where |
|---|---|---|
| Licence **class** (`XRT_CONV_LICENCE_PERMISSIVE` / `_COMMERCIAL` / `_RESEARCH_ONLY`, per capability) and `XRT_CONV_CAP_LICENSED_LOCAL_INSTALL` | under what **terms** does this model ship? | the `AllowResearchOnly` gate, §3.4 step 2 and § *Licence gate* below. Unchanged |
| Readiness `XRT_CONV_STATE_UNLICENSED` (per capability; `XRT_CONV_FAIL_LICENCE`) | can this capability serve **now**? | §4.3; selection falls through it, §3.4 step 4. Unchanged |
| Licence **state** (per provider: `licensed` / `trial` / `expired` / `unlicensed`, with source, expiry, message, purchase URL) | does **this user** hold an entitlement to the provider? | the optional `get_license_state` slot, the contract every component class shares (plugin-discovery.md §2.4) |

The third maps onto the second, so nothing in selection is new: **while a
provider's licence state is `unlicensed` or `expired`, the runtime reads every
one of its capabilities as `XRT_CONV_STATE_UNLICENSED` with
`XRT_CONV_FAIL_LICENCE`** (`xrt_conv_state_apply_license`, applied where the
provider's `get_state` is read: the in-process host, which the satellite host
serves through too, and the headless status pass). Step 4 of §3.4 then falls
through to the next candidate. `licensed`, `trial` and a provider with no
slot (`not_applicable`) leave each capability's own state alone, and a
provider may keep reporting `UNLICENSED` per capability itself, as before.

- **Threading.** `get_license_state` is a [C] slot: from memory, any thread,
  concurrent with anything; it runs with every readiness read.
- **Live change.** A provider whose licence state changes calls
  `host->notify_changed(0)` like for any other readiness change. A satellite
  host also watches the state itself and asks the service to re-describe when
  it crosses the blocking line, so the selection follows either way.
- **Activation.** The optional `activate` slot receives an opaque token; it
  may block for a few seconds and never overlaps another `activate` on the
  provider. `displayxr-cli conv activate <id> <token | @file>`.
- **A licence key** may be a setting of type `secret` (§3.9): stored with
  `conv set`, read through `host->get_setting`, never printed.
- **Where it shows.** `conv list` has a `licence` column; each provider row of
  `conv list --json` carries the whole `licence` object, and the status
  snapshot row (§7.3) its compact form.

### 4.4 In-service and satellite hosting

Both hostings implement the same service-side **host interface** (describe, warm / evict, stream open / reset / close, submit, job submit / cancel, register image, heartbeat, shutdown; callbacks for state, completion, progress and log). The provider ABI cannot tell them apart.

**In-service (P1).** The provider DLL is loaded in the service with one exec thread per provider, a single-threaded executor that behaves exactly like a satellite. It still receives shared handles, opened once per slot lifetime. Used by the legacy adapter (always), the sim provider in P1, and any row with `Hosting=in-service`. Cost: a provider crash, `exit()` or heap corruption takes the service and every app down; a hung provider can only be abandoned (`FAILED(hung)`) until the service restarts.

**Satellite (P2).** `displayxr-conversion-host.exe --provider <id>`, one per provider DLL, spawned lazily by the service's supervisor in a job object (`KILL_ON_JOB_CLOSE`; parent-death signal on POSIX), at medium IL — it exits if elevated. The host writes its own minidumps. A host with no bound task and no prewarm exits after **10 min** idle. P2's test vehicle is the sim provider's D3D11 NT-handle + fence path plus the CI kill tests.

- **Channels.** Control over a named pipe / AF_UNIX socket ACL'd to the service user; data over a pair of shm rings per lane with one wake signal each way. Ring records carry image indices, never handles.
- **Handles.** The service holds the only cross-process right: it **pulls** host-allocated output handles with `DuplicateHandle(host → self)` through its own handle on the host process. The host never holds a handle to the service process. POSIX: `SCM_RIGHTS` both ways.
- **GPU sync.** Shared fence values; keyed mutexes are never used service ↔ host. **The service never enqueues a GPU wait on a host-signalled fence on any compositor context.** It observes completion from the CPU on the dispatcher thread (`SetEventOnCompletion` or a fence poll, with a timeout) before it consumes a host output; the client-facing export path follows the same rule. CI case: kill the host between submit and signal; the compositor frame rate is unaffected.
- **Failure.** A crash fails in-flight work, reports `WARMING(restarting)`, keeps stream handles and the last published result, and respawns with backoff (0.5 s doubling to 30 s). Exit 20 respawns only per §3.8.
- **Exit codes** (`conv_host_wire.h`; an own namespace, unrelated to selftest's exit 13):

  | Code | Meaning | Supervisor |
  |---|---|---|
  | 0 | orderly: a requested shutdown, or the 10 min idle exit | not a crash |
  | 2 | bad command line | `FAILED`, not retryable |
  | 10 | ABI reject; also a refused hello (git-tag or wire-family mismatch) | `FAILED` until the row changes or a retry |
  | 11 | negotiate or describe failed | same |
  | 12 | licence (reserved: an unlicensed capability is reported as state, not as an exit) | same |
  | 13 | no usable device on `--adapter-luid` | same |
  | 14 | refused to run elevated | same |
  | 15 | the inherited control channel is unusable | crash accounting |
  | 16 | the provider's probe declined (`XRT_ERROR_PROBER_NOT_SUPPORTED`): an opt-in provider not enabled (sim-conversion without `ENABLE=1`), or nothing to serve here. Not an error: the host logs it at WARN | `FAILED` (`probe_declined`) until a configuration change. The service reports the provider's row as `load: PROBE_DECLINED` (hint `probe returned -17 ...`), the same word the headless CLI pass uses, until a host comes up or the row is rebound to another binary (§3.8.1); it stays through a retry |
  | 20 | closed for update (§3.8) | no backoff, no crash accounting; respawn only per §3.8 |
  | 30 | killed by the supervisor (call watchdog, hello timeout, heartbeat silence) | crash accounting |
  | other | crash; the host wrote a minidump | backoff, crash-loop cutoff |
- **Logs:** `DisplayXR_conversion-host_<id>.<pid>_<ts>.log`; WARN+ lines are forwarded into the service log, prefixed `[conv:<id>]`. The host's **stdout and stderr** go to `DisplayXR_conversion-host_<id>.stderr.log` in the same per-user log directory (one file per provider, appended across host starts with one `=== … starting the conversion host …` line each, moved to `.stderr.log.1` at a start once past 1 MiB). That file is where a provider's own `fprintf(stderr, …)` lands, e.g. a backend falling back to the CPU, and anything printed before the host's logger starts or as it crashes. The service logs its path once, `[conv:<id>] the host's stdout / stderr go to …`; a file it cannot write never stops the host.
- **Licence state (ADR-054 N5, §4.3a).** The provider runs in the host, so its licence state crosses the control channel: the host sends `LICENSE_STATE` (0x0008, the flat twin of `xrt_component_license_state`) once it has one to report and again on every change, plus `STATE_CHANGED` with cap 0 when the state crosses the blocking line, so the service re-describes and selection follows. A provider with nothing to report sends nothing: the channel is byte-for-byte what it was. The service hands an activation token to the provider with `ACTIVATE` (0x0116; the token is opaque to both ends and neither logs it), and the reply carries the provider's answer and its state after the call. Exit code 12 stays reserved: an unlicensed provider is a state, not an exit.

### 4.5 The legacy DP-lift adapter (`dp-lift`)

A runtime-internal provider with no DLL and no negotiate: a synthetic row at **ProbeOrder 150**. It wraps whatever the lift-only factory resolves to today — the active display plug-in's `create_dp_d3d11_lift` (`xrt_plugin.h:1261`, plumbed at `target_instance.c:136-143`), else the ordinary D3D11 factory with a NULL window (`comp_d3d11_service.cpp:35798-35799`, `d3d11_lift.cpp:837-839`) — and its D3D11 lift slots (BASE+25..29, +33).

- **Listed only when the display driver offers lift (#2769, the 2026-11 decision).** No display driver carries a 2D-to-3D converter from now on; converters ship only as conversion providers. So the row is registered in the service, and listed by `conv list` / `selftest` / the Dashboard, **only when the active display plug-in exports the lift-only factory** (`create_dp_d3d11_lift`). That is the one cheap, truthful sign that a driver offers lift: the runtime reads a pointer and creates nothing. A driver without it gets no row at all, and the service logs one line saying so. The live service and the headless pass use the same test, so they agree. Not covered: a plug-in that fills the lift slots on its ordinary factory but exports no lift-only factory is no longer probed (that needed a display processor created on a NULL window just to look); the slots and the factory were introduced together and every released plug-in that fills the slots exports the factory.
- **The answer is re-checked while the service runs:** when the GPU side attaches, on every display re-probe and on a `DisplayProcessors` registry change. A plug-in that offers lift and is adopted after the service started gets its row then. The other direction is not live: the conversion core cannot remove a provider, so a row that was registered stays until the service restarts and answers `ABSENT`, as it did before this rule.
- **Hosting: in-service, always.** It needs the display plug-in, which never leaves the service (ADR-035 D4), and the lift-only factory assumes the service's context. It ignores `Hosting`.
- **Hidden** when a registered provider declares `Supersedes = dp-lift`, so a vendor's new provider and its old DP slots are never listed twice.
- **Re-resolved on every retry** from the plug-in that registered it, never from the per-window DP factory; a display plug-in swap (`refresh_display_processors_cb`, `target_instance.c:565`) re-describes it.

**Static describe.** If the active display plug-in exposes the lift-only factory, the adapter declares `DEPTH_MONO`, `DEPTH_VIDEO` and `VIEWS_MONO` (min 2, max 8) as **INSTALLED** with provisional outputs, without calling the factory. It refines the declaration after the first `lift_get_caps`, and reports `ABSENT` only after the factory refuses or the module reports ABSENT. "Not yet asked" is never terminal.

**Capability refinement** from `lift_get_caps` (polled ≤ 1 Hz while not READY):

| Legacy mode bit (`xrt_dp_lift.h:42-45`) | Capability (`cap_id`) | Mapping |
|---|---|---|
| `DEPTH` | `DEPTH_MONO` (1) + `DEPTH_VIDEO` (2), stream | `content_hint` PHOTO / VIDEO. RELATIVE → `AFFINE`, METRIC → `METRIC`. `TEMPORAL` on cap 2 only |
| `SBS`, `NVIEW` | one `VIEWS_MONO` (3), min 2, max = `caps.max_views` (2 when only `SBS`) | `outputs = VIEWS` (+ `DEPTH` iff `AUX_DEPTH`); aux kind from `aux_depth_semantics` + encoding. `max_views` is now **enforced** |
| `GAUSSIANS` | none | no shipping plug-in implements the blob slot |

All three capabilities: `licence_class = UNKNOWN`, `commercial_ok = 0`, **exempt from the `AllowResearchOnly` gate** (grandfathered: the user installed that module before the gate existed; the module's own licence string from the plug-in's detail text is shown in the dashboard, and a shipping module reads "internal use only", so COMMERCIAL would be a lie); `backend` and `model_version` from the caps; `max_streams` from the caps (0 → 4); `import_memory_kinds = CPU | NT_HANDLE`; `EXPLICIT_VIEWPOINTS` + `OFFAXIS_CAMERA` only when the plug-in's `struct_size` covers the ADR-048 policy fields. They share one module state and exclude nothing: depth and views streams run at once, as today.

**State is a plain copy:** `caps.module_status` when non-zero (values asserted equal); else READY → READY, ACTIVATING → WARMING, UNAVAILABLE → ABSENT. Terminal states are re-polled at 0.1 Hz. Depth metadata maps onto `xrt_conv_depth_info` field by field with `intrinsics_source = ASSUMED`; `range_*` stays 0 because the legacy contract cannot express it.

**Deprecation path.**

| Step | When | What |
|---|---|---|
| Freeze | P1 | Nothing is ever appended to `xrt_dp_lift.h`, the D3D11 lift slots or `create_dp_d3d11_lift`. A header banner says so; the header stays in `downstream-pins.json` `feature_surface` so a stray edit still trips the repin gate. Frozen as dead ABI under `XRT_PLUGIN_API_VERSION` 5. |
| Parallel | P3 | The vendor ships a separate conversion provider with `Supersedes = dp-lift`, satellite-hosted; it may keep filling the DP slots for older runtimes (ABI 5 unaffected). |
| Deprecate | **as built, 2026-11 (#2769 step a, "hide")** | Chosen by the 2026-11 decision in place of the WARN this row used to describe (never built): the row exists only when the active display driver offers lift (the rule at the top of this section). Nothing is deleted: a plug-in that still fills the slots is served exactly as before. One WARN when the row is registered; one line when it is not listed. The in-tree `sim_display` follows the same rule: it exports the lift-only factory only with its test converter on (setting `LIFT`). |
| Remove | the next `XRT_PLUGIN_API_VERSION` major (**v6**), whenever it happens for its own reasons | the slots leave with the v6 layout; `xrt_dp_lift.h` is deleted. No lift-only major bump: dead appended slots cost nothing (ADR-020 §2). |

---

## 5. Model packs (schema 2)

Schema 2 replaces the browser's `models.json` schema 1. The browser's store is deleted in P4, so schema 2 carries no schema-1 compatibility block.

### 5.1 Ownership and location (ADR-053 decision 7)

| Thing | Owner | Where / rule |
|---|---|---|
| Store root (blobs + stamps) | **the runtime** (service / host); the runtime installer creates it | Resolved in order: `HKLM\Software\DisplayXR\Models\Path`, then `HKLM\Software\DisplayXR\Browser\ModelsPath` (so installed blobs are not re-downloaded), then `%ProgramData%\DisplayXR\Models`. The browser installer writes both keys for as long as it ships models. The browser uninstaller must never delete the store once the `Models` key exists (it deletes `blobs\` today); the runtime treats a wiped store as `DOWNLOADING`, never as a latched failure |
| Layout, write protocol, read check, ACL | unchanged from the browser's model-distribution contract | `blobs/<sha256>`; `<sha256>.<nonce>.part`; `.ok` stamp written **last**; read check = stamp + size; ACL `*S-1-5-32-545:(OI)(CI)(RX)` + `(CI)(WD,AD)` by SID |
| Load check | **the host** | verified on entry, size-checked on every load (ADR-057 amendment 2026-11-22): a blob is hashed once, when it enters the store; a load in any process checks stamp + size + a trusted writer and does not hash. A blob another local user wrote is hashed on its first load per process; `DXR_CONV_STORE_FULL_VERIFY=1` and `conv models verify` re-check on demand (§5.4) |
| Pack manifests | **each provider ships its own** `<pack>.models.json` | registered via `Packs` (registry) / `packs[]` (POSIX manifest) |
| Download | **the host**, on `model_request` | Range resume; follow redirects; 200-instead-of-206 restarts; verify size then sha256; rename; stamp last. Shows as `DOWNLOADING`. Concurrent requests for one sha256 share one download. Asks before > 100 MB on metered networks; a refused or policy-forbidden download is `ABSENT(policy)` |
| Pre-fetch | the installer, as a SYSTEM writer | only `prefetch: true` commercial blobs |
| Variant choice | **the provider** | picks a variant for its backend and device, then asks by ref |
| GC | manual | never automatic; `displayxr-cli conv models prune` deletes blobs no registered pack references |

### 5.2 Schema

```jsonc
{
  "schema": 2,
  "pack": "dxr-open-depth",                 // unique; == the registered pack id
  "generated": "2026-10-12",
  "provider": "open-conversion",            // consuming provider id (informational)
  "blobBaseUrl": "https://github.com/DisplayXR/displayxr-models/releases/download/blobs",
  "models": [{
    "name": "depth-large",                  // unique in the pack
    "version": "1.0.0",                     // bump on any byte change; never re-point name@version
    "task": "depth-mono",                   // depth-mono | depth-video | disparity-stereo | views-mono |
                                            //   views-from-depth | splats-mono | splats-stereo | aux:<x>
    "pipeline_tag": "depth-estimation",     // optional
    "io": {
      "input":  { "color_space": "srgb", "range": [0, 1], "resolution": "dynamic-multiple-of-14",
                  "native_long_edge": 770, "temporal_window": 1, "intrinsics_in": "optional" },
      "output": { "depth_kind": "metric", "measure": "planar", "intrinsics_out": "estimated",
                  "confidence": false, "coords": "opencv", "splat_format": null }
    },
    "license": {
      "spdx": "MIT", "link": "https://…", "commercial": true, "attribution": "…",
      "dependencies": [{ "name": "backbone", "spdx": "Apache-2.0", "commercial": true }]
    },
    "provenance": { "source_url": "https://…", "base_model": "…", "converted_by": "…" },
    "prefetch": false,                      // in the installer's default pre-fetch set
    "variants": [{
      "id": "gpu-fp16",
      "backend": "<inference-runtime>",     // an inference runtime id, or vendor:<x>
      "ep": ["<execution-provider>"],       // acceptable execution providers, preference order
      "precision": "fp16",
      "os": ["windows>=10.0.19041"],
      "min_vram_mb": 2048, "min_ram_mb": 3000, "min_driver": null,
      "est_warmup_ms": 2500, "est_latency_ms": { "770": 1300 },
      "files": [{ "role": "model", "format": "onnx", "sha256": "<64 hex>", "size": 715220757 }]
    }]
  }],
  "defaults": { "depth-mono": { "low": "depth-small", "medium": "depth-medium", "high": "depth-large" } }
}
```

### 5.3 Rules

- **Commercial is an AND, over the runtime too.** `license.commercial` is the AND over the model, every `dependencies[]` entry and the inference runtime the provider loads. Any `false` or missing value makes the capability `RESEARCH_ONLY`, selectable only with `AllowResearchOnly`.
- **Verified on entry; size-checked on every load; full re-check on demand.** A blob is hashed once, when it enters the store: a download is hashed while it streams, a `local_build` script hashes its bytes before it stamps them, and an unstamped right-size blob is hashed by the first request and then stamped. After that no process hashes it again on load: the check is the stamp, the size, and the blob's owner (this user, or an administrator / SYSTEM on Windows, root on POSIX). The owner check is there because the Windows store root lets every local user create files: a same-size blob + stamp another user planted before the real download is not trusted on size, and is hashed on its first load per process as before. `DXR_CONV_STORE_FULL_VERIFY=1` in the hosting process brings back the hash on first load per process for every blob, and `conv models verify` always hashes (§5.4).
- **Signing.** A signed installer MUST NOT pre-fetch a non-commercial blob; the open-provider repo's CI asserts it.
- **Blob identity.** `sha256` + `size` identify a blob; variants may share blobs.
- **URL.** `<blobBaseUrl>/<sha256>.<format>`, unless the model gives its own `url` (§5.5).
- **Locally built models (`local_build`).** A model whose bytes may not be redistributed can be produced on the user's box by a deterministic script instead (ADR-057 §5): the model carries `"local_build": { "script": "<repo-relative path>", … }` (other keys informational) and its files list the sha256 + size the script produces, like any blob. The store treats the bytes like any other blob (hash, stamp, the `AllowResearchOnly` gate on fetch and hand-out); only the outcome of a fetch that finds nothing changes: when the blob is not in the store and no source answered (no `url` / `blobBaseUrl`, or a mirror that does not have it), the result is **`build-locally`** (`CONV_STORE_BLOB_LOCAL_BUILD`), not `network`, and `conv models fetch` names the script. A `url` or `blobBaseUrl` that serves the bytes (a dev mirror) is still fetched normally. `model_request` for a missing locally built blob that nothing can serve (its URL is empty, or a `file://` path that does not exist — a pack with no `url` / `blobBaseUrl` resolves to its manifest's directory) **queues no download**: it returns false, logs `build-locally` with the script, and `model_resolve` reads `ABSENT` with `failure_reason = XRT_CONV_FAIL_MODEL` (missing; not `POLICY`, so a provider that names the model says it must be built rather than that a policy forbids it). This wins over `AllowDownloads` = 0; the `AllowResearchOnly` gate still answers first. It is not sticky: once the script has written and stamped the blob (it hashes the bytes first, which is the entry check) it reads `READY`; a blob written without a stamp is hashed and stamped by the next request. An http(s) mirror is a source and is fetched as usual. A model whose `local_build` also names a `tool` and `sources` can be built by the runtime itself, on the user's explicit request: §5.6.
- **Validation.** `scripts/check_model_pack.py` (open-provider repo) checks the schema and the licence AND; `--verify-store` checks a store against its packs.

### 5.4 The store as built (P4, #2108)

`src/xrt/conversion/conv_model_store.{c,h}` (target `displayxr::conversion_store`) is the one
implementation; both hosts, the CLI and the installer pre-fetch run it.

**Root.** `HKLM\Software\DisplayXR\Models\Path` → `HKLM\Software\DisplayXR\Browser\ModelsPath`
→ `%ProgramData%\DisplayXR\Models` (64-bit registry view); POSIX `$XDG_DATA_HOME/displayxr/models`
(default `~/.local/share`) when writable, else the packaged root `/var/lib/displayxr/models`. `DXR_CONV_MODELS_ROOT`, in the environment of the process that
owns the store, overrides all of them (tests and dev boxes only; the service reads its own
environment, not a client's). Layout:

```
<root>/displayxr-runtime.owner        the runtime claims the root (installer, or the store when it creates it)
<root>/packs/<pack>.models.json       a pack this store provisioned: an absent default set is then "evicted"
<root>/blobs/<sha256>                 bytes; <sha256>.ok stamp written last; <sha256>.<nonce>.part in flight
```

**Packs.** Each registered provider's `Packs` (registry `REG_MULTI_SZ`) / `packs[]` (manifest),
a path relative to the provider binary's directory unless absolute. A relative `blobBaseUrl`
resolves against the manifest's directory (`file://`). `http(s)://` downloads use WinHTTP on
Windows and **libcurl on macOS and desktop Linux** (#2195), loaded at run time with `dlopen`
(`/usr/lib/libcurl.4.dylib`, which macOS always ships; `libcurl.so.4` on Linux), so nothing
links it: a Linux box without libcurl still runs, and a missing blob there is
`FAILED(NETWORK)` with the reason logged (`conv_model_store_http_available()`). Both downloaders
feed the same sink, so the write protocol — `<sha256>.<nonce>.part`, size then sha256 while
streaming, rename without replace, `.ok` stamp (`"<sha256> <size>\n"`) last — is one code path
(`blob_protocol`) on every platform, byte-identical to what the browser writes on Windows. Both
follow redirects (at most 5; libcurl restricted to http / https), give up on a connect after
15 s or a receive stalled for 30 s with no total limit, and report progress per received chunk
into `DOWNLOADING`; a store shutdown aborts a transfer, stalled or not. **As built, neither
resumes with `Range`** (§5.1's contract): an interrupted download restarts from byte 0 under a
new nonce, and the metered-network ask is not implemented on any platform. The host ops carry no provider
context, so a host's store serves the union of the packs it was configured with: the service
every registered provider's, a satellite its own provider's.

**`model_resolve(ref)`** never hashes and never touches the network (a stat of the blob, its owner
and its stamp). `ref` is `<pack>/<model>[/<variant>]` (first variant when omitted) or a bare sha256.
`xrt_conv_model_location::state`:

| state | meaning | provider does |
|---|---|---|
| `READY` | every file present at its size and stamped by a trusted writer (it was hashed when it entered the store), or hashed by this process; `path` = the variant's `model` file | load `path` |
| `INSTALLED` | on disk and stamped, but this process must hash it before handing it out: another local user wrote it, or `DXR_CONV_STORE_FULL_VERIFY=1` | `model_request` (warm-up verifies it) |
| `WARMING` | the store's worker is hashing it (only in the `INSTALLED` cases above, or an unstamped blob entering the store; `progress` n/a, so a multi-GB blob reads `WARMING` for tens of seconds) | wait; it is progress, not a refusal |
| `DOWNLOADING` | in flight; `progress` = bytes / total over the model's files | report `DOWNLOADING` with that progress |
| `ABSENT` | not in the store; `failure_reason = XRT_CONV_FAIL_POLICY` when a request was refused by policy, `XRT_CONV_FAIL_MODEL` when it is a locally built model nothing can fetch (`build-locally`, §5.3) | report `ABSENT` with that reason (the core shows `ABSENT(policy)`) |
| `FAILED` | `NETWORK` (retryable: a new request retries) or `MODEL` (bytes failed size / hash) | report `FAILED(reason)` |

**`model_request(ref)`** queues verification or download of every file that is not `READY` on
the store's one worker thread; concurrent requests for one sha256 share one job. It returns
false for an unknown ref, a policy refusal, or a locally built blob nothing can fetch (§5.3).

**Policy.** `AllowDownloads` (DWORD under `ConversionProviders`, HKCU over HKLM unless
`Policy\Lock`; default 1; `DXR_CONV_ALLOW_DOWNLOADS=0` in the hosting process forces it off): a
missing blob with downloads off is `ABSENT(POLICY)`. A model whose `license.commercial` AND is
false is fetched **and handed out** only with `AllowResearchOnly`; withdrawing the opt-in makes a
present blob `ABSENT(POLICY)` again. `conv models fetch --installer` never fetches one, whatever
the opt-in says.

A change reaches a process that is already running, with no restart. The service's store is told by
the component watch (§4.1). A satellite host gets no message: its store reads the two values itself
(`conv_store_policy_fn`, installed by `conv_host_provider.c`), on every `model_request` and on a
`model_resolve` of a non-commercial model or of one a policy refused before. A `model_resolve` of a
commercial model that was not refused reads nothing. The acceptance record (§5.6.3) is read on every
hand-out in both. A policy refusal is never sticky: once it no longer holds, the next call answers
from what is on disk, so a model built or accepted after the host started serves on the next warm.

**Tamper rejection (verified on entry; size-checked on every load; full re-check on demand).**
Downloaded bytes are hashed while they stream; a part that fails size or hash is deleted and never
renamed. An unstamped blob is hashed before it is stamped; a mismatch deletes it. Once stamped, a
blob of the right size from a trusted writer is handed out with no hash, in every process (a
2.5 GB model used to cost about 19 s of hashing per process). A blob whose size no longer matches
reads `ABSENT` at once, is never handed out, and the next request deletes it unhashed and fetches
it again. A blob another local user wrote, and every blob under `DXR_CONV_STORE_FULL_VERIFY=1`, is
hashed on its first `model_request` per process; a mismatch deletes the blob and its stamp and
fetches it again (`FAILED(MODEL)` when downloads are off). `conv models verify` always hashes.
**Threat model.** The load check catches a partial write, a truncation or append, and anything
that changes the size. It does not catch a same-size in-place edit or bit rot after entry: that is
what the on-demand full check is for. A same-user attacker who can rewrite a blob can also rewrite
its stamp and the pack manifest it is checked against, so a per-process hash never protected
against them; that stays out of scope, as before. A different local user planting a blob is still
caught (owner check, above).

**ACL (Windows).** A root the store (or `conv models init`) creates gets a protected DACL:
SYSTEM and Administrators full; `BUILTIN\Users` `(OI)(CI)` read + execute and `(CI)` create
files / create folders (the service and the browser run as the logged-in user); `CREATOR OWNER`
full on what a writer creates (so a writer can rename and clean up its own parts); `ALL
APPLICATION PACKAGES` `(OI)(CI)` read (an AppContainer reader). Users therefore cannot overwrite,
append to or delete a blob another writer made. An existing root's ACL is left alone.
`tests_conv_store` checks the effective rights of each SID.

**Readiness.** A provider that learns at warm-up that its model is missing reports `DOWNLOADING`;
the core moves the row `WARMING → DOWNLOADING` and on to `WARMING` / `READY` as the provider
reports. A provider `ABSENT` with `XRT_CONV_FAIL_POLICY` becomes `ABSENT(policy)` (a registry or
policy change lifts it). Progress bumps the status generation at most at 2 Hz and only when it
moved 5 % (or reached 100 %), so `status --watch` and the dashboard stay quiet during a download.

**Snapshot.** The CLI adds `conv_model_store` (`root`, `source`) and `conv_packs[]` to every
snapshot it prints, read from disk (no IPC): `display-dashboard.md` §3.3.

**CLI.** `conv models list [--json]` (per pack and model: on disk, stamped, in flight),
`verify` (re-hash every referenced blob, whatever the load rule says; a tampered one is deleted;
exit 1 when any is),
`prune` (delete blobs no registered pack references), `fetch <pack-url|path> [--prefetch]
[--model <name>] [--installer]` (the write protocol on the calling thread; `--installer` =
nonce `installer`, stamped blobs skipped without hashing, non-commercial models never),
`init [--root <dir>]` (create the root with its ACL and marker). `fetch --prefetch` with no URL
pre-fetches every registered pack's `prefetch` models. `fetch` honours `AllowResearchOnly` (§3.1,
POSIX §3.5) and the per-run `--allow-research-only`, never with `--installer`; a research-only
model refused by that gate prints `policy` with what would lift it, and a locally built model with
nothing to fetch prints `build-locally` with its script (§5.3).

### 5.5 Per-model `url` and `auth` (ADR-057 §5)

Two optional model keys, so a pack can point at an upstream file (a vendor CDN, a Hugging Face
`resolve` URL) instead of re-hosting it:

```jsonc
{
  "name": "sharp", "version": "1.0.0", "task": "splats-mono",
  "url": "https://<host>/<path>/model.pt",            // overrides <blobBaseUrl>/<sha256>.<format>
  "auth": { "kind": "huggingface", "credential": "hf-token" },   // or "bearer"
  "license": { "spdx": "LicenseRef-<owner>", "commercial": false },
  "variants": [{ "id": "pt", "files": [{ "role": "model", "format": "pt", "sha256": "<64 hex>", "size": 2809738232 }] }]
}
```

- **`url`** serves the model's `model`-role file. `sha256` + `size` still identify the bytes, so
  every variant's `model` file must be the **same** blob; a pack where they differ is refused as
  ambiguous. Other files (role `data`, …) keep `<blobBaseUrl>/<sha256>.<format>`. Scheme
  `https://`, `http://` or `file://`.
- **`auth`** names a credential; it never carries one. `kind` is `bearer` (an auth server, a private
  release) or `huggingface` (a gated repository); both send `Authorization: Bearer <token>`.
  `credential` is a name in the **OS credential store** (Windows Credential Manager via `CredReadW`,
  macOS Keychain via `SecItemCopyMatching`, Linux Secret Service via libsecret loaded at run time —
  absent = a clear `unsupported` error, never a fallback), read by the host's downloader at fetch
  time and wiped after (`util/u_credential.h`). **Never** from the registry, a settings file, a
  manifest or the environment. `displayxr-cli conv credential set <name>` stores one (§7.1).
- **Only over https, only to the named host.** An `auth` model needs an `https://` url (or an https
  `blobBaseUrl` when it has no url); the downloader follows redirects itself when it sends a token,
  and sends it only to the host the pack named — a CDN a gated repository redirects to never sees
  it. With its own `url`, the auth applies to that file; without one, to every file of the model.
- A missing, unreadable or refused credential is **`CONV_STORE_BLOB_AUTH`** → `FAILED(NETWORK)`,
  retryable: adding the credential and requesting again fixes it.
- **As built:** `fetch_http` — WinHTTP on Windows, libcurl (loaded at run time) on macOS and
  desktop Linux (#2195). With a credential each downloader follows redirects itself and sends
  the token only over https to the host the pack named; libcurl copies the header line and
  frees it without wiping (the local copy is wiped), the same caveat as the remote provider.
- Research-only weights are still never bundled, mirrored or pre-fetched (§5.3); `url` exists so the
  user's own download can come from the official source.

### 5.6 Locally built models: the builder contract (ADR-057 amendment 2026-11-27)

A research-only model whose licence forbids us to publish its weights, or any file made from them,
can still be installed from the Dashboard or the CLI: the user's machine downloads the **upstream
checkpoint** from its official source at a pinned revision and converts it **on the machine** with
a **signed builder** we ship. We host no weights and no derived file, ever. The first user is the
SHARP pack (`dxr-open-sharp`, `displayxr-conversion-open`). §5.3's `local_build` rule still
holds; this section adds what lets the runtime run the build itself instead of naming a script.

#### 5.6.1 Pack schema: `local_build.tool` and `local_build.sources`

A model is runtime-buildable when its `local_build` carries `recipe`, `variant`, `tool` and
`sources`. A `local_build` without `tool` keeps today's behaviour (`build-locally`, script named).

```jsonc
"local_build": {
  "script": "scripts/export_sharp.py",     // unchanged: the recipe's source, informational
  "script_version": "1.0.0",               // unchanged: the recipe version these bytes come from
  "deterministic": true,                   // required true for a buildable model
  "recipe": "sharp-onnx",                  // build recipe id; models that share it can be built in one run
  "variant": "int4",                       // the builder's --variant that produces THIS model's files
  "tool": {
    "id": "open-model-builder",            // registered id (§5.6.3) == catalog item registered_id
    "catalog_id": "open-conversion-model-builder",   // the schema-2 catalog item (§5.6.6)
    "min_version": "1.0.0",                // lowest builder version whose output equals this model's files
    "signer": "first-party"                // Windows: one of DXR_FIRST_PARTY_SIGNERS (get_signers.h)
  },
  "sources": [{
    "role": "checkpoint",                  // the builder's --source <role>=...
    "url": "https://huggingface.co/apple/Sharp/resolve/<revision>/sharp_2572gikvuh.pt",
    "revision": "50753d96c1f7ad0bae4184ddfb6aa98bca975f29",   // the url names it; informational
    "sha256": "<64 hex>", "size": 2809738232,
    "auth": null,                          // optional, §5.5 rules
    "license": {
      "id": "apple-amlr",                  // what --accept-license must equal
      "name": "Apple Machine Learning Research Model licence",
      "link": "https://huggingface.co/apple/Sharp/blob/<revision>/LICENSE",
      "text": "dxr-open-sharp.apple-amlr.txt",   // beside the pack manifest, shipped with the provider
      "text_sha256": "<64 hex>"            // of that file; what an acceptance record names
    }
  }],
  "needs": { "ram_mb": 8192, "disk_mb": 10240, "os": ["windows>=10.0.19041", "linux", "macos"] }
}
```

Rules:

- **Output is the model's existing `variants[].files`** (sha256 + size). Nothing about a built blob
  differs from a downloaded one: same `blobs/<sha256>`, same `.ok` stamp, same load check (§5.4).
- **`sources[]`** are fetched by the store's own downloader (§5.4, §5.5: redirects, auth, size then
  sha256 while streaming). A source is never a store blob and never kept: it lives in the build's
  staging directory and is deleted with it. Every source carries a `license`; each distinct
  `license.id` needs its own acceptance (§5.6.4).
- **`license.text`** is a file shipped beside the pack (so it can be shown offline and pinned by
  hash); the provider repo's CI checks it against `license.link` at the pinned revision. A text whose
  sha256 is not `text_sha256` is refused: no row offers the build.
- **`needs`** is the build's peak, not the model's run-time need (`variants[].min_ram_mb` keeps
  that). `disk_mb` counts the sources, the builder's work files and the output, all on the store's
  volume.
- **A buildable model has no download path for its files**: no `url`, and its files are not under
  any `blobBaseUrl` we publish. `check_model_pack.py` refuses a non-commercial model that has both
  `local_build.tool` and a `url` / `blobBaseUrl` pointing at a host we run.
- **Licence class is unchanged**: the model's `license.commercial` is false, so the capability stays
  `RESEARCH_ONLY` and everything in §3.4 / §5.4 about `AllowResearchOnly` applies.
- **The runtime refuses a half-described build** (the whole pack, like any other schema error):
  a `local_build.tool` without `recipe`, `variant` and `sources`, or with `deterministic` not
  `true`; a buildable model with its own `url`; a source without `role`, an https / http / file
  `url`, `sha256` and `size`; a source licence without `id`, `text` and `text_sha256`; a
  `license.text` that is not a bare file name (no directory part, never `..`); `tool.signer`
  other than `first-party`; source `auth` without an https `url`. Ids (`recipe`, `variant`,
  `role`, `license.id`, `tool.id`) are `[A-Za-z0-9._-]`. As built a pack holds at most 8
  buildable models and a model at most 2 sources (`CONV_STORE_MAX_BUILDS`,
  `CONV_STORE_MAX_SOURCES`, `conv_model_store.h`).

#### 5.6.2 The builder's command line

One executable per platform (`dxr-model-builder.exe`, `dxr-model-builder`). It holds every pinned
dependency of every recipe it serves, so its output is byte-identical to the pack's hashes. It never
runs as a server, never writes the store, the registry or the user's home directory.

```
dxr-model-builder describe --json
dxr-model-builder build --recipe <id> --variant <v> [--variant <v> ...]
                        --source <role>=<path | https-url> [...]
                        --out <dir> --work <dir> --cancel-file <path>
                        --accept-license <licence-id> [...] [--threads <n>]
```

- **`describe --json`** prints one object and exits 0: `{"v":1, "tool":"open-model-builder",
  "version":"X.Y.Z", "recipes":[{"recipe","variants":[…], "sources":[{"role","sha256","size",
  "license_id"}], "needs":{…}}]}`. The store compares `version` with `tool.min_version` and the
  recipe's pins with the pack's `sources`; a disagreement is `build-tool-mismatch`.
- **`--source`** takes a file (the runtime always passes a file it downloaded and verified) or an
  `https` URL (standalone use; the builder downloads it into `--work`). Either way the builder
  re-checks size and sha256 against **its own compiled-in pins** before reading a byte of it.
- **`--accept-license`** must name every `license_id` of the recipe's sources, exactly. Missing or
  different = exit 10, before any download or file read.
- **Writes only into `--work` and `--out`**, both directories the store created inside the build's
  staging directory (§5.6.3). The builder points every library cache (`TMP`, `TEMP`, `TMPDIR`, the
  framework caches) into `--work`. Output files go flat into `--out`, named as it likes; the store
  identifies them by hash, not by name. It deletes nothing outside `--work`.
- **Progress** on **stdout**, one JSON object per line (UTF-8, `\n`), nothing else on stdout; human
  text goes to stderr. Every line has `"v":1` and `"event"`. Unknown keys and events are ignored by
  readers.

  | `event` | keys | when |
  |---|---|---|
  | `start` | `tool`, `version`, `recipe`, `variants[]` | first line |
  | `phase` | `phase` (`verify-source`, `download-source`, `prepare`, `export`, `convert`, `write`), `variant` (or null), `step`, `steps` | a phase begins |
  | `progress` | `phase`, `done`, `total` (0 = unknown; bytes for downloads, units otherwise) | at most 4 per second |
  | `output` | `variant`, `role`, `file` (relative to `--out`), `sha256`, `size` | a file is complete |
  | `warning` | `message` | non-fatal |
  | `error` | `code` (the exit-code name below), `message` | just before a non-zero exit |
  | `done` | `ok` | last line |

- **Exit codes** (the runtime maps each to a `conv models fetch` result, §5.6.3):

  | code | name | meaning |
  |---|---|---|
  | 0 | `ok` | every requested variant written to `--out` |
  | 1 | `internal` | anything not below |
  | 2 | `usage` | bad arguments, unknown recipe or variant |
  | 10 | `license` | `--accept-license` missing or not the recipe's licence id |
  | 11 | `download` | a source URL could not be fetched (standalone use only) |
  | 12 | `source-mismatch` | a source's size or sha256 is not the pinned one |
  | 13 | `output-mismatch` | the builder's own check of its output against its pins failed |
  | 14 | `memory` | out of memory (including a failed large allocation) |
  | 15 | `disk` | out of disk space in `--work` or `--out` |
  | 16 | `unsupported` | this machine cannot run the recipe (OS, CPU architecture or instruction set) |
  | 17 | `cancelled` | the cancel file appeared, or SIGINT / SIGTERM / Ctrl+C / Ctrl+Break |

- **Cancellation.** The builder checks `--cancel-file` at least once a second and exits 17 within
  10 s of it appearing, leaving whatever it wrote in `--work` / `--out` (the store deletes the
  staging directory).
- **What the store gives the builder** (as built, `conv_model_build.c`): `argv` only, in this
  order — `build --recipe <r>`, one `--variant` per requested model of the recipe, one
  `--source <role>=<path>` per source (the file is `source/<role>`, already verified), `--out`,
  `--work`, `--cancel-file <root>/staging/<nonce>/cancel`, then one `--accept-license` per
  distinct source licence id. The working directory is `--work`; stdin is the null device;
  **stderr is appended to a per-user log**, `<scratch root>/model-builder/<recipe>-<nonce>.log`
  (the scratch root of #2194, `conv_host_paths.h`), which the fetch result names. The
  environment is exactly: POSIX `PATH=/usr/bin:/bin:/usr/sbin:/sbin`, `LANG` and `LC_ALL`
  `C.UTF-8`, and `HOME`, `TMPDIR`, `TMP`, `TEMP` = `--work`; Windows `SystemRoot`,
  `SystemDrive`, `windir`, `PATH=%SystemRoot%\System32;%SystemRoot%`,
  `NUMBER_OF_PROCESSORS`, `PROCESSOR_ARCHITECTURE`, and `TMP`, `TEMP`, `USERPROFILE`, `APPDATA`,
  `LOCALAPPDATA`, `HOME` = `--work`. Nothing else is inherited: a builder that needs a variable
  (a framework's cache path, a thread count) sets it itself, under `--work`.
- **Reading stdout.** A line is at most 16 KiB; a longer one, and any line that is not a JSON
  object with `"v":1` and an `event`, is dropped (logged, never forwarded). Only stdout bytes
  reset the no-output watchdog; stderr does not. After the builder exits the store drains its
  stdout for at most 2 s (a grandchild holding the pipe does not hold the build).

#### 5.6.3 Store behaviour: `conv models fetch` for a buildable model

`displayxr-cli conv models fetch <pack> --model <name> [--model <name> ...] [--accept-license <id>]
[--events] [--json]` (the Dashboard's Build button runs exactly this). **Only this explicit action
runs a build.** `model_request` in the service or a satellite never does: a missing buildable model
still reads `ABSENT` with `XRT_CONV_FAIL_MODEL` and logs `build-locally` (§5.3), and an installer
never builds (`--installer` refuses a buildable model, as it refuses every non-commercial one).

**The running service hears about it.** `conv models fetch`, `cancel`, `remove`, `prune` (when it
deleted a blob) and `license accept|withdraw` change what the store can hand out from the CLI's own
process, so each ends with the conversion class re-select poke (DIAG
`system_request_component_reselect`, the one a policy write sends, §3.4): the service rescans and
retries every provider's `ABSENT` and `FAILED` rows (`conv_core_provider_changed`). A row that went
terminal `ABSENT(model)` because its model had to be built therefore re-warms once the build lands,
with no service restart (#2898).

A provider may also rank its backend and model once, when its host starts, so a running satellite host
would not take a model that landed later. When the rescan finds a complete variant in a provider's
packs that was not there at the last one, the service restarts **that provider's** host as soon as
nothing uses it: no open stream, no call running or queued, no model download
(`conv_host_proxy_restart_when_idle`). An idle host restarts at once, a busy one when its last use
ends. It is the closed-for-update path (exit 20, §3.8): no crash record, no backoff, the respawn is
owed, warm rows re-warm, and `ABSENT` rows are retried on the new host. Removing a model restarts
nothing, and a provider hosted inside the service is not restarted.

The poke is silent (`--json` / `--events` stay one document) and an
unreachable service is not an error.

`--model auto` (unless the pack has a model named `auto`) names the model this machine's provider
would load: per task, the `model_id` of the pack's provider's capability row in the conversion
status (`conv status`: the service's rows, else the headless describe), the selected row first, then
selection order. The provider makes that choice (the open provider's `MODEL=auto`), never the CLI.
The pick is printed (stderr under `--json` / `--events`, and as `model_auto` in the JSON) and the
fetch proceeds as if it had been named; with no such row it exits 2 and says why. The "Accepting
licence" notice for `--accept-license` is printed once per licence id per run, however many builds
share the licence.

In order, failing closed (the first failure is the result; nothing is written to the store):

1. **Policy.** The model is non-commercial, so the `AllowResearchOnly` gate (§3.1, POSIX §3.5) or
   the per-run `--allow-research-only` must be on: else `policy`. Under HKLM `Policy\Lock` with HKLM
   `AllowResearchOnly` = 0, nothing can turn it on and the result is `policy-locked`.
2. **Licence.** Every source licence needs this user's acceptance record (§5.6.4) whose
   `text_sha256` equals the pack's, or `--accept-license <id>` on this command, which writes the
   record first (the CLI prints the licence name, link and the local text path when it does).
   Else `build-license`. Before either, the text file beside the pack must hash to
   `text_sha256`, else `build-license-text` (the user cannot accept a text nobody can show
   them). A model whose files are all already stamped in the store then reads `ok` and nothing
   is built (the acceptance still had to be this user's).
3. **Builder.** Found by `tool.id`:
   - Windows: `HKLM\Software\DisplayXR\ModelBuilders\<id>` (64-bit view), values `Binary`
     (absolute), `Version`, `DisplayName`, `UninstallString`, written by the builder's signed
     installer, `Version` last.
   - POSIX: `<id>.json` (`{"id","version","binary"}`) in `/usr/share/displayxr/model-builders/`
     (the `.deb`) or `/Library/Application Support/DisplayXR/ModelBuilders/` (the macOS `.pkg`).
   - Dev boxes only: `DXR_MODEL_BUILDER_<ID>=<path>`, honoured only with
     `DXR_ALLOW_DEV_PLUGIN_PATHS` on a non-elevated process. `<ID>` is `tool.id` upper-cased
     with `-` and `.` as `_` (`DXR_MODEL_BUILDER_OPEN_MODEL_BUILDER`). When honoured it wins
     over a registration; it has no `Version`, so `build-tool-old` is not checked and
     `describe --json` decides (`build-tool-mismatch`).
   - The POSIX manifest must be root-owned, up to `/`, and not group- or world-writable (the
     platform-trusted owner chain of plugin-discovery §4.3); one that is not is ignored, so the
     result is `build-tool-missing`.

   Absent = `build-tool-missing` (the result names `tool.catalog_id`). `Version` below
   `tool.min_version` = `build-tool-old`.
4. **Builder provenance**, through the shared classifier (`target_component_provenance_classify`,
   plugin-discovery §4.3) with a stricter rule than the load gate, on every platform and whatever
   `Trust\Enforce` says, because the store runs this binary:
   - Windows: `signed` **and** the leaf CN is one of `DXR_FIRST_PARTY_SIGNERS`; or `allowlisted`.
   - Linux / macOS: `platform-trusted` (root-owned file under a root-owned path, not group- or
     world-writable); or `allowlisted` (`/etc/displayxr/trust/allowlist`).
   - `dev-override` only for a builder found through `DXR_MODEL_BUILDER_<ID>`; a registered
     row's unsigned binary is not admitted by the dev switch. Anything else is
     `build-tool-untrusted`, with the verdict's reason. A Windows binary validly signed by
     anyone else is refused even if it is also allowlisted (the classifier stops at `signed`).
     `describe --json` must then agree with the pack (`build-tool-mismatch`): it runs before
     anything is staged, in the per-user scratch dir, with the same minimal environment, and
     must exit 0 within 60 s.
5. **Resources.** Free space on the store's volume ≥ `needs.disk_mb`, and the machine's physical
   memory ≥ `needs.ram_mb`, and the OS in `needs.os`: else `build-disk`, `build-memory`,
   `build-unsupported`, before any download. For models built in one run the need is the
   largest of theirs. `needs.os` entries are `windows`, `macos` or `linux`, optionally
   `>=<dotted version>` (Windows: `RtlGetVersion` major.minor.build; macOS:
   `kern.osproductversion`; Linux: the kernel release); no entry = any OS.
6. **Staging.** `<root>/staging/<nonce>/{source,work,out}`, created by this user on the store's
   volume (so ingest is a rename). One build per `recipe` at a time per store: a second fetch
   waits on a lock file `<root>/staging/<recipe>.lock` held by a live process, or reports `busy`
   with `--events` (a terminal fetch waits). The lock file is created exclusively and holds
   `<pid> <nonce> <pack>/<model> ...`; a lock whose process is gone is stale and taken over.
   Stale staging directories (no live lock, older than 24 h, written by this user — on Windows
   an elevated writer's default owner, `BUILTIN\Administrators`, counts as this user) are
   deleted by the next build and by `conv models prune`. A failure to create the staging
   directory, the lock or the store is `io`.
7. **Sources.** Downloaded into `source/` by the store's downloader (progress as a `phase` /
   `progress` pair with `phase: "download-source"`). Failure = `build-download` (retryable) or
   `bad-download` (size / hash).
8. **Run.** The builder is started directly (no shell; argv array; working directory `work/`; a
   minimal environment, §5.6.2), in a Windows job object with kill-on-close / its own POSIX process group,
   with every requested model's `variant` that shares the `recipe` (one source download serves
   them). `--events` forwards each builder line to stdout unchanged. A builder that prints nothing
   for 10 minutes is killed (`build-stalled`). Exit code → result: 10 `build-license`, 11
   `build-download`, 12 `build-source-mismatch`, 13 / output mismatch `build-output-mismatch`, 14
   `build-memory`, 15 `build-disk`, 16 `build-unsupported`, 17 `build-cancelled`, anything else
   `build-failed`.
9. **Ingest.** The store ignores the builder's `output` lines for trust: it hashes every regular
   file in `out/`, matches `(sha256, size)` against the requested models' files, and moves each
   match into `blobs/<sha256>` under the entry rule of §5.3 (this hash is the entry check; then
   rename, `.ok` stamp last; `data` role before `model` role). A requested model with any file
   unmatched is `build-output-mismatch` and none of its files is stamped; other models of the run
   that matched are kept. Unmatched files are deleted. Then the staging directory is deleted, the
   pack is recorded under `packs/`, and the result is `built`.

**Cancel.** `displayxr-cli conv models cancel <pack> --model <name>` creates the running build's
cancel file (`<root>/staging/<nonce>/cancel`, found through the live lock that names
`<pack>/<model>`; exit 1 when no live build has it); the builder exits 17; the store kills the
process tree after a further 10 s and deletes the staging directory. The store polls the same
file during the source download (a cancelled download is `build-cancelled` too). Ctrl+C,
Ctrl+Break, SIGINT, SIGTERM or SIGHUP to the fetch process write the cancel file and take the
same path. A fetch process that is killed outright takes the builder with it through the
Windows job object and, on Linux, `PR_SET_PDEATHSIG`; **macOS has no parent-death signal**, so
there a builder whose fetch process was `SIGKILL`ed runs to its own end (its output is never
ingested, and its staging directory is cleaned as stale).

**Remove.** `displayxr-cli conv models remove <pack> --model <name>` deletes that model's blobs that
no other model of a registered pack references. It does not touch `AllowResearchOnly` or the
licence record.

**JSON.** With `--json` the per-model entry of `fetch` keeps `name`, `result`, `hint` and adds
`build`: `{ "tool", "tool_version", "provenance", "staging", "log", "exit_code" }` for a model
that ran a build (`exit_code` -1: killed, or never started). With `--events` the stdout stream is
NDJSON: forwarded builder lines, the store's own `phase` / `progress` lines with
`phase: "download-source"` and one `phase: "ingest"` line before the store hashes `out/`, and a
final `{"v":1,"event":"result", …}` carrying that JSON object; human text goes to stderr. The
exit code is 0 when every model is `built` or `ok`, 2 otherwise, 1 for a usage error, like the
other `conv models` verbs.

**Results beyond the steps above:** `ok` (already in the store), `unknown-model` (the pack has
no such model), `not-buildable` (its `local_build` names no tool), `skipped-buildable`
(`--installer`), `busy` (step 6), `io` (step 6, or recording an acceptance failed). A fetch
that does not name a buildable model with `--model` (a whole-pack fetch, `--prefetch`) never
builds it: it reads `build-locally` with the `conv models fetch <pack> --model <name>` hint.
`<pack>` is a manifest path or URL, or the id of a registered pack.

**Hand-out.** Unchanged (§5.4) plus one rule: a model whose `local_build.sources` carry a licence is
handed out to a process only when that process's user has an acceptance record for every such
licence with the pack's `text_sha256`. Without one, `model_resolve` reads `ABSENT` with
`XRT_CONV_FAIL_POLICY` and `model_request`'s log names the licence. As built the store asks a
callback (`conv_model_store_config::licence_accepted`); both hosts install the per-user record
reader through `target_conv_store_configure`, and a store with no callback hands no such model
out (fail closed). This matters on Windows, where one store
serves every user of the PC: another user's build is not this user's acceptance.

#### 5.6.4 Licence acceptance and the `AllowResearchOnly` decision

**Acceptance is per user, per licence id, per text hash.** It is never written by an installer and
has no machine tier.

| Platform | Where | Value |
|---|---|---|
| Windows | `HKCU\Software\DisplayXR\ConversionProviders\LicenceAccepted`, value `<licence-id>` (REG_SZ) | `"<text_sha256> <unix-seconds>"` |
| Linux, macOS | file `conversion-licence-<licence-id>` in the per-user dir of §3.5, beside `conversion-allow-research-only` | `<text_sha256> <unix-seconds>\n` |

A new licence text (another `text_sha256`) needs a new acceptance. `conv models license
accept|withdraw|status <licence-id> [--pack <pack>] [--json]` reads and writes it; withdrawing makes every model under that
licence `ABSENT(POLICY)` for this user at the next resolve (blobs stay until `remove`). `accept`
finds the licence in the registered packs (and `--pack`), verifies its text and records that
text's hash (`unknown-licence`, `ambiguous` when two packs pin different texts under one id,
`build-license-text`); `status` reads `accepted`, `outdated` (a record for another text) or
`not-accepted`. `LicenceAccepted` is a reserved subkey of `ConversionProviders` (never a
provider id, §3.1).

**Decision: the gate stays `AllowResearchOnly`, unchanged and global per user; there is no
per-model allow.** The Dashboard's single accept step writes the acceptance record **and** turns on
the per-user `AllowResearchOnly` (HKCU, or the §3.5 file), and its tick says so in words. Why:

- Selection filters **capabilities** by licence class (§3.4 step 2), and the provider picks the
  model inside its capability (`MODEL=auto`). A per-model allow could not open selection without a
  new ABI field naming the model a capability will load; with the gate shut the capability is never
  selected, whatever the store would hand out.
- One gate keeps one code path that every reader already honours (selection, the store's fetch and
  hand-out, `conv run`, `conv list`'s `policy.allow_research_only`) and one setting the user can
  find and switch off.
- What the per-model allow would have added, consent to *this* licence, is carried by the
  acceptance record, which the store checks at hand-out (§5.6.3).

The CLI does not turn the gate on by itself: `conv models fetch` asks for it (`policy`, with the
`conv research on` hint), because a terminal user may want the per-run `--allow-research-only`
only. Removing the model does not turn the gate off; the Dashboard's Settings toggle does.

#### 5.6.5 Dashboard

One row per buildable model in the **2D-to-3D models** section (`ModelPacks`, `Components.cs`), from
`conv models list --json` (which gains, per model, `installed`, `size` (bytes of its first
variant's files), `local_build` {`recipe`, `variant`, `tool` {`id`, `catalog_id`,
`min_version`}, `tool_installed`, `tool_version`, `tool_current`, `needs` {`ram_mb`, `disk_mb`,
`os`[]}, `download_size`, `sources`[{`role`, `size`, `url`, `license` {`id`, `name`, `link`,
`text` (absolute path), `text_sha256`, `text_verified`, `accepted`, `accepted_at`}}]} and
`license_accepted`; and at the root `research` {`allow_research_only`, `locked_off`} and
`machine` {`phys_mb`, `free_mb`, `os`, `os_version`}, the store volume's free space; on Windows also
`gpus`[{`name`, `dedicated_mb`, `software`}]).

- **Recommended for this PC.** Where a pack's `defaults` offer a choice between buildable models, the
  CLI marks one: `recommended` (bool) and `recommend_note` (one plain line: why, or what is different
  about the others) on each of them. The Dashboard shows that model with its Build button and keeps the
  others under a closed "Other models"; it decides nothing itself. The mark comes from the pack (the
  low / medium / high default, each variant's `ep`) and the machine (memory, graphics adapters), never
  from the provider's current answer, which depends on what is already built. The memory limits mirror
  the open provider's ranking (`cli_conv_models_recommend.h`, `oc_rank.h` there): change them together.
  It is a hint: what runs stays the provider's choice. Both fields are absent on a PC the CLI cannot
  classify and outside Windows, and every model is then listed as before.
- **Badge:** `Research preview (non-commercial)`. Title: the model name; a line "Built on this PC
  from the official file. DisplayXR does not host this model." and "Model and licence: <source
  licence `name`>" with `license.link` as a link. (The pack names no licence owner as a field,
  so the row quotes the licence's own name rather than deriving an owner from it.)
- **Facts:** Download (sum of `sources[].size`), Space needed while building (`needs.disk_mb`),
  Memory needed to build (`needs.ram_mb`), Size when installed (sum of the model's files), Licence
  (`name`).
- **Licence:** the full text from `license.text`, shown in the row (scrollable), after its sha256 is
  checked; a mismatch hides the Build action and says "The licence text could not be verified."
- **Tick** (never pre-ticked; shown unticked every time unless this user has a record for this text
  hash, in which case it reads "Licence accepted on <date>" with a Withdraw link): *"I have read
  this licence. I will use this model for non-commercial research only, and I allow DisplayXR to use
  research-only models on this account."*
- **Actions:** no builder installed → **Get the builder** (installs `tool.catalog_id` through the
  catalog, §5.6.6); a builder below `tool.min_version` → **Update the builder**; else **Build**
  (enabled only when ticked, the machine meets `needs`, and the gate can be turned on); while
  running, **Cancel**; when installed, **Remove**. With the tick, Build runs `conv research on`
  and then `conv models fetch <pack> --model <name> --accept-license <id> --events`; the tick is
  shown again whenever this user's record for this text **or** the gate is missing (a new text,
  or the gate turned off in Settings since). The builder's catalog row sits in the same section
  with the badge; with no such section it is listed with the apps.
- **Progress:** from `--events`: "Downloading the official file: X of Y MB", then "Converting on
  this PC: step n of m (<phase>)", then "Checking and storing". Percent from `done / total` when
  `total` > 0, else an indeterminate bar.
- **Machine check before Build:** physical memory below `needs.ram_mb` → disabled, "This PC has X GB
  of memory; building needs Y GB."; free space below `needs.disk_mb` on the store's drive →
  disabled, "Building needs Y GB free on <drive>; X GB is free."; `policy-locked` → hidden,
  "Your administrator has turned off research-only models."
- **Failure messages** (by result):

  | result | message |
  |---|---|
  | `build-license` | "The licence was not accepted. Tick the box to build." |
  | `build-download`, `bad-download` | "The official file could not be downloaded. Check the connection and try again." |
  | `build-source-mismatch` | "The downloaded file is not the expected one, so nothing was built." |
  | `build-output-mismatch` | "The built model did not match the expected files, so it was not installed. Update the builder and try again." |
  | `build-memory` | "This PC ran out of memory while building. Close other apps and try again." |
  | `build-disk` | "Not enough free space on <drive>. Free Y GB and try again." |
  | `build-unsupported` | "This PC cannot build this model." |
  | `build-cancelled` | "Cancelled. Nothing was installed." |
  | `build-tool-missing`, `build-tool-old` | "Get the builder first." / "Update the builder first." (with the catalog action) |
  | `build-tool-untrusted`, `build-tool-mismatch` | "The installed builder could not be verified. Reinstall it from the Catalog." |
  | `build-stalled`, `build-failed` | "The build stopped unexpectedly. Try again; the log is in <path>." |
  | `build-license-text` | "The licence text could not be verified." |
  | `policy`, `policy-locked` | "Turn on research-only models to build this." / "Your administrator has turned off research-only models." |
  | `busy` | "Another build of this model is running on this PC. Try again when it has finished." |
  | `io`, anything else | "The model could not be stored. Try again; the log is in <path>." |

#### 5.6.6 Catalog and installers

- **The builder is a catalog item, never a model.** Schema-2 item (component-catalog.md § Item) with
  a new class **`model_builder`** (an older client skips it, as it skips any unknown class), id
  `open-conversion-model-builder`, `registered_id` `open-model-builder` (the `ModelBuilders\<id>`
  row / POSIX manifest of §5.6.3), publisher DisplayXR, `license` `{ "class": "open", "spdx":
  "BSL-1.0" }` (the builder's own code) and a new item key **`research: true`**, which a client
  shows as the badge `Research preview (non-commercial)` and which forbids `recommended` and
  `detect` on the item. So it is **never pre-ticked** and `install --default` never installs it.
- **Assets:** signed like every asset (Authenticode by a first-party signer on Windows; a `.deb` /
  `.pkg` installing into the platform-trusted paths of §5.6.3 on Linux / macOS, `provenance.mode`
  `platform-trusted`). The installer writes the builder and its row; it downloads nothing, builds
  nothing and never writes `AllowResearchOnly` or an acceptance record.
- **No model weights, sources or derived files are ever a catalog asset or inside one.** The
  catalog generator's `verify` refuses an asset whose sha256 equals any registered pack file or
  `sources[]` sha256, and the builder's CI asserts that no file in its installer does. As built
  the generator has no registry of packs: they are passed to it, `gen_catalog.py generate|verify
  --pack <manifest|dir>` (repeatable), and the check covers every item asset and every external
  prerequisite's asset.
- The runtime bundle and `versions.json`: the builder is **not** in the default bundle. Its
  `versions.json` field is `model_builder`, pinning its own tag line `model-builder-vX.Y.Z` in
  `displayxr-conversion-open` (versions-json-autobump.md, "The `model_builder` field"); it is
  offered from the catalog, not by `setup-displayxr`.

#### 5.6.7 Platforms

- **`AllowResearchOnly`** is read in `target_conv_policy_read`
  (`src/xrt/targets/common/target_conv_status.c`): on Windows from HKCU / HKLM `ConversionProviders`
  via `conv_select_resolve_research_only` (HKCU over HKLM unless `Policy\Lock`); on Linux and macOS
  from the per-user file `conversion-allow-research-only` (`read_research_file`, §3.5, since #2759);
  on Android not at all (always off). The POSIX setting therefore already exists and this contract
  uses it unchanged; the acceptance record (§5.6.4) sits beside it in the same per-user dir and the
  service's per-user dir poll covers both. (The `displayxr-conversion-open` README paragraph saying
  the runtime reads it only from the Windows registry predates #2759.)
- **Android:** out of scope; no builder, no buildable rows.

#### 5.6.8 Out of scope

- Hosting, mirroring or caching converted weights, or the upstream checkpoint, anywhere we run (no
  release asset, no CDN, no `blobBaseUrl`, no remote endpoint fed from a built file).
- Putting a buildable model in a default pack, the installer's pre-fetch set, or any default
  install; building at install time.
- Partner / OEM material: no vendor-specific builders, no OEM pre-builds or pre-acceptance, no
  partner bundle that includes the builder or an acceptance.

---

## 6. Reference provider and stage

### 6.1 `DisplayXR-SimConversion` (hardware-free)

`src/xrt/drivers/sim_conversion/`, shipped as `DisplayXR-SimConversion.{dll,so,dylib}` and `libdxrc250_sim_conversion.so`, id `sim-conversion`. ProbeOrder 250 with `XRT_CONV_PROVIDER_FLAG_FALLBACK`: never selected over a non-fallback capability. `probe` declines unless setting `ENABLE` = 1 (`Settings\ENABLE`, or `DXR_CONV_SIM_CONVERSION_ENABLE=1`), the sim-input pattern. It ports today's DP-side fake (`sim_display_lift_d3d11.cpp`); `SIM_DISPLAY_FAKE_LIFT` stays an alias for one release, then the fake is deleted. It is P2's satellite test vehicle.

**CPU compute.** Every capability imports `XRT_CONV_MEM_CPU` and computes on the CPU, so `selftest` and the CI `Runtime` job run on a GPU-less runner or WARP with no shader compiler. `DETERMINISTIC` is set, enabling golden-byte tests. A D3D11 import path exists only to exercise NT-handle + fence sync on WARP, in-service and across the satellite boundary.

| Task (`cap_id`) | Lane | Fake output |
|---|---|---|
| `DEPTH_MONO` (1) | stream + job | R32F vertical ramp, `AFFINE`, 0 at the top; `range_min/max` filled |
| `DEPTH_VIDEO` (2) | stream | ramp × (1 + 0.1·sin(frame_id)), `TEMPORAL`; `FRAME_RESET` snaps the phase to 0 (observable) |
| `DISPARITY_STEREO` (3) | stream + job | constant `infinity_shift_px + 4` px, `STEREO_DISPARITY_PX`; a METRIC job with `baseline_m == 0` is refused (never-defaulted rule) |
| `VIEWS_MONO` (4) | stream | N ≤ 8 shifted copies, ROW or ARRAY; shift from `viewpoints_xyz.x / rect_width_m`; aux depth = metric ramp 1→2 m; `suggested_convergence = 0.5` |
| `VIEWS_FROM_DEPTH` (5) | stream | depth-scaled shift; exercises runtime pipeline composition |
| `SPLATS_MONO` (6) | job | PLY or a 3-splat SPZ; `metric = 0`, intrinsics `ASSUMED` |
| `SPLATS_STEREO` (7) | job | as (6); `metric = 1` only when `baseline_m > 0` |

**Knobs** (setting keys read through `get_setting`, so they reach the service and the host; env form `DXR_CONV_SIM_CONVERSION_<KEY>`):

| Key | Exercises |
|---|---|
| `WARM_MS` (0) | WARMING with progress 0→1 |
| `DOWNLOAD_MS` | DOWNLOADING: `warm` first calls `model_request("sim/fake")` against a local fake pack (1 KiB blob, `file://` base URL) — the host's store write protocol without network |
| `STATE_<cap>` = `absent` \| `incompatible` \| `unlicensed` \| `failed:<reason>` \| `disabled` \| `installed` | the scripted state machine: every terminal and cold state, and fall-through in selection |
| `FLAP_MS` | READY ↔ EVICTED square wave with `notify_changed`: events and the no-live-swap rule |
| `LATENCY_MS` (8) | per-convert delay |
| `JOB_MS` (2000), `JOB_FAIL_AT` | job progress, cancel (polled every 50 ms), mid-job failure |
| `HANG_MS` | the stall watchdog naming provider + slot; host restart |
| `LICENCE=research` | the `AllowResearchOnly` gate |
| `DEVICE_LOST_EVERY=N` | `FAILED(DEVICE_LOST)` → re-warm |

It writes only within `struct_size`; `tests/tests_conversion_abi.cpp` feeds it every truncation of every out-struct.

### 6.2 The reference view-synthesis stage

A runtime **pipeline stage**, never a provider row and never selectable. It turns image + depth into N views so every depth capability yields views (a composed pipeline, §3.4), and it is the A/B baseline; it does not compete with a provider's own `VIEWS_MONO`. Apps see it only through the task's `COMPOSED` output bit. **Acceptance bar:** match or beat the browser's current in-page view synthesis on the lift panel corpus (real media), including temporal stability; its hole-fill is ported from there, not written anew.

### 6.3 `DisplayXR-RemoteConversion` — the generic remote provider (ADR-057 S2)

`src/xrt/drivers/remote_conversion/`, shipped as `DisplayXR-RemoteConversion.{dll,so,dylib}`, id
`remote-conversion`. **One provider for every remote splat endpoint**: an endpoint is configuration,
not code. It serves `SPLATS_MONO` (cap 1) and `SPLATS_STEREO` (cap 2) on the job lane, both flagged
`XRT_CONV_CAP_REMOTE | NEEDS_NETWORK_TO_WARM`, CPU import (RGBA8 / BGRA8; it encodes PNG). Off by
default exactly like the sims (`probe` declines unless `ENABLE` = 1) and **opt-in to register**: no
installer writes its row (like `net-input`); a user adds a registry row / POSIX manifest.

**Settings** (the options contract, §3.9; `conv options remote-conversion`):

| Key | Default | Meaning |
|---|---|---|
| `ENABLE` | 0 | `probe` declines unless 1 |
| `ENDPOINTS` | — | base URLs in **fallback order** (comma / space separated). The authority is **parsed**, not prefix-matched: any userinfo (`@`), backslash, white space or control character is refused; `https://<host>[:<port>]`, or `http://` only when the host is **exactly** `localhost`, `127.0.0.1` or `[::1]` (so `http://localhost:x@evil.example/` and `http://localhost.evil.example/` are refused — a token never crosses a network in clear); anything else reports DISABLED with the reason |
| `CREDENTIAL` | — | the **name** of the bearer token in the OS credential store (§5.5); never the token. Empty = no `Authorization` header (an open endpoint) |
| `TIMEOUT_S` | 120 | per request; a timeout falls through to the next host |
| `MAX_RESPONSE_MB` | 512 | the largest result blob accepted (1–4096); lowered further to a host's own `max_result_bytes` when its describe states one. The buffer never grows past the cap; a larger answer fails that host |
| `FORMAT` | `sog` | `sog` \| `ply`, when the job names none |
| `OPTIONS` | — | a JSON object passed through as `params.options` (model-specific switches such as an alignment stage — settings, never contract fields) |

**Consent.** Sending a photo off the box is a **per-provider, per-user, revocable** consent, stored
beside ADR-043's camera-consumer consent (`util/u_camera_consent.h`: Windows
`HKCU\Software\DisplayXR\CameraConsent\OffBox\<id>` = 1; POSIX `camera_consent.json` `"offbox"`).
The provider asks through the new host slot **`xrt_conversion_plugin_host_iface::get_consent(
XRT_CONV_CONSENT_OFFBOX)`**, carved from `reserved[0]` (a host that predates it leaves it NULL =
not granted: fail closed); every host — service, satellite, headless CLI — answers it from the store
for the provider it hosts. Never a setting: an environment variable, a machine policy or an installer
cannot grant it. Without it both capabilities report **`DISABLED`, "consent required"**; consent is
re-read for every job, so a revoke stops the next upload. `displayxr-cli conv consent <id>
grant|revoke|status` writes / reads it (§7.1). The Dashboard row (grant / revoke, shown while active)
is the N3e drawer's work.

**Endpoint contract v1** (ADR-057 §6), what it calls:

| Call | Provider behaviour |
|---|---|
| `GET <base>/v1/describe` | at warm-up, on each endpoint switch, and **once in the background as soon as consent is granted** (no picture is sent; the state stays INSTALLED). The background call exists because selection drops a capability whose licence class is `UNKNOWN` unless `AllowResearchOnly` (§3.4) — a capability that is never selected is never warmed, so without it a commercial endpoint could never be reached through the service. When it answers, the generation moves and the runtime re-describes the capability with the stated class. `contract` must be 1 (else that host is skipped, `FAILED(VERSION)` if none speaks it). Reads tasks, `max_long_side` (→ the capability's `max_input_edge`; the runtime downscales above it), `max_bytes`, `rectified_required`, `formats`, the **licence class as stated** (`commercial` → `COMMERCIAL`, `research_only` → `RESEARCH_ONLY`, else `UNKNOWN`: remote hosting never makes a research-only model commercial, so `AllowResearchOnly` decides) and the **build stamp**, logged once per host (WARN). Hosts of one list reporting **different builds** log one WARN |
| `POST <base>/v1/jobs` | `multipart/form-data`: `params` (JSON: `task`, `format`, `baseline_m` only when known, `rectified` for pairs, `focal_px` only when given, `max_long_side` when set, `options`) + `image`, or `left` + `right` (an SBS input is split; `eye_order` honoured). 200: the body is the blob, `X-DXR-Result` the facts (→ `splat_info` + `splat_result`; `metric` only with a real baseline) |
| `422 {code, message}` (and any other 4xx but 401 / 403 / 404 / 408 / 429) | bad input: **never retried**; the job fails with the refusal mapped from `code` (`413` → `INPUT_TOO_LARGE`) |
| `5xx`, `429`, `408`, `401`, `403`, `404`, timeout, connect error | **fall through** to the next host. All failed: `REMOTE_ERROR`, and the capability goes `FAILED(NETWORK, retryable)` so selection falls through and the runtime re-warms on its backoff |
| cancel | the client **closes the connection** (`is_cancelled` is polled during the transfer) |

Before any upload the provider refuses, locally: an undeclared pair, a raw pair to a
`rectified_required` endpoint (`UNRECTIFIED_PAIR`), an input above `max_long_side` or `max_bytes`
(`INPUT_TOO_LARGE`). A credential that is configured but missing / unreadable is
`FAILED(LICENCE)`, retryable, with the store's message (nothing is sent without it); an endpoint
that answers 401 / 403 on describe likewise. Redirects are never followed (the token reaches only
the configured host).

**HTTP stack, no new dependency.** Windows: WinHTTP (a watcher thread closes the request handle on
cancel / deadline). macOS and desktop Linux: **libcurl loaded at run time** (`dlopen`; macOS always
has it). On Linux without `libcurl.so.4` the provider status is `PLATFORM_ABSENT` and both
capabilities **`ABSENT(PLATFORM)`** with that reason — the plug-in still loads.

Not in v1 (contract 2): signed-URL uploads and webhooks for long jobs.

Tests: `tests/tests_remote_conversion.cpp` against `tests/conv_remote_test_server.py`, a stdlib-only
contract-v1 endpoint on 127.0.0.1 (success, 422 no-retry, 503 fall-through, every host down,
metric-fit refusal, missing / refused credential, no consent → DISABLED, research-only as-is,
cancel), plus pack `url` / `auth`, the camera-block writer, the satellite twin and the consent store.

---

## 7. Diagnostics

### 7.1 `displayxr-cli conv`

Verbs (ADR-053); `lift caps|probe` stay as aliases.

| Verb | Path | What |
|---|---|---|
| `conv list [--json]` | DIAG IPC; headless describe as fallback | providers × capabilities, selection order, `selected`, reason per row. JSON: each provider row adds what the lister resolved — `provenance` / `provenance_reason` / `signer` (N4b), `enabled_source` (`user` = a per-user HKCU `Enabled` is in force, not hidden by `Policy\Lock`; `machine` = disabled by HKLM `Enabled` = 0; `manifest` = disabled by the POSIX manifest; `default` otherwise — the `dp list` / `input list` vocabulary) and `built_in` (the `dp-lift` adapter: no `Enabled` value, no settings, `conv enable\|disable dp-lift` refused); the root `policy` object carries `policy_lock`, `allow_research_only` and the per-task `preferred` |
| `conv status [--watch]` | DIAG | readiness, streams, jobs |
| `conv candidates <task> [--json]` | DIAG → service (`conv_enum_candidates`), never headless | exactly what an app's `xrEnumerateLiftTaskCandidatesDXR` returns (lift spec 5): one row per provider in selection order — id, the provider's own display name, state, licence class, hosting, `selected`, `user-default` |
| `conv use <task> <id>[/<cap>] [--machine]` / `conv reset <task>\|all` | registry (HKCU; HKLM with `--machine`) | per-task preference, like `dp use --screen` |
| `conv research on\|off\|status [--machine]` | registry `AllowResearchOnly` (HKCU; HKLM with `--machine`) / the POSIX per-user file (§3.5; `--machine` refused) | the research-only opt-in; `status` prints the resolved value. Never run by an installer |
| `conv warm <task>\|<id>/<cap> [--wait]` / `conv evict <task>` | DIAG → service | explicit prewarm / unload; `evict` is accepted only on the CLI's own DIAG connection |
| `conv enable\|disable <id>` | registry | `Enabled` |
| `conv options <id> [--json]` / `conv set <id> <KEY> <value> [--machine]` / `conv unset <id> <KEY> [--machine]` | registry (HKCU; HKLM with `--machine`) / the POSIX per-user `<id>.settings.json`; `options` negotiates the binary headless | the one options contract (§3.9, N3c): declared + stored keys with value and source; `Settings\<KEY>` writes. A setting of type `secret` (a licence key) shows as `<set>` / `<unset>` only |
| `conv activate <id> <token \| @file> [--json]` | negotiates the binary headless | hands an activation token to the provider's `activate` slot (§4.3a); prints the new licence state or the provider's reason. The token is never printed |
| `conv probe <task> <file\|dir>` | APP connection, stream lane | today's `lift probe` |
| `conv run <task> <in> [<in-right>] <out> [--provider <id>]` | **as built (ADR-057): headless, in the CLI** | file → file; the provider is the runtime's selection for the task with `--provider` as the per-create hint (§3.4, lift spec 5), but **strict**: when the selection cannot bind the named provider (unknown, disabled, licence-gated, terminal, no job lane) the command exits 5 with the reason — no fall-through, which is for apps (`conv candidates` shows why); the CLI decodes the input (the service never decodes media), hosts the provider headless (negotiate, probe, describe, warm, `job_execute`: the job lane the core drives), downscales to the capability's `max_input_edge` (each side rounded; a `--focal-px` — given in the input file's pixels — is scaled per axis with the image), writes the blob untouched and prints the facts. The provider's host answers `get_path` and the model store like the satellite (§2.7). Options: `--baseline-m`, `--rectified` / `--raw`, `--sbs`, `--focal-px`, `--max-long-side`, `--format sog\|ply`, `--facts <json>`, `--camera-block auto`, `--allow-research-only` (the per-run opt-in, beside the root `AllowResearchOnly`: it applies to selection **and** to the run's model store). Moves to the APP connection once spec-5 jobs run over IPC; for a local provider it loads a second model instance meanwhile, and says so. Splat tasks only in this release |
| `conv consent <id> grant\|revoke\|status` / `conv consent status` | the per-user consent store | off-box consent for a `REMOTE` provider (§6.3) |
| `conv camera-block <sog\|meta.json\|dir> --facts <json>` | local | the convenience writer on its own (§2.6): `"source": "auto"`, never over an authored block |
| `conv credential set\|delete\|status <name>` | the OS credential store | stores a provider's token (`set` reads one line from stdin; `status` never prints it). On macOS an item a DisplayXR binary made is readable by DisplayXR binaries without a prompt; one made with the `security` tool is not (its partition list names Apple's tools), and reads as `denied` — never a prompt, never a hang |
| `conv jobs` / `conv cancel <id>` | DIAG | |
| `conv models list\|verify\|prune\|fetch\|init` | local + registry | model store (§5.4) |
| `conv models fetch <pack> --model <name> [--accept-license <id>] [--allow-research-only] [--events] [--json]`, `conv models cancel\|remove <pack> --model <name>`, `conv models license accept\|withdraw\|status <licence-id> [--pack <pack>]` for a locally built model | local + registry + the builder | runs the signed builder, ingests its output by hash, records the licence acceptance (§5.6) |

The CLI never loads a second model instance. When a service is reachable it asks it; otherwise it loads providers headless and calls `describe_cap` / `get_state` only, **never `warm`** (today's `probe_lift_caps_d3d11`, `cli_query.c:270-347`, which instantiates the module on WARP and waits up to 8 s, is retired). MCP `convert_file` and `get_conversion_status` are CLI-backed (ADR-051 D4).

### 7.2 Selftest

New check **`conversion_providers`** (`cli_query.c` check table `:2918-3087`):

- Verifies ABI 1, a well-formed `describe_cap` (known task, `lanes ≠ 0`, `min_views ≤ max_views ≤ 8`, `VIEWS_*` ⇒ `EXPLICIT_VIEWPOINTS`, known licence class, unique `cap_id`) and in-range states.
- **Absence never fails** — no provider registered, or no service, passes.
- A malformed descriptor fails with the new exit code **`CLI_SELFTEST_BAD_CONVERSION = 13`**.
- `lift_caps` / exit 11 stays and reads the `dp-lift` row when there is one. With a display driver that offers no lift there is no row (§4.5); the note then reads "not listed, the display driver offers no lift (no lift-only factory; OK)" and nothing fails.
- CI registers `sim-conversion` with `ENABLE` = 1 and requires `conversion_providers.count ≥ 1` in `selftest --json`.

As built (#2006): the pass is `target_conv_status` (targets/common), shared with `conv
list|status` and the headless status snapshot. `selftest --json` carries a
`conversion_providers` object (`evaluated`, `count`, `registered`, `negotiated`,
`malformed_rows`, `bad_descriptors`, `task_rows`, `dp_lift_declared`, `note`, `providers[]`
in the §7.3 row shape) next to the `conversion_providers` row of `checks[]`. A malformed
*registry row* (no `Binary`, bad JSON) and a loader reject (ABI, missing binary) are
reported, never failed — only a malformed *descriptor* or an out-of-range `get_state` is.
`lift_caps` no longer instantiates anything headless: it reports the static `dp-lift` row
(present only when the active display driver offers lift, §4.5; `dp_lift_declared` says which)
and, when a service is listening, the service's live caps over one DIAG
`lift_get_properties` (`cli_lift_service.c`). The CI gate on `count ≥ 1` runs only when the
sim provider DLL was built and registered (until #2002 makes that unconditional).

### 7.3 Status snapshot (ADR-051)

`xrt_status_snapshot` gains `conv_providers[]` (id, name, vendor, version, load, status state + hint, fallback, probe_order, hosting `in_service` / `satellite` / `android_service`, host pid, restarts, last exit code, adapter, backend, VRAM used, licence class, and the compact `licence` object `{state, source, expires_unix}` of §4.3a) and per-task rows (provider index, task, cap_id, state, reason, progress, selected, licence class, backend, model id for diagnostics, typical latency, streams, queued jobs). Rows are fetched **by index** over DIAG to stay under the 1 KB DIAG limit. Keys are only added, so the schema number stays **1**. A `conversion` generation counter bumps on every readiness transition, so `status --watch` and the dashboard update live. New warning codes: `CONV_CRASH_LOOP`, `CONV_RESEARCH_MODEL_ENABLED`, `CONV_TASK_UNSERVED`, `CONV_CPU_STAGING`.

As built (#2006): the row types are `xrt_status_conv_provider` / `xrt_status_conv_task`
(`xrt_display_status.h`), fetched with `system_get_conv_provider_row(index)` /
`system_get_conv_task_row(index)`; the generation counter is
`xrt_status_generation::conversion`. The JSON shape and warning rules are in
[`display-dashboard.md`](../../roadmap/display-dashboard.md) §3.2 / §4. The service fills
the rows from a registered conversion status source (`ipc_server_set_conv_status_source`),
which the core's service object (#2003) registers; with none registered the service reports
zero rows and `conv list` falls back to the headless describe, saying so.

### 7.4 Logging

Per [`debug-logging.md`](../../reference/debug-logging.md):

| Event | Level |
|---|---|
| provider discovered / rejected (ABI, missing binary) | WARN, once per change |
| readiness transition per (provider, capability), with reason | WARN per transition, never per poll |
| host spawn / exit (code) / backoff / crash-loop cutoff / idle exit | WARN |
| selection at create (task → provider, why), fall-through | WARN, once per stream |
| watchdog breach (names provider, slot, duration) | WARN, once per breach |
| CPU-staging fallback, adapter mismatch | WARN, once per stream |
| per-stream stats (rate, latency, drops, failures, `blocked_by_job`, `blocked_by_warm`) | INFO, throttled to 10 s |
| anything per frame | never |

---

## 8. Gates and tooling checklist

| # | Item | Where | Change |
|---|---|---|---|
| 1 | Tripwire | `oxr_plugin_stub.c` (DP asserts `:34-48`) | entry literal; `XRT_CONVERSION_PLUGIN_API_VERSION_CURRENT == _1`; host-iface size; slot offsets; frozen embedded-struct `sizeof` / `offsetof` per architecture; `XRT_CONV_STATE_0..7 == XRT_DP_LIFT_MODULE_*`; every plug-in ↔ spec-4 app enum pair; CONTENT / AXIS / VIEWPOINT / BLOB_PLY,SOG parity; `xrt_conv_provider_status` == `xrt_plugin_platform_status` (`xrt_plugin.h:399`) |
| 2 | Repin surface | `downstream-pins.json` | `feature_surface.headers += xrt_conversion_plugin.h`; open-provider track (`bump_when: abi` on the conversion constant); vendor-template `conversion` track |
| 3 | Per-constant ABI | `scripts/downstream_pin_bump.py` (`:123`, `:146`) | `abi_at_tag(tag, header, macro)`; per-track `abi_constant` |
| 4 | ABI gate | `scripts/check_plugin_abi.py` (`:51-85`), `versions-bump.yml:128-176` | `--field` → (repo, header, constant) via an `abi_gate` table |
| 5 | `versions.json` | + installer mirror | `open_conversion` field |
| 6 | Selftest | `cli_query.c`, `cli_query.h:58-138` | `conversion_providers`, exit 13 (§7.2) |
| 7 | CI | `build-windows.yml:316-333, 383-402`, Linux, macOS | exact export sets; register sim-conversion; POSIX `250-sim-conversion-conversion-provider.json`; host-kill-between-submit-and-signal case (§4.4) |
| 8 | Dev registration | `register_dev_plugin.bat` (`:43-47`) | `conv <dll>` (ProbeOrder 50), `conv sim`, `unregister-conv`; `dev-setup.bat --all` runs `conv sim` |
| 9 | CLI | new `cli_cmd_conv.cpp`; `cli_main.c:95-131` | §7.1 |
| 10 | Snapshot | `xrt_display_status.h` | §7.3; dashboard moves off `info --json` `lift_caps` |
| 11 | MCP | `displayxr-mcp` | `convert_file`, `get_conversion_status` via the CLI |
| 12 | Extensions index | `docs/specs/extensions/index.json` | lift note update for spec 4 / 5 |
| 13 | Docs | this spec; `docs/reference/xrt_conversion_plugin_iface.md` | |
| 14 | Onboarding | `vendor-plugin-onboarding.md` §9 (P3) | separate DLL, §2.4 rules, ProbeOrder 50, `Supersedes`; "close the host, never the service", `Version` written last, the `ConvMaintenance` mutex (§3.8); the `displayxr-conversion-template` starter kit |
| 15 | Layering | `separation-of-concerns.md` | "Conversion provider" layer row + must-NOT list (§1.5); Vendor Isolation Rule covers conversion-vendor identifiers, CI link-line assert extended |
| 16 | ADR | ADR-053 | ADR-042 and ADR-049 marked "amended by" |
| 17 | Tests | `tests_conversion_abi.cpp`, `tests_conversion_select.cpp`, loader suffix tests | truncation, assert parity, selection (preference, `Policy\Lock`, licence, ties, fall-through on any FAILED, no live swap), cold-boot spec-3 ACTIVATING golden |
| 18 | Provider template | `displayxr-conversion-template` (its own repository: a model vendor is not a display vendor) | a CPU-only `DEPTH_MONO` provider, a fake host for hardware-free checks, dev registration (registry row / POSIX manifest), CI on Windows, Linux and macOS |
| 19 | Loader | new `target_conversion_plugin_loader.{c,h}` | reuses `target_plugin_path_check`, `…_preload_runtime_core_dll`, `…_build_discovery_roots`, `…_sanitized_preload`; enumerate / try_load per `target_input_plugin_loader.c:331-566`; Android parse takes a prefix |
| 20 | Service wiring | `d3d11_lift.cpp` `lift_activate` (`:777-871`), `comp_d3d11_service.cpp` `svc_lift` (`:35787-35807`) | P1a: the core behind the existing lift thread, the adapter wrapping the same DP calls; P1b: file split and deletions one release later. Mailbox, export and weave paths unchanged; v3 wire byte-for-byte |

### References

- [ADR-053](../../adr/ADR-053-conversion-providers.md) (Accepted) — conversion providers.
- [`conversion-providers-headers-draft.md`](../../roadmap/conversion-providers-headers-draft.md) — `xrt_conversion_plugin.h`, `XR_DXR_lift` spec 4 / 5, the `conv_*` wire family.
- [`plugin-discovery.md`](plugin-discovery.md) — display-processor discovery; §4 DLL contract, §5 registration lifetime, §6 version negotiation.
- [`input-provider-discovery.md`](input-provider-discovery.md) — the second plug-in type; shape of this spec.
- [ADR-019](../../adr/ADR-019-vendor-plugin-aux-boundary.md), [ADR-020](../../adr/ADR-020-plugin-abi-compatibility-policy.md), [ADR-034](../../adr/ADR-034-input-provider-plugins.md), [ADR-035](../../adr/ADR-035-service-owned-arbitration-single-pipeline-isolated-satellites.md), [ADR-038](../../adr/ADR-038-android-vendor-plugin-ships-in-the-runtime-apk.md), [ADR-040](../../adr/ADR-040-rear-depth-budget.md), [ADR-042](../../adr/ADR-042-vendor-2d3d-conversion-supersedes-default.md), [ADR-045](../../adr/ADR-045-plugins-always-loadable-and-report-platform-state.md), [ADR-046](../../adr/ADR-046-depth-aware-cursor.md), [ADR-048](../../adr/ADR-048-lift-viewpoint-policy.md), [ADR-049](../../adr/ADR-049-in-process-lift-rides-the-service.md), [ADR-051](../../adr/ADR-051-display-status-model-and-dashboard.md).
- [`service-architecture.md`](../../architecture/service-architecture.md) — threads, locks, failure domains; the satellite shape.

## Licence gate: a model the user installed

A capability may set `XRT_CONV_CAP_LICENSED_LOCAL_INSTALL` when its model is a runtime the **user installed on this box separately, under its own licence**, and the provider has found a valid, usable copy of it (Leia's `leia-conversion` sets it while the NeurD runtime is installed at a supported version). Selection then admits the capability without `AllowResearchOnly`, whatever its licence class. The install is the opt-in: it is the reason the grandfathered `dp-lift` adapter was exempt, carried over to the provider that supersedes it.

Rules: set it only while that install is present and usable, so selection falls through to the next candidate (e.g. Open Conversion) the moment it is not. Never set it for a model the runtime or the provider fetches itself (`USES_MODEL_STORE`); that stays behind `AllowResearchOnly`. A first-use licence activation of the installed runtime (`NEEDS_NETWORK_TO_WARM`) does not change this. The status snapshot reports the provider as `licence_exempt`, and no `CONV_RESEARCH_MODEL_ENABLED` warning is raised for it.
