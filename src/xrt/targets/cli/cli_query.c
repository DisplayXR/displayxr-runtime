// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Implementation of the shared CLI query core + serializers.
 * @author David Fattal
 */

// COBJMACROS must be defined before ANY include: xrt_plugin.h / xrt_compositor.h
// transitively pull in <d3d11.h>, so defining it later (at the WIN32 block below)
// is too late — the guard has already skipped the C COM-macro definitions, and
// ID3D11Device_Release/ID3D11DeviceContext_Release link as unresolved externals.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#endif

#include "cli_query.h"
#include "cli_metres_check.h"

#include "xrt/xrt_space.h"
#include "xrt/xrt_system.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_instance.h"
#include "xrt/xrt_plugin.h"
#include "xrt/xrt_compositor.h" // xrt_dp_factory_registry + XRT_DP_REGISTRY_MAX_ENTRIES
#include "xrt/xrt_config_os.h"

#include "os/os_display_edid.h"
#include "os/os_display_desktop.h"
#include "os/os_time.h" // #1380 rig-role sampling window
#include "util/u_git_tag.h"
#include "util/u_setting.h" // #1252 settings chain (env > per-user > machine)
#include "util/u_screen_info.h" // multi-screen M1 per-screen info
#include "util/u_openxr_layers.h"   // Ultraleap implicit-layer advisory
#include "util/u_status_snapshot.h" // ADR-053 conversion provider row JSON
#ifdef XRT_OS_WINDOWS
#include "util/u_windows.h" // #1201 DPI awareness reporting
#endif

#include "target_plugin_loader.h"
#include "target_screens.h"
#include "target_input_plugin_loader.h"
#include "target_tracking_plugin_loader.h"
#include "target_viewer_tracking.h"
#include "target_builder_input_provider.h"
#include "target_input_arbiter.h"
#include "target_conv_status.h" // ADR-053 selftest `conversion_providers` (#2006)

#include <cjson/cJSON.h>

#include <math.h> // #1380 isfinite() over the sampled rig poses
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h> // calloc (conversion status)
#include <string.h>

#ifdef XRT_OS_WINDOWS
#include <windows.h> // WIN32_LEAN_AND_MEAN + COBJMACROS are set at the top of the file
#include <d3d11.h>   // WARP device for the headless zone-caps probe (#224 / ADR-027 P4)
#include <dxgi.h>    // adapter enumeration for the #918 GPU-topology probe
#include <stdlib.h>  // getenv (DXR_WEAVE_ON_SCANOUT)
#include "xrt/xrt_display_processor_d3d11.h"
#include "d3d/d3d_scanout_helpers.h" // panel rect -> scanout adapter LUID (#918)
#include "d3d/d3d_render_adapter.h"  // ADR-037 §2 resolver — the service's ingest adapter (#1153)
#endif

#ifdef CLI_HAVE_WORKSPACE_CONFIG
// Display dashboard phase 8: workspace_controllers[] (after <windows.h>: the
// registry header falls back to its own MAX_PATH otherwise).
#include "service_config.h"
#include "service_workspace_registry.h"
#endif


/*
 *
 * Query.
 *
 */

//! Placeholder for an empty/absent string, shared by the query core (whose
//! notes quote device names) and the serializers below.
static const char *
or_q(const char *s)
{
	return (s != NULL && s[0] != '\0') ? s : "?";
}

/*!
 * ADR-043 `stereo_camera_caps`: enumerate the plug-in's stereo cameras straight
 * through the iface (this is the in-process no-comp instance — the service's
 * camera manager is not involved) and validate each description.
 */
/*!
 * XR_DXR_stereo_camera v8 (§9b) part of `stereo_camera_caps`: the camera's
 * modes, control capabilities and still slots, as the plug-in answers them.
 * Absence never fails (an older plug-in has none of the slots); only a
 * contradictory answer does. Writes camera 0's summary to the out-params.
 * @return NULL when sane, else why not.
 */
static const char *
probe_stereo_camera_v8(const struct xrt_plugin_iface *iface,
                       struct xrt_plugin_instance *inst,
                       uint32_t index,
                       const struct xrt_plugin_stereo_camera_info *c,
                       uint32_t *out_modes,
                       uint32_t *out_controls,
                       bool *out_stills)
{
	uint32_t modes = 1, controls = 0;
	const bool stills = XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, stereo_camera_request_still) &&
	                    XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, stereo_camera_poll_still) &&
	                    XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, stereo_camera_release_still);
	if (XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, stereo_camera_enumerate_modes)) {
		struct xrt_plugin_stereo_camera_mode pm[16];
		memset(pm, 0, sizeof(pm));
		for (int k = 0; k < 16; k++) {
			pm[k].struct_size = (uint32_t)sizeof(pm[k]);
		}
		uint32_t m = iface->stereo_camera_enumerate_modes(inst, index, 16, pm);
		m = m > 16 ? 16 : m;
		if (m > 0 && (pm[0].eye_width != c->eye_width || pm[0].eye_height != c->eye_height)) {
			return "spec v8: mode 0 is not the camera's default eye size";
		}
		for (uint32_t k = 0; k < m; k++) {
			if (pm[k].eye_width == 0 || pm[k].eye_height == 0 || (pm[k].eye_width & 1u) ||
			    (pm[k].eye_height & 1u)) {
				return "spec v8: a mode with a zero or odd eye extent";
			}
			if (!(pm[k].max_frame_rate >= 0.0f && pm[k].max_frame_rate <= 1000.0f)) {
				return "spec v8: a mode's max_frame_rate is negative, NaN or > 1000";
			}
			if ((pm[k].flags & XRT_PLUGIN_STEREO_CAMERA_MODE_STILL) && !stills) {
				return "spec v8: STILL sizes listed without the still slots";
			}
		}
		modes = m > 0 ? m : 1;
	}
	if (XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, stereo_camera_get_control_caps)) {
		struct xrt_plugin_stereo_camera_control_caps k;
		memset(&k, 0, sizeof(k));
		k.struct_size = (uint32_t)sizeof(k);
		if (iface->stereo_camera_get_control_caps(inst, index, &k) == XRT_SUCCESS &&
		    k.supported_controls != 0) {
			if ((k.supported_controls & ~0xFu) != 0) {
				return "spec v8: unknown control bits";
			}
			if ((k.supported_controls & XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_DISTANCE) &&
			    !(k.min_focus_distance_diopters > 0.0f)) {
				return "spec v8: a focus distance control on a fixed-focus lens (min focus 0)";
			}
			if ((k.supported_controls & XRT_PLUGIN_STEREO_CAMERA_CONTROL_EXPOSURE_COMPENSATION) &&
			    !(k.exposure_compensation_step_ev > 0.0f &&
			      k.exposure_compensation_min_ev <= k.exposure_compensation_max_ev)) {
				return "spec v8: exposure compensation with no step or an empty range";
			}
			if (!XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, stereo_camera_set_controls)) {
				return "spec v8: control capabilities without stereo_camera_set_controls";
			}
			controls = k.supported_controls;
		}
	}
	if (index == 0) {
		*out_modes = modes;
		*out_controls = controls;
		*out_stills = stills;
	}
	return NULL;
}

static void
probe_stereo_camera(struct cli_query_result *r, const struct xrt_plugin_iface *iface)
{
	r->stereo_camera_count = 0;
	r->stereo_camera_malformed = false;
	if (!xrt_plugin_iface_has_stereo_camera(iface)) {
		snprintf(r->stereo_camera_note, sizeof(r->stereo_camera_note),
		         "plug-in has no stereo camera slots (OK)");
		return;
	}
	struct xrt_plugin_instance *inst = target_plugin_get_active_instance();
	struct xrt_plugin_stereo_camera_info infos[4];
	memset(infos, 0, sizeof(infos));
	for (int i = 0; i < 4; i++) {
		infos[i].struct_size = (uint32_t)sizeof(infos[i]);
	}
	uint32_t n = iface->stereo_camera_enumerate(inst, 4, infos);
	r->stereo_camera_count = n;
	if (n == 0) {
		snprintf(r->stereo_camera_note, sizeof(r->stereo_camera_note), "0 cameras (OK)");
		return;
	}
	uint32_t v8_modes = 0, v8_controls = 0; // camera 0's, for the note
	bool v8_stills = false;
	for (uint32_t i = 0; i < n && i < 4; i++) {
		const struct xrt_plugin_stereo_camera_info *c = &infos[i];
		const char *why = NULL;
		if (c->eye_width == 0 || c->eye_height == 0 || (c->eye_width & 1u) || (c->eye_height & 1u)) {
			why = "zero or odd eye extent";
		} else if (c->native_format < 1 || c->native_format > 3) {
			why = "unknown native format";
		} else if (!(c->max_frame_rate >= 0.0f && c->max_frame_rate <= 1000.0f)) {
			// 0 is legal: "unknown until measured" (the service measures it).
			why = "max_frame_rate negative, NaN or > 1000";
		} else if (c->flags & XRT_PLUGIN_STEREO_CAMERA_CALIBRATED) {
			struct xrt_plugin_stereo_camera_calibration k;
			memset(&k, 0, sizeof(k));
			k.struct_size = (uint32_t)sizeof(k);
			const double *t = k.translation_right_from_left_mm;
			if (iface->stereo_camera_get_calibration(inst, i, &k) != XRT_SUCCESS) {
				why = "CALIBRATED but get_calibration failed";
			} else if (!(k.k[0][0] > 0.0) || !(k.k[1][0] > 0.0) ||
			           !(t[0] * t[0] + t[1] * t[1] + t[2] * t[2] > 0.0)) {
				why = "CALIBRATED with a non-positive focal length or zero baseline";
			}
		}
		if (why == NULL) {
			why = probe_stereo_camera_v8(iface, inst, i, c, &v8_modes, &v8_controls, &v8_stills);
		}
		if (why != NULL) {
			r->stereo_camera_malformed = true;
			snprintf(r->stereo_camera_note, sizeof(r->stereo_camera_note), "camera %u \"%.60s\": %s", i,
			         c->display_name, why);
			return;
		}
	}
	snprintf(r->stereo_camera_note, sizeof(r->stereo_camera_note),
	         "%u camera(s); [0] \"%.60s\" %ux%u/eye, advertised %.1f Hz (0 = unknown), flags 0x%x; v8: %u mode(s), "
	         "controls 0x%x, stills %s",
	         n, infos[0].display_name, infos[0].eye_width, infos[0].eye_height, (double)infos[0].max_frame_rate,
	         infos[0].flags, v8_modes, v8_controls, v8_stills ? "yes" : "no");
}

//! Drop a trailing INCOMPLETE UTF-8 sequence, so a string cut to a fixed
//! buffer is still valid UTF-8 (cJSON / any JSON reader rejects a half
//! character). Plug-in text is arbitrary; never trust its byte length.
static inline void
dxr_utf8_trim_partial(char *s)
{
	size_t n = strlen(s);
	size_t i = n;
	size_t back = 0;
	while (i > 0 && back < 4 && (((unsigned char)s[i - 1]) & 0xC0) == 0x80) {
		i--;
		back++;
	}
	if (i == 0) {
		return;
	}
	const unsigned char lead = (unsigned char)s[i - 1];
	size_t need = (lead & 0x80) == 0 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 0;
	if (need == 0 || back + 1 < need) {
		s[i - 1] = '\0'; // a lone or cut-off lead byte (and its tail)
	}
}

#ifdef XRT_OS_WINDOWS

/*!
 * #224 / ADR-027 P4 — headless zone-caps probe. Creates a D3D11 WARP device
 * (no GPU / display required), asks the active plug-in's D3D11 DP factory
 * for a DP with a NULL window handle, queries get_local_zone_caps with a
 * caller-zeroed struct (struct_size pre-set per the append contract), then
 * tears everything down.
 *
 * Outcome contract: ABSENCE NEVER FAILS — no D3D11 factory, factory
 * failure, WARP failure, or a DP without the zone slots all leave
 * zone_caps_probed false with an informational note (an old Leia plug-in on
 * a user box must pass). Only a present-but-MALFORMED answer (supported > 1,
 * supported with a zero grid, wish_fractional > 1, switch_granularity out of
 * range) sets zone_caps_malformed.
 */
static void
probe_zone_caps_d3d11(struct cli_query_result *r, const struct xrt_plugin_iface *iface)
{
	// create_dp_d3d11 is a core v2 iface field (the loader rejects
	// mismatched ABI majors before we get here), so a NULL check suffices.
	if (iface->create_dp_d3d11 == NULL) {
		snprintf(r->zone_probe_note, sizeof(r->zone_probe_note),
		         "not probed: plug-in has no D3D11 DP factory (OK)");
		return;
	}

	ID3D11Device *device = NULL;
	ID3D11DeviceContext *context = NULL;
	D3D_FEATURE_LEVEL fl;
	HRESULT hr =
	    D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &device, &fl, &context);
	if (FAILED(hr) || device == NULL || context == NULL) {
		snprintf(r->zone_probe_note, sizeof(r->zone_probe_note),
		         "not probed: WARP D3D11 device creation failed (0x%08lx, OK)", (unsigned long)hr);
		if (context != NULL) {
			ID3D11DeviceContext_Release(context);
		}
		if (device != NULL) {
			ID3D11Device_Release(device);
		}
		return;
	}

	struct xrt_display_processor_d3d11 *xdp = NULL;
	xrt_result_t xret = iface->create_dp_d3d11(device, context, NULL, &xdp);
	if (xret != XRT_SUCCESS || xdp == NULL) {
		snprintf(r->zone_probe_note, sizeof(r->zone_probe_note),
		         "not probed: D3D11 DP factory declined (xret=%d, OK)", (int)xret);
		ID3D11DeviceContext_Release(context);
		ID3D11Device_Release(device);
		return;
	}

	struct xrt_dp_local_zone_caps caps;
	memset(&caps, 0, sizeof(caps)); // append contract: caller zeroes, then sets struct_size
	caps.struct_size = (uint32_t)sizeof(caps);
	bool got = xrt_display_processor_d3d11_get_local_zone_caps(xdp, &caps);
	if (!got) {
		snprintf(r->zone_probe_note, sizeof(r->zone_probe_note),
		         "not probed: DP exposes no zone slots (legacy plug-in, OK)");
	} else {
		r->zone_caps_probed = true;
		r->zone_caps = caps;
		bool malformed = caps.supported > 1 ||
		                 (caps.supported == 1 && (caps.zone_grid_width == 0 || caps.zone_grid_height == 0)) ||
		                 caps.wish_fractional > 1 ||
		                 caps.switch_granularity > (uint32_t)XRT_DP_SWITCH_GRANULARITY_CELL_GRID;
		r->zone_caps_malformed = malformed;
		if (malformed) {
			snprintf(r->zone_probe_note, sizeof(r->zone_probe_note),
			         "MALFORMED caps: supported=%u grid=%ux%u wish_fractional=%u granularity=%u",
			         caps.supported, caps.zone_grid_width, caps.zone_grid_height, caps.wish_fractional,
			         caps.switch_granularity);
		} else {
			snprintf(r->zone_probe_note, sizeof(r->zone_probe_note),
			         "supported=%u grid=%ux%u max_mask=%ux%u max_hz=%u wish_fractional=%u granularity=%u",
			         caps.supported, caps.zone_grid_width, caps.zone_grid_height, caps.max_mask_width,
			         caps.max_mask_height, caps.max_update_hz, caps.wish_fractional,
			         caps.switch_granularity);
		}
	}

	xrt_display_processor_d3d11_destroy(&xdp);
	ID3D11DeviceContext_Release(context);
	ID3D11Device_Release(device);
}

#endif // XRT_OS_WINDOWS (the zone probe above)

/*
 * ADR-042 lift caps. The headless WARP probe (`probe_lift_caps_d3d11`, which
 * instantiated a SECOND copy of the vendor module and waited up to 8 s) is
 * retired by ADR-053 §7.1: the CLI never loads a second model instance. The
 * headless pass reports the static `dp-lift` row (target_conv_status); live
 * caps come from the running service (cli_query_lift_caps_from_service, in the
 * CLI executable) through the same `lift_caps` shape.
 */
bool
cli_query_lift_caps_malformed(const struct xrt_dp_lift_caps *caps)
{
	const uint32_t known =
	    XRT_DP_LIFT_MODE_DEPTH | XRT_DP_LIFT_MODE_SBS | XRT_DP_LIFT_MODE_NVIEW | XRT_DP_LIFT_MODE_GAUSSIANS;
	return (caps->modes & ~known) != 0 || caps->state > XRT_DP_LIFT_STATE_READY ||
	       (caps->modes != 0 && caps->state == XRT_DP_LIFT_STATE_READY && caps->max_streams == 0) ||
	       ((caps->modes & XRT_DP_LIFT_MODE_NVIEW) != 0 && caps->max_views < 2) ||
	       caps->depth_semantics > XRT_DP_LIFT_DEPTH_METRIC;
}

void
cli_query_set_lift_caps(struct cli_query_result *r, const struct xrt_dp_lift_caps *caps, const char *source)
{
	r->lift_caps_probed = true;
	r->lift_caps = *caps;
	const bool malformed = cli_query_lift_caps_malformed(caps);
	r->lift_caps_malformed = malformed;
	snprintf(r->lift_probe_note, sizeof(r->lift_probe_note),
	         "%smodes=0x%x state=%u streams=%u views=%u depth=%s latency=%.1fms backend='%s' (%s)",
	         malformed ? "MALFORMED caps: " : "", caps->modes, caps->state, caps->max_streams, caps->max_views,
	         caps->depth_semantics == XRT_DP_LIFT_DEPTH_METRIC ? "metric" : "relative",
	         (double)caps->typical_latency_ns / 1e6, caps->backend, source != NULL ? source : "?");
	// Version + detail travel in their own fields; the note only names the status.
	const char *ms = xrt_dp_lift_module_status_str(caps->module_status);
	if (ms != NULL) {
		const size_t used = strlen(r->lift_probe_note);
		snprintf(r->lift_probe_note + used, sizeof(r->lift_probe_note) - used, " module=%s", ms);
	}
	if (malformed && r->result_code == CLI_SELFTEST_PASS) {
		r->result_code = CLI_SELFTEST_BAD_LIFT_CAPS;
	}
}

/*!
 * ADR-053 `conversion_providers` (#2006): the headless pass, then the verdict.
 * Absence never fails; a malformed descriptor is CLI_SELFTEST_BAD_CONVERSION.
 */
static void
probe_conversion_providers(struct cli_query_result *r, const struct xrt_plugin_iface *active)
{
	struct target_conv_status *st = calloc(1, sizeof(*st));
	if (st == NULL) {
		snprintf(r->conv_note, sizeof(r->conv_note), "not evaluated: out of memory");
		return;
	}
	target_conv_status_build_headless(active, st);
	cli_query_apply_conversion(r, st);
	free(st);
}

void
cli_query_apply_conversion(struct cli_query_result *r, const struct target_conv_status *st)
{
	r->conv_evaluated = true;
	r->conv_count = st->provider_count;
	r->conv_registered = st->registered;
	r->conv_negotiated = st->negotiated;
	r->conv_malformed_rows = st->malformed_rows;
	r->conv_bad_descriptors = st->bad_descriptors;
	r->conv_task_count = st->task_count;
	r->conv_dp_lift_declared = st->dp_lift_declared;
	memcpy(r->conv_providers, st->providers, sizeof(r->conv_providers));

	snprintf(r->conv_kill_switch, sizeof(r->conv_kill_switch), "%s", st->kill_switch);

	if (st->kill_switch[0] != '\0') {
		// Discovery spec §3.2 (#2029). This is the CLI's own environment: the
		// service reads ITS own, so say where to set it for the service.
		snprintf(r->conv_note, sizeof(r->conv_note),
		         "%s=0: no conversion service (kill switch in this process's environment; the service honours "
		         "it only when set in the service's own environment) -- OK",
		         st->kill_switch);
	} else if (st->bad_descriptors > 0) {
		snprintf(r->conv_note, sizeof(r->conv_note), "MALFORMED descriptor (%u): %s", st->bad_descriptors,
		         st->bad_note);
	} else if (st->registered == 0) {
		snprintf(r->conv_note, sizeof(r->conv_note), "no conversion provider registered (OK); %s",
		         st->dp_lift_note);
	} else {
		snprintf(r->conv_note, sizeof(r->conv_note),
		         "%u registered, %u negotiated, %u provider row%s, %u task row%s, %u malformed registry row%s",
		         st->registered, st->negotiated, st->provider_count, st->provider_count == 1 ? "" : "s",
		         st->task_count, st->task_count == 1 ? "" : "s", st->malformed_rows,
		         st->malformed_rows == 1 ? "" : "s");
	}

	// The lift_caps row reads the dp-lift row headless (no module instantiated).
	snprintf(r->lift_probe_note, sizeof(r->lift_probe_note), "%s; live caps come from the service",
	         st->dp_lift_note);

	// Absence never fails; a malformed descriptor does (when nothing failed before).
	if (r->conv_bad_descriptors > 0 && r->result_code == CLI_SELFTEST_PASS) {
		r->result_code = CLI_SELFTEST_BAD_CONVERSION;
	}
}

#ifdef XRT_OS_WINDOWS

//! Pack a Windows LUID the way Vulkan reports deviceLUID (raw bytes, LowPart
//! first) — the same packing @ref d3d_scanout_adapter_luid returns, so the two
//! can be compared directly.
static uint64_t
pack_luid(LUID luid)
{
	uint64_t packed = 0;
	memcpy(&packed, &luid, sizeof(packed));
	return packed;
}

//! Defined with the serializers below; the probe composes a LUID-bearing line too.
static const char *
luid_label(uint64_t packed, char *buf, size_t cap);

/*!
 * #918 Phase 2b PR 6 — the SERVICE output-device split, stated from the two
 * inputs this process can legitimately see.
 *
 * `displayxr-cli` is HEADLESS: no compositor, no service, no IPC connection. It
 * cannot report what the running service actually decided, and must not invent
 * it. But the service's Stage A takes exactly two inputs — the topology (render
 * adapter != scanout adapter, resolved above) and `DXR_WEAVE_ON_SCANOUT` — so
 * "would it engage, given this environment" is answerable and is the question a
 * bug report needs answered. The wording keeps the distinction visible.
 *
 * #918 Phase 3 inverted the env's role: it is a KILL SWITCH now, not an opt-in,
 * so on an ordinary box with no env set the answer is "would engage", and the
 * interesting bug report is the one where it says KILLED.
 *
 * The ingress policy (`DXR_SPLIT_INGRESS`) rides along because it is the other
 * env var that changes what the split costs, and reading it from a bug report is
 * how a stray `staged` gets spotted.
 */
static void
describe_service_split(struct cli_query_result *r)
{
	char ing_buf[64];
	const char *ing = u_setting_get_raw("DXR_SPLIT_INGRESS", ing_buf, sizeof(ing_buf), NULL);
	const bool staged = ing != NULL && strcmp(ing, "staged") == 0;
	snprintf(r->gpu_split_ingress, sizeof(r->gpu_split_ingress), "%s%s", staged ? "staged" : "adaptive",
	         (ing != NULL && ing[0] != '\0') ? "" : " (default)");

	/*
	 * #918 Phase 3 — the split is the DEFAULT (ADR-037 §1), so the question this
	 * answers inverted: not "did someone turn it on" but "did someone turn it
	 * off". The kill switch is a false spelling of DXR_WEAVE_ON_SCANOUT; every
	 * other value, including unset, leaves the split allowed.
	 *
	 * Mirrors comp_split_gate_parse_requested's leading-character test rather
	 * than calling it, for the same reason this whole file re-derives the
	 * service's Stage A: displayxr-cli is headless and links no compositor.
	 */
	const char *w = r->gpu_weave_env_set ? r->gpu_weave_env : NULL;
	const bool killed = w != NULL && (w[0] == '0' || w[0] == 'f' || w[0] == 'F' || w[0] == 'n' || w[0] == 'N' ||
	                                  strcmp(w, "off") == 0 || strcmp(w, "OFF") == 0);
	if (killed) {
		snprintf(r->gpu_service_split, sizeof(r->gpu_service_split),
		         "service split: KILLED (DXR_WEAVE_ON_SCANOUT=%s — the default is ON since #918 Phase 3)", w);
	} else if (!r->gpu_split_applies) {
		snprintf(r->gpu_service_split, sizeof(r->gpu_service_split),
		         "service split: allowed but INERT (render and scanout are the same adapter — Stage A "
		         "no-ops, reason=same_adapter)");
	} else {
		snprintf(r->gpu_service_split, sizeof(r->gpu_service_split),
		         "service split: WOULD ENGAGE (default on, render != scanout); ingress %s",
		         r->gpu_split_ingress);
	}
}

/*!
 * ADR-037 §7 / #1153 — which adapter the service will create its INGEST device
 * on, resolved with the same `d3d_render_adapter` unit the service itself calls.
 *
 * Unlike the split line above, this is not a "would" statement: the resolver is
 * deterministic and reads the same environment the service reads, so running it
 * here answers the question exactly. That matters most for the override arm —
 * `DXR_D3D_FORCE_GPU=scanout` deliberately puts ingest on a different adapter
 * from the clients, and being able to confirm the override took effect BEFORE
 * starting the service is what makes the arm buildable.
 *
 * @param panel_left/@param panel_top/@param panel_w/@param panel_h The panel
 *        rect, consulted only by the `scanout` keyword (zeroes are fine).
 */
static void
describe_service_ingest(
    struct cli_query_result *r, int32_t panel_left, int32_t panel_top, uint32_t panel_w, uint32_t panel_h)
{
	uint64_t luid = 0;
	const char *provenance = NULL;
	if (!d3d_render_adapter_luid(panel_left, panel_top, panel_w, panel_h, &luid, &provenance)) {
		snprintf(r->gpu_service_ingest, sizeof(r->gpu_service_ingest),
		         "service ingest: UNRESOLVED — the service would fall back to D3D_DRIVER_TYPE_HARDWARE");
		return;
	}

