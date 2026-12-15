# Repositories and issue routing

Moved here from `CLAUDE.md`, which keeps only the rules every session needs and points here for the rest.

| Repo | Visibility | Contents |
|---|---|---|
| `displayxr-runtime` | Public | Runtime source + dev issues + CI. **This repo.** |
| `displayxr-runtime-legacy-mirror` | Public (archived) | Pre-deprivatize history; read-only. Old links auto-redirect. |
| `displayxr-shell-pvt` | Private | Shell source, dev issues, CI. |
| `displayxr-shell-releases` | Public | Shell installer releases (auto-published on tags) + user-facing bug reports. |
| `displayxr-leia-plugin` | Public | Leia SR DP plug-in source + `DisplayXRLeiaSRSetup-*.exe`. |
| `displayxr-conversion-open` | Public | Open-model conversion provider (ADR-053 P4) + `DisplayXROpenConversionSetup-*.exe`; pinned as `conversion_open`. The converter every install gets by default. |
| `displayxr-leia-conversion` | Public | Leia 2D-to-3D conversion provider (was inside the Leia SR plug-in) + `DisplayXRLeiaConversionSetup-*.exe`. Needs the NeurD runtime, which has its own installer. **No release yet**; field `leia_conversion` is added by its first release. |
| `displayxr-ultraleap` | Public | Ultraleap hands input provider (was `src/xrt/drivers/ultraleap/`) + `DisplayXRUltraleapSetup-*.exe`. Built at one exact runtime release (ADR-063). **No release yet**; field `ultraleap` is added by its first release. |
| `displayxr-tracking-open` | Public | Open camera tracking provider: one binary registered as the viewer-tracking provider `open-tracking` and the hands input provider `open-tracking-hands` (webcam, open models) + `DisplayXR-OpenTracking-*.pkg` (macOS) / `DisplayXROpenTrackingSetup-*.exe` (Windows, coming). Opt-in (`--with open-tracking`): it opens a camera. Field `tracking_open` is added by its first release that dispatches a bump. |
| `displayxr-extensions` | Public | OpenXR extension headers, auto-synced from this repo. |
| `displayxr-demo-*` | Public | Standalone demos (independent evolution; no source-mirror). |
| `displayxr-browser-pvt` | Private | Chromium fork source that weaves glasses-free inline 3D (`XR_DXR_weave`): patch series, build lanes (`build-box*.yml`, `pipeline.yml`), scripts, internal docs, Android keystore. Windows + Android. Dev issues here. Mirrors the shell split (`displayxr-shell-pvt` → `displayxr-shell-releases`). |
| `displayxr-browser` | Public | **Keeps its name** (load-bearing: `versions.json[browser]`, `install-android-bundle.sh --links`, and tester install URLs all resolve against it). Holds the `v*` releases + assets (`DisplayXR-Browser-Setup-X.Y.Z.exe`, `DisplayXR-Browser-X.Y.Z-android-arm64.apk`), user-facing issues, public-safe docs. The Developer-Preview channel (`preview-*` pre-releases, `…-Browser-Preview-*` assets) is retired at **v1.0.0** — browser-pvt#120. Published by `displayxr-browser-pvt`'s tag-triggered `publish-browser-releases.yml` via `/dxr-release browser vX.Y.Z`; pinned in `versions.json` as `browser`. |
| `displayxr-unity` | Public | Unity engine plug-in (UPM package `com.displayxr.unity`); dev issues here. Coupled to the runtime only by the OpenXR extension wire protocol. |
| `displayxr-unity-samples` | Public | Unity sample projects (birp-multipass, urp/hdrp-singlepass-ui, desktop-avatar) + a single shared NSIS installer. Signed `v1.0.0` ships 4 per-sample installers. **Releases are NOT in `versions.json` / the meta-bundle / `/dxr-release`.** Consolidates the four **archived** `displayxr-unity-test*` repos (now redirect). |

**Issue rules:** runtime dev issues → this repo; shell dev issues → `displayxr-shell-pvt`; user-facing shell bugs → `displayxr-shell-releases` (triage → file dev issue on shell-pvt if actionable). Never dual-create across repos. External contributors PR directly against this repo.

**Demo-repo dev-build rule (when working in `displayxr-demo-*` from this hub).** Each demo's Windows/macOS dev-build scripts must **auto-provision the OpenXR loader**, pinned to the same spec rev as that repo's vendored `openxr_includes/` headers (`XR_CURRENT_API_VERSION`) — never hardcode an SDK path (`C:/dev/openxr_sdk`, `C:/VulkanSDK/<ver>`); Vulkan comes from the `VULKAN_SDK` env. Keep three pins equal per repo: CI (`build-windows.yml`) == dev script == header rev. This is a **dev clone-and-build** concern only — released installers always provisioned the loader via CI, so they were never affected. `displayxr-demo-mediaplayer` is the reference (CMake `FetchContent`); avatar/gaussiansplat/modelviewer/earthview were retrofitted (mid-2026) after shipping with hardcoded paths. Each demo's own `CLAUDE.md` carries this rule.