	r->gpu_ingest_resolved = true;
	r->gpu_ingest_luid = luid;
	snprintf(r->gpu_ingest_provenance, sizeof(r->gpu_ingest_provenance), "%s",
	         provenance != NULL ? provenance : "unknown");
	for (uint32_t a = 0; a < r->gpu_adapter_count; a++) {
		if (r->gpu_adapters[a].luid == luid) {
			snprintf(r->gpu_ingest_name, sizeof(r->gpu_ingest_name), "%s", r->gpu_adapters[a].name);
			break;
		}
	}

	/*
	 * The forced case is called out because it is the one configuration in
	 * which ingest may legitimately NOT be the adapter the clients are on.
	 *
	 * "Was it forced" is read off the PROVENANCE, never off getenv: the
	 * resolver ignores a value it cannot parse (and a stray trailing space is
	 * enough — observed while testing this line), and a report that says
	 * "FORCED" for an override that did not take is worse than no report.
	 */
	// #1252: "was it set" now spans the whole settings chain, not just getenv —
	// otherwise a value set from the Dashboard would read as unset here.
	// The provenance the resolver returned names the source it actually used
	// ("env-forced:" / "user-forced:" / "machine-forced:"), so match the shared
	// "-forced" suffix rather than one specific source.
	char force_buf[64];
	const char *force = u_setting_get_raw("DXR_D3D_FORCE_GPU", force_buf, sizeof(force_buf), NULL);
	const bool env_set = force != NULL && force[0] != '\0';
	const bool honoured = strstr(r->gpu_ingest_provenance, "-forced") != NULL;
	char lb[32];
	snprintf(r->gpu_service_ingest, sizeof(r->gpu_service_ingest),
	         "service ingest: '%s' LUID=%s (%s) — the adapter clients must share (ADR-037 §7)%s%s%s",
	         r->gpu_ingest_name[0] != '\0' ? r->gpu_ingest_name : "<not enumerated>",
	         luid_label(luid, lb, sizeof(lb)), r->gpu_ingest_provenance, env_set ? "; DXR_D3D_FORCE_GPU=" : "",
	         env_set ? force : "",
	         !env_set ? "" : (honoured ? " HONOURED" : " set but NOT honoured — see the resolver's WARN"));
}

/*!
 * #1201 — read the AUTHORITATIVE current display mode for the panel the
 * plug-in describes, so the `display_dims` check can prove its number.
 *
 * `EnumDisplaySettingsW(ENUM_CURRENT_SETTINGS)` reports the mode the adapter
 * is actually scanning out, in true pixels, *regardless of the calling
 * process's DPI awareness* — unlike the GDI monitor rects the EDID enumerator
 * reads, which a DPI-unaware process is handed pre-divided by the scale
 * factor. That independence is the whole reason it is usable as the oracle
 * here: were it DPI-sensitive too, both sides of the comparison would be wrong
 * together and the check would pass on a scaled box exactly as before.
 *
 * The monitor is picked by the plug-in's own `display_screen_left/top`, so a
 * DP that claims a secondary display is compared against THAT display; both
 * zero means "no preference" and resolves to the primary monitor, which is
 * what such a plug-in (sim_display) sizes itself from.
 *
 * Sets `native_probed` false and returns quietly when the monitor cannot be
 * resolved — absence never fails.
 */
static void
probe_native_display_mode(struct cli_query_result *r, const struct xrt_plugin_display_info *info)
{
	POINT pt = {(LONG)info->display_screen_left, (LONG)info->display_screen_top};
	HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
	if (mon == NULL) {
		return;
	}

	MONITORINFOEXW mi;
	memset(&mi, 0, sizeof(mi));
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfoW(mon, (LPMONITORINFO)&mi)) {
		return;
	}

	DEVMODEW dm;
	memset(&dm, 0, sizeof(dm));
	dm.dmSize = sizeof(dm);
	if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {
		return;
	}
	if (dm.dmPelsWidth == 0 || dm.dmPelsHeight == 0) {
		return;
	}

	r->native_probed = true;
	r->native_pixel_width = (uint32_t)dm.dmPelsWidth;
	r->native_pixel_height = (uint32_t)dm.dmPelsHeight;
	r->native_refresh_hz = (uint32_t)dm.dmDisplayFrequency;
	WideCharToMultiByte(CP_UTF8, 0, mi.szDevice, -1, r->native_device, (int)sizeof(r->native_device), NULL, NULL);
}

/*!
 * One managed on-by-default setting as THIS process resolves it (the settings
 * chain: env, then the per-user and machine stores): whether it is set, its
 * raw value, and where it came from ("env" / "user" / "machine" / "default").
 */
static void
probe_managed_setting(
    const char *name, bool *out_set, char *out_value, size_t value_size, char *out_source, size_t source_size)
{
	char buf[64];
	enum u_setting_source src = U_SETTING_SOURCE_DEFAULT;
	const char *v = u_setting_get_raw(name, buf, sizeof(buf), &src);
	snprintf(out_source, source_size, "%s", u_setting_source_str(src));
	*out_set = v != NULL && v[0] != '\0';
	if (*out_set) {
		snprintf(out_value, value_size, "%s", v);
	}
}

/*!
 * #918 — GPU topology. Enumerates the hardware adapters, names the one that
 * scans out the 3D panel, names the one the runtime would suggest to render
 * on, and states whether the weave-on-scanout split has anything to do on this
 * box (i.e. whether the session pays a cross-adapter present).
 *
 * The render suggestion mirrors `oxr_d3d.cpp`'s dGPU classification — the
 * hardware adapter with the MOST dedicated VRAM — deliberately NOT
 * EnumAdapterByGpuPreference, whose answer a per-app UserGpuPreferences
 * registry entry can reorder.
 *
 * Purely informational: nothing here can fail the self-test. Unresolvable is
 * reported as unresolvable, never guessed.
 */
static void
probe_gpu_topology(struct cli_query_result *r, const struct xrt_plugin_display_info *info)
{
	r->gpu_probed = true;

	// #1252: through the settings chain, not getenv alone — otherwise this
	// report would disagree with what the runtime does the moment anyone sets
	// the lever from the Dashboard instead of the environment.
	// The managed split / hub kill switches, read as the runtime reads them
	// (through the settings chain): DXR_WEAVE_ON_SCANOUT, DXR_HUB (#2317 step
	// 2) and the D3D12 hybrid reroute (#2375).
	probe_managed_setting("DXR_WEAVE_ON_SCANOUT", &r->gpu_weave_env_set, r->gpu_weave_env, sizeof(r->gpu_weave_env),
	                      r->gpu_weave_source, sizeof(r->gpu_weave_source));
	probe_managed_setting("DXR_HUB", &r->gpu_hub_env_set, r->gpu_hub_env, sizeof(r->gpu_hub_env), r->gpu_hub_source,
	                      sizeof(r->gpu_hub_source));
	probe_managed_setting("DXR_SPLIT_D3D12_HYBRID_REROUTE", &r->gpu_d3d12_reroute_env_set, r->gpu_d3d12_reroute_env,
	                      sizeof(r->gpu_d3d12_reroute_env), r->gpu_d3d12_reroute_source,
	                      sizeof(r->gpu_d3d12_reroute_source));
	// Answered from the env alone here, so every early return below still
	// reports it; re-stated at the end once the topology is known.
	describe_service_split(r);

	IDXGIFactory1 *factory = NULL;
	if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory)) || factory == NULL) {
		snprintf(r->gpu_note, sizeof(r->gpu_note), "DXGI factory unavailable — adapters not enumerated");
		snprintf(r->gpu_verdict, sizeof(r->gpu_verdict),
		         "weave-on-scanout topology: unknown (DXGI factory unavailable)");
		snprintf(r->gpu_service_ingest, sizeof(r->gpu_service_ingest),
		         "service ingest: unknown (DXGI factory unavailable)");
		return;
	}

	uint64_t best_vram = 0;
	for (UINT i = 0;; i++) {
		IDXGIAdapter1 *adapter = NULL;
		if (FAILED(IDXGIFactory1_EnumAdapters1(factory, i, &adapter)) || adapter == NULL) {
			break;
		}
		DXGI_ADAPTER_DESC1 d;
		memset(&d, 0, sizeof(d));
		if (SUCCEEDED(IDXGIAdapter1_GetDesc1(adapter, &d)) && (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
			const uint64_t luid = pack_luid(d.AdapterLuid);
			const uint64_t vram = (uint64_t)d.DedicatedVideoMemory;

			if (r->gpu_adapter_count < CLI_MAX_GPU_ADAPTERS) {
				struct cli_gpu_adapter *e = &r->gpu_adapters[r->gpu_adapter_count++];
				WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, e->name, (int)sizeof(e->name), NULL,
				                    NULL);
				e->luid = luid;
				e->dedicated_vram_bytes = vram;
				e->vendor_id = d.VendorId;
				e->device_id = d.DeviceId;
				// The user-mode driver version, as the vendor's control panel shows it.
				LARGE_INTEGER umd;
				if (SUCCEEDED(IDXGIAdapter1_CheckInterfaceSupport(adapter, &IID_IDXGIDevice, &umd))) {
					const DWORD hi = (DWORD)umd.HighPart, lo = umd.LowPart;
					snprintf(e->driver_version, sizeof(e->driver_version), "%lu.%lu.%lu.%lu",
					         (unsigned long)HIWORD(hi), (unsigned long)LOWORD(hi), (unsigned long)HIWORD(lo),
					         (unsigned long)LOWORD(lo));
				}
			}

			// Default render suggestion: most dedicated VRAM wins.
			if (!r->gpu_render_resolved || vram > best_vram) {
				r->gpu_render_resolved = true;
				r->gpu_render_luid = luid;
				best_vram = vram;
				WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, r->gpu_render_name,
				                    (int)sizeof(r->gpu_render_name), NULL, NULL);
			}
		}
		IDXGIAdapter1_Release(adapter);
	}
	IDXGIFactory1_Release(factory);

	// #1153 — resolved HERE, above every remaining early return, so the ingest
	// line survives an unresolvable panel rect: the ranking needs nothing but
	// DXGI, and only the `scanout` keyword degrades without the rect.
	describe_service_ingest(
	    r, info != NULL ? info->display_screen_left : 0, info != NULL ? info->display_screen_top : 0,
	    info != NULL ? info->display_pixel_width : 0, info != NULL ? info->display_pixel_height : 0);

	// The panel's scanout adapter, from the plug-in's own panel rect.
	uint64_t scanout_luid = 0;
	if (info != NULL &&
	    d3d_scanout_adapter_luid(info->display_screen_left, info->display_screen_top, info->display_pixel_width,
	                             info->display_pixel_height, &scanout_luid)) {
		r->gpu_scanout_resolved = true;
		r->gpu_scanout_luid = scanout_luid;
		for (uint32_t a = 0; a < r->gpu_adapter_count; a++) {
			if (r->gpu_adapters[a].luid == scanout_luid) {
				snprintf(r->gpu_scanout_name, sizeof(r->gpu_scanout_name), "%s",
				         r->gpu_adapters[a].name);
				break;
			}
		}
	}

	if (!r->gpu_scanout_resolved) {
		if (r->gpu_note[0] == '\0') {
			snprintf(r->gpu_note, sizeof(r->gpu_note),
			         "panel's scanout adapter unresolvable (panel %ux%u at %d,%d)",
			         info != NULL ? info->display_pixel_width : 0,
			         info != NULL ? info->display_pixel_height : 0,
			         info != NULL ? (int)info->display_screen_left : 0,
			         info != NULL ? (int)info->display_screen_top : 0);
		}
		snprintf(r->gpu_verdict, sizeof(r->gpu_verdict),
		         "weave-on-scanout topology: unknown (scanout adapter unresolvable)");
		return;
	}

	if (!r->gpu_render_resolved) {
		snprintf(r->gpu_verdict, sizeof(r->gpu_verdict),
		         "weave-on-scanout topology: unknown (no hardware render adapter found)");
		return;
	}

	r->gpu_split_applies = r->gpu_render_luid != r->gpu_scanout_luid;
	if (r->gpu_split_applies) {
		snprintf(r->gpu_verdict, sizeof(r->gpu_verdict),
		         "weave-on-scanout topology: APPLIES (render != scanout)");
	} else {
		snprintf(r->gpu_verdict, sizeof(r->gpu_verdict), "weave-on-scanout topology: does not apply (%s)",
		         r->gpu_adapter_count <= 1 ? "single adapter" : "same adapter");
	}
	describe_service_split(r);
}

/*!
 * Read `ActiveRuntime` and judge it.
 *
 * The verdict is the point: a runtime that starts perfectly is still useless
 * if apps resolve to somebody else's manifest, and that is invisible from
 * every other probe in this file. Compare against the installer's own
 * `InstallPath` rather than sniffing the path for "DisplayXR", so a competing
 * runtime that merely lives under a similarly-named folder cannot pass.
 */
static void
read_active_runtime(struct cli_query_result *r)
{
	r->active_runtime_queried = true;
	r->active_runtime_ok = true; // Absence never fails; see CLI_SELFTEST_RUNTIME_HIJACKED.

	wchar_t wbuf[1024];
	DWORD wbuf_bytes = sizeof(wbuf);
	LSTATUS rc = RegGetValueW(HKEY_LOCAL_MACHINE, L"Software\\Khronos\\OpenXR\\1", L"ActiveRuntime", RRF_RT_REG_SZ,
	                          NULL, wbuf, &wbuf_bytes);
	if (rc != ERROR_SUCCESS) {
		snprintf(r->active_runtime_note, sizeof(r->active_runtime_note),
		         "ActiveRuntime is unset (OK — from-source or CI box; installed runtimes set it)");
		return;
	}
	WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, r->active_runtime, (int)sizeof(r->active_runtime), NULL, NULL);
	r->active_runtime_set = r->active_runtime[0] != '\0';
	if (!r->active_runtime_set) {
		snprintf(r->active_runtime_note, sizeof(r->active_runtime_note), "ActiveRuntime is empty");
		return;
	}

	// Resolve where this install's manifest should be, from the record the
	// installer wrote. No InstallPath means we are not an installed runtime
	// and have no standing to call the key wrong.
	wchar_t install[MAX_PATH];
	DWORD install_bytes = sizeof(install);
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"Software\\DisplayXR\\Runtime", L"InstallPath", RRF_RT_REG_SZ, NULL,
	                 install, &install_bytes) != ERROR_SUCCESS) {
		snprintf(r->active_runtime_note, sizeof(r->active_runtime_note),
		         "%s (not evaluated — no installed DisplayXR to compare against)", r->active_runtime);
		return;
	}
	wchar_t expect[MAX_PATH];
	_snwprintf_s(expect, MAX_PATH, _TRUNCATE, L"%s\\DisplayXR_win64.json", install);

	if (_wcsicmp(expect, wbuf) == 0) {
		snprintf(r->active_runtime_note, sizeof(r->active_runtime_note), "%s (this install)", r->active_runtime);
		return;
	}

	// Kept short on purpose: this lands in a 256-byte check detail, and the
	// hijacker's path is the one part that must survive verbatim.
	r->active_runtime_ok = false;
	snprintf(r->active_runtime_note, sizeof(r->active_runtime_note),
	         "HIJACKED — apps resolve to '%s', not this install. Fix (elevated): displayxr-cli runtime activate",
	         r->active_runtime);
}

//! Fallback for a plug-in that doesn't self-report a version through
//! xrt_plugin_iface::version: read the installer-written value from
//! HKLM\Software\DisplayXR\DisplayProcessors\<id>\Version. The discovery
//! registry is the authoritative install record (the NSI writes Version from
//! PROJECT_VERSION, and the loader already uses it for skew detection — #461),
//! so this surfaces a real version even for plug-ins built before adopting the
//! iface field. Leaves @p out untouched on any miss.
static void
read_plugin_version_from_registry(const char *id, char *out, size_t cap)
{
	if (id == NULL || id[0] == '\0') {
		return;
	}
	char subkey[256];
	snprintf(subkey, sizeof(subkey), "Software\\DisplayXR\\DisplayProcessors\\%s", id);

	HKEY key;
	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
		return;
	}
	char buf[128];
	DWORD len = sizeof(buf);
	DWORD type = 0;
	if (RegQueryValueExA(key, "Version", NULL, &type, (LPBYTE)buf, &len) == ERROR_SUCCESS && type == REG_SZ &&
	    len > 0) {
		buf[(len < sizeof(buf)) ? len : sizeof(buf) - 1] = '\0'; // RegQueryValueEx may omit the NUL
		if (buf[0] != '\0') {
			snprintf(out, cap, "%s", buf);
		}
	}
	RegCloseKey(key);
}
#endif

/*!
 * #1252 — resolve every allow-listed performance setting through the same chain
 * the runtime uses, recording where each value came from.
 *
 * The provenance is the point. Without it a reader cannot tell a value that is
 * merely this process's environment (and therefore says nothing about any other
 * process) from one in the per-user or machine store (which every app on the
 * box will see). Flattening those two into "the current value" is exactly the
 * trap `docs/roadmap/control-panel-performance-settings.md` is about.
 *
 * Platform-independent on purpose — it sits outside the Windows-only block
 * above, because the per-user store works everywhere the runtime does.
 */
static void
collect_settings(struct cli_query_result *r)
{
	r->setting_count = 0;

	char path[512];
	if (u_setting_user_path(path, sizeof(path))) {
		snprintf(r->settings_user_file, sizeof(r->settings_user_file), "%s", path);
	}
	char written[32];
	if (u_setting_user_written(written, sizeof(written)) != NULL) {
		snprintf(r->settings_user_written, sizeof(r->settings_user_written), "%s", written);
	}

	uint32_t n = u_setting_managed_count();
	for (uint32_t i = 0; i < n && r->setting_count < CLI_MAX_SETTINGS; i++) {
		const char *name = u_setting_managed_name(i);
		if (name == NULL) {
			continue;
		}
		struct cli_setting_row *row = &r->settings[r->setting_count++];
		memset(row, 0, sizeof(*row));
		snprintf(row->name, sizeof(row->name), "%s", name);

		char buf[128];
		enum u_setting_source src = U_SETTING_SOURCE_DEFAULT;
		const char *val = u_setting_get_raw(name, buf, sizeof(buf), &src);
		if (val != NULL && val[0] != '\0') {
			snprintf(row->value, sizeof(row->value), "%s", val);
			row->set = true;
		}
		snprintf(row->source, sizeof(row->source), "%s", u_setting_source_str(src));
	}
}

//! Human label for an xrt_display_claim_confidence value.
static const char *
dp_confidence_label(uint32_t c)
{
	switch (c) {
	case (uint32_t)XRT_DISPLAY_CLAIM_FALLBACK: return "FALLBACK";
	case (uint32_t)XRT_DISPLAY_CLAIM_EDID: return "EDID";
	case (uint32_t)XRT_DISPLAY_CLAIM_VERIFIED: return "VERIFIED";
	default: return "?";
	}
}

/*!
 * Compute what DP each render path would pick and flag divergence. The
 * in-process path uses the active plug-in (scalar dp_factory). The service /
 * shell path uses the registry's primary entry — reproduced here with the same
 * `os_display_edid_enumerate` → `target_plugin_build_descriptors` →
 * `target_plugin_resolve_displays` sequence the compositor builds it from, then
 * picking the entry exactly as `comp_dp_factory_for_window(COMP_DP_PRIMARY_
 * MONITOR)` does (`xrt_dp_registry_primary_entry`: the active plug-in's
 * monitor, else entries[0]). Runs after the active plug-in is known; safe headless (no
 * service, no GPU). On Android the EDID enumerator yields no monitors, so
 * the registry is empty and the service path falls back to the scalar — reported
 * as agreement, never a false mismatch.
 */
//! The registry @ref probe_dp_selection resolved — reused for the per-screen
//! list so the plug-ins' probe_displays run once per CLI invocation.
static struct xrt_dp_factory_registry g_cli_dp_registry;

static void
probe_dp_selection(struct cli_query_result *r, const struct xrt_plugin_iface *active)
{
	r->dp_sel_probed = true;
	snprintf(r->dp_sel_inproc_id, sizeof(r->dp_sel_inproc_id), "%s",
	         (active != NULL && active->id != NULL) ? active->id : "");

	struct os_display_edid_list list = {0};
	os_display_edid_enumerate(&list);

	struct xrt_display_descriptor descs[XRT_DP_REGISTRY_MAX_ENTRIES];
	uint32_t dn = target_plugin_build_descriptors(&list, descs, XRT_DP_REGISTRY_MAX_ENTRIES);
	r->dp_sel_monitor_count = dn;

	struct xrt_dp_factory_registry reg = {0};
	target_plugin_resolve_displays(descs, dn, &reg);
	r->dp_sel_claim_count = reg.entry_count;
	g_cli_dp_registry = reg;

	if (reg.entry_count > 0) {
		// The compositor passes COMP_DP_PRIMARY_MONITOR, which selects via
		// xrt_dp_registry_primary_entry; mirror that exactly.
		const struct xrt_dp_registry_entry *e = xrt_dp_registry_primary_entry(&reg, r->dp_sel_inproc_id);
		snprintf(r->dp_sel_service_id, sizeof(r->dp_sel_service_id), "%s", e->plugin_id);
		snprintf(r->dp_sel_service_conf, sizeof(r->dp_sel_service_conf), "%s",
		         dp_confidence_label(e->confidence));
		r->dp_sel_mismatch =
		    r->dp_sel_service_id[0] != '\0' && strcmp(r->dp_sel_service_id, r->dp_sel_inproc_id) != 0;
	} else {
		// Empty registry → comp_dp_factory_for_window returns the scalar,
		// i.e. the same plug-in the in-process path uses. No divergence.
		snprintf(r->dp_sel_service_id, sizeof(r->dp_sel_service_id), "%s", r->dp_sel_inproc_id);
		snprintf(r->dp_sel_service_conf, sizeof(r->dp_sel_service_conf), "%s", "scalar-fallback");
		r->dp_sel_mismatch = false;
	}
}

/*
 *
 * Rig (navigation) role -- ADR-034 Amendment 4 / #1380.
 *
 */

//! Head samples taken while watching the rig move. 80 x 20 ms = 1.6 s.
#define CLI_RIG_SAMPLES 80
#define CLI_RIG_SAMPLE_INTERVAL_NS (20 * 1000 * 1000)
//! How long to wait for provider presence to settle into `roles.rig`.
#define CLI_RIG_ROLE_ATTEMPTS 20

//! Find an input by name; the RECENTER input is optional by contract.
static struct xrt_input *
rig_find_input(struct xrt_device *xdev, enum xrt_input_name name)
{
	if (xdev == NULL || xdev->inputs == NULL) {
		return NULL;
	}
	for (size_t i = 0; i < xdev->input_count; i++) {
		if (xdev->inputs[i].name == name) {
			return &xdev->inputs[i];
		}
	}
	return NULL;
}

static bool
rig_pose_finite(const struct xrt_pose *p)
{
	return isfinite(p->position.x) && isfinite(p->position.y) && isfinite(p->position.z) &&
	       isfinite(p->orientation.x) && isfinite(p->orientation.y) && isfinite(p->orientation.z) &&
	       isfinite(p->orientation.w);
}

static float
rig_distance(const struct xrt_vec3 *a, const struct xrt_vec3 *b)
{
	const float dx = a->x - b->x;
	const float dy = a->y - b->y;
	const float dz = a->z - b->z;
	return sqrtf(dx * dx + dy * dy + dz * dz);
}

/*!
 * ADR-034 Amendment 4 / #1380 -- the rig (navigation) role, end to end.
 *
 * ABSENCE NEVER FAILS: a system with no `XRT_DEVICE_TYPE_NAVIGATION` device
 * leaves every field at "not evaluated" and the verdict untouched, because
 * `roles.rig == -1` is not "no rig" -- it is the runtime's own fly camera
 * holding it, which is what every box without a navigating provider reports.
 *
 * When a navigation device IS there, three things are asserted, and the second
 * is the one that matters: a role that resolves while the head stands still is
 * precisely the regression an index-only check cannot see.
 *
 *   1. `xrt_system_roles::rig` resolves to that device (the arbiter walk).
 *   2. The HEAD's pose -- which IS the composed rig -- changes over a 1.6 s
 *      window and every sample is finite (the composer really took the
 *      provider's navigation frame as the rig source). Judged against the
 *      provider's own pose: a still head fails only when the provider moved.
 *      A user-driven provider (touch, a pad) is idle in a headless run, so
 *      head and provider both still is "at rest", reported and passed.
 *   3. If the device fired at least two recenters during that window (watched
 *      on its own durable RECENTER timestamp -- never inferred from an env
 *      knob, so a real provider that recenters only on user intent stays
 *      unexpected and passes), the head returned to ONE identical pose each
 *      time: `rig_initial`, the single deliberate jump in the contract.
 */
static void
probe_rig_role(struct cli_query_result *r, struct cli_query_handles *h, struct xrt_device *head)
{
	if (h->xsysd == NULL || head == NULL) {
		snprintf(r->rig_note, sizeof(r->rig_note), "not evaluated: no system devices");
		return;
	}

	int32_t nav_index = -1;
	for (uint32_t i = 0; i < h->xsysd->xdev_count; i++) {
		struct xrt_device *xdev = h->xsysd->xdevs[i];
		if (xdev != NULL && xdev->device_type == XRT_DEVICE_TYPE_NAVIGATION) {
			nav_index = (int32_t)i;
			break;
		}
	}
	if (nav_index < 0) {
		snprintf(r->rig_note, sizeof(r->rig_note),
		         "not evaluated: no navigation device (OK - the runtime's fly camera holds the rig)");
		return;
	}

	struct xrt_device *nav = h->xsysd->xdevs[nav_index];
	r->rig_nav_present = true;
	r->rig_evaluated = true;
	snprintf(r->rig_nav_str, sizeof(r->rig_nav_str), "%s", nav->str);

	// Presence is cached and refreshed by the arbiter's poll thread, so the
	// role can take a beat to settle after system build.
	for (int attempt = 0; attempt < CLI_RIG_ROLE_ATTEMPTS; attempt++) {
		struct xrt_system_roles roles = XRT_SYSTEM_ROLES_INIT;
		if (xrt_system_devices_get_roles(h->xsysd, &roles) == XRT_SUCCESS && roles.rig >= 0 &&
		    (uint32_t)roles.rig < h->xsysd->xdev_count &&
		    h->xsysd->xdevs[roles.rig]->device_type == XRT_DEVICE_TYPE_NAVIGATION) {
			// #1465 — assert against the HOLDER, not against whichever
			// navigation device happens to sit first in xdevs. With two
			// providers registered and only one of them plugged in, those
			// are different devices, and it is the one that won the
			// presence walk whose pose composition is under test here.
			nav_index = roles.rig;
			nav = h->xsysd->xdevs[nav_index];
			snprintf(r->rig_nav_str, sizeof(r->rig_nav_str), "%s", nav->str);
			r->rig_role_ok = true;
			break;
		}
		os_nanosleep(CLI_RIG_SAMPLE_INTERVAL_NS);
	}
	if (!r->rig_role_ok) {
		// #1465 — ABSENCE NEVER FAILS, here too. The rig walk only
		// gives the role to a PRESENT candidate, so a navigation device
		// whose provider's hardware is unplugged leaving `roles.rig == -1`
		// is the runtime behaving correctly (the fly camera holds the
		// rig), exactly as an absent provider leaving the hands to qwerty
		// is. Ask the arbiter which of the two this is, and only fail for
		// a candidate that IS present.
		int32_t present_index = -1;
		for (uint32_t i = 0; i < h->xsysd->xdev_count; i++) {
			struct xrt_device *xdev = h->xsysd->xdevs[i];
			if (xdev == NULL || xdev->device_type != XRT_DEVICE_TYPE_NAVIGATION) {
				continue;
			}
			if (t_input_arbiter_nav_candidate_present((int32_t)i)) {
				present_index = (int32_t)i;
				break;
			}
		}
		if (present_index < 0) {
			snprintf(r->rig_note, sizeof(r->rig_note),
			         "not evaluated: navigation device '%s' found but its provider's hardware is "
			         "absent (OK — the runtime's fly camera holds the rig)",
			         r->rig_nav_str);
			r->rig_evaluated = false;
			return;
		}
		snprintf(r->rig_nav_str, sizeof(r->rig_nav_str), "%s", h->xsysd->xdevs[present_index]->str);
		snprintf(r->rig_note, sizeof(r->rig_note),
		         "FAIL: '%s' is a navigation device but never took the rig role", r->rig_nav_str);
		return;
	}

	struct xrt_input *recenter = rig_find_input(nav, XRT_INPUT_GENERIC_NAVIGATION_RECENTER);
	int64_t recenter_ts = 0;
	bool first_recenter_seen = false;

	struct xrt_vec3 samples[CLI_RIG_SAMPLES];
	uint32_t count = 0;
	bool finite = true;

	// The provider's own N(t), read next to every head sample. It is what
	// tells a broken composition (the provider moved, the head did not) from
	// a rig at rest (nobody touched the screen / the stick): a user-driven
	// provider is idle during a headless run, and that is not a fault.
	struct xrt_vec3 nav_first = {0};
	bool nav_have_first = false;
	float nav_travel = 0.0f;

	for (int i = 0; i < CLI_RIG_SAMPLES; i++) {
		struct xrt_space_relation rel = XRT_SPACE_RELATION_ZERO;
		if (xrt_device_get_tracked_pose(head, XRT_INPUT_GENERIC_HEAD_POSE, (int64_t)os_monotonic_get_ns(),
		                                &rel) == XRT_SUCCESS) {
			finite = finite && rig_pose_finite(&rel.pose);
			samples[count++] = rel.pose.position;
		}

		// After the head poll, so this reads the pose the composer was just
		// handed. Navigation pose reads are side-effect free (sim-input,
		// touch-input and gamepad all only sample).
		struct xrt_space_relation nav_rel = XRT_SPACE_RELATION_ZERO;
		if (xrt_device_get_tracked_pose(nav, XRT_INPUT_GENERIC_NAVIGATION_POSE, (int64_t)os_monotonic_get_ns(),
		                                &nav_rel) == XRT_SUCCESS &&
		    rig_pose_finite(&nav_rel.pose)) {
			if (!nav_have_first) {
				nav_first = nav_rel.pose.position;
				nav_have_first = true;
			} else {
				const float d = rig_distance(&nav_first, &nav_rel.pose.position);
				if (d > nav_travel) {
					nav_travel = d;
				}
			}
		}

		// The head poll above is what drives the composer's own
		// update_inputs on the navigation device, so this reads the
		// timestamp the composer just consumed.
		if (recenter != NULL && recenter->active && recenter->value.boolean &&
		    recenter->timestamp > recenter_ts) {
			if (first_recenter_seen) {
				r->rig_recenter_seen++;
			}
			first_recenter_seen = true;
			recenter_ts = recenter->timestamp;
		}

		os_nanosleep(CLI_RIG_SAMPLE_INTERVAL_NS);
	}

	// Travel: the head must actually go somewhere.
	float travel = 0.0f;
	for (uint32_t i = 1; i < count; i++) {
		const float d = rig_distance(&samples[0], &samples[i]);
		if (d > travel) {
			travel = d;
		}
	}
	r->rig_travel_m = travel;
	r->rig_nav_travel_m = nav_travel;
	// A still head is a fault only when the provider moved: then the composer
	// did not take its frame as the rig source. Both still = a rig at rest
	// (a user-driven provider with no input during the window), which says
	// nothing about composition either way.
	r->rig_at_rest = finite && count >= 2 && travel <= 1e-4f && nav_have_first && nav_travel <= 1e-4f;
	r->rig_moves_ok = finite && count >= 2 && (travel > 1e-4f || r->rig_at_rest);

	// A recenter lands the rig on `rig_initial` EXACTLY (the one deliberate
	// jump), so two or more recenters put the same value in the sample set
	// twice. Identity, not a tolerance: the composer returns the stored
	// pose verbatim, and a "nearly equal" rule would also be satisfied by a
	// rig that merely happened to pass back through.
	uint32_t repeat_max = 1;
	for (uint32_t i = 0; i < count; i++) {
		uint32_t n = 1;
		for (uint32_t k = i + 1; k < count; k++) {
			if (samples[k].x == samples[i].x && samples[k].y == samples[i].y &&
			    samples[k].z == samples[i].z) {
				n++;
			}
		}
		if (n > repeat_max) {
			repeat_max = n;
		}
	}
	r->rig_repeat_max = repeat_max;
	r->rig_recenter_expected = r->rig_recenter_seen >= 2;
	r->rig_recenter_ok = !r->rig_recenter_expected || repeat_max >= 2;

	if (!r->rig_moves_ok) {
		snprintf(r->rig_note, sizeof(r->rig_note),
		         "FAIL: rig role on '%s' but the head %s (head %.4f m, provider %.4f m over %u samples)",
		         r->rig_nav_str, finite ? "never moved" : "went non-finite", (double)travel, (double)nav_travel,
		         count);
	} else if (r->rig_at_rest) {
		snprintf(r->rig_note, sizeof(r->rig_note),
		         "rig held by '%s': at rest (no navigation input in %u samples; composition not exercised)",
		         r->rig_nav_str, count);
	} else if (!r->rig_recenter_ok) {
		snprintf(r->rig_note, sizeof(r->rig_note),
		         "FAIL: %u recenter(s) fired on '%s' but the head never returned to one pose",
		         r->rig_recenter_seen, r->rig_nav_str);
	} else {
		snprintf(r->rig_note, sizeof(r->rig_note), "rig held by '%s': head travelled %.3f m, %u recenter(s)%s",
		         r->rig_nav_str, (double)travel, r->rig_recenter_seen,
		         r->rig_recenter_expected ? " returned to rig_initial" : " (no recenter to assert)");
	}
}


/*!
 * ADR-034 / #823 — input-provider checks. ABSENCE NEVER FAILS: with no
 * provider registered, the ForceQwerty override set, or the provider's
 * hardware not actually plugged in, the checks are skipped with an
 * informational note (qwerty keeping the hand roles is the normal
 * configuration in all three cases). Only a registered, non-overridden
 * provider whose hardware IS present and which then failed to produce
 * left+right motion-controller role devices with a valid interaction
 * profile flips the verdict — applied at the end of cli_query_fill so
 * display failures keep their more fundamental result codes.
 */
/*!
 * ADR-054 N6 Part 2: the tracking class's view — what is registered and
 * resident, and the primary screen's viewer source as the trunk arbitrates it
 * (the DP's policy slot, whether it tracks, the best resident provider).
 * Headless: the provider is loaded and probed, never started.
 */
static void
probe_tracking_providers(struct cli_query_result *r,
                         const struct xrt_plugin_iface *iface,
                         uint32_t dp_supported,
                         uint32_t dp_default)
{
	struct target_viewer_decision d;
	target_viewer_tracking_evaluate(iface, target_plugin_get_active_instance(), dp_supported, &d);
	// ADR-054 N5: what each registered provider says about its licence.
	{
		struct target_tracking_plugin_desc ldescs[CLI_QUERY_MAX_LICENSES];
		const int ln = target_tracking_plugin_enumerate(ldescs, CLI_QUERY_MAX_LICENSES);
		r->tracking_license_count = 0;
		for (int i = 0; i < ln; i++) {
			struct cli_query_license *l = &r->tracking_licenses[r->tracking_license_count++];
			snprintf(l->id, sizeof(l->id), "%s", ldescs[i].id);
			(void)target_tracking_plugin_license_state(ldescs[i].id, &l->license);
		}
	}
	target_tracking_plugin_get_scan_result(&r->tracking_registered, &r->tracking_enabled,
	                                       &r->tracking_scan_declined, &r->tracking_scan_failed,
	                                       &r->tracking_scan_untrusted);
	// A scan that did not run (the display tracks / is FIXED) still lists the rows.
	if (r->tracking_registered == 0) {
		struct target_tracking_plugin_desc descs[16];
		const int n = target_tracking_plugin_enumerate(descs, 16);
		r->tracking_registered = n;
		r->tracking_enabled = 0;
		for (int i = 0; i < n; i++) {
			r->tracking_enabled += descs[i].enabled ? 1 : 0;
		}
	}
	r->tracking_ranked_count = 0;
	const int resident = target_tracking_plugin_get_count();
	for (int i = 0; i < resident && r->tracking_ranked_count < 16; i++) {
		snprintf(r->tracking_ranked[r->tracking_ranked_count++], sizeof(r->tracking_ranked[0]), "%s",
		         target_tracking_plugin_get_row_id(i));
	}
	target_viewer_source_label(&d, r->tracking_viewer_source, sizeof(r->tracking_viewer_source));
	snprintf(r->tracking_viewer_reason, sizeof(r->tracking_viewer_reason), "%s", d.reason);
	snprintf(r->tracking_viewer_policy, sizeof(r->tracking_viewer_policy), "%s",
	         target_viewer_policy_str(d.dp_policy));
	uint32_t def = 0;
	bool mark = false;
	target_viewer_compose_advertisement(dp_supported, dp_default, &d, &r->tracking_composed_modes, &def, &mark);
	r->tracking_evaluated = true;
}

//! Case-insensitive "contains", for spotting an Ultraleap row by id or binary name.
static bool
contains_nocase(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL) {
		return false;
	}
	const size_t n = strlen(needle);
	for (; *hay != '\0'; hay++) {
		size_t i = 0;
		while (i < n && hay[i] != '\0' &&
		       (hay[i] | 0x20) == (needle[i] | 0x20)) { // ASCII letters only; fine for "ultraleap"
			i++;
		}
		if (i == n) {
			return true;
		}
	}
	return false;
}

/*!
 * Ultraleap's implicit OpenXR layer vs DisplayXR's `ultraleap` provider. The
 * layer is in every OpenXR app (the loader's doing, not ours) and resets the
 * Leap service to Head-mounted mode, so a desk-mounted Leap read by our
 * provider comes back L/R-swapped with sideways motion turned into depth.
 * Selftest runs headless — no loader — so it would never see the layer act;
 * this reads the registration instead. Advisory: never a failure.
 */
static void
check_ultraleap_layer(struct cli_query_result *r, const struct target_input_plugin_desc *descs, int count)
{
	r->input_ultraleap_layer_warn = false;
	r->input_ultraleap_layer_note[0] = '\0';
	bool have_provider = false;
	for (int i = 0; i < count; i++) {
		if (descs[i].enabled &&
		    (contains_nocase(descs[i].id, "ultraleap") || contains_nocase(descs[i].binary_path, "ultraleap"))) {
			have_provider = true;
			break;
		}
	}
	if (!have_provider) {
		return;
	}
	struct u_openxr_implicit_layer layer;
	if (!u_openxr_implicit_layer_find(U_OPENXR_LAYER_ULTRALEAP_HAND_TRACKING, &layer) || !layer.active) {
		return;
	}
	r->input_ultraleap_layer_warn = true;
	u_openxr_layer_ultraleap_advice(&layer, r->input_ultraleap_layer_note, sizeof(r->input_ultraleap_layer_note));
}

static void
probe_input_providers(struct cli_query_result *r, struct cli_query_handles *h)
{
	struct target_input_plugin_desc descs[16];
	r->input_provider_count = target_input_plugin_enumerate(descs, 16);
	// ADR-054 N5: what each registered provider says about its licence.
	r->input_license_count = 0;
	for (int i = 0; i < r->input_provider_count && r->input_license_count < CLI_QUERY_MAX_LICENSES; i++) {
		struct cli_query_license *l = &r->input_licenses[r->input_license_count++];
		snprintf(l->id, sizeof(l->id), "%s", descs[i].id);
		(void)target_input_plugin_license_state(descs[i].id, &l->license);
	}
	r->input_force_qwerty = target_input_plugin_get_force_qwerty();
	// N7: the gate, and the device list it shapes — recorded before any of
	// the early returns below, so they are data whatever the verdict.
	{
		const char *src = "default";
		r->input_emulated_controllers = target_input_plugin_get_emulated_controllers(&src) ? 1 : 0;
		snprintf(r->input_emulated_source, sizeof(r->input_emulated_source), "%s", src);
		r->input_device_count = 0;
		if (h->xsysd != NULL) {
			for (uint32_t i = 0; i < h->xsysd->xdev_count && r->input_device_count < CLI_INPUT_MAX_DEVICES;
			     i++) {
				struct xrt_device *xdev = h->xsysd->xdevs[i];
				if (xdev == NULL) {
					continue;
				}
				const int k = r->input_device_count++;
				snprintf(r->input_device_str[k], sizeof(r->input_device_str[k]), "%s", xdev->str);
				r->input_device_type[k] = (int)xdev->device_type;
			}
		}
	}
	r->input_enabled_count = 0;
	for (int i = 0; i < r->input_provider_count; i++) {
		if (descs[i].enabled) {
			r->input_enabled_count++;
		}
	}
	check_ultraleap_layer(r, descs, r->input_provider_count);
	// N7: what "nobody holds the hands" means depends on the gate — the
	// qwerty floor, or no role at all. Either is OK; the note must not claim
	// a pair that was not published.
	const char *floor = r->input_emulated_controllers != 0
	                        ? "qwerty keeps the hand roles"
	                        : "the hand roles stay unassigned, EmulatedControllers=0";

	if (r->input_provider_count == 0) {
		snprintf(r->input_note, sizeof(r->input_note), "not evaluated: no input provider registered (OK — %s)",
		         floor);
		return;
	}
	if (r->input_force_qwerty) {
		snprintf(r->input_note, sizeof(r->input_note), "not evaluated: ForceQwerty override set (OK — %s)",
		         floor);
		return;
	}
	// ADR-054 N4: Enabled=0 is the user saying "not this one"; the loader
	// never touches a disabled row, so with every row disabled there is
	// nothing to evaluate and qwerty correctly keeps the hand roles.
	if (r->input_enabled_count == 0) {
		snprintf(r->input_note, sizeof(r->input_note),
		         "not evaluated: all %d registered provider(s) disabled (Enabled=0) (OK — %s)",
		         r->input_provider_count, floor);
		return;
	}

	const struct xrt_input_plugin_iface *iface = target_input_plugin_get_active();
	r->input_provider_active = iface != NULL;
	if (iface != NULL) {
		snprintf(r->input_provider_id, sizeof(r->input_provider_id), "%s", iface->id ? iface->id : "");
	}
	// N3b: the resident rows in priority order, by REGISTRATION id —
	// `PreferredPlugin` names a row, and two rows of one DLL share iface->id.
	r->input_ranked_count = 0;
	const int resident = target_input_plugin_get_count();
	for (int i = 0; i < resident && r->input_ranked_count < 16; i++) {
		snprintf(r->input_ranked[r->input_ranked_count], sizeof(r->input_ranked[0]), "%s",
		         target_input_plugin_get_row_id(i));
		r->input_ranked_count++;
	}
	// The scan tally is reported whether or not somebody claimed the system:
	// a provider that could not be dispatched (load failure, ABI-major
	// mismatch) is a misconfiguration worth seeing even when a lower-ranked
	// one fell through and took the roles (ADR-054 N4 conformance).
	target_input_plugin_get_scan_result(&r->input_scan_declined, &r->input_scan_failed);
	r->input_scan_untrusted = target_input_plugin_get_scan_untrusted();

	// Nobody claimed the system. That is only a fault if a provider
	// failed to LOAD (bad entry point, ABI-major mismatch); providers
	// declining cleanly — no hardware of their type, or sim-input's
	// DXR_SIM_INPUT opt-in left unset — is the ordinary state of most
	// boxes and leaves qwerty correctly holding the hand roles.
	if (!r->input_provider_active) {
		if (r->input_scan_untrusted > 0) {
			// ADR-054 N4b: a refused provider is the trust policy speaking, not a
			// broken DLL — say so, and where the row to write is shown.
			r->input_evaluated = true;
			snprintf(r->input_note, sizeof(r->input_note),
			         "FAIL: %d registered provider(s) refused by the provenance gate (unsigned, not "
			         "allowlisted; `input list --json` names the Trust\\Allowlist row), %d failed to load "
			         "(%d declined cleanly)",
			         r->input_scan_untrusted, r->input_scan_failed, r->input_scan_declined);
		} else if (r->input_scan_failed > 0) {
			r->input_evaluated = true;
			snprintf(r->input_note, sizeof(r->input_note),
			         "FAIL: %d registered provider(s) failed to load (%d declined cleanly)",
			         r->input_scan_failed, r->input_scan_declined);
		} else {
			snprintf(r->input_note, sizeof(r->input_note),
			         "not evaluated: all %d registered provider(s) declined (OK — %s)",
			         r->input_scan_declined, floor);
		}
		return;
	}

	// Presence-gated arbitration: a loaded provider whose hardware is
	// unplugged is SUPPOSED to leave the hand roles to qwerty, so there
	// is nothing to assert about role devices in that state.
	r->input_provider_present = t_input_arbiter_provider_holds_roles();
	if (!r->input_provider_present) {
		snprintf(r->input_note, sizeof(r->input_note),
		         "not evaluated: provider '%s' loaded but its hardware is absent (OK — %s)",
		         r->input_provider_id, floor);
		return;
	}

	r->input_evaluated = true;

	bool claimed_left = false;
	bool claimed_right = false;
	t_builder_input_provider_get_claims(&claimed_left, &claimed_right);

	struct xrt_system_roles roles = XRT_SYSTEM_ROLES_INIT;
	xrt_system_devices_get_roles(h->xsysd, &roles);

	// A provider is asserted only on the hands it SUPPLIED. One controller
	// is a complete provider: Android touch-input supplies a single
	// ANY_HAND_CONTROLLER (it fills left, per the builder), a navigation- or
	// gamepad-only provider supplies none, and the side it leaves is the
	// floor's (qwerty) by design, not a role the provider failed to fill.
	if (!claimed_left) {
		r->input_left_ok = true;
		snprintf(r->input_left_str, sizeof(r->input_left_str), "%s", "n/a (not supplied by the provider)");
	}
	if (!claimed_right) {
		r->input_right_ok = true;
		snprintf(r->input_right_str, sizeof(r->input_right_str), "%s", "n/a (not supplied by the provider)");
	}

	if (claimed_left && roles.left >= 0 && (uint32_t)roles.left < h->xsysd->xdev_count) {
		struct xrt_device *xdev = h->xsysd->xdevs[roles.left];
		bool type_ok = xdev->device_type == XRT_DEVICE_TYPE_LEFT_HAND_CONTROLLER ||
		               xdev->device_type == XRT_DEVICE_TYPE_ANY_HAND_CONTROLLER;
		r->input_left_ok = type_ok && xdev->name != 0;
		snprintf(r->input_left_str, sizeof(r->input_left_str), "%s", xdev->str);
	}
	if (claimed_right && roles.right >= 0 && (uint32_t)roles.right < h->xsysd->xdev_count) {
		struct xrt_device *xdev = h->xsysd->xdevs[roles.right];
		bool type_ok = xdev->device_type == XRT_DEVICE_TYPE_RIGHT_HAND_CONTROLLER ||
		               xdev->device_type == XRT_DEVICE_TYPE_ANY_HAND_CONTROLLER;
		r->input_right_ok = type_ok && xdev->name != 0;
		snprintf(r->input_right_str, sizeof(r->input_right_str), "%s", xdev->str);
	}

	// #825 Tier 2 — hand-tracking role arbitration. Expected iff the
	// provider's role device advertises supported.hand_tracking; ok iff
	// the builder actually filled the matching static hand-tracking role
	// (either data source). Providers without hand tracking expect
	// nothing and pass.
	if (roles.left >= 0 && (uint32_t)roles.left < h->xsysd->xdev_count) {
		r->input_ht_expected_left = claimed_left && h->xsysd->xdevs[roles.left]->supported.hand_tracking;
	}
	if (roles.right >= 0 && (uint32_t)roles.right < h->xsysd->xdev_count) {
		r->input_ht_expected_right = claimed_right && h->xsysd->xdevs[roles.right]->supported.hand_tracking;
	}
	bool ht_claimed_left = false;
	bool ht_claimed_right = false;
	t_builder_input_provider_get_ht_claims(&ht_claimed_left, &ht_claimed_right);
	r->input_ht_left_ok = ht_claimed_left && (h->xsysd->static_roles.hand_tracking.unobstructed.left != NULL ||
	                                          h->xsysd->static_roles.hand_tracking.conforming.left != NULL);
	r->input_ht_right_ok = ht_claimed_right && (h->xsysd->static_roles.hand_tracking.unobstructed.right != NULL ||
	                                            h->xsysd->static_roles.hand_tracking.conforming.right != NULL);

	const bool ht_ok = (!r->input_ht_expected_left || r->input_ht_left_ok) &&
	                   (!r->input_ht_expected_right || r->input_ht_right_ok);

	if (!r->input_left_ok || !r->input_right_ok) {
		snprintf(r->input_note, sizeof(r->input_note),
		         "FAIL: provider '%s' active but roles incomplete (left=%s right=%s)", r->input_provider_id,
		         r->input_left_ok ? "ok" : "missing", r->input_right_ok ? "ok" : "missing");
	} else if (!ht_ok) {
		snprintf(
		    r->input_note, sizeof(r->input_note),
		    "FAIL: provider '%s' devices advertise hand tracking but roles unfilled (ht-left=%s ht-right=%s)",
		    r->input_provider_id,
		    !r->input_ht_expected_left ? "n/a"
		    : r->input_ht_left_ok      ? "ok"
		                               : "missing",
		    !r->input_ht_expected_right ? "n/a"
		    : r->input_ht_right_ok      ? "ok"
		                                : "missing");
	} else {
		char scan[112] = {0};
		if (r->input_scan_failed > 0 || r->input_scan_untrusted > 0) {
			// Not a failure of THIS provider, but a better-ranked one that
			// could not be dispatched is a misconfiguration worth a word.
			snprintf(scan, sizeof(scan), "; %d other provider(s) failed to load, %d refused by the provenance gate",
			         r->input_scan_failed, r->input_scan_untrusted);
		}
		snprintf(r->input_note, sizeof(r->input_note), "provider '%s': left='%s' right='%s'%s%s",
		         r->input_provider_id, r->input_left_str, r->input_right_str,
		         (r->input_ht_left_ok || r->input_ht_right_ok) ? " (+hand-tracking roles)" : "", scan);
	}
}

#ifdef XRT_OS_WINDOWS
//! UTF-16 -> UTF-8 into a caller buffer. Empty string on any failure.
static void
w_to_utf8(const WCHAR *w, char *out, int out_size)
{
	out[0] = '\0';
	if (w == NULL) {
		return;
	}
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, out_size, NULL, NULL);
	if (n <= 0) {
		out[0] = '\0';
	}
}

/*!
 * #1234 / #902 — is `VK_LAYER_DXR_queue_lock` still reachable by the Vulkan
 * loader on this box?
 *
 * Deliberately answered from the REGISTRATION, not by loading `vulkan-1.dll`
 * and enumerating. Two reasons: this tool's whole value is that it needs no
 * GPU and no Vulkan, and post-#1229 a tool that loads `vulkan-1` is one more
 * process a stray loader beside the runtime can poison. The cost is that this
 * reimplements a slice of loader lookup rather than asking the loader — so it
 * checks the three things that actually rot (the value, the manifest, the
 * library path) and reports what it found rather than claiming a verdict the
 * loader would necessarily agree with.
 *
 * INFORMATIONAL ONLY — see the field comment in cli_query.h. Every exit path
 * writes `vk_layer_note`.
 */
static void
probe_vk_queue_lock_layer(struct cli_query_result *r)
{
	r->vk_layer_probed = true;

	HKEY key = NULL;
	// KEY_WOW64_64KEY: the loader reads the 64-bit view, and so must we —
	// a 32-bit build of this tool would otherwise look in the WOW6432Node
	// redirect and report a perfectly registered layer as missing.
	LSTATUS ls = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Khronos\\Vulkan\\ExplicitLayers", 0,
	                           KEY_READ | KEY_WOW64_64KEY, &key);
	if (ls != ERROR_SUCCESS) {
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note),
		         "NOT registered: no HKLM\\Software\\Khronos\\Vulkan\\ExplicitLayers key "
		         "(#868 late-weave repaint unavailable on a single-graphics-queue GPU)");
		return;
	}

	// The value NAME is the manifest path; the DWORD data is the enable flag
	// (0 = enabled). Ours is whatever path the installer wrote, so match on
	// the filename rather than assuming an install directory.
	static const WCHAR *k_manifest_leaf = L"VkLayer_DXR_queue_lock.json";
	WCHAR name[1024];
	DWORD enable_data = 0;
	bool found = false;
	for (DWORD i = 0;; i++) {
		DWORD name_len = (DWORD)(sizeof(name) / sizeof(name[0]));
		DWORD type = 0;
		DWORD data = 0;
		DWORD data_len = sizeof(data);
		ls = RegEnumValueW(key, i, name, &name_len, NULL, &type, (LPBYTE)&data, &data_len);
		if (ls == ERROR_NO_MORE_ITEMS) {
			break;
		}
		if (ls != ERROR_SUCCESS) {
			continue; // a value we cannot read is not a reason to stop looking
		}
		size_t len = wcslen(name);
		size_t leaf = wcslen(k_manifest_leaf);
		if (len >= leaf && _wcsicmp(name + (len - leaf), k_manifest_leaf) == 0) {
			found = true;
			enable_data = (type == REG_DWORD) ? data : 0;
			w_to_utf8(name, r->vk_layer_manifest, (int)sizeof(r->vk_layer_manifest));
			break;
		}
	}
	RegCloseKey(key);

	if (!found) {
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note),
		         "NOT registered: no ExplicitLayers value names %s "
		         "(#868 late-weave repaint unavailable on a single-graphics-queue GPU)",
		         "VkLayer_DXR_queue_lock.json");
		return;
	}
	r->vk_layer_registered = true;
	r->vk_layer_enabled = (enable_data == 0);

	FILE *f = fopen(r->vk_layer_manifest, "rb");
	if (f == NULL) {
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note), "registered but the manifest is MISSING: %s",
		         r->vk_layer_manifest);
		return;
	}
	char json[4096];
	size_t got = fread(json, 1, sizeof(json) - 1, f);
	fclose(f);
	json[got] = '\0';

	cJSON *root = cJSON_Parse(json);
	cJSON *layer = (root != NULL) ? cJSON_GetObjectItemCaseSensitive(root, "layer") : NULL;
	cJSON *lib = (layer != NULL) ? cJSON_GetObjectItemCaseSensitive(layer, "library_path") : NULL;
	if (!cJSON_IsString(lib) || lib->valuestring == NULL || lib->valuestring[0] == '\0') {
		cJSON_Delete(root);
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note),
		         "registered but the manifest has no usable layer.library_path: %s", r->vk_layer_manifest);
		return;
	}
	r->vk_layer_manifest_ok = true;
	snprintf(r->vk_layer_library, sizeof(r->vk_layer_library), "%s", lib->valuestring);
	cJSON_Delete(root);

	// What the loader accepts is narrower than "a path", and NOT simply
	// "absolute only" - see the measured note in
	// src/xrt/targets/vk_layer/CMakeLists.txt. library_path is resolved
	// against the manifest's own directory ONLY when it contains the platform
	// directory symbol, which on Windows is a BACKSLASH. So:
	//   "C:\\dir\\x.dll"  absolute            -> ok
	//   ".\\x.dll"          relative + backslash -> ok (joined to the manifest dir)
	//   "./x.dll" / "x.dll"  no backslash        -> handed to LoadLibraryEx verbatim,
	//                                              which rejects it with error 87 and
	//                                              surfaces as VK_ERROR_OUT_OF_HOST_MEMORY
	//                                              naming neither layer nor path.
	// Flagging the second form would be a FALSE ALARM against the shape the
	// package deliberately ships, and would invite someone to "fix" a working
	// manifest into a broken one.
	const char *p = r->vk_layer_library;
	bool absolute = (p[0] != '\0' && p[1] == ':') || (p[0] == '\\' && p[1] == '\\');
	char resolved[1024];
	if (absolute) {
		snprintf(resolved, sizeof(resolved), "%s", p);
	} else if (strchr(p, '\\') != NULL) {
		char dir[512];
		snprintf(dir, sizeof(dir), "%s", r->vk_layer_manifest);
		char *slash = strrchr(dir, '\\');
		if (slash != NULL) {
			*slash = '\0';
		} else {
			dir[0] = '\0';
		}
		// Drop a leading ".\\" so the reported path reads as a path and not
		// as "...\\.\\name.dll"; both resolve, only one is legible in a bug report.
		const char *rel = p;
		if (rel[0] == '.' && rel[1] == '\\') {
			rel += 2;
		}
		snprintf(resolved, sizeof(resolved), "%s\\%s", dir, rel);
	} else {
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note),
		         "registered but library_path '%s' has no directory separator — the loader "
		         "hands it to LoadLibraryEx verbatim, which fails with error 87 (the app sees "
		         "VK_ERROR_OUT_OF_HOST_MEMORY naming neither layer nor path)",
		         r->vk_layer_library);
		return;
	}
	if (GetFileAttributesA(resolved) == INVALID_FILE_ATTRIBUTES) {
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note), "registered but the layer DLL is MISSING: %s",
		         resolved);
		return;
	}
	r->vk_layer_library_ok = true;

	if (!r->vk_layer_enabled) {
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note),
		         "registered and present but DISABLED (ExplicitLayers value is non-zero): %s",
		         r->vk_layer_manifest);
		return;
	}

	// Reachable. Deliberately not phrased as "repaint is on": the tier also
	// depends on whether the driver hands out a dedicated queue, which is a
	// device-time fact this headless tool cannot see.
	snprintf(r->vk_layer_note, sizeof(r->vk_layer_note), "VK_LAYER_DXR_queue_lock reachable (%s)", resolved);
}
#endif

#ifdef XRT_OS_LINUX_DESKTOP
/*!
 * #2036 — the desktop-Linux twin of the Windows probe above: is a
 * `VkLayer_DXR_queue_lock.json` manifest on the Vulkan loader's explicit-layer
 * search path, and does its `library_path` resolve to a file that exists?
 *
 * Same contract as the Windows one: answered from the FILES, never by loading
 * libvulkan (this tool needs no GPU), INFORMATIONAL ONLY, and every exit path
 * writes `vk_layer_note`. It reimplements the loader's directory list
 * (docs: LoaderLayerInterface.md, "Linux Layer Discovery"):
 *
 *   VK_LAYER_PATH set   -> ONLY those directories (it REPLACES the defaults)
 *   otherwise           -> VK_ADD_LAYER_PATH, then <dir>/vulkan/explicit_layer.d
 *                          for $XDG_CONFIG_HOME (~/.config), $XDG_CONFIG_DIRS
 *                          (/etc/xdg), /etc, $XDG_DATA_HOME (~/.local/share),
 *                          $XDG_DATA_DIRS (/usr/local/share:/usr/share)
 *
 * The .deb ships the manifest in /usr/share/vulkan/explicit_layer.d with an
 * ABSOLUTE library_path; the tarball's install.sh writes one into
 * $XDG_DATA_HOME (or /usr/local/share for --system). A library_path with a
 * '/' that is not absolute is joined to the manifest's directory, as the
 * loader does; a bare name goes to dlopen()'s own search and is reported as
 * unverified rather than guessed at.
 */
static bool
vk_layer_try_dir(char *out, size_t out_size, const char *dir, size_t dir_len, const char *suffix)
{
	if (dir_len == 0) {
		return false;
	}
	char path[512];
	int n = snprintf(path, sizeof(path), "%.*s%s/VkLayer_DXR_queue_lock.json", (int)dir_len, dir, suffix);
	if (n <= 0 || (size_t)n >= sizeof(path)) {
		return false;
	}
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		return false;
	}
	fclose(f);
	snprintf(out, out_size, "%s", path);
	return true;
}

//! Walk a ':'-separated list (or @p fallback when @p list is unset/empty).
static bool
vk_layer_try_list(char *out, size_t out_size, const char *list, const char *fallback, const char *suffix)
{
	const char *p = (list != NULL && list[0] != '\0') ? list : fallback;
	while (p != NULL && *p != '\0') {
		const char *colon = strchr(p, ':');
		size_t len = colon != NULL ? (size_t)(colon - p) : strlen(p);
		if (vk_layer_try_dir(out, out_size, p, len, suffix)) {
			return true;
		}
		p = colon != NULL ? colon + 1 : NULL;
	}
	return false;
}

#define VKL_OUT r->vk_layer_manifest, sizeof(r->vk_layer_manifest)

static void
probe_vk_queue_lock_layer(struct cli_query_result *r)
{
	r->vk_layer_probed = true;

	static const char *k_sub = "/vulkan/explicit_layer.d";
	const char *home = getenv("HOME");
	char home_config[512] = "";
	char home_data[512] = "";
	if (home != NULL && home[0] != '\0') {
		snprintf(home_config, sizeof(home_config), "%s/.config", home);
		snprintf(home_data, sizeof(home_data), "%s/.local/share", home);
	}

	const char *layer_path = getenv("VK_LAYER_PATH");
	bool found = false;
	if (layer_path != NULL && layer_path[0] != '\0') {
		found = vk_layer_try_list(VKL_OUT, layer_path, NULL, "");
	} else {
		found = vk_layer_try_list(VKL_OUT, getenv("VK_ADD_LAYER_PATH"), NULL, "") ||
		        vk_layer_try_list(VKL_OUT, getenv("XDG_CONFIG_HOME"), home_config, k_sub) ||
		        vk_layer_try_list(VKL_OUT, getenv("XDG_CONFIG_DIRS"), "/etc/xdg", k_sub) ||
		        vk_layer_try_list(VKL_OUT, NULL, "/etc", k_sub) ||
		        vk_layer_try_list(VKL_OUT, getenv("XDG_DATA_HOME"), home_data, k_sub) ||
		        vk_layer_try_list(VKL_OUT, getenv("XDG_DATA_DIRS"), "/usr/local/share:/usr/share", k_sub);
	}
	if (!found) {
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note),
		         "NOT found: no VkLayer_DXR_queue_lock.json on the Vulkan loader's explicit-layer path%s "
		         "(#868 repaint unavailable on a single-graphics-queue GPU)",
		         (layer_path != NULL && layer_path[0] != '\0') ? " (VK_LAYER_PATH replaces the defaults)" : "");
		return;
	}
	r->vk_layer_registered = true;
	r->vk_layer_enabled = true; // no per-manifest disable flag on Linux

	FILE *f = fopen(r->vk_layer_manifest, "rb");
	if (f == NULL) {
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note), "manifest vanished while reading: %s",
		         r->vk_layer_manifest);
		return;
	}
	char json[4096];
	size_t got = fread(json, 1, sizeof(json) - 1, f);
	fclose(f);
	json[got] = '\0';

	cJSON *root = cJSON_Parse(json);
	cJSON *layer = (root != NULL) ? cJSON_GetObjectItemCaseSensitive(root, "layer") : NULL;
	cJSON *name = (layer != NULL) ? cJSON_GetObjectItemCaseSensitive(layer, "name") : NULL;
	cJSON *lib = (layer != NULL) ? cJSON_GetObjectItemCaseSensitive(layer, "library_path") : NULL;
	if (!cJSON_IsString(name) || strcmp(name->valuestring, "VK_LAYER_DXR_queue_lock") != 0 ||
	    !cJSON_IsString(lib) || lib->valuestring == NULL || lib->valuestring[0] == '\0') {
		cJSON_Delete(root);
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note),
		         "manifest does not parse as VK_LAYER_DXR_queue_lock with a library_path: %s",
		         r->vk_layer_manifest);
		return;
	}
	r->vk_layer_manifest_ok = true;
	snprintf(r->vk_layer_library, sizeof(r->vk_layer_library), "%s", lib->valuestring);
	cJSON_Delete(root);

	const char *p = r->vk_layer_library;
	char resolved[1024];
	if (p[0] == '/') {
		snprintf(resolved, sizeof(resolved), "%s", p);
	} else if (strchr(p, '/') != NULL) {
		char dir[512];
		snprintf(dir, sizeof(dir), "%s", r->vk_layer_manifest);
		char *slash = strrchr(dir, '/');
		if (slash != NULL) {
			*slash = '\0';
		}
		const char *rel = (p[0] == '.' && p[1] == '/') ? p + 2 : p;
		snprintf(resolved, sizeof(resolved), "%s/%s", dir, rel);
	} else {
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note),
		         "found, but library_path '%s' is a bare name left to dlopen()'s search — not verified (%s)", p,
		         r->vk_layer_manifest);
		return;
	}
	FILE *so = fopen(resolved, "rb");
	if (so == NULL) {
		snprintf(r->vk_layer_note, sizeof(r->vk_layer_note),
		         "manifest found but the layer library is MISSING: %s", resolved);
		return;
	}
	fclose(so);
	r->vk_layer_library_ok = true;

	// Not phrased as "repaint is on" — see the Windows probe.
	snprintf(r->vk_layer_note, sizeof(r->vk_layer_note), "VK_LAYER_DXR_queue_lock reachable (%s)", resolved);
}
#undef VKL_OUT

/*!
 * #886 — the IMPLICIT twin of the manifest above: the same layer for
 * vulkan_enable1 apps (they create their own VkInstance, so the runtime cannot
 * inject it), loaded only when the app's environment has DXR_VK_QUEUE_LOCK=1.
 * Same contract as the explicit probe — files only, informational — plus the
 * one property that makes an implicit layer safe to ship: its
 * enable_environment gate. An UNGATED implicit layer would load into every
 * Vulkan process on the box, so that is reported loudly.
 *
 * Loader search order for implicit layers mirrors the explicit one with
 * implicit_layer.d, VK_IMPLICIT_LAYER_PATH (replaces) and
 * VK_ADD_IMPLICIT_LAYER_PATH (prepends).
 */
static void
probe_vk_queue_lock_implicit_layer(struct cli_query_result *r)
{
	r->vk_ilayer_probed = true;

	static const char *k_sub = "/vulkan/implicit_layer.d";
	const char *home = getenv("HOME");
	char home_config[512] = "";
	char home_data[512] = "";
	if (home != NULL && home[0] != '\0') {
		snprintf(home_config, sizeof(home_config), "%s/.config", home);
		snprintf(home_data, sizeof(home_data), "%s/.local/share", home);
	}

	char *m = r->vk_ilayer_manifest;
	const size_t ms = sizeof(r->vk_ilayer_manifest);
	const char *ipath = getenv("VK_IMPLICIT_LAYER_PATH");
	bool found = false;
	if (ipath != NULL && ipath[0] != '\0') {
		found = vk_layer_try_list(m, ms, ipath, NULL, "");
	} else {
		found = vk_layer_try_list(m, ms, getenv("VK_ADD_IMPLICIT_LAYER_PATH"), NULL, "") ||
		        vk_layer_try_list(m, ms, getenv("XDG_CONFIG_HOME"), home_config, k_sub) ||
		        vk_layer_try_list(m, ms, getenv("XDG_CONFIG_DIRS"), "/etc/xdg", k_sub) ||
		        vk_layer_try_list(m, ms, NULL, "/etc", k_sub) ||
		        vk_layer_try_list(m, ms, getenv("XDG_DATA_HOME"), home_data, k_sub) ||
		        vk_layer_try_list(m, ms, getenv("XDG_DATA_DIRS"), "/usr/local/share:/usr/share", k_sub);
	}
	if (!found) {
		snprintf(r->vk_ilayer_note, sizeof(r->vk_ilayer_note),
		         "NOT found: no implicit VkLayer_DXR_queue_lock.json (vulkan_enable1 apps can only get the "
		         "layer by naming it themselves)");
		return;
	}

	FILE *f = fopen(m, "rb");
	if (f == NULL) {
		snprintf(r->vk_ilayer_note, sizeof(r->vk_ilayer_note), "manifest vanished while reading: %s", m);
		return;
	}
	char json[4096];
	size_t got = fread(json, 1, sizeof(json) - 1, f);
	fclose(f);
	json[got] = '\0';

	cJSON *root = cJSON_Parse(json);
	cJSON *layer = (root != NULL) ? cJSON_GetObjectItemCaseSensitive(root, "layer") : NULL;
	cJSON *name = (layer != NULL) ? cJSON_GetObjectItemCaseSensitive(layer, "name") : NULL;
	cJSON *lib = (layer != NULL) ? cJSON_GetObjectItemCaseSensitive(layer, "library_path") : NULL;
	cJSON *en = (layer != NULL) ? cJSON_GetObjectItemCaseSensitive(layer, "enable_environment") : NULL;
	cJSON *en_v = (en != NULL) ? cJSON_GetObjectItemCaseSensitive(en, "DXR_VK_QUEUE_LOCK") : NULL;
	if (!cJSON_IsString(name) || strcmp(name->valuestring, "VK_LAYER_DXR_queue_lock") != 0 ||
	    !cJSON_IsString(lib) || lib->valuestring == NULL || lib->valuestring[0] == '\0') {
		cJSON_Delete(root);
		snprintf(r->vk_ilayer_note, sizeof(r->vk_ilayer_note),
		         "implicit manifest does not parse as VK_LAYER_DXR_queue_lock with a library_path: %s", m);
		return;
	}
	r->vk_ilayer_gated = cJSON_IsString(en_v) && strcmp(en_v->valuestring, "1") == 0;
	snprintf(r->vk_ilayer_library, sizeof(r->vk_ilayer_library), "%s", lib->valuestring);
	cJSON_Delete(root);

	if (!r->vk_ilayer_gated) {
		snprintf(r->vk_ilayer_note, sizeof(r->vk_ilayer_note),
		         "implicit manifest is NOT gated by enable_environment DXR_VK_QUEUE_LOCK=1 — the layer loads "
		         "into EVERY Vulkan process: %s",
		         m);
		return;
	}
	// The packaged manifests use an absolute library_path; anything else is
	// reported as unverified rather than re-deriving the loader's rules twice.
	if (r->vk_ilayer_library[0] != '/') {
		snprintf(r->vk_ilayer_note, sizeof(r->vk_ilayer_note),
		         "implicit manifest found, library_path '%s' not absolute — not verified (%s)",
		         r->vk_ilayer_library, m);
		return;
	}
	FILE *so = fopen(r->vk_ilayer_library, "rb");
	if (so == NULL) {
		snprintf(r->vk_ilayer_note, sizeof(r->vk_ilayer_note),
		         "implicit manifest found but the layer library is MISSING: %s", r->vk_ilayer_library);
		return;
	}
	fclose(so);
	r->vk_ilayer_library_ok = true;
	snprintf(r->vk_ilayer_note, sizeof(r->vk_ilayer_note),
	         "VK_LAYER_DXR_queue_lock implicit twin reachable (%s), opt-in DXR_VK_QUEUE_LOCK=1",
	         r->vk_ilayer_library);
}
#endif

/*!
 * ADR-045: snapshot every registered plug-in's load outcome + platform state.
 * Registered entries come from the discovery root (so a plug-in the loader
 * never had to try still shows, as NOT_ATTEMPTED); the loader's records add
 * what each attempt found. On Android, where enumeration is a stub, the
 * loader's records alone are the list.
 */
static void
fill_plugin_states(struct cli_query_result *r)
{
	struct target_plugin_desc descs[16];
	struct target_plugin_status st[16];
	int nd = target_plugin_enumerate(descs, 16);
	int ns = target_plugin_get_status(st, 16);
	int n = 0;

	for (int i = 0; i < nd && n < 16; i++) {
		struct target_plugin_status *o = &r->plugin_states[n++];
		bool found = false;
		for (int j = 0; j < ns; j++) {
			if (strcmp(st[j].id, descs[i].id) == 0) {
				*o = st[j];
				found = true;
				break;
			}
		}
		if (!found) {
			memset(o, 0, sizeof(*o));
			snprintf(o->id, sizeof(o->id), "%s", descs[i].id);
			o->result = TARGET_PLUGIN_RESULT_NOT_ATTEMPTED;
			o->fallback = strcmp(descs[i].id, "sim-display") == 0;
		}
		// The registration is the authority for name / version / order.
		snprintf(o->display_name, sizeof(o->display_name), "%s", descs[i].display_name);
		snprintf(o->version, sizeof(o->version), "%s", descs[i].version);
		o->probe_order = descs[i].probe_order;
	}
	for (int j = 0; j < ns && n < 16; j++) {
		bool listed = false;
		for (int i = 0; i < nd; i++) {
			if (strcmp(st[j].id, descs[i].id) == 0) {
				listed = true;
				break;
			}
		}
		if (!listed) {
			r->plugin_states[n++] = st[j];
		}
	}
	// Insertion sort by ProbeOrder (n <= 16).
	for (int i = 1; i < n; i++) {
		struct target_plugin_status tmp = r->plugin_states[i];
		int k = i - 1;
		while (k >= 0 && r->plugin_states[k].probe_order > tmp.probe_order) {
			r->plugin_states[k + 1] = r->plugin_states[k];
			k--;
		}
		r->plugin_states[k + 1] = tmp;
	}
	r->plugin_state_count = n;
}

//! Find the ADR-045 record for @p id in @p r, or NULL.
static const struct target_plugin_status *
find_plugin_state(const struct cli_query_result *r, const char *id)
{
	for (int i = 0; i < r->plugin_state_count; i++) {
		if (strcmp(r->plugin_states[i].id, id) == 0) {
			return &r->plugin_states[i];
		}
	}
	return NULL;
}

/*!
 * One human line per registered plug-in, e.g.
 *   vendor plug-in 'Example 3D Display' 2.8.3 — PLATFORM_ABSENT: install the ... (DECLINED; id=..., ProbeOrder=50)
 * Name and version are the registration's own; nothing vendor-specific here.
 */
static void
format_plugin_state_line(const struct target_plugin_status *p, char *out, size_t cap)
{
	const char *name = p->display_name[0] != '\0' ? p->display_name : p->id;
	char state[192];
	if (p->platform_state == XRT_PLUGIN_PLATFORM_STATE_UNKNOWN) {
		snprintf(state, sizeof(state), "UNKNOWN (platform state not reported)");
	} else {
		snprintf(state, sizeof(state), "%s%s%s", target_plugin_platform_state_str(p->platform_state),
		         p->hint[0] != '\0' ? ": " : "", p->hint);
	}
	char detail[224];
	int used = snprintf(detail, sizeof(detail), "%s", target_plugin_load_result_str(p->result));
	if (used > 0 && (size_t)used < sizeof(detail) && p->reason[0] != '\0') {
		used += snprintf(detail + used, sizeof(detail) - (size_t)used, ", %s", p->reason);
	} else if (used > 0 && (size_t)used < sizeof(detail) && p->os_error != 0) {
		used += snprintf(detail + used, sizeof(detail) - (size_t)used, ", err=%u", (unsigned)p->os_error);
	}
	snprintf(out, cap, "%s plug-in '%s'%s%s — %s (%s; id=%s, ProbeOrder=%u, provenance=%s%s%s)",
	         p->fallback ? "fallback" : "vendor", name, p->version[0] != '\0' ? " " : "", p->version, state, detail,
	         p->id, (unsigned)p->probe_order, target_component_provenance_str(p->provenance),
	         p->signer[0] != '\0' ? " by " : "", p->signer);
}

static void
print_plugin_states_text(const struct cli_query_result *r)
{
	// P()/PT() are defined further down; spelled out here.
	printf(" :: Registered display plug-ins (ADR-045 platform state)\n");
	if (r->plugin_state_count == 0) {
		printf("\tnone registered\n");
		return;
	}
	for (int i = 0; i < r->plugin_state_count; i++) {
		char line[640];
		format_plugin_state_line(&r->plugin_states[i], line, sizeof(line));
		printf("\t%s\n", line);
		// ADR-045 Amendment 2026-11-22: the plug-in's update notice, verbatim.
		if (u_status_remedy_format(&r->plugin_states[i].remedy, line, sizeof(line))) {
			printf("\t    %s\n", line);
		}
	}
}

/*!
 * ADR-045 Amendment 2026-11-22: selftest's platform-remedy warnings. ADVISORY —
 * never a check row, never the exit code, for RECOMMENDED and REQUIRED alike
 * (a plug-in that truly cannot run reports a non-READY state and declines,
 * which the existing rows already judge). Calls @p emit once per plug-in with
 * a remedy: code PLATFORM_UPDATE_REQUIRED or PLATFORM_UPDATE_RECOMMENDED.
 */
static void
for_each_plugin_remedy(const struct cli_query_result *r,
                       void (*emit)(void *ctx, const char *code, const char *text),
                       void *ctx)
{
	for (int i = 0; i < r->plugin_state_count; i++) {
		const struct target_plugin_status *p = &r->plugin_states[i];
		char line[512];
		if (!u_status_remedy_format(&p->remedy, line, sizeof(line))) {
			continue;
		}
		char text[640];
		snprintf(text, sizeof(text), "plug-in '%s': %s", p->display_name[0] != '\0' ? p->display_name : p->id,
		         line);
		emit(ctx, p->remedy.update_required ? "PLATFORM_UPDATE_REQUIRED" : "PLATFORM_UPDATE_RECOMMENDED", text);
	}
}

static void
emit_remedy_text(void *ctx, const char *code, const char *text)
{
	(void)ctx;
	printf("WARN: %s — %s\n", code, text);
}

static void
emit_remedy_json(void *ctx, const char *code, const char *text)
{
	cJSON *w = cJSON_CreateObject();
	cJSON_AddStringToObject(w, "code", code);
	cJSON_AddStringToObject(w, "level", "warn");
	cJSON_AddStringToObject(w, "text", text);
	cJSON_AddItemToArray((cJSON *)ctx, w);
}

static void
add_plugin_states_json(cJSON *root, const struct cli_query_result *r)
{
	cJSON *arr = cJSON_AddArrayToObject(root, "plugins");
	for (int i = 0; i < r->plugin_state_count; i++) {
		const struct target_plugin_status *p = &r->plugin_states[i];
		cJSON *o = cJSON_CreateObject();
		cJSON_AddStringToObject(o, "id", p->id);
		cJSON_AddStringToObject(o, "display_name", p->display_name);
		cJSON_AddStringToObject(o, "version", p->version);
		cJSON_AddNumberToObject(o, "probe_order", (double)p->probe_order);
		cJSON_AddBoolToObject(o, "fallback", p->fallback);
		cJSON_AddStringToObject(o, "load_result", target_plugin_load_result_str(p->result));
		cJSON_AddStringToObject(o, "platform_state", target_plugin_platform_state_str(p->platform_state));
		cJSON_AddStringToObject(o, "hint", p->hint);
		cJSON_AddStringToObject(o, "reason", p->reason);
		cJSON_AddNumberToObject(o, "os_error", (double)p->os_error);
		// ADR-054 N4b provenance, as the shared loader classified the binary.
		cJSON_AddStringToObject(o, "provenance", target_component_provenance_str(p->provenance));
		cJSON_AddStringToObject(o, "signer", p->signer);
		cJSON_AddStringToObject(o, "provenance_reason", p->provenance_reason);
		// ADR-054 N5: the plug-in's licence state at the last load attempt.
		u_status_license_add_cjson(o, &p->license);
		// ADR-045 Amendment 2026-11-22: platform remedy (update notice), flat keys.
		u_status_remedy_add_cjson(o, &p->remedy);
		cJSON_AddItemToArray(arr, o);
	}
}

void
cli_query_fill(struct cli_query_result *r, struct cli_query_handles *h, const struct xrt_instance_info *ii)
{
	memset(r, 0, sizeof(*r));
	memset(h, 0, sizeof(*h));
	snprintf(r->runtime_description, sizeof(r->runtime_description), "%s", u_runtime_description);
	snprintf(r->version, sizeof(r->version), "%u.%u.%u", (unsigned)u_version_major, (unsigned)u_version_minor,
	         (unsigned)u_version_patch);
	snprintf(r->git_tag, sizeof(r->git_tag), "%s", u_git_tag);
	r->plugin_abi_version = (uint32_t)XRT_PLUGIN_API_VERSION_CURRENT;
	r->result_code = CLI_SELFTEST_INIT_FAIL;
	// X11 placement quantum — vendor-blind, so measured before anything that
	// can return early for want of a display processor. Stub (false) off Linux
	// desktop, so this is free everywhere else.
	r->x11_scale_ok = os_display_scale_query(&r->x11_scale);
	// Default-true so the ActiveRuntime verdict is a PASS everywhere the
	// concept does not exist (non-Windows); read_active_runtime() below is
	// the only thing that may clear it.
	r->active_runtime_ok = true;

#ifdef XRT_OS_WINDOWS
	read_active_runtime(r);
	// #1201 — record what this process is entitled to SEE before it looks at
	// anything. `unaware` here is the tell that every pixel dimension below
	// came through DPI virtualisation.
	{
		enum u_win_dpi_awareness aware = u_win_get_process_dpi_awareness();
		snprintf(r->dpi_awareness, sizeof(r->dpi_awareness), "%s", u_win_dpi_awareness_to_string(aware));
		r->dpi_aware_ok = aware == U_WIN_DPI_PER_MONITOR_AWARE;
	}
#else
	snprintf(r->dpi_awareness, sizeof(r->dpi_awareness), "n/a");
	r->dpi_aware_ok = true;
#endif

	// xrt_instance_create takes a non-const ii but only reads it.
	if (xrt_instance_create((struct xrt_instance_info *)ii, &h->xi) != 0) {
		return; // instance_ok stays false, result_code = INIT_FAIL
	}
	r->instance_ok = true;

	xrt_result_t xret = xrt_instance_create_system(h->xi, &h->xsys, &h->xsysd, &h->xso, NULL);
	// ADR-045: discovery has run (or failed) by now either way.
	fill_plugin_states(r);
	if (xret != XRT_SUCCESS || h->xsysd == NULL) {
		r->result_code = CLI_SELFTEST_INIT_FAIL;
		return;
	}
	r->system_ok = true;

	// ADR-034 / #823 — input-provider checks (fields only; the verdict
	// is applied at the end so display failures keep their codes).
	probe_input_providers(r, h);

	// The head role is the display-processor-backed device the active
	// plug-in created through the builder. No head = no display.
	struct xrt_device *head = h->xsysd->static_roles.head;
	if (head == NULL) {
		r->result_code = CLI_SELFTEST_NO_DP;
		return;
	}
	r->head_ok = true;
	snprintf(r->head_str, sizeof(r->head_str), "%s", head->str);

	// ADR-034 Amendment 4 / #1380 -- the rig (navigation) role. Needs the
	// head, because the head's pose IS the composed rig; skipped entirely
	// (and silently) when no provider supplied a navigation device.
	probe_rig_role(r, h, head);

	// Rendering-mode snapshot incl. per-mode tracking flags (#441).
	r->rendering_mode_count = head->rendering_mode_count;
	if (r->rendering_mode_count > XRT_MAX_RENDERING_MODES) {
		r->rendering_mode_count = XRT_MAX_RENDERING_MODES;
	}
	for (uint32_t m = 0; m < r->rendering_mode_count; m++) {
		r->rendering_modes[m] = head->rendering_modes[m];
	}

	const struct xrt_plugin_iface *iface = target_plugin_get_active();
	if (iface == NULL) {
		r->result_code = CLI_SELFTEST_NO_DP;
		return;
	}
	r->plugin_ok = true;

	/* #1212 — was a BETTER-ranked plug-in present and rejected?
	 *
	 * plugin_ok above is true for ANY plug-in that wins discovery, including
	 * the vendor-neutral sim_display at ProbeOrder 200. That is why a Leia
	 * device whose vendor plug-in failed to load used to report a green PASS
	 * while rendering nothing. Discovery attempts in ascending ProbeOrder and
	 * returns on first success, so anything it rejected out-ranked the winner.
	 *
	 * ABSENCE NEVER FAILS — same rule zone_caps and input_providers already
	 * follow — so a hardware-free dev box, CI, and a machine that legitimately
	 * has only sim_display all stay green. */
	struct target_plugin_discovery_summary disc;
	target_plugin_get_discovery_summary(&disc);
	r->vendor_dp_ok = (disc.rejected_count == 0);
	// N3b: a disabled better-ranked plug-in is the user's choice, not a
	// fault — but say so, or "sim-display is active" on a vendor box reads
	// as a mystery.
	r->skipped_disabled_count = 0;
	for (int i = 0; i < disc.skipped_disabled_count && i < 8; i++) {
		snprintf(r->skipped_disabled[r->skipped_disabled_count], sizeof(r->skipped_disabled[0]), "%s",
		         disc.skipped_disabled_ids[i]);
		r->skipped_disabled_count++;
	}
	snprintf(r->active_row_id, sizeof(r->active_row_id), "%s", disc.active_id);
	if (r->vendor_dp_ok) {
		snprintf(r->vendor_dp_note, sizeof(r->vendor_dp_note),
		         "no better-ranked plug-in failed to load (active ProbeOrder=%u, %d declined their probe)",
		         (unsigned)disc.active_probe_order, disc.declined_count);
	} else {
		// ADR-045: add what the rejected plug-in said about its platform
		// (UNKNOWN when it never got far enough to be asked).
		const struct target_plugin_status *rp = find_plugin_state(r, disc.best_rejected_id);
		char pstate[160] = "";
		if (rp != NULL) {
			snprintf(pstate, sizeof(pstate), " [platform %s%s%s]",
			         target_plugin_platform_state_str(rp->platform_state), rp->hint[0] != '\0' ? ": " : "",
			         rp->hint);
		}
		snprintf(r->vendor_dp_note, sizeof(r->vendor_dp_note),
		         "'%s' (ProbeOrder=%u) out-ranks the active plug-in but was rejected: %s%s — the runtime "
		         "fell back to '%s'",
		         disc.best_rejected_id, (unsigned)disc.best_rejected_order, disc.best_rejected_reason, pstate,
		         iface->id ? iface->id : "?");
	}

	snprintf(r->plugin_id, sizeof(r->plugin_id), "%s", iface->id ? iface->id : "");
	snprintf(r->plugin_name, sizeof(r->plugin_name), "%s", iface->display_name ? iface->display_name : "");
	snprintf(r->plugin_vendor, sizeof(r->plugin_vendor), "%s", iface->vendor ? iface->vendor : "");
	snprintf(r->plugin_version, sizeof(r->plugin_version), "%s", iface->version ? iface->version : "");
#ifdef XRT_OS_WINDOWS
	// A plug-in that ships no iface version still has an installer-written
	// Version in its discovery registry key — surface that rather than "?".
	if (r->plugin_version[0] == '\0') {
		read_plugin_version_from_registry(r->plugin_id, r->plugin_version, sizeof(r->plugin_version));
	}
#endif

	// Which DP does each render path pick? Flags the in-process-vs-service
	// divergence that silently kills shell head-tracking (EDID-invisible
	// vendor panels). Independent of the display-info checks below.
	probe_dp_selection(r, iface);

	if (iface->get_display_info == NULL) {
		r->result_code = CLI_SELFTEST_BAD_INFO;
		return;
	}

	struct xrt_plugin_display_info info = {0};
	info.struct_size = (uint32_t)sizeof(info);
	if (!iface->get_display_info(target_plugin_get_active_instance(), head, &info)) {
		r->result_code = CLI_SELFTEST_BAD_INFO;
		return;
	}
	r->display_info = info;
	r->display_info_ok = true;

	// ADR-054 N6 Part 2: the viewer-tracking class, as data (never a verdict:
	// absence of a provider, or one in standby, is normal).
	probe_tracking_providers(r, iface, info.supported_eye_tracking_modes, info.default_eye_tracking_mode);

	// #1301 — resolve the full monitor rect apps are told to place their window
	// in. Same resolver, same inputs as the runtime (origin, native pixel size
	// and physical size), so `info` reports what an app would actually receive,
	// including WHICH rule picked the monitor.
	{
		const struct os_display_panel_hint hint = {
		    .screen_left = info.display_screen_left,
		    .screen_top = info.display_screen_top,
		    .pixel_width = info.display_pixel_width,
		    .pixel_height = info.display_pixel_height,
		    .width_m = info.display_width_m,
		    .height_m = info.display_height_m,
		    .origin_valid = (info.display_flags & XRT_PLUGIN_DISPLAY_FLAG_SCREEN_ORIGIN_VALID) != 0,
		};
		// The claim rule first, exactly as fill_display_desktop_info runs it
		// (displayxr-leia-plugin#430), over the registry probe_dp_selection
		// just resolved.
		if (target_screens_panel_from_claims(&g_cli_dp_registry, iface->id, &hint, &r->desktop_info, NULL)) {
			memset(&r->desktop_match, 0, sizeof(r->desktop_match));
			r->desktop_match.rule = OS_DISPLAY_DESKTOP_RULE_CLAIM;
			r->desktop_info_ok = true;
		} else {
			r->desktop_info_ok =
			    os_display_desktop_info_for_panel(&hint, &r->desktop_info, &r->desktop_match);
		}
	}
	// Caller-DPI space on both sides — the plug-in's dims are virtualised
	// whenever this process is DPI-unaware, so the physical rect is the wrong
	// thing to compare them against.
	r->desktop_info_is_panel = r->desktop_info_ok && info.display_pixel_width > 0 &&
	                           info.display_pixel_height > 0 &&
	                           r->desktop_info.width_in_caller_dpi == info.display_pixel_width &&
	                           r->desktop_info.height_in_caller_dpi == info.display_pixel_height;

	// Multi-screen M1 — the per-screen list xrEnumerateDisplaysDXR reports. The
	// system-default screen gets the active plug-in's panel info, with the
	// view-scale baseline derived from the mode table exactly as
	// apply_plugin_display_info does when the plug-in leaves it 0.
	{
		struct target_screens_system sys;
		memset(&sys, 0, sizeof(sys));
		u_screen_info_from_plugin(&info, XRT_SCREEN_INFO_SOURCE_SYSTEM, &sys.info);
		if (!(sys.info.recommended_view_scale_x > 0.0f) || !(sys.info.recommended_view_scale_y > 0.0f)) {
			float min_x = 1.0f, min_y = 1.0f;
			for (uint32_t mi = 0; mi < head->rendering_mode_count; mi++) {
				const struct xrt_rendering_mode *rm = &head->rendering_modes[mi];
				if (rm->view_scale_x > 0.0f && rm->view_scale_x < min_x) {
					min_x = rm->view_scale_x;
				}
				if (rm->view_scale_y > 0.0f && rm->view_scale_y < min_y) {
					min_y = rm->view_scale_y;
				}
			}
			sys.info.recommended_view_scale_x = min_x;
			sys.info.recommended_view_scale_y = min_y;
		}
		sys.info_valid = info.display_width_m > 0.0f && info.display_height_m > 0.0f;
		if (r->desktop_info_ok) {
			sys.desktop_left = r->desktop_info.left;
			sys.desktop_top = r->desktop_info.top;
			sys.desktop_width = r->desktop_info.width;
			sys.desktop_height = r->desktop_info.height;
			sys.native_width = r->desktop_info.native_width;
			sys.native_height = r->desktop_info.native_height;
			sys.desktop_scale = (float)r->desktop_info.scale;
			sys.is_primary = r->desktop_info.is_primary;
			snprintf(sys.device_name, sizeof(sys.device_name), "%.*s", (int)(sizeof(sys.device_name) - 1),
			         r->desktop_info.device_name);
		}
		target_screens_build(&g_cli_dp_registry, iface->id, &sys, &r->screens);
		r->screens_probed = true;
	}

	// #1252 — the allow-listed performance settings, resolved through the same
	// chain the runtime uses. Platform-independent, and deliberately BEFORE the
	// GPU probe so it is reported even where that probe does not run.
	collect_settings(r);

	// #918 — GPU topology. Runs BEFORE the dims check so a box with a
	// half-broken plug-in still gets its adapter list dumped; the scanout
	// resolution simply reports "unresolvable" when the rect is unusable.
#ifdef XRT_OS_WINDOWS
	probe_gpu_topology(r, &r->display_info);
#else
	snprintf(r->gpu_verdict, sizeof(r->gpu_verdict), "weave-on-scanout topology: n/a (Windows-only)");
	snprintf(r->gpu_service_split, sizeof(r->gpu_service_split), "service split: n/a (Windows-only)");
	snprintf(r->gpu_service_ingest, sizeof(r->gpu_service_ingest), "service ingest: n/a (Windows-only)");
#endif

	if (!(info.display_width_m > 0.0f) || !(info.display_height_m > 0.0f) || info.display_pixel_width == 0 ||
	    info.display_pixel_height == 0) {
		r->result_code = CLI_SELFTEST_BAD_INFO;
		snprintf(r->dims_note, sizeof(r->dims_note), "reported dimensions are not sane");
		return;
	}

	// #1201 — sane is not the same as CORRECT. Prove the reported pixel size
	// against the mode the adapter is actually scanning out; a check that
	// passes on a wrong number is worse than no check.
#ifdef XRT_OS_WINDOWS
	probe_native_display_mode(r, &info);
#endif
	r->dims_verdict = cli_dims_compare(r->native_probed, info.display_pixel_width, info.display_pixel_height,
	                                   r->native_pixel_width, r->native_pixel_height);
	switch (r->dims_verdict) {
	case CLI_DIMS_MATCH:
		snprintf(r->dims_note, sizeof(r->dims_note), "%ux%u px == %s current mode (%ux%u @ %u Hz)",
		         info.display_pixel_width, info.display_pixel_height, or_q(r->native_device),
		         r->native_pixel_width, r->native_pixel_height, r->native_refresh_hz);
		break;
	case CLI_DIMS_MISMATCH: {
		uint32_t pct = cli_dims_scaling_percent(info.display_pixel_width, info.display_pixel_height,
		                                        r->native_pixel_width, r->native_pixel_height);
		if (pct != 0) {
			snprintf(r->dims_note, sizeof(r->dims_note),
			         "reported %ux%u px but %s is %ux%u — exactly %u%% scaling, i.e. LOGICAL "
			         "coordinates (process is %s)",
			         info.display_pixel_width, info.display_pixel_height, or_q(r->native_device),
			         r->native_pixel_width, r->native_pixel_height, pct, or_q(r->dpi_awareness));
		} else {
			snprintf(r->dims_note, sizeof(r->dims_note), "reported %ux%u px but %s is %ux%u @ %u Hz",
			         info.display_pixel_width, info.display_pixel_height, or_q(r->native_device),
			         r->native_pixel_width, r->native_pixel_height, r->native_refresh_hz);
		}
		break;
	}
	default:
		snprintf(r->dims_note, sizeof(r->dims_note), "%ux%u px (no authoritative mode to compare: %s)",
		         info.display_pixel_width, info.display_pixel_height,
#ifdef XRT_OS_WINDOWS
		         "monitor unresolvable"
#else
		         "Windows-only probe"
#endif
		);
		break;
	}

	if (r->dims_verdict == CLI_DIMS_MISMATCH) {
		r->result_code = CLI_SELFTEST_DIMS_MISMATCH;
		return;
	}

	r->dims_ok = true;
	r->result_code = CLI_SELFTEST_PASS;

	// #224 / ADR-027 P4 — zone-caps probe, after the display-info checks
	// passed. Absence never fails; only malformed caps flip the verdict.
#ifdef XRT_OS_WINDOWS
	probe_zone_caps_d3d11(r, iface);
	if (r->zone_caps_malformed) {
		r->result_code = CLI_SELFTEST_BAD_ZONE_CAPS;
	}
#else
	snprintf(r->zone_probe_note, sizeof(r->zone_probe_note), "not probed: zone-caps probe is Windows-only (OK)");
#endif

	// ADR-053 (#2006) — conversion providers: enumerate, negotiate, probe,
	// describe; never warm. Absence never fails; only a malformed descriptor
	// does. Also fills the headless lift_caps note from the static dp-lift row
	// (ADR-042 lift_caps / exit 11 now read live caps from the service only).
	probe_conversion_providers(r, iface);

	// ADR-043 — stereo camera slots. Absence never fails; only a camera the
	// plug-in describes out of contract flips the verdict.
	probe_stereo_camera(r, iface);
	if (r->stereo_camera_malformed && r->result_code == CLI_SELFTEST_PASS) {
		r->result_code = CLI_SELFTEST_BAD_STEREO_CAMERA;
	}

	// #1234 / #902 — can the Vulkan loader still reach the queue-lock layer?
	// Pure reporting: never touches result_code. See the field comment in
	// cli_query.h for why this must not be fatal.
#if defined(XRT_OS_WINDOWS) || defined(XRT_OS_LINUX_DESKTOP)
	probe_vk_queue_lock_layer(r);
#ifdef XRT_OS_LINUX_DESKTOP
	probe_vk_queue_lock_implicit_layer(r);
#endif
#else
	snprintf(r->vk_layer_note, sizeof(r->vk_layer_note),
	         "not probed: the queue-lock layer is registered only on Windows and desktop Linux (OK)");
#endif

	// ADR-034 / #823 — a registered, non-overridden input provider whose
	// hardware is actually PRESENT must have produced left+right
	// motion-controller role devices — and (#825 Tier 2) hand-tracking
	// roles for any role device that advertises hand tracking. Providers
	// that declined, or whose hardware is unplugged, leave input_evaluated
	// false and pass: the arbiter giving the roles to qwerty is the
	// correct outcome there, not a fault. Applied last so display
	// failures keep their more fundamental codes.

	// #1201 — a DPI-unaware process reads VIRTUALISED geometry, so every
	// pixel dimension above is suspect. On a 100%-scaled box the numbers come
	// out right anyway and the dims check cannot see the regression, which is
	// exactly why awareness is asserted in its own right.
	if (r->result_code == CLI_SELFTEST_PASS && !r->dpi_aware_ok) {
		r->result_code = CLI_SELFTEST_NOT_DPI_AWARE;
	}

	if (r->result_code == CLI_SELFTEST_PASS && r->input_evaluated &&
	    !(r->input_provider_active && r->input_left_ok && r->input_right_ok &&
	      (!r->input_ht_expected_left || r->input_ht_left_ok) &&
	      (!r->input_ht_expected_right || r->input_ht_right_ok))) {
		r->result_code = CLI_SELFTEST_BAD_INPUT;
	}

	// ADR-034 Amendment 4 / #1380 -- the rig role. Same absence-never-fails
	// rule: no navigation device leaves rig_evaluated false and passes,
	// because the qwerty fly camera holding the rig is the normal state.
	if (r->result_code == CLI_SELFTEST_PASS && r->rig_evaluated &&
	    !(r->rig_role_ok && r->rig_moves_ok && r->rig_recenter_ok)) {
		r->result_code = CLI_SELFTEST_BAD_RIG;
	}

	// #1212 — a better-ranked plug-in was present and rejected, so the
	// runtime is running on a fallback DP. Applied last so a more
	// fundamental display failure keeps its own code: this is a
	// misconfiguration verdict, not a broken-runtime one, and everything
	// above it still describes a runtime that came up.
	if (r->result_code == CLI_SELFTEST_PASS && !r->vendor_dp_ok) {
		r->result_code = CLI_SELFTEST_VENDOR_DP_REJECTED;
	}

	// Another runtime holds ActiveRuntime. Applied last, for the same reason
	// as the check above: everything before it describes a runtime that came
	// up correctly, and this one says apps will never reach it.
	if (r->result_code == CLI_SELFTEST_PASS && !r->active_runtime_ok) {
		r->result_code = CLI_SELFTEST_RUNTIME_HIJACKED;
	}
}

void
cli_query_teardown(struct cli_query_handles *h)
{
	xrt_space_overseer_destroy(&h->xso);
	xrt_system_devices_destroy(&h->xsysd);
	xrt_system_destroy(&h->xsys);
	xrt_instance_destroy(&h->xi);
}

void
cli_query_run(struct cli_query_result *r)
{
	struct cli_query_handles h;
	cli_query_fill(r, &h, NULL);
	cli_query_teardown(&h);
}


/*
 *
 * Info serializers.
 *
 */

#define P(...) printf(__VA_ARGS__)
#define PT(...) printf("\t" __VA_ARGS__)

/*!
 * Decode the eye-tracking-mode bitmask into a human label. Bits per
 * `xrt_plugin_display_info`: 0x1 = MANAGED, 0x2 = MANUAL.
 */
static const char *
eye_modes_label(uint32_t mask, char *buf, size_t cap)
{
	buf[0] = '\0';
	if (mask & 0x1u) {
		snprintf(buf, cap, "MANAGED");
	}
	if (mask & 0x2u) {
		size_t n = strlen(buf);
		snprintf(buf + n, cap - n, "%sMANUAL", n ? "|" : "");
	}
	if (buf[0] == '\0') {
		snprintf(buf, cap, "none");
	}
	return buf;
}

/*!
 * Decode the default-eye-tracking-mode value (0 = MANAGED, 1 = MANUAL).
 */
static const char *
eye_default_label(uint32_t def)
{
	switch (def) {
	case 0: return "MANAGED";
	case 1: return "MANUAL";
	default: return "?";
	}
}

/*!
 * Render a packed adapter LUID the same way the runtime's session logs do
 * (`HighPart:LowPart`), so a CLI dump and an app log can be grepped against
 * each other without conversion.
 */
static const char *
luid_label(uint64_t packed, char *buf, size_t cap)
{
	snprintf(buf, cap, "%08lx:%08lx", (unsigned long)(packed >> 32), (unsigned long)(packed & 0xffffffffu));
	return buf;
}

/*!
 * Decode the advisory switch-granularity value (xrt_dp_switch_granularity).
 */
static const char *
zone_granularity_label(uint32_t g)
{
	switch (g) {
	case 0: return "unknown";
	case 1: return "global";
	case 2: return "column-band";
	case 3: return "row-band";
	case 4: return "cell-grid";
	default: return "?";
	}
}

/*!
 * One sentence on whether a window drag can be phase-snapped in this session.
 * Shared by `info` and the `x11_placement` self-test row so they never
 * disagree.
 */
static const char *
x11_snap_capability(const struct cli_query_result *r)
{
	if (!r->x11_scale_ok || r->x11_scale.verdict.state == U_X11_SCALE_UNKNOWN) {
		return "unknown — no X11/DRM evidence to compare (snap behaviour unchanged)";
	}
	if (r->head_ok && r->desktop_info_ok && !r->desktop_info_is_panel) {
		return "NO — the 3D panel's X11 rect is not its native size, so X11 pixels are not panel "
		       "pixels; the runtime refuses drag snaps and the weave phase feed";
	}
	if (r->x11_scale.verdict.state == U_X11_SCALE_QUANTIZED) {
		return "PARTIAL — window origins land only on the reachable lattice; the runtime snaps on "
		       "it, so 3D stays phased but the window follows the pointer in coarser steps. Every "
		       "output at 100% restores 1 px drags";
	}
	return "yes — X11 is device pixels and every pixel is reachable";
}

static void
print_x11_scale_text(const struct cli_query_result *r)
{
	if (!r->x11_scale_ok) {
		return;
	}
	const struct os_display_scale_report *s = &r->x11_scale;
	P(" :: X11 coordinate space (XWayland global scale / window-placement quantum)\n");
	PT("verdict:      %s", os_display_scale_state_str(s->verdict.state));
	if (s->verdict.state == U_X11_SCALE_QUANTIZED) {
		printf(" — placement quantum %u px, driven by '%s' at %.0f%%", s->verdict.quantum,
		       s->verdict.culprit >= 0 ? s->outputs[s->verdict.culprit].name : "?",
		       s->verdict.culprit_scale * 100.0);
	}
	printf("\n");
	PT("drag snap:    %s\n", x11_snap_capability(r));
	PT("X root:       %ux%u X11 px (native width of matched outputs: %u px)%s\n", s->root_w, s->root_h,
	   s->native_sum_w, s->drm_available ? "" : " [no device modes: no Mutter DisplayConfig, no /sys/class/drm]");
	for (uint32_t i = 0; i < s->output_count; i++) {
		const struct u_x11_output_sizes *o = &s->outputs[i];
		if (o->native_w > 0) {
			// Derived monitor scale = native * G / X11 — the number the user
			// set in Settings. Any output above 100% forces G >= 2.
			const uint32_t g = s->verdict.quantum > 0 ? s->verdict.quantum : 1u;
			const double scale = (double)o->native_w * (double)g / (double)o->x11_w;
			PT("  %-10s X11 %ux%u  DRM %ux%u  scale %.0f%%%s\n", o->name, o->x11_w, o->x11_h, o->native_w,
			   o->native_h, scale * 100.0, scale > 1.02 ? "  <- above 100%" : "");
		} else {
			PT("  %-10s X11 %ux%u  DRM ?\n", o->name, o->x11_w, o->x11_h);
		}
	}
	if (s->verdict.state == U_X11_SCALE_DEVICE_PIXELS) {
		PT("              (geometry cannot see a UNIFORM integer scale — all outputs at 200%% looks\n");
		PT("               like 100%%; the app's 'drag: placement' check catches that case)\n");
	}
}

void
cli_query_print_info_text(const struct cli_query_result *r)
{
	P(" :: Runtime\n");
	PT("description: '%s'\n", r->runtime_description);
	PT("version:     %s\n", r->version);
	PT("git-tag:     '%s'\n", r->git_tag);
	PT("plug-in ABI: v%u (runtime speaks XRT_PLUGIN_API_VERSION_CURRENT)\n", (unsigned)r->plugin_abi_version);

	if (r->active_runtime_queried) {
		P(" :: Active OpenXR runtime (HKLM\\Software\\Khronos\\OpenXR\\1\\ActiveRuntime)\n");
		PT("%s\n", r->active_runtime_set ? r->active_runtime : "<unset>");
	}

	print_x11_scale_text(r);

	print_plugin_states_text(r);

	P(" :: Display processor\n");
	if (!r->head_ok) {
		PT("No display processor discovered.\n");
		return;
	}
	if (!r->plugin_ok) {
		PT("device: '%s' (no active vendor plug-in iface)\n", r->head_str);
		return;
	}

	PT("plug-in: id='%s' name='%s' vendor='%s' version='%s'\n", or_q(r->plugin_id), or_q(r->plugin_name),
	   or_q(r->plugin_vendor), or_q(r->plugin_version));
	if (r->skipped_disabled_count > 0) {
		PT("skipped: selected over %d disabled higher-ranked plug-in(s) (Enabled=0):",
		   r->skipped_disabled_count);
		for (int i = 0; i < r->skipped_disabled_count; i++) {
			printf("%s %s", i > 0 ? "," : "", r->skipped_disabled[i]);
		}
		printf("\n");
	}
	PT("ABI:     v%u (loader-verified match)\n", (unsigned)r->plugin_abi_version);
	PT("device:  '%s'\n", r->head_str);

	if (!r->display_info_ok) {
		PT("get_display_info unavailable or returned false.\n");
		return;
	}
	const struct xrt_plugin_display_info *i = &r->display_info;
	PT("physical:     %.4fm x %.4fm\n", (double)i->display_width_m, (double)i->display_height_m);
	PT("pixels:       %ux%u\n", i->display_pixel_width, i->display_pixel_height);
	// #1201 — the reported pixels CHECKED against the mode the adapter is
	// actually scanning out, plus this process's own DPI awareness. A bug
	// report that quotes a panel resolution has to carry the evidence for it;
	// this tool used to quote a DPI-virtualised number with none.
	if (r->native_probed) {
		PT("panel mode:   %ux%u @ %u Hz on %s  [%s]\n", r->native_pixel_width, r->native_pixel_height,
		   r->native_refresh_hz, or_q(r->native_device),
		   r->dims_verdict == CLI_DIMS_MATCH ? "matches reported pixels" : "** MISMATCH vs reported pixels **");
	} else {
		PT("panel mode:   not probed\n");
	}
	PT("DPI aware:    %s\n", or_q(r->dpi_awareness));
	if (r->dims_verdict == CLI_DIMS_MISMATCH) {
		PT("** %s\n", r->dims_note);
	}
	PT("viewer:       (%.4f, %.4f, %.4f) m\n", (double)i->nominal_viewer_x_m, (double)i->nominal_viewer_y_m,
	   (double)i->nominal_viewer_z_m);
	// Baseline hint only — the authoritative scale is per rendering mode (below).
	PT("view scale:   (%.3f, %.3f) (baseline hint; see per-mode scale)\n", (double)i->recommended_view_scale_x,
	   (double)i->recommended_view_scale_y);
	// The origin APPS ARE GIVEN, which is not always the one the plug-in
	// reported: on a size match the runtime overrides a (0, 0) with the
	// resolved rect's origin (see fill_display_desktop_info). Print both when
	// they differ — a bug report needs the plug-in's raw answer too.
	{
		const bool overridden =
		    r->desktop_info_ok &&
		    ((r->desktop_info_is_panel && r->desktop_match.rule == OS_DISPLAY_DESKTOP_RULE_PIXEL_MATCH) ||
		     r->desktop_match.rule == OS_DISPLAY_DESKTOP_RULE_CONNECTOR_MODE ||
		     r->desktop_match.rule == OS_DISPLAY_DESKTOP_RULE_CLAIM) &&
		    (r->desktop_info.left != i->display_screen_left || r->desktop_info.top != i->display_screen_top);
		if (overridden) {
			PT("screen pos:   (%d, %d)  [runtime override by %s; plug-in reported "
			   "(%d, %d)]\n",
			   r->desktop_info.left, r->desktop_info.top,
			   os_display_desktop_rule_str(r->desktop_match.rule), i->display_screen_left,
			   i->display_screen_top);
		} else {
			PT("screen pos:   (%d, %d)\n", i->display_screen_left, i->display_screen_top);
		}
	}
	// #1301: the full monitor rect apps place windows into, plus the device
	// name. The RULE is the point of this line as much as the rect: "origin"
	// is the plug-in's own answer, "size match" is a deduction from the panel's
	// native resolution, "physical-size match" found the right monitor running
	// a non-native mode, and "primary fallback" found nothing at all and is
	// just the monitor at the desktop origin.
	PT("desktop rect: %ux%u at (%d, %d) on '%s'%s [rule: %s] [%s]\n", r->desktop_info.width, r->desktop_info.height,
	   r->desktop_info.left, r->desktop_info.top,
	   r->desktop_info.device_name[0] != 0 ? r->desktop_info.device_name : "?",
	   r->desktop_info.is_primary ? " [primary]" : "", os_display_desktop_rule_str(r->desktop_match.rule),
	   r->desktop_info_is_panel ? "panel-confirmed" : "not panel-confirmed");
	if (r->desktop_info.native_width > 0 && r->desktop_info.native_height > 0) {
		const int one_to_one = os_display_desktop_info_is_1to1(&r->desktop_info);
		PT("              connector mode %ux%u", r->desktop_info.native_width, r->desktop_info.native_height);
		if (r->desktop_info.scale > 0.0) {
			printf(" at %.0f%%", r->desktop_info.scale * 100.0);
		}
		printf(" (%s) - %s\n", os_display_native_source_str(r->desktop_info.native_source),
		       r->desktop_info.native_source == OS_DISPLAY_NATIVE_SOURCE_COREGRAPHICS
		           ? "the rect is in points; the mode is the backing store's pixels"
		       : one_to_one == 1 ? "the rect is device pixels (X11 windows land 1:1)"
		                         : "the rect is NOT device pixels: X11 windows there are resampled, so they "
		                           "present 2D (#1831)");
	}
	if ((r->desktop_match.rule == OS_DISPLAY_DESKTOP_RULE_PIXEL_MATCH ||
	     r->desktop_match.rule == OS_DISPLAY_DESKTOP_RULE_CONNECTOR_MODE) &&
	    r->desktop_match.candidate_count > 1) {
		PT("              ** AMBIGUOUS: %u of %u monitors match the panel size; tie broken on physical "
		   "size / non-primary\n",
		   r->desktop_match.candidate_count, r->desktop_match.monitor_count);
	}
	char et_buf[64];
	PT("eye-tracking: supported=%s (0x%x) default=%s\n",
	   eye_modes_label(i->supported_eye_tracking_modes, et_buf, sizeof(et_buf)), i->supported_eye_tracking_modes,
	   eye_default_label(i->default_eye_tracking_mode));
	PT("modes:        %u\n", r->rendering_mode_count);
	for (uint32_t m = 0; m < r->rendering_mode_count; m++) {
		const struct xrt_rendering_mode *rm = &r->rendering_modes[m];
		PT("  [%u] %-14s views=%u 3d=%c tracked=%c rot=%c scale=%.3fx%.3f\n", rm->mode_index, rm->mode_name,
		   rm->view_count, rm->hardware_display_3d ? 'y' : 'n',
		   (rm->mode_flags & XRT_RENDERING_MODE_FLAG_HAS_TRACKING) ? 'y' : 'n',
		   (rm->mode_flags & XRT_RENDERING_MODE_FLAG_CAN_ROTATE) ? 'y' : 'n', (double)rm->view_scale_x,
		   (double)rm->view_scale_y);
	}

	P(" :: DP selection (which plug-in each render path picks)\n");
	if (!r->dp_sel_probed) {
		PT("not evaluated\n");
	} else {
		PT("in-process D3D11/D3D12/VK/Metal: '%s'\n", or_q(r->dp_sel_inproc_id));
		PT("service / shell / in-process GL: '%s' (%s)\n", or_q(r->dp_sel_service_id), r->dp_sel_service_conf);
		PT("monitors=%u  claimed=%u\n", r->dp_sel_monitor_count, r->dp_sel_claim_count);
		if (r->dp_sel_mismatch) {
			PT("** MISMATCH: the shell and GL apps will weave with '%s' while D3D11/D3D12/VK "
			   "standalone apps use '%s'.\n",
			   r->dp_sel_service_id, r->dp_sel_inproc_id);
			PT("   If '%s' is a non-tracking DP (e.g. sim_display), shell head-tracking is broken\n",
			   r->dp_sel_service_id);
			PT("   even though standalone apps track fine — the registry lost the display to a\n");
			PT("   fallback claim (EDID table stale vs the vendor runtime).\n");
		} else {
			PT("paths agree.\n");
		}
	}

	P(" :: Displays (XR_DXR_display_info v22 — what xrEnumerateDisplaysDXR reports)\n");
	if (!r->screens_probed) {
		PT("not evaluated\n");
	} else if (r->screens.count == 0) {
		PT("none (no monitor enumerated and no display info)\n");
	} else {
		for (uint32_t i = 0; i < r->screens.count; i++) {
			const struct xrt_screen *sc = &r->screens.screens[i];
			const struct xrt_screen_info *si = &sc->info;
			char et[64];
			PT("[%u] 0x%016llx '%s' plug-in='%s'%s%s%s\n", i, (unsigned long long)sc->id,
			   or_q(sc->device_name), or_q(sc->plugin_id),
			   (sc->flags & XRT_SCREEN_FLAG_SYSTEM_DEFAULT) ? " SYSTEM_DEFAULT" : "",
			   (sc->flags & XRT_SCREEN_FLAG_PRIMARY) ? " PRIMARY" : "",
			   (sc->flags & XRT_SCREEN_FLAG_TRACKED) ? " TRACKED" : "");
			PT("    desktop %ux%u @ (%d,%d)  native %ux%u  scale %.2f  edid %ux%u mm\n", sc->desktop_width,
			   sc->desktop_height, (int)sc->desktop_left, (int)sc->desktop_top, sc->native_width,
			   sc->native_height, (double)sc->desktop_scale, sc->physical_width_mm, sc->physical_height_mm);
			PT("    info[%s]: %.4f x %.4f m  %ux%u px  nominal=(%.3f, %.3f, %.3f) m  view scale %.3f x "
			   "%.3f  "
			   "eye tracking %s%s%s%s\n",
			   u_screen_info_source_str(si->source), (double)si->width_m, (double)si->height_m,
			   si->pixel_width, si->pixel_height, (double)si->nominal_viewer_x_m,
			   (double)si->nominal_viewer_y_m, (double)si->nominal_viewer_z_m,
			   (double)si->recommended_view_scale_x, (double)si->recommended_view_scale_y,
			   eye_modes_label(si->supported_eye_tracking_modes, et, sizeof(et)),
			   si->supported_eye_tracking_modes != 0 ? " (default " : "",
			   si->supported_eye_tracking_modes != 0 ? eye_default_label(si->default_eye_tracking_mode)
			                                         : "",
			   si->supported_eye_tracking_modes != 0 ? ")" : "");
		}
	}

	P(" :: GPU topology (#918 — does the weave cross adapters to reach the panel?)\n");
	if (!r->gpu_probed) {
		PT("%s\n", r->gpu_verdict[0] != '\0' ? r->gpu_verdict : "not evaluated");
	} else {
		char lb[32];
		PT("adapters:     %u\n", r->gpu_adapter_count);
		for (uint32_t a = 0; a < r->gpu_adapter_count; a++) {
			const struct cli_gpu_adapter *g = &r->gpu_adapters[a];
			PT("  [%u] %-32s LUID=%s  dedicated VRAM %llu MB  driver %s\n", a, g->name,
			   luid_label(g->luid, lb, sizeof(lb)),
			   (unsigned long long)(g->dedicated_vram_bytes / (1024 * 1024)),
			   g->driver_version[0] != '\0' ? g->driver_version : "?");
		}
		if (r->gpu_scanout_resolved) {
			PT("panel scanout: '%s' LUID=%s\n",
			   r->gpu_scanout_name[0] != '\0' ? r->gpu_scanout_name : "<not enumerated>",
			   luid_label(r->gpu_scanout_luid, lb, sizeof(lb)));
		} else {
			PT("panel scanout: UNRESOLVED (%s)\n", or_q(r->gpu_note));
		}
		if (r->gpu_render_resolved) {
			PT("render (default suggestion): '%s' LUID=%s\n", r->gpu_render_name,
			   luid_label(r->gpu_render_luid, lb, sizeof(lb)));
		} else {
			PT("render (default suggestion): <none>\n");
		}
		PT("%s\n", r->gpu_verdict);
		PT("DXR_WEAVE_ON_SCANOUT=%s (kill switch; the split is ON by default)\n",
		   r->gpu_weave_env_set ? r->gpu_weave_env : "<unset>");
		PT("DXR_HUB=%s [%s] (kill switch; in-process D3D11 apps weave through the D3D11 hub by "
		   "default, cross-adapter and on one adapter, where VK/D3D12/D3D11 read frames in place, "
		   "ADR-059 Am. 4; OpenGL only with =1 -- "
		   "each app's log 'hub placement:' line says what it did)\n",
		   r->gpu_hub_env_set ? r->gpu_hub_env : "<unset>",
		   r->gpu_hub_source[0] ? r->gpu_hub_source : "default");
		PT("DXR_SPLIT_D3D12_HYBRID_REROUTE=%s [%s] (kill switch; in-process D3D12 apps on a cross-adapter box "
		   "weave through the D3D11 hub by default, #2375 -- each app's log 'hub placement:' line says what it "
		   "did)\n",
		   r->gpu_d3d12_reroute_env_set ? r->gpu_d3d12_reroute_env : "<unset>",
		   r->gpu_d3d12_reroute_source[0] ? r->gpu_d3d12_reroute_source : "default");
		PT("%s\n", r->gpu_service_split);
		PT("%s\n", r->gpu_service_ingest);
	}

	// #1234 / #902 - VK late-weave repaint reachability.
	P(" :: VK late-weave repaint (#868/#902)\n");
	PT("%s\n", r->vk_layer_note[0] != '\0' ? r->vk_layer_note : "not evaluated");
	if (r->vk_layer_registered) {
		PT("manifest:     %s%s\n", r->vk_layer_manifest, r->vk_layer_enabled ? "" : "  (DISABLED)");
		if (r->vk_layer_library[0] != '\0') {
			PT("library_path: %s%s\n", r->vk_layer_library, r->vk_layer_library_ok ? "" : "  (UNUSABLE)");
		}
	}
	// #886: the implicit twin for vulkan_enable1 apps (desktop Linux).
	if (r->vk_ilayer_probed) {
		PT("%s\n", r->vk_ilayer_note[0] != '\0' ? r->vk_ilayer_note : "implicit: not evaluated");
		if (r->vk_ilayer_manifest[0] != '\0') {
			PT("implicit:     %s%s\n", r->vk_ilayer_manifest, r->vk_ilayer_gated ? "" : "  (UNGATED)");
		}
	}

	P(" :: Input providers (ADR-034)\n");
	PT("registered:   %d%s\n", r->input_provider_count,
	   r->input_force_qwerty ? "  (ForceQwerty override SET)" : "");
	PT("emulated:     %s (%s)%s\n", r->input_emulated_controllers != 0 ? "on" : "off", r->input_emulated_source,
	   r->input_emulated_controllers != 0 ? "" : "  — no qwerty pair; hand roles unassigned without a provider");
	if (r->input_provider_count > 0) {
		PT("enabled:      %d  (scan: %d declined, %d failed to load, %d refused by the provenance gate)\n",
		   r->input_enabled_count, r->input_scan_declined, r->input_scan_failed, r->input_scan_untrusted);
	}
	if (r->input_evaluated) {
		PT("active:       %s\n", r->input_provider_active ? r->input_provider_id : "<none claimed>");
		if (r->input_ranked_count > 0) {
			PT("ranked:      ");
			for (int i = 0; i < r->input_ranked_count; i++) {
				printf(" %s", r->input_ranked[i]);
			}
			printf("  (registration ids, priority order)\n");
		}
		PT("hardware:     %s\n", r->input_provider_present ? "present (provider holds the hand roles)"
		                                                   : "absent (qwerty holds the hand roles)");
		PT("left:         %s\n", r->input_left_ok ? r->input_left_str : "<missing>");
		PT("right:        %s\n", r->input_right_ok ? r->input_right_str : "<missing>");
		PT("hand-track:   left=%s right=%s\n",
		   !r->input_ht_expected_left ? "n/a"
		   : r->input_ht_left_ok      ? "ok"
		                              : "MISSING",
		   !r->input_ht_expected_right ? "n/a"
		   : r->input_ht_right_ok      ? "ok"
		                               : "MISSING");
	} else {
		PT("%s\n", r->input_note[0] != '\0' ? r->input_note : "not evaluated");
	}
	if (r->input_ultraleap_layer_warn) {
		P("WARN: ULTRALEAP_OPENXR_LAYER — %s\n", r->input_ultraleap_layer_note);
	}

	P(" :: Rig (navigation) role (ADR-034 Amendment 4)\n");
	if (r->rig_evaluated) {
		PT("device:       %s\n", r->rig_nav_str);
		PT("role:         %s\n", r->rig_role_ok ? "held (xrt_system_roles::rig)" : "NOT HELD");
		PT("head travel:  %.4f m%s\n", (double)r->rig_travel_m,
		   !r->rig_moves_ok ? "  (STALLED)"
		   : r->rig_at_rest ? "  (at rest: no navigation input)"
		                    : "");
		PT("nav travel:   %.4f m\n", (double)r->rig_nav_travel_m);
		PT("recenters:    %u%s\n", r->rig_recenter_seen,
		   !r->rig_recenter_expected ? "  (none to assert)"
		   : r->rig_recenter_ok      ? "  (returned to rig_initial)"
		                             : "  (NO RETURN)");
	} else {
		PT("%s\n", r->rig_note[0] != '\0' ? r->rig_note : "not evaluated");
	}

	P(" :: Local zone caps (#224/ADR-027, headless D3D11 WARP probe)\n");
	if (r->zone_caps_probed) {
		const struct xrt_dp_local_zone_caps *z = &r->zone_caps;
		PT("supported:    %u%s\n", z->supported, r->zone_caps_malformed ? "  (MALFORMED — see below)" : "");
		PT("zone grid:    %ux%u\n", z->zone_grid_width, z->zone_grid_height);
		PT("max mask:     %ux%u\n", z->max_mask_width, z->max_mask_height);
		PT("max hz:       %u%s\n", z->max_update_hz, z->max_update_hz == 0 ? " (unlimited)" : "");
		PT("wish:         fractional=%u granularity=%s (%u)\n", z->wish_fractional,
		   zone_granularity_label(z->switch_granularity), z->switch_granularity);
		if (r->zone_caps_malformed) {
			PT("%s\n", r->zone_probe_note);
		}
	} else {
		PT("%s\n", r->zone_probe_note[0] != '\0' ? r->zone_probe_note : "not evaluated");
	}

	P(" :: 2D->3D conversion module (XR_DXR_lift / ADR-042; live caps from the service, else the static dp-lift row)\n");
	PT("%s\n", r->lift_probe_note[0] != '\0' ? r->lift_probe_note : "not evaluated");
	P(" :: Conversion providers (ADR-053; headless describe, no model load)\n");
	PT("%s\n", r->conv_note[0] != '\0' ? r->conv_note : "not evaluated");
	for (uint32_t i = 0; i < r->conv_count && i < XRT_STATUS_MAX_CONV_PROVIDERS; i++) {
		const struct xrt_status_conv_provider *cp = &r->conv_providers[i];
		PT("  %-16s %-14s order %3u  caps %u%s%s\n", cp->id, cp->load, cp->probe_order, cp->cap_count,
		   cp->enabled ? "" : "  (disabled)", cp->hidden ? "  (hidden)" : "");
	}
}

static void
add_conversion_providers_json(cJSON *root, const struct cli_query_result *r);

/*!
 * N7: the EmulatedControllers gate and the device list, as data, on the
 * `input_providers` object of both `info --json` and `selftest --json`.
 */
//! ADR-054 N5: `licences`: [{"id", "licence": {...}}], one per registered provider of a class.
static void
add_licences_json(cJSON *obj, const struct cli_query_license *list, int count)
{
	cJSON *arr = cJSON_AddArrayToObject(obj, "licences");
	for (int i = 0; i < count; i++) {
		cJSON *o = cJSON_CreateObject();
		cJSON_AddStringToObject(o, "id", list[i].id);
		u_status_license_add_cjson(o, &list[i].license);
		cJSON_AddItemToArray(arr, o);
	}
}

static void
add_input_emulated_json(cJSON *ip, const struct cli_query_result *r)
{
	add_licences_json(ip, r->input_licenses, r->input_license_count);
	cJSON *em = cJSON_AddObjectToObject(ip, "emulated_controllers");
	cJSON_AddNumberToObject(em, "value", (double)r->input_emulated_controllers);
	cJSON_AddStringToObject(em, "source", r->input_emulated_source);
	cJSON *devs = cJSON_AddArrayToObject(ip, "devices");
	for (int i = 0; i < r->input_device_count; i++) {
		cJSON *d = cJSON_CreateObject();
		cJSON_AddStringToObject(d, "str", r->input_device_str[i]);
		cJSON_AddNumberToObject(d, "type", (double)r->input_device_type[i]);
		cJSON_AddItemToArray(devs, d);
	}
}

/*!
 * ADR-054 N6 Part 2: the `tracking_providers` object of both `info --json`
 * and `selftest --json` — what is registered and resident, and the primary
 * screen's viewer source as the trunk arbitrates it. Data, never a verdict.
 */
static void
add_tracking_providers_json(cJSON *root, const struct cli_query_result *r)
{
	cJSON *tp = cJSON_AddObjectToObject(root, "tracking_providers");
	cJSON_AddNumberToObject(tp, "registered", (double)r->tracking_registered);
	cJSON_AddNumberToObject(tp, "enabled", (double)r->tracking_enabled);
	cJSON_AddNumberToObject(tp, "scan_declined", (double)r->tracking_scan_declined);
	cJSON_AddNumberToObject(tp, "scan_failed", (double)r->tracking_scan_failed);
	cJSON_AddNumberToObject(tp, "scan_untrusted", (double)r->tracking_scan_untrusted);
	cJSON *rk = cJSON_AddArrayToObject(tp, "ranked");
	for (int i = 0; i < r->tracking_ranked_count; i++) {
		cJSON_AddItemToArray(rk, cJSON_CreateString(r->tracking_ranked[i]));
	}
	cJSON_AddStringToObject(tp, "active_id", r->tracking_ranked_count > 0 ? r->tracking_ranked[0] : "");
	cJSON_AddBoolToObject(tp, "evaluated", r->tracking_evaluated);
	cJSON_AddStringToObject(tp, "viewer_source", r->tracking_viewer_source);
	cJSON_AddStringToObject(tp, "viewer_reason", r->tracking_viewer_reason);
	cJSON_AddStringToObject(tp, "display_viewer_policy", r->tracking_viewer_policy);
	cJSON_AddNumberToObject(tp, "composed_eye_tracking_modes", (double)r->tracking_composed_modes);
	add_licences_json(tp, r->tracking_licenses, r->tracking_license_count);
}

cJSON *
cli_query_info_to_cjson(const struct cli_query_result *r)
{
	cJSON *root = cJSON_CreateObject();
	cJSON_AddNumberToObject(root, "schema", (double)CLI_JSON_SCHEMA);

	if (r->x11_scale_ok) {
		cJSON *xs = cJSON_AddObjectToObject(root, "x11_coordinate_space");
		cJSON_AddStringToObject(xs, "verdict", os_display_scale_state_str(r->x11_scale.verdict.state));
		cJSON_AddNumberToObject(xs, "placement_quantum", (double)r->x11_scale.verdict.quantum);
		cJSON_AddStringToObject(
		    xs, "culprit",
		    r->x11_scale.verdict.culprit >= 0 ? r->x11_scale.outputs[r->x11_scale.verdict.culprit].name : "");
		cJSON_AddNumberToObject(xs, "culprit_scale", r->x11_scale.verdict.culprit_scale);
		cJSON_AddStringToObject(xs, "drag_snap", x11_snap_capability(r));
		cJSON_AddNumberToObject(xs, "root_w", (double)r->x11_scale.root_w);
		cJSON_AddNumberToObject(xs, "root_h", (double)r->x11_scale.root_h);
		cJSON *outs = cJSON_AddArrayToObject(xs, "outputs");
		for (uint32_t i = 0; i < r->x11_scale.output_count; i++) {
			const struct u_x11_output_sizes *o = &r->x11_scale.outputs[i];
			cJSON *oj = cJSON_CreateObject();
			cJSON_AddStringToObject(oj, "name", o->name);
			cJSON_AddNumberToObject(oj, "x11_w", (double)o->x11_w);
			cJSON_AddNumberToObject(oj, "x11_h", (double)o->x11_h);
			cJSON_AddNumberToObject(oj, "native_w", (double)o->native_w);
			cJSON_AddNumberToObject(oj, "native_h", (double)o->native_h);
			cJSON_AddItemToArray(outs, oj);
		}
	}

	cJSON *rt = cJSON_AddObjectToObject(root, "runtime");
	cJSON_AddStringToObject(rt, "description", r->runtime_description);
	cJSON_AddStringToObject(rt, "version", r->version);
	cJSON_AddStringToObject(rt, "git_tag", r->git_tag);
	cJSON_AddNumberToObject(rt, "plugin_abi_version", (double)r->plugin_abi_version);

	if (r->active_runtime_queried) {
		cJSON *ar = cJSON_AddObjectToObject(root, "active_openxr_runtime");
		cJSON_AddBoolToObject(ar, "set", r->active_runtime_set);
		if (r->active_runtime_set) {
			cJSON_AddStringToObject(ar, "value", r->active_runtime);
		} else {
			cJSON_AddNullToObject(ar, "value");
		}
	}

	add_plugin_states_json(root, r);

	if (r->plugin_ok) {
		cJSON *pl = cJSON_AddObjectToObject(root, "plugin");
		cJSON_AddStringToObject(pl, "id", r->plugin_id);
		cJSON_AddStringToObject(pl, "display_name", r->plugin_name);
		cJSON_AddStringToObject(pl, "vendor", r->plugin_vendor);
		cJSON_AddStringToObject(pl, "version", r->plugin_version);
		cJSON_AddNumberToObject(pl, "abi_version", (double)r->plugin_abi_version);
	} else {
		cJSON_AddNullToObject(root, "plugin");
	}

	if (r->head_ok) {
		cJSON_AddStringToObject(root, "device", r->head_str);
		cJSON *rms = cJSON_AddArrayToObject(root, "rendering_modes");
		for (uint32_t m = 0; m < r->rendering_mode_count; m++) {
			const struct xrt_rendering_mode *rm = &r->rendering_modes[m];
			cJSON *o = cJSON_CreateObject();
			cJSON_AddNumberToObject(o, "mode_index", (double)rm->mode_index);
			cJSON_AddStringToObject(o, "name", rm->mode_name);
			cJSON_AddNumberToObject(o, "view_count", (double)rm->view_count);
			cJSON_AddBoolToObject(o, "hardware_display_3d", rm->hardware_display_3d);
			cJSON_AddBoolToObject(o, "has_tracking",
			                      (rm->mode_flags & XRT_RENDERING_MODE_FLAG_HAS_TRACKING) != 0);
			cJSON_AddBoolToObject(o, "can_rotate",
			                      (rm->mode_flags & XRT_RENDERING_MODE_FLAG_CAN_ROTATE) != 0);
			cJSON *vs = cJSON_AddObjectToObject(o, "view_scale");
			cJSON_AddNumberToObject(vs, "x", (double)rm->view_scale_x);
			cJSON_AddNumberToObject(vs, "y", (double)rm->view_scale_y);
			cJSON_AddItemToArray(rms, o);
		}
	} else {
		cJSON_AddNullToObject(root, "device");
	}

	if (r->display_info_ok) {
		const struct xrt_plugin_display_info *i = &r->display_info;
		cJSON *d = cJSON_AddObjectToObject(root, "display");
		cJSON_AddNumberToObject(d, "physical_width_m", (double)i->display_width_m);
		cJSON_AddNumberToObject(d, "physical_height_m", (double)i->display_height_m);
		cJSON_AddNumberToObject(d, "pixel_width", (double)i->display_pixel_width);
		cJSON_AddNumberToObject(d, "pixel_height", (double)i->display_pixel_height);
		cJSON *v = cJSON_AddObjectToObject(d, "viewer_m");
		cJSON_AddNumberToObject(v, "x", (double)i->nominal_viewer_x_m);
		cJSON_AddNumberToObject(v, "y", (double)i->nominal_viewer_y_m);
		cJSON_AddNumberToObject(v, "z", (double)i->nominal_viewer_z_m);
		cJSON *s = cJSON_AddObjectToObject(d, "recommended_view_scale");
		cJSON_AddNumberToObject(s, "x", (double)i->recommended_view_scale_x);
		cJSON_AddNumberToObject(s, "y", (double)i->recommended_view_scale_y);
		cJSON *sp = cJSON_AddObjectToObject(d, "screen_pos");
		cJSON_AddNumberToObject(sp, "left", (double)i->display_screen_left);
		cJSON_AddNumberToObject(sp, "top", (double)i->display_screen_top);
		cJSON *dr = cJSON_AddObjectToObject(d, "desktop_rect");
		cJSON_AddBoolToObject(dr, "resolved", r->desktop_info_ok);
		cJSON_AddNumberToObject(dr, "left", (double)r->desktop_info.left);
		cJSON_AddNumberToObject(dr, "top", (double)r->desktop_info.top);
		cJSON_AddNumberToObject(dr, "width", (double)r->desktop_info.width);
		cJSON_AddNumberToObject(dr, "height", (double)r->desktop_info.height);
		cJSON_AddStringToObject(dr, "device_name", r->desktop_info.device_name);
		cJSON_AddBoolToObject(dr, "is_primary", r->desktop_info.is_primary);
		cJSON_AddBoolToObject(dr, "is_panel_confirmed", r->desktop_info_is_panel);
		cJSON_AddStringToObject(dr, "rule", os_display_desktop_rule_str(r->desktop_match.rule));
		cJSON_AddNumberToObject(dr, "match_candidates", (double)r->desktop_match.candidate_count);
		cJSON_AddNumberToObject(dr, "monitors_enumerated", (double)r->desktop_match.monitor_count);
		// True when the runtime publishes THIS rect's origin to apps in place
		// of the (0, 0) the plug-in reported. `screen_pos` above stays the
		// plug-in's raw answer.
		cJSON_AddBoolToObject(
		    dr, "origin_overrides_plugin",
		    r->desktop_info_ok &&
		        ((r->desktop_info_is_panel && r->desktop_match.rule == OS_DISPLAY_DESKTOP_RULE_PIXEL_MATCH) ||
		         r->desktop_match.rule == OS_DISPLAY_DESKTOP_RULE_CLAIM) &&
		        (r->desktop_info.left != i->display_screen_left ||
		         r->desktop_info.top != i->display_screen_top));
		cJSON *et = cJSON_AddObjectToObject(d, "eye_tracking");
		cJSON_AddNumberToObject(et, "supported_modes", (double)i->supported_eye_tracking_modes);
		cJSON_AddNumberToObject(et, "default_mode", (double)i->default_eye_tracking_mode);
		char et_buf[64];
		cJSON_AddStringToObject(et, "supported_label",
		                        eye_modes_label(i->supported_eye_tracking_modes, et_buf, sizeof(et_buf)));
		cJSON_AddStringToObject(et, "default_label", eye_default_label(i->default_eye_tracking_mode));

		// #1201 — the proof behind `pixel_width`/`pixel_height`: the mode the
		// adapter is scanning out, and whether the plug-in's number equals it.
		cJSON *nm = cJSON_AddObjectToObject(d, "native_mode");
		cJSON_AddBoolToObject(nm, "probed", r->native_probed);
		if (r->native_probed) {
			cJSON_AddStringToObject(nm, "device", r->native_device);
			cJSON_AddNumberToObject(nm, "pixel_width", (double)r->native_pixel_width);
			cJSON_AddNumberToObject(nm, "pixel_height", (double)r->native_pixel_height);
			cJSON_AddNumberToObject(nm, "refresh_hz", (double)r->native_refresh_hz);
		}
		cJSON_AddBoolToObject(nm, "matches_reported", r->dims_verdict == CLI_DIMS_MATCH);
		cJSON_AddStringToObject(nm, "note", r->dims_note);
	} else {
		cJSON_AddNullToObject(root, "display");
	}

	// #1201 — this process's DPI awareness. Anything but "per-monitor-aware"
	// on Windows means every pixel dimension above came through DPI
	// virtualisation and must not be trusted.
	cJSON_AddStringToObject(root, "dpi_awareness", r->dpi_awareness);

	// DP-selection divergence probe (in-process vs service/shell).
	{
		cJSON *ds = cJSON_AddObjectToObject(root, "dp_selection");
		cJSON_AddBoolToObject(ds, "probed", r->dp_sel_probed);
		cJSON_AddBoolToObject(ds, "mismatch", r->dp_sel_mismatch);
		cJSON_AddStringToObject(ds, "in_process_plugin_id", r->dp_sel_inproc_id);
		cJSON_AddStringToObject(ds, "service_plugin_id", r->dp_sel_service_id);
		cJSON_AddStringToObject(ds, "service_confidence", r->dp_sel_service_conf);
		cJSON_AddNumberToObject(ds, "monitor_count", (double)r->dp_sel_monitor_count);
		cJSON_AddNumberToObject(ds, "claim_count", (double)r->dp_sel_claim_count);
	}

	// Multi-screen M1 — the per-screen list (xrEnumerateDisplaysDXR).
	{
		cJSON *arr = cJSON_AddArrayToObject(root, "displays");
		for (uint32_t i = 0; r->screens_probed && i < r->screens.count; i++) {
			const struct xrt_screen *sc = &r->screens.screens[i];
			const struct xrt_screen_info *si = &sc->info;
			cJSON *d = cJSON_CreateObject();
			char idbuf[32];
			snprintf(idbuf, sizeof(idbuf), "0x%016llx", (unsigned long long)sc->id);
			cJSON_AddStringToObject(d, "id", idbuf);
			cJSON_AddStringToObject(d, "device_name", sc->device_name);
			cJSON_AddStringToObject(d, "plugin_id", sc->plugin_id);
			cJSON_AddBoolToObject(d, "system_default", (sc->flags & XRT_SCREEN_FLAG_SYSTEM_DEFAULT) != 0);
			cJSON_AddBoolToObject(d, "primary", (sc->flags & XRT_SCREEN_FLAG_PRIMARY) != 0);
			cJSON_AddBoolToObject(d, "tracked", (sc->flags & XRT_SCREEN_FLAG_TRACKED) != 0);
			cJSON_AddNumberToObject(d, "desktop_left", (double)sc->desktop_left);
			cJSON_AddNumberToObject(d, "desktop_top", (double)sc->desktop_top);
			cJSON_AddNumberToObject(d, "desktop_width", (double)sc->desktop_width);
			cJSON_AddNumberToObject(d, "desktop_height", (double)sc->desktop_height);
			cJSON_AddNumberToObject(d, "native_width", (double)sc->native_width);
			cJSON_AddNumberToObject(d, "native_height", (double)sc->native_height);
			cJSON_AddNumberToObject(d, "desktop_scale", (double)sc->desktop_scale);
			cJSON_AddStringToObject(d, "info_source", u_screen_info_source_str(si->source));
			cJSON_AddNumberToObject(d, "width_m", (double)si->width_m);
			cJSON_AddNumberToObject(d, "height_m", (double)si->height_m);
			cJSON_AddNumberToObject(d, "pixel_width", (double)si->pixel_width);
			cJSON_AddNumberToObject(d, "pixel_height", (double)si->pixel_height);
			cJSON_AddNumberToObject(d, "nominal_viewer_x_m", (double)si->nominal_viewer_x_m);
			cJSON_AddNumberToObject(d, "nominal_viewer_y_m", (double)si->nominal_viewer_y_m);
			cJSON_AddNumberToObject(d, "nominal_viewer_z_m", (double)si->nominal_viewer_z_m);
			cJSON_AddNumberToObject(d, "recommended_view_scale_x", (double)si->recommended_view_scale_x);
			cJSON_AddNumberToObject(d, "recommended_view_scale_y", (double)si->recommended_view_scale_y);
			cJSON_AddNumberToObject(d, "supported_eye_tracking_modes",
			                        (double)si->supported_eye_tracking_modes);
			cJSON_AddNumberToObject(d, "default_eye_tracking_mode", (double)si->default_eye_tracking_mode);
			cJSON_AddItemToArray(arr, d);
		}
	}

	// #1234 / #902 - VK late-weave repaint reachability (informational).
	{
		cJSON *vl = cJSON_AddObjectToObject(root, "vk_repaint_tier");
		cJSON_AddBoolToObject(vl, "probed", r->vk_layer_probed);
		cJSON_AddBoolToObject(vl, "registered", r->vk_layer_registered);
		cJSON_AddBoolToObject(vl, "enabled", r->vk_layer_enabled);
		cJSON_AddBoolToObject(vl, "manifest_ok", r->vk_layer_manifest_ok);
		cJSON_AddBoolToObject(vl, "library_ok", r->vk_layer_library_ok);
		cJSON_AddStringToObject(vl, "manifest", r->vk_layer_manifest);
		cJSON_AddStringToObject(vl, "library_path", r->vk_layer_library);
		cJSON_AddStringToObject(vl, "note", r->vk_layer_note);
		// #886: the implicit twin (desktop Linux only; probed=false elsewhere).
		cJSON *il = cJSON_AddObjectToObject(vl, "implicit");
		cJSON_AddBoolToObject(il, "probed", r->vk_ilayer_probed);
		cJSON_AddBoolToObject(il, "gated", r->vk_ilayer_gated);
		cJSON_AddBoolToObject(il, "library_ok", r->vk_ilayer_library_ok);
		cJSON_AddStringToObject(il, "manifest", r->vk_ilayer_manifest);
		cJSON_AddStringToObject(il, "library_path", r->vk_ilayer_library);
		cJSON_AddStringToObject(il, "note", r->vk_ilayer_note);
	}

	// #918 GPU topology.
	{
		char lb[32];
		cJSON *gt = cJSON_AddObjectToObject(root, "gpu_topology");
		cJSON_AddBoolToObject(gt, "probed", r->gpu_probed);
		cJSON_AddStringToObject(gt, "verdict", r->gpu_verdict);
		cJSON_AddBoolToObject(gt, "applies", r->gpu_split_applies);
		cJSON_AddStringToObject(gt, "weave_on_scanout_env",
		                        r->gpu_weave_env_set ? r->gpu_weave_env : "<unset>");
		cJSON_AddStringToObject(gt, "hub_env", r->gpu_hub_env_set ? r->gpu_hub_env : "<unset>");
		cJSON_AddStringToObject(gt, "hub_source", r->gpu_hub_source[0] ? r->gpu_hub_source : "default");
		cJSON_AddStringToObject(gt, "d3d12_hybrid_reroute_env",
		                        r->gpu_d3d12_reroute_env_set ? r->gpu_d3d12_reroute_env : "<unset>");
		cJSON_AddStringToObject(gt, "d3d12_hybrid_reroute_source",
		                        r->gpu_d3d12_reroute_source[0] ? r->gpu_d3d12_reroute_source : "default");
		cJSON_AddStringToObject(gt, "service_split", r->gpu_service_split);
		cJSON_AddStringToObject(gt, "split_ingress", r->gpu_split_ingress);
		cJSON_AddStringToObject(gt, "service_ingest", r->gpu_service_ingest);
		if (r->gpu_note[0] != '\0') {
			cJSON_AddStringToObject(gt, "note", r->gpu_note);
		}
		cJSON *ads = cJSON_AddArrayToObject(gt, "adapters");
		for (uint32_t a = 0; a < r->gpu_adapter_count; a++) {
			const struct cli_gpu_adapter *g = &r->gpu_adapters[a];
			cJSON *o = cJSON_CreateObject();
			cJSON_AddStringToObject(o, "name", g->name);
			cJSON_AddStringToObject(o, "luid", luid_label(g->luid, lb, sizeof(lb)));
			cJSON_AddNumberToObject(o, "dedicated_vram_bytes", (double)g->dedicated_vram_bytes);
			cJSON_AddItemToArray(ads, o);
		}
		cJSON *sc = cJSON_AddObjectToObject(gt, "scanout");
		cJSON_AddBoolToObject(sc, "resolved", r->gpu_scanout_resolved);
		if (r->gpu_scanout_resolved) {
			cJSON_AddStringToObject(sc, "name", r->gpu_scanout_name);
			cJSON_AddStringToObject(sc, "luid", luid_label(r->gpu_scanout_luid, lb, sizeof(lb)));
		}
		cJSON *rn = cJSON_AddObjectToObject(gt, "render_suggestion");
		cJSON_AddBoolToObject(rn, "resolved", r->gpu_render_resolved);
		if (r->gpu_render_resolved) {
			cJSON_AddStringToObject(rn, "name", r->gpu_render_name);
			cJSON_AddStringToObject(rn, "luid", luid_label(r->gpu_render_luid, lb, sizeof(lb)));
		}
		// ADR-037 §7 / #1153 — the service's ingest adapter, as the resolver
		// answers it in THIS environment (so a DXR_D3D_FORCE_GPU arm is
		// verifiable without starting the service).
		cJSON *ig = cJSON_AddObjectToObject(gt, "service_ingest_adapter");
		cJSON_AddBoolToObject(ig, "resolved", r->gpu_ingest_resolved);
		if (r->gpu_ingest_resolved) {
			cJSON_AddStringToObject(ig, "name", r->gpu_ingest_name);
			cJSON_AddStringToObject(ig, "luid", luid_label(r->gpu_ingest_luid, lb, sizeof(lb)));
			cJSON_AddStringToObject(ig, "provenance", r->gpu_ingest_provenance);
		}
	}

	// ADR-034 / #823 input-provider checks.
	{
		cJSON *ip = cJSON_AddObjectToObject(root, "input_providers");
		cJSON_AddNumberToObject(ip, "registered", (double)r->input_provider_count);
		cJSON_AddNumberToObject(ip, "enabled", (double)r->input_enabled_count);
		cJSON_AddNumberToObject(ip, "scan_declined", (double)r->input_scan_declined);
		cJSON_AddNumberToObject(ip, "scan_failed", (double)r->input_scan_failed);
		cJSON_AddNumberToObject(ip, "scan_untrusted", (double)r->input_scan_untrusted);
		cJSON_AddBoolToObject(ip, "force_qwerty", r->input_force_qwerty);
		add_input_emulated_json(ip, r);
		cJSON_AddBoolToObject(ip, "hardware_present", r->input_provider_present);
		cJSON_AddBoolToObject(ip, "evaluated", r->input_evaluated);
		cJSON_AddStringToObject(ip, "note", r->input_note[0] != '\0' ? r->input_note : "not evaluated");
		if (r->input_ultraleap_layer_warn) {
			cJSON_AddStringToObject(ip, "ultraleap_openxr_layer_warning", r->input_ultraleap_layer_note);
		}
		if (r->input_evaluated) {
			cJSON_AddBoolToObject(ip, "active", r->input_provider_active);
			cJSON_AddStringToObject(ip, "active_id", r->input_provider_id);
			cJSON_AddBoolToObject(ip, "left_ok", r->input_left_ok);
			cJSON_AddStringToObject(ip, "left", r->input_left_str);
			cJSON_AddBoolToObject(ip, "right_ok", r->input_right_ok);
			cJSON_AddStringToObject(ip, "right", r->input_right_str);
			// #825 Tier 2 hand-tracking roles.
			cJSON_AddBoolToObject(ip, "ht_expected_left", r->input_ht_expected_left);
			cJSON_AddBoolToObject(ip, "ht_left_ok", r->input_ht_left_ok);
			cJSON_AddBoolToObject(ip, "ht_expected_right", r->input_ht_expected_right);
			cJSON_AddBoolToObject(ip, "ht_right_ok", r->input_ht_right_ok);
		}
	}

	// ADR-054 N6 Part 2: the viewer-tracking class (the Dashboard's Components page).
	add_tracking_providers_json(root, r);

	// ADR-034 Amendment 4 / #1380 rig (navigation) role.
	{
		cJSON *rg = cJSON_AddObjectToObject(root, "rig_role");
		cJSON_AddBoolToObject(rg, "evaluated", r->rig_evaluated);
		cJSON_AddStringToObject(rg, "note", r->rig_note[0] != '\0' ? r->rig_note : "not evaluated");
		if (r->rig_evaluated) {
			cJSON_AddStringToObject(rg, "device", r->rig_nav_str);
			cJSON_AddBoolToObject(rg, "role_ok", r->rig_role_ok);
			cJSON_AddBoolToObject(rg, "moves_ok", r->rig_moves_ok);
			cJSON_AddNumberToObject(rg, "head_travel_m", (double)r->rig_travel_m);
			cJSON_AddNumberToObject(rg, "nav_travel_m", (double)r->rig_nav_travel_m);
			cJSON_AddBoolToObject(rg, "at_rest", r->rig_at_rest);
			cJSON_AddNumberToObject(rg, "recenters", (double)r->rig_recenter_seen);
			cJSON_AddBoolToObject(rg, "recenter_expected", r->rig_recenter_expected);
			cJSON_AddBoolToObject(rg, "recenter_ok", r->rig_recenter_ok);
			cJSON_AddNumberToObject(rg, "repeat_max", (double)r->rig_repeat_max);
		}
	}

	// ADR-042 lift-caps probe.
	{
		cJSON *lc = cJSON_AddObjectToObject(root, "lift_caps");
		cJSON_AddBoolToObject(lc, "probed", r->lift_caps_probed);
		cJSON_AddBoolToObject(lc, "malformed", r->lift_caps_malformed);
		cJSON_AddStringToObject(lc, "note", r->lift_probe_note[0] != '\0' ? r->lift_probe_note : "not evaluated");
		if (r->lift_caps_probed) {
			cJSON_AddNumberToObject(lc, "modes", (double)r->lift_caps.modes);
			cJSON_AddNumberToObject(lc, "state", (double)r->lift_caps.state);
			cJSON_AddNumberToObject(lc, "max_streams", (double)r->lift_caps.max_streams);
			cJSON_AddNumberToObject(lc, "max_views", (double)r->lift_caps.max_views);
			cJSON_AddStringToObject(lc, "backend", r->lift_caps.backend);
			// XRT_DP_LIFT_HAS_MODULE_INFO: only when the plug-in reports it, so an
			// older plug-in's JSON is byte-for-byte what it was (absent = unknown).
			const char *ms = xrt_dp_lift_module_status_str(r->lift_caps.module_status);
			if (ms != NULL) {
				char ver[sizeof(r->lift_caps.module_version)];
				char det[sizeof(r->lift_caps.module_detail)];
				snprintf(ver, sizeof(ver), "%s", r->lift_caps.module_version);
				snprintf(det, sizeof(det), "%s", r->lift_caps.module_detail);
				dxr_utf8_trim_partial(ver);
				dxr_utf8_trim_partial(det);
				cJSON_AddStringToObject(lc, "module_status", ms);
				cJSON_AddStringToObject(lc, "module_version", ver);
				cJSON_AddStringToObject(lc, "module_detail", det);
			}
		}
	}

	// ADR-053 (#2006) conversion providers (same object as selftest --json).
	add_conversion_providers_json(root, r);

	// #224 / ADR-027 P4 zone-caps probe.
	{
		cJSON *zc = cJSON_AddObjectToObject(root, "zone_caps");
		cJSON_AddBoolToObject(zc, "probed", r->zone_caps_probed);
		cJSON_AddStringToObject(zc, "note",
		                        r->zone_probe_note[0] != '\0' ? r->zone_probe_note : "not evaluated");
		if (r->zone_caps_probed) {
			const struct xrt_dp_local_zone_caps *z = &r->zone_caps;
			cJSON_AddBoolToObject(zc, "malformed", r->zone_caps_malformed);
			cJSON_AddNumberToObject(zc, "supported", (double)z->supported);
			cJSON *g = cJSON_AddObjectToObject(zc, "zone_grid");
			cJSON_AddNumberToObject(g, "width", (double)z->zone_grid_width);
			cJSON_AddNumberToObject(g, "height", (double)z->zone_grid_height);
			cJSON *mm = cJSON_AddObjectToObject(zc, "max_mask");
			cJSON_AddNumberToObject(mm, "width", (double)z->max_mask_width);
			cJSON_AddNumberToObject(mm, "height", (double)z->max_mask_height);
			cJSON_AddNumberToObject(zc, "max_update_hz", (double)z->max_update_hz);
			cJSON_AddNumberToObject(zc, "wish_fractional", (double)z->wish_fractional);
			cJSON_AddNumberToObject(zc, "switch_granularity", (double)z->switch_granularity);
			cJSON_AddStringToObject(zc, "switch_granularity_label",
			                        zone_granularity_label(z->switch_granularity));
		}
	}

	/*
	 * #918 GPU topology. Printed in the human dump since Phase 0; serialized
	 * here so the Dashboard (which only parses `--json`) can show the same
	 * answer instead of being blind to the one thing a hybrid box needs.
	 *
	 * The split is deliberate and load-bearing: everything at the top level is
	 * a MACHINE fact — the same in any process on this box — while everything
	 * under `env_scoped` is read from THIS process's environment and is only
	 * true of a process launched the same way. A GUI that renders the second
	 * kind as if it were the first is exactly the trap
	 * `docs/roadmap/control-panel-performance-settings.md` is about, so the
	 * grouping (and its `scope` string) is what stops a consumer conflating
	 * them. Do not flatten this object.
	 */
	{
		char lb[32];
		cJSON *g = cJSON_AddObjectToObject(root, "gpu");
		cJSON_AddBoolToObject(g, "probed", r->gpu_probed);
		cJSON_AddStringToObject(g, "note", r->gpu_note);

		if (r->gpu_probed) {
			cJSON_AddStringToObject(g, "verdict", r->gpu_verdict);
			cJSON_AddBoolToObject(g, "split_applies", r->gpu_split_applies);

			cJSON *arr = cJSON_AddArrayToObject(g, "adapters");
			for (uint32_t a = 0; a < r->gpu_adapter_count; a++) {
				const struct cli_gpu_adapter *ga = &r->gpu_adapters[a];
				cJSON *o = cJSON_CreateObject();
				cJSON_AddNumberToObject(o, "index", (double)a);
				cJSON_AddStringToObject(o, "name", ga->name);
				cJSON_AddStringToObject(o, "luid", luid_label(ga->luid, lb, sizeof(lb)));
				cJSON_AddNumberToObject(o, "dedicated_vram_mb",
				                        (double)(ga->dedicated_vram_bytes / (1024 * 1024)));
				char ids[16];
				snprintf(ids, sizeof(ids), "0x%04x", (unsigned)ga->vendor_id);
				cJSON_AddStringToObject(o, "vendor_id", ids);
				snprintf(ids, sizeof(ids), "0x%04x", (unsigned)ga->device_id);
				cJSON_AddStringToObject(o, "device_id", ids);
				if (ga->driver_version[0] != '\0') {
					cJSON_AddStringToObject(o, "driver_version", ga->driver_version);
				} else {
					cJSON_AddNullToObject(o, "driver_version");
				}
				cJSON_AddItemToArray(arr, o);
			}

			cJSON *sc = cJSON_AddObjectToObject(g, "scanout");
			cJSON_AddBoolToObject(sc, "resolved", r->gpu_scanout_resolved);
			if (r->gpu_scanout_resolved) {
				cJSON_AddStringToObject(sc, "name", r->gpu_scanout_name);
				cJSON_AddStringToObject(sc, "luid", luid_label(r->gpu_scanout_luid, lb, sizeof(lb)));
			}

			cJSON *rd = cJSON_AddObjectToObject(g, "render");
			cJSON_AddBoolToObject(rd, "resolved", r->gpu_render_resolved);
			if (r->gpu_render_resolved) {
				cJSON_AddStringToObject(rd, "name", r->gpu_render_name);
				cJSON_AddStringToObject(rd, "luid", luid_label(r->gpu_render_luid, lb, sizeof(lb)));
			}

			// #1153 — the adapter clients must share (ADR-037 §7). Its
			// `provenance` already names the rule that decided ("most VRAM" /
			// "env-forced: scanout"), which is the shape every other setting
			// wants; surface it rather than re-deriving.
			cJSON *ig = cJSON_AddObjectToObject(g, "service_ingest");
			cJSON_AddBoolToObject(ig, "resolved", r->gpu_ingest_resolved);
			if (r->gpu_ingest_resolved) {
				cJSON_AddStringToObject(ig, "name", r->gpu_ingest_name);
				cJSON_AddStringToObject(ig, "luid", luid_label(r->gpu_ingest_luid, lb, sizeof(lb)));
			}
			cJSON_AddStringToObject(ig, "provenance", r->gpu_ingest_provenance);
			cJSON_AddStringToObject(ig, "line", r->gpu_service_ingest);

			// Derived from the topology AND the resolved kill switch, so it
			// lives here rather than under `performance`. `weave_on_scanout`
			// carries its own source: "env" means this process's environment
			// and says nothing about another process, while "user"/"machine"
			// are shared and do describe what other apps will see.
			cJSON *sp = cJSON_AddObjectToObject(g, "split");
			cJSON_AddBoolToObject(sp, "weave_on_scanout_set", r->gpu_weave_env_set);
			if (r->gpu_weave_env_set) {
				cJSON_AddStringToObject(sp, "weave_on_scanout", r->gpu_weave_env);
			} else {
				cJSON_AddNullToObject(sp, "weave_on_scanout");
			}
			cJSON_AddStringToObject(sp, "weave_on_scanout_source", r->gpu_weave_source);
			cJSON_AddStringToObject(sp, "ingress", r->gpu_split_ingress);
			cJSON_AddStringToObject(sp, "service_split", r->gpu_service_split);
		}
	}

	/*
	 * #1252 — the allow-listed performance settings, resolved through the same
	 * chain the runtime uses (env > per-user file > machine default). This is
	 * what the Dashboard's three controls read and write.
	 *
	 * Every row carries its `source`, and consumers must not drop it: a value
	 * sourced from `env` is a property of THIS process and says nothing about
	 * any other, while `user` / `machine` / `default` are machine-wide.
	 */
	{
		cJSON *pf = cJSON_AddObjectToObject(root, "performance");
		cJSON_AddStringToObject(pf, "note",
		                        "Resolved as a process starting now would resolve it: environment first, "
		                        "then the per-user file, then the machine default. A row whose source is "
		                        "\"env\" reflects THIS process's environment only.");
		cJSON_AddStringToObject(pf, "user_file", r->settings_user_file);
		if (r->settings_user_written[0] != '\0') {
			cJSON_AddStringToObject(pf, "user_written", r->settings_user_written);
		} else {
			cJSON_AddNullToObject(pf, "user_written");
		}

		cJSON *arr = cJSON_AddArrayToObject(pf, "levers");
		for (uint32_t i = 0; i < r->setting_count; i++) {
			const struct cli_setting_row *row = &r->settings[i];
			cJSON *o = cJSON_CreateObject();
			cJSON_AddStringToObject(o, "name", row->name);
			if (row->set) {
				cJSON_AddStringToObject(o, "value", row->value);
			} else {
				cJSON_AddNullToObject(o, "value");
			}
			cJSON_AddStringToObject(o, "source", row->source);
			cJSON_AddItemToArray(arr, o);
		}
	}

#ifdef CLI_HAVE_WORKSPACE_CONFIG
	/*
	 * Display dashboard phase 8: the registered workspace controllers with
	 * their launch settings — the same objects as `workspace list --json`,
	 * headless (`connected` / `pid` null; `workspace list` asks the service).
	 */
	{
		struct service_config wcfg;
		service_config_load(&wcfg);
		struct workspace_controller_entry wentries[WORKSPACE_REGISTRY_MAX_ENTRIES];
		const int wn = service_workspace_registry_enumerate(wentries, WORKSPACE_REGISTRY_MAX_ENTRIES);
		cJSON *wdoc = (cJSON *)service_workspace_controllers_to_cjson(&wcfg, wentries, wn, NULL);
		cJSON *warr = wdoc != NULL ? cJSON_DetachItemFromObjectCaseSensitive(wdoc, "controllers") : NULL;
		if (warr != NULL) {
			cJSON_AddItemToObject(root, "workspace_controllers", warr);
		} else {
			cJSON_AddArrayToObject(root, "workspace_controllers");
		}
		cJSON_Delete(wdoc);
	}
#endif

	return root;
}

void
cli_query_print_info_json(const struct cli_query_result *r)
{
	cJSON *root = cli_query_info_to_cjson(r);
	char *out = cJSON_Print(root);
	if (out != NULL) {
		printf("%s\n", out);
		fflush(stdout); // #1892: the tail must be out before any teardown
		cJSON_free(out);
	}
	cJSON_Delete(root);
}


/*
 *
 * Self-test serializers.
 *
 */

struct check
{
	const char *name;
	bool ok;
	char detail[256];
};

/*!
 * ADR-053 (#2006): `conversion_providers` in `selftest --json` (CI gates on
 * `count`) and `info --json`. Provider rows use the status snapshot's shape.
 */
static void
add_conversion_providers_json(cJSON *root, const struct cli_query_result *r)
{
	cJSON *cp = cJSON_AddObjectToObject(root, "conversion_providers");
	cJSON_AddBoolToObject(cp, "evaluated", r->conv_evaluated);
	cJSON_AddNumberToObject(cp, "count", (double)r->conv_count);
	cJSON_AddNumberToObject(cp, "registered", (double)r->conv_registered);
	cJSON_AddNumberToObject(cp, "negotiated", (double)r->conv_negotiated);
	cJSON_AddNumberToObject(cp, "malformed_rows", (double)r->conv_malformed_rows);
	cJSON_AddNumberToObject(cp, "bad_descriptors", (double)r->conv_bad_descriptors);
	cJSON_AddNumberToObject(cp, "task_rows", (double)r->conv_task_count);
	cJSON_AddBoolToObject(cp, "dp_lift_declared", r->conv_dp_lift_declared);
	// #2029: DXR_CONV=0 / DXR_LIFT=0 in this process ("" = none).
	cJSON_AddStringToObject(cp, "kill_switch", r->conv_kill_switch);
	cJSON_AddStringToObject(cp, "note", r->conv_note);
	cJSON *arr = cJSON_AddArrayToObject(cp, "providers");
	for (uint32_t i = 0; i < r->conv_count && i < XRT_STATUS_MAX_CONV_PROVIDERS; i++) {
		cJSON_AddItemToArray(arr, u_status_conv_provider_to_cjson(&r->conv_providers[i]));
	}
}

/*!
 * Display dashboard phase 0 (ADR-051 `NO_PHYSICAL_SIZE`): count the screens
 * claimed at VERIFIED confidence and those among them that resolved to 0 m.
 * Returns the number missing metres; pure over @p r, so the check row, the
 * WARN lines and the JSON `warnings[]` can never disagree.
 */
static uint32_t
count_verified_without_metres(const struct cli_query_result *r, uint32_t *out_verified)
{
	uint32_t verified = 0;
	uint32_t missing = 0;
	for (uint32_t i = 0; r->screens_probed && i < r->screens.count && i < XRT_SCREEN_LIST_MAX; i++) {
		const struct xrt_screen *sc = &r->screens.screens[i];
		if (sc->confidence >= (uint32_t)XRT_DISPLAY_CLAIM_VERIFIED) {
			verified++;
		}
		if (cli_screen_verified_without_metres(sc)) {
			missing++;
		}
	}
	if (out_verified != NULL) {
		*out_verified = verified;
	}
	return missing;
}

//! The one-sentence `NO_PHYSICAL_SIZE` text for screen @p sc.
static void
no_physical_size_text(const struct xrt_screen *sc, char *out, size_t cap)
{
	snprintf(out, cap,
	         "Screen 0x%016llx ('%s') is claimed VERIFIED by '%s' but has no physical size from the plug-in "
	         "or EDID, so a window spanning it gets one view set for the whole window instead of one per screen.",
	         (unsigned long long)sc->id, or_q(sc->device_name), or_q(sc->plugin_id));
}

/*!
 * Build the ordered list of checks the self-test reports. Returns the count
 * and whether the overall verdict is PASS. A check is only meaningful up to
 * the first failure; later checks are reported as not-run (ok=false) only
 * when the run got far enough to evaluate them.
 */
static int
build_checks(const struct cli_query_result *r, struct check *out)
{
	int n = 0;
	struct check *c;

	c = &out[n++];
	c->name = "instance";
	c->ok = r->instance_ok;
	snprintf(c->detail, sizeof(c->detail), "%s", r->instance_ok ? "xrt_instance_create ok" : "creation failed");

	c = &out[n++];
	c->name = "system";
	c->ok = r->system_ok;
	snprintf(c->detail, sizeof(c->detail), "%s",
	         r->system_ok ? "system devices created" : "xrt_instance_create_system failed");

	c = &out[n++];
	c->name = "head_device";
	c->ok = r->head_ok;
	snprintf(c->detail, sizeof(c->detail), "%s", r->head_ok ? r->head_str : "no head/display device");

	c = &out[n++];
	c->name = "active_plugin";
	c->ok = r->plugin_ok;
	if (r->plugin_ok) {
		int used = snprintf(c->detail, sizeof(c->detail), "id='%s' name='%s' (ABI v%u)", or_q(r->plugin_id),
		                    or_q(r->plugin_name), (unsigned)r->plugin_abi_version);
		// N3b: say when a disabled higher-ranked plug-in was passed over.
		for (int i = 0; i < r->skipped_disabled_count && used > 0 && (size_t)used < sizeof(c->detail); i++) {
			used += snprintf(c->detail + used, sizeof(c->detail) - (size_t)used, "%s%s",
			                 i == 0 ? "; selected over disabled: " : ", ", r->skipped_disabled[i]);
		}
	} else {
		snprintf(c->detail, sizeof(c->detail), "%s", "no active vendor plug-in");
	}

	// #1212 — the check that stops a sim fallback reporting PASS. See
	// cli_query_fill() for why plugin_ok alone cannot express this.
	// ABSENCE NEVER FAILS: ok stays true when nothing better-ranked was
	// rejected, so hardware-free boxes and CI are unaffected.
	c = &out[n++];
	c->name = "vendor_dp";
	c->ok = !r->plugin_ok || r->vendor_dp_ok;
	snprintf(c->detail, sizeof(c->detail), "%s",
	         r->vendor_dp_note[0] != '\0' ? r->vendor_dp_note : "not evaluated");

	c = &out[n++];
	c->name = "display_info";
	c->ok = r->display_info_ok;
	snprintf(c->detail, sizeof(c->detail), "%s",
	         r->display_info_ok ? "get_display_info returned valid struct" : "get_display_info missing/false");

	// #1201 — this check PROVES the pixel dimensions against the display
	// mode the adapter is scanning out; it does not merely print them. It
	// FAILS on a mismatch, which is how a DPI-awareness regression (or any
	// other divergence) gets caught instead of laundered into a green PASS.
	// Absence of an authoritative mode never fails.
	c = &out[n++];
	c->name = "display_dims";
	c->ok = r->dims_ok;
	if (r->display_info_ok) {
		const struct xrt_plugin_display_info *i = &r->display_info;
		snprintf(c->detail, sizeof(c->detail), "%.4fm x %.4fm, %s", (double)i->display_width_m,
		         (double)i->display_height_m,
		         r->dims_note[0] != '\0' ? r->dims_note : "dimensions not evaluated");
	} else {
		snprintf(c->detail, sizeof(c->detail), "%s", "not evaluated");
	}

	// #1201 — the tool's own entitlement to the numbers above. FAILS when
	// Windows says this process is not per-monitor aware; "n/a" elsewhere.
	c = &out[n++];
	c->name = "dpi_awareness";
	c->ok = r->dpi_aware_ok;
	snprintf(c->detail, sizeof(c->detail), "process is %s%s", or_q(r->dpi_awareness),
	         r->dpi_aware_ok ? "" : " — Win32/GDI geometry is DPI-virtualised, panel dims cannot be trusted");

	// #224 / ADR-027 P4 — zone-caps probe. ABSENCE NEVER FAILS: ok stays
	// true for legacy plug-ins / no factory / non-Windows; only a
	// present-but-malformed caps struct fails (BAD_ZONE_CAPS).
	// ADR-043 — stereo camera slots. ABSENCE NEVER FAILS.
	c = &out[n++];
	c->name = "stereo_camera_caps";
	c->ok = !r->stereo_camera_malformed;
	snprintf(c->detail, sizeof(c->detail), "%s",
	         r->stereo_camera_note[0] != '\0' ? r->stereo_camera_note : "not evaluated");

	c = &out[n++];
	c->name = "zone_caps";
	c->ok = !r->zone_caps_malformed;
	snprintf(c->detail, sizeof(c->detail), "%s",
	         r->zone_probe_note[0] != '\0' ? r->zone_probe_note : "not evaluated");

	// ADR-042 — lift-caps probe (XR_DXR_lift). ABSENCE NEVER FAILS: modes 0
	// passes; only a present-but-malformed caps struct fails (BAD_LIFT_CAPS).
	c = &out[n++];
	c->name = "lift_caps";
	c->ok = !r->lift_caps_malformed;
	snprintf(c->detail, sizeof(c->detail), "%s",
	         r->lift_probe_note[0] != '\0' ? r->lift_probe_note : "not evaluated");

	// ADR-053 (#2006) — conversion providers. ABSENCE NEVER FAILS: no provider
	// registered, a declined probe or a loader reject pass; only a malformed
	// descriptor fails (BAD_CONVERSION, exit 13).
	c = &out[n++];
	c->name = "conversion_providers";
	c->ok = r->conv_bad_descriptors == 0;
	snprintf(c->detail, sizeof(c->detail), "%s", r->conv_note[0] != '\0' ? r->conv_note : "not evaluated");

	// ADR-034 / #823 — input-provider check. ABSENCE NEVER FAILS: ok
	// stays true with no provider registered, ForceQwerty set, every
	// provider declining, or the active provider's hardware unplugged.
	// A provider that IS present must yield left+right role devices —
	// and (#825 Tier 2) hand-tracking roles wherever a role device
	// advertises hand tracking.
	// #918 — GPU topology. INFORMATIONAL ONLY: this check is always ok, it
	// exists so `selftest` output carries the one verdict line that says
	// whether this box pays a cross-adapter present to reach the panel.
	c = &out[n++];
	c->name = "gpu_topology";
	c->ok = true;
	snprintf(c->detail, sizeof(c->detail), "%s", r->gpu_verdict[0] != '\0' ? r->gpu_verdict : "not evaluated");

	// #1234 - VK late-weave repaint reachability. INFORMATIONAL ONLY, for the
	// same reason gpu_topology is: the tier also depends on whether the driver
	// hands out a dedicated queue, which is decided at compositor create on a
	// real device and is invisible from here. A from-source build and CI's own
	// selftest gate both legitimately lack the registration, so failing on it
	// would break the very gate this check exists to sharpen.
	c = &out[n++];
	c->name = "vk_repaint_tier";
	c->ok = true;
	snprintf(c->detail, sizeof(c->detail), "%s", r->vk_layer_note[0] != '\0' ? r->vk_layer_note : "not evaluated");

	// The "can apps even reach us?" check. ABSENCE NEVER FAILS: an unset key
	// (CI, from-source dev boxes) is a PASS. FAILS only when the key is set
	// and points at a different runtime — the one condition under which every
	// other check here can be green while no app on the box loads DisplayXR.
	c = &out[n++];
	c->name = "active_runtime";
	c->ok = r->active_runtime_ok;
	snprintf(c->detail, sizeof(c->detail), "%s",
	         r->active_runtime_note[0] != '\0' ? r->active_runtime_note : "not evaluated");

	c = &out[n++];
	c->name = "input_providers";
	c->ok = !r->input_evaluated || (r->input_provider_active && r->input_left_ok && r->input_right_ok &&
	                                (!r->input_ht_expected_left || r->input_ht_left_ok) &&
	                                (!r->input_ht_expected_right || r->input_ht_right_ok));
	snprintf(c->detail, sizeof(c->detail), "%s", r->input_note[0] != '\0' ? r->input_note : "not evaluated");

	// ADR-034 Amendment 4 / #1380 -- the rig (navigation) role. ABSENCE
	// NEVER FAILS: with no navigation device in the system the row is "not
	// evaluated" and ok, because the runtime's own fly camera holding the
	// rig is the normal configuration, not a fault.
	c = &out[n++];
	c->name = "rig_role";
	c->ok = !r->rig_evaluated || (r->rig_role_ok && r->rig_moves_ok && r->rig_recenter_ok);
	snprintf(c->detail, sizeof(c->detail), "%s", r->rig_note[0] != '\0' ? r->rig_note : "not evaluated");

	// Display dashboard phase 0 (ADR-051): every VERIFIED claim has metres.
	// NON-FAILING: a 0 m screen is a warning (the per-segment view layout
	// refuses it, so a straddling window gets one view set), never an exit
	// code; the WARN lines and `warnings[]` carry the per-screen detail.
	{
		uint32_t verified = 0;
		const uint32_t missing = count_verified_without_metres(r, &verified);
		c = &out[n++];
		c->name = "verified_metres";
		c->ok = true;
		if (!r->screens_probed) {
			snprintf(c->detail, sizeof(c->detail), "%s", "not evaluated");
		} else if (missing > 0) {
			snprintf(c->detail, sizeof(c->detail),
			         "WARNING: %u of %u VERIFIED screen(s) have no physical size (NO_PHYSICAL_SIZE)",
			         missing, verified);
		} else {
			snprintf(c->detail, sizeof(c->detail), "%u VERIFIED screen(s), all with physical metres",
			         verified);
		}
	}

	// X11 window-placement quantum. INFORMATIONAL — always ok: a scaled
	// output is a user display setting, not a broken install, and failing
	// selftest on it would make CI and every HiDPI laptop red. The detail
	// line is the visible warning. Only present where the probe ran.
	if (r->x11_scale_ok) {
		c = &out[n++];
		c->name = "x11_placement";
		c->ok = true;
		snprintf(c->detail, sizeof(c->detail), "%s%s",
		         r->x11_scale.verdict.state == U_X11_SCALE_QUANTIZED ? "WARNING: " : "",
		         x11_snap_capability(r));
	}

	return n;
}

void
cli_query_print_selftest_text(const struct cli_query_result *r)
{
	P(" :: DisplayXR CLI self-test (headless, no compositor)\n");

	struct check checks[20];
	int n = build_checks(r, checks);
	for (int i = 0; i < n; i++) {
		P("%s: %s — %s\n", checks[i].ok ? "PASS" : "FAIL", checks[i].name, checks[i].detail);
	}

	// ADR-051 NO_PHYSICAL_SIZE: warnings only, never the exit code.
	for (uint32_t i = 0; r->screens_probed && i < r->screens.count && i < XRT_SCREEN_LIST_MAX; i++) {
		if (cli_screen_verified_without_metres(&r->screens.screens[i])) {
			char text[320];
			no_physical_size_text(&r->screens.screens[i], text, sizeof(text));
			P("WARN: NO_PHYSICAL_SIZE — %s\n", text);
		}
	}

	// Advisory, never the exit code: the layer is a third party's, and the fix is the user's.
	if (r->input_ultraleap_layer_warn) {
		P("WARN: ULTRALEAP_OPENXR_LAYER — %s\n", r->input_ultraleap_layer_note);
	}

	// ADR-045 Amendment 2026-11-22: a platform update notice warns, never fails.
	for_each_plugin_remedy(r, emit_remedy_text, NULL);

	// ADR-045: informational — never changes the verdict or the exit code.
	print_plugin_states_text(r);

	if (r->result_code == CLI_SELFTEST_PASS) {
		P(" :: SELF-TEST PASSED\n");
	} else {
		P(" :: SELF-TEST FAILED (rc=%d)\n", (int)r->result_code);
	}
}

cJSON *
cli_query_selftest_to_cjson(const struct cli_query_result *r)
{
	cJSON *root = cJSON_CreateObject();

	struct check checks[20];
	int n = build_checks(r, checks);
	cJSON *arr = cJSON_AddArrayToObject(root, "checks");
	for (int i = 0; i < n; i++) {
		cJSON *c = cJSON_CreateObject();
		cJSON_AddStringToObject(c, "name", checks[i].name);
		cJSON_AddBoolToObject(c, "ok", checks[i].ok);
		cJSON_AddStringToObject(c, "detail", checks[i].detail);
		cJSON_AddItemToArray(arr, c);
	}

	// ADR-051 warnings as data: {code, level, text}; never changes the verdict.
	cJSON *warnings = cJSON_AddArrayToObject(root, "warnings");
	for (uint32_t i = 0; r->screens_probed && i < r->screens.count && i < XRT_SCREEN_LIST_MAX; i++) {
		if (cli_screen_verified_without_metres(&r->screens.screens[i])) {
			char text[320];
			no_physical_size_text(&r->screens.screens[i], text, sizeof(text));
			cJSON *w = cJSON_CreateObject();
			cJSON_AddStringToObject(w, "code", "NO_PHYSICAL_SIZE");
			cJSON_AddStringToObject(w, "level", "warn");
			cJSON_AddStringToObject(w, "text", text);
			cJSON_AddItemToArray(warnings, w);
		}
	}
	if (r->input_ultraleap_layer_warn) {
		cJSON *w = cJSON_CreateObject();
		cJSON_AddStringToObject(w, "code", "ULTRALEAP_OPENXR_LAYER");
		cJSON_AddStringToObject(w, "level", "warn");
		cJSON_AddStringToObject(w, "text", r->input_ultraleap_layer_note);
		cJSON_AddItemToArray(warnings, w);
	}
	for_each_plugin_remedy(r, emit_remedy_json, warnings);

	cJSON_AddStringToObject(root, "dpi_awareness", r->dpi_awareness);
	add_plugin_states_json(root, r);
	// N3b: the display-processor selection as data — which plug-in is
	// active and which better-ranked ones discovery skipped because they are
	// DISABLED (user / machine Enabled=0, manifest "enabled": false, or a
	// disabled PreferredPlugin). Why THIS one is active; never a failure.
	{
		cJSON *dp = cJSON_AddObjectToObject(root, "display_processor");
		cJSON_AddBoolToObject(dp, "active", r->plugin_ok);
		// The REGISTRATION id of the winning row (what `Enabled` /
		// `PreferredPlugin` name); `plugin.id` elsewhere is iface->id.
		cJSON_AddStringToObject(dp, "active_id", r->plugin_ok ? r->active_row_id : "");
		cJSON *sk = cJSON_AddArrayToObject(dp, "skipped_disabled");
		for (int i = 0; i < r->skipped_disabled_count; i++) {
			cJSON_AddItemToArray(sk, cJSON_CreateString(r->skipped_disabled[i]));
		}
	}
	add_conversion_providers_json(root, r);
	// ADR-054 N4: the input-provider loader's view, as data — what was
	// registered, what was enabled, who claimed, and how many could not be
	// dispatched — so the per-class conformance gate reads a field, not a
	// detail string. Same shape as `info --json`'s object, minus the roles.
	{
		cJSON *ip = cJSON_AddObjectToObject(root, "input_providers");
		cJSON_AddNumberToObject(ip, "registered", (double)r->input_provider_count);
		cJSON_AddNumberToObject(ip, "enabled", (double)r->input_enabled_count);
		cJSON_AddNumberToObject(ip, "scan_declined", (double)r->input_scan_declined);
		cJSON_AddNumberToObject(ip, "scan_failed", (double)r->input_scan_failed);
		cJSON_AddNumberToObject(ip, "scan_untrusted", (double)r->input_scan_untrusted);
		cJSON_AddBoolToObject(ip, "force_qwerty", r->input_force_qwerty);
		add_input_emulated_json(ip, r); // N7: {value, source} + the device list
		cJSON_AddBoolToObject(ip, "active", r->input_provider_active);
		cJSON_AddStringToObject(ip, "active_id", r->input_provider_id);
		// N3b: registration ids of the resident rows, priority order —
		// index 0 is the PreferredPlugin row when one is set and claimed.
		cJSON *rk = cJSON_AddArrayToObject(ip, "ranked");
		for (int i = 0; i < r->input_ranked_count; i++) {
			cJSON_AddItemToArray(rk, cJSON_CreateString(r->input_ranked[i]));
		}
		cJSON_AddBoolToObject(ip, "hardware_present", r->input_provider_present);
		cJSON_AddBoolToObject(ip, "evaluated", r->input_evaluated);
		cJSON_AddStringToObject(ip, "note", r->input_note[0] != '\0' ? r->input_note : "not evaluated");
	}
	// ADR-054 N6 Part 2: the viewer-tracking class, as data (the N4 conformance
	// cells read these fields; a provider in standby is not a fault).
	add_tracking_providers_json(root, r);
	cJSON_AddStringToObject(root, "verdict", r->result_code == CLI_SELFTEST_PASS ? "PASS" : "FAIL");
	cJSON_AddNumberToObject(root, "result_code", (double)r->result_code);

	return root;
}

void
cli_query_print_selftest_json(const struct cli_query_result *r)
{
	cJSON *root = cli_query_selftest_to_cjson(r);
	char *out = cJSON_Print(root);
	if (out != NULL) {
		printf("%s\n", out);
		cJSON_free(out);
	}
	cJSON_Delete(root);
}
