// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Warning derivation + JSON / text serialisation of the display status
 *         snapshot (ADR-051, design `docs/roadmap/display-dashboard.md` §3/§4/§7).
 * @ingroup aux_util
 */

#include "util/u_status_snapshot.h"

#include "xrt/xrt_instance.h" // enum xrt_client_class
#include "xrt/xrt_plugin.h"   // enum xrt_display_claim_confidence, xrt_plugin_platform_state
#include "xrt/xrt_conversion_plugin.h" // XRT_CONV_STATE_* / _FAIL_* / _LICENCE_* (ADR-053 rows)

#include <cjson/cJSON.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>


/*
 *
 * Enum spellings.
 *
 */

const char *
u_status_source_str(enum xrt_status_source s)
{
	return s == XRT_STATUS_SOURCE_SERVICE ? "service" : "headless";
}

const char *
u_status_desktop_source_str(uint32_t source)
{
	switch (source) {
	case XRT_STATUS_DESKTOP_SOURCE_WINDOW_SYSTEM: return "window_system";
	case XRT_STATUS_DESKTOP_SOURCE_COMPOSITOR: return "compositor";
	default: return "unknown";
	}
}

const char *
u_status_tracking_str(enum xrt_status_tracking t)
{
	switch (t) {
	case XRT_STATUS_TRACKING_TRACKING: return "TRACKING";
	case XRT_STATUS_TRACKING_NOT_TRACKING: return "NOT_TRACKING";
	case XRT_STATUS_TRACKING_NO_DP: return "NO_DP";
	default: return "UNKNOWN";
	}
}

const char *
u_status_presenter_str(enum xrt_status_presenter p)
{
	switch (p) {
	case XRT_STATUS_PRESENTER_APP_HWND: return "APP_HWND";
	case XRT_STATUS_PRESENTER_CLIENT_TEXTURE: return "CLIENT_TEXTURE";
	case XRT_STATUS_PRESENTER_SERVICE_WINDOW: return "SERVICE_WINDOW";
	case XRT_STATUS_PRESENTER_SELF: return "SELF";
	default: return "NONE";
	}
}

const char *
u_status_lease_str(enum xrt_status_lease l)
{
	switch (l) {
	case XRT_STATUS_LEASE_CONTROLLER: return "controller";
	case XRT_STATUS_LEASE_SLOT: return "slot";
	default: return "none";
	}
}

const char *
u_status_level_str(enum xrt_status_level l)
{
	switch (l) {
	case XRT_STATUS_LEVEL_WARN: return "warn";
	case XRT_STATUS_LEVEL_CRITICAL: return "critical";
	default: return "info";
	}
}

const char *
u_status_vendor_tracker_str(enum xrt_status_vendor_tracker t)
{
	switch (t) {
	case XRT_STATUS_VENDOR_TRACKER_NONE: return "NONE";
	case XRT_STATUS_VENDOR_TRACKER_OFF: return "OFF";
	case XRT_STATUS_VENDOR_TRACKER_STARTING: return "STARTING";
	case XRT_STATUS_VENDOR_TRACKER_RUNNING: return "RUNNING";
	case XRT_STATUS_VENDOR_TRACKER_DOWN: return "DOWN";
	case XRT_STATUS_VENDOR_TRACKER_UNSUPPORTED: return "UNSUPPORTED";
	default: return "UNKNOWN";
	}
}

const char *
u_status_vendor_lens_str(enum xrt_status_vendor_lens l)
{
	switch (l) {
	case XRT_STATUS_VENDOR_LENS_2D: return "2D";
	case XRT_STATUS_VENDOR_LENS_3D: return "3D";
	default: return "UNKNOWN";
	}
}

const char *
u_status_mm_source_str(enum xrt_status_mm_source s)
{
	switch (s) {
	case XRT_STATUS_MM_SOURCE_EDID: return "edid";
	case XRT_STATUS_MM_SOURCE_PLUGIN: return "plugin";
	default: return "none";
	}
}

const char *
u_status_layout_source_str(uint32_t src)
{
	// SYSTEM is the active plug-in's own get_display_info as applied to the
	// system, so to a reader it is "the plug-in said so", like PLUGIN_MONITOR.
	switch (src) {
	case XRT_SCREEN_INFO_SOURCE_SYSTEM:
	case XRT_SCREEN_INFO_SOURCE_PLUGIN_MONITOR: return "plugin";
	case XRT_SCREEN_INFO_SOURCE_DERIVED: return "derived";
	default: return "none";
	}
}

const char *
u_status_dp_api_str(enum xrt_status_dp_api a)
{
	switch (a) {
	case XRT_STATUS_DP_API_D3D11: return "d3d11";
	case XRT_STATUS_DP_API_D3D12: return "d3d12";
	case XRT_STATUS_DP_API_VK: return "vk";
	case XRT_STATUS_DP_API_GL: return "gl";
	case XRT_STATUS_DP_API_METAL: return "metal";
	default: return "?";
	}
}

const char *
u_status_dp_kind_str(enum xrt_status_dp_kind k)
{
	return k == XRT_STATUS_DP_KIND_SEGMENT ? "segment" : "primary";
}

const char *
u_status_dp_backend_str(enum xrt_status_dp_backend b)
{
	switch (b) {
	case XRT_STATUS_DP_BACKEND_DEGRADED: return "DEGRADED";
	case XRT_STATUS_DP_BACKEND_STALE: return "STALE";
	default: return "OK";
	}
}

const char *
u_status_eye_source_str(enum xrt_status_eye_source e)
{
	switch (e) {
	case XRT_STATUS_EYE_SOURCE_DP: return "DP";
	case XRT_STATUS_EYE_SOURCE_PRIMARY: return "PRIMARY";
	default: return "NONE";
	}
}

const char *
u_status_confidence_str(uint32_t c)
{
	switch (c) {
	case 0: return "NONE";
	case (uint32_t)XRT_DISPLAY_CLAIM_FALLBACK: return "FALLBACK";
	case (uint32_t)XRT_DISPLAY_CLAIM_EDID: return "EDID";
	case (uint32_t)XRT_DISPLAY_CLAIM_VERIFIED: return "VERIFIED";
	default: return "UNKNOWN";
	}
}

const char *
u_status_pref_source_str(enum xrt_status_pref_source s)
{
	switch (s) {
	case XRT_STATUS_PREF_SOURCE_ENV: return "env";
	case XRT_STATUS_PREF_SOURCE_USER: return "user";
	case XRT_STATUS_PREF_SOURCE_MACHINE: return "machine";
	case XRT_STATUS_PREF_SOURCE_NONE:
	default: return NULL;
	}
}

const char *
u_status_apply_str(enum xrt_status_apply a)
{
	return a == XRT_STATUS_APPLY_NEXT_SESSION ? "next-session" : "live";
}

const char *
u_status_mode_3d_source_str(uint32_t source)
{
	switch (source) {
	case XRT_STATUS_MODE_3D_SOURCE_DRIVER_DEFAULT: return "driver_default";
	case XRT_STATUS_MODE_3D_SOURCE_USER: return "user";
	case XRT_STATUS_MODE_3D_SOURCE_MACHINE: return "machine";
	case XRT_STATUS_MODE_3D_SOURCE_RUNTIME_DEFAULT:
	default: return "runtime_default";
	}
}

const char *
u_status_mode_3d_applies_str(uint32_t applies)
{
	switch (applies) {
	case XRT_STATUS_MODE_3D_APPLIES_RESTART_APP: return "restart_app";
	case XRT_STATUS_MODE_3D_APPLIES_NOT_SUPPORTED: return "not_supported";
	case XRT_STATUS_MODE_3D_APPLIES_NOW:
	default: return "now";
	}
}

void
u_status_mode_3d_mark_active(struct xrt_status_mode_3d *m3)
{
	if (m3 == NULL || !m3->valid) {
		return;
	}
	for (uint32_t i = 0; i < m3->choice_count && i < XRT_STATUS_MAX_MODE_3D_CHOICES; i++) {
		struct xrt_status_mode_3d_choice *c = &m3->choices[i];
		if (m3->active[0] != '\0' && strcmp(c->name, m3->active) == 0) {
			c->applies = XRT_STATUS_MODE_3D_APPLIES_NOW;
			c->reason[0] = '\0';
		} else if (c->applies == XRT_STATUS_MODE_3D_APPLIES_NOW && c->views > 2 && c->reason[0] == '\0') {
			(void)snprintf(c->reason, sizeof(c->reason), "%u views: stereo apps show 2D", c->views);
		}
	}
}

bool
u_status_mode_3d_driver_differs(const struct xrt_status_screen *sc)
{
	if (sc == NULL || !sc->roles.runtime_default || !sc->mode_3d.valid) {
		return false;
	}
	const char *table = sc->mode_3d.driver;
	const char *weaver = sc->claim.plugin_id;
	return table[0] != '\0' && weaver[0] != '\0' && strcmp(table, weaver) != 0;
}

bool
u_status_mode_3d_note_driver(struct xrt_status_screen *sc)
{
	if (!u_status_mode_3d_driver_differs(sc)) {
		return false;
	}
	struct xrt_status_mode_3d *m3 = &sc->mode_3d;
	(void)snprintf(m3->reason, sizeof(m3->reason),
	               "its 3D modes are those of the head display driver '%.31s'; '%.31s' only weaves it", m3->driver,
	               sc->claim.plugin_id);
	return true;
}

cJSON *
u_status_mode_3d_to_cjson(const struct xrt_status_mode_3d *m3)
{
	if (m3 == NULL || (!m3->valid && m3->setting[0] == '\0')) {
		return cJSON_CreateNull();
	}
	cJSON *mo = cJSON_CreateObject();
	if (m3->valid && m3->active[0] != '\0') {
		cJSON_AddStringToObject(mo, "active", m3->active);
	} else {
		cJSON_AddNullToObject(mo, "active");
	}
	if (m3->setting[0] != '\0') {
		cJSON_AddStringToObject(mo, "setting", m3->setting);
	} else {
		cJSON_AddNullToObject(mo, "setting");
	}
	cJSON_AddStringToObject(mo, "source", u_status_mode_3d_source_str(m3->source));
	if (m3->reason[0] != '\0') {
		cJSON_AddStringToObject(mo, "reason", m3->reason);
	} else {
		cJSON_AddNullToObject(mo, "reason");
	}
	if (m3->driver[0] != '\0') {
		cJSON_AddStringToObject(mo, "driver", m3->driver);
	} else {
		cJSON_AddNullToObject(mo, "driver");
	}
	cJSON *ch = cJSON_AddArrayToObject(mo, "choices");
	for (uint32_t i = 0; m3->valid && i < m3->choice_count && i < XRT_STATUS_MAX_MODE_3D_CHOICES; i++) {
		const struct xrt_status_mode_3d_choice *c = &m3->choices[i];
		cJSON *co = cJSON_CreateObject();
		cJSON_AddStringToObject(co, "name", c->name);
		cJSON_AddStringToObject(co, "label", c->label);
		cJSON_AddNumberToObject(co, "views", (double)c->views);
		cJSON_AddBoolToObject(co, "tracked", c->tracked);
		cJSON_AddBoolToObject(co, "passthrough", c->passthrough);
		cJSON_AddStringToObject(co, "applies", u_status_mode_3d_applies_str(c->applies));
		if (c->reason[0] != '\0') {
			cJSON_AddStringToObject(co, "reason", c->reason);
		} else {
			cJSON_AddNullToObject(co, "reason");
		}
		cJSON_AddItemToArray(ch, co);
	}
	return mo;
}

const char *
u_status_platform_state_str(uint32_t state)
{
	switch (state) {
	case XRT_PLUGIN_PLATFORM_STATE_READY: return "READY";
	case XRT_PLUGIN_PLATFORM_STATE_PLATFORM_ABSENT: return "PLATFORM_ABSENT";
	case XRT_PLUGIN_PLATFORM_STATE_PLATFORM_NOT_RUNNING: return "PLATFORM_NOT_RUNNING";
	case XRT_PLUGIN_PLATFORM_STATE_NO_DISPLAY: return "NO_DISPLAY";
	case XRT_PLUGIN_PLATFORM_STATE_INCOMPATIBLE: return "INCOMPATIBLE";
	default: return "UNKNOWN";
	}
}

const char *
u_status_client_class_str(uint32_t client_class, bool verified)
{
	if (!verified) {
		return "UNVERIFIED";
	}
	switch (client_class) {
	case XRT_CLIENT_CLASS_APP: return "APP";
	case XRT_CLIENT_CLASS_CONTROLLER: return "CONTROLLER";
	case XRT_CLIENT_CLASS_PRESENT_OWNER: return "PRESENT_OWNER";
	case XRT_CLIENT_CLASS_RELAY: return "RELAY";
	case XRT_CLIENT_CLASS_PROVIDER_HOST: return "PROVIDER_HOST";
	case XRT_CLIENT_CLASS_DIAG: return "DIAG";
	case XRT_CLIENT_CLASS_CAMERA_CONSUMER: return "CAMERA_CONSUMER";
	default: return "?";
	}
}

const char *
u_status_conv_hosting_str(enum xrt_status_conv_hosting h)
{
	switch (h) {
	case XRT_STATUS_CONV_HOSTING_IN_SERVICE: return "in_service";
	case XRT_STATUS_CONV_HOSTING_SATELLITE: return "satellite";
	case XRT_STATUS_CONV_HOSTING_ANDROID_SERVICE: return "android_service";
	default: return "unknown";
	}
}

const char *
u_status_conv_licence_str(uint32_t licence_class)
{
	switch (licence_class) {
	case XRT_CONV_LICENCE_UNKNOWN: return "UNKNOWN";
	case XRT_CONV_LICENCE_PERMISSIVE: return "PERMISSIVE";
	case XRT_CONV_LICENCE_COMMERCIAL: return "COMMERCIAL";
	case XRT_CONV_LICENCE_RESEARCH_ONLY: return "RESEARCH_ONLY";
	default: return "INVALID";
	}
}


/*
 *
 * Warnings (§4).
 *
 */

bool
u_status_warning_push(struct xrt_status_warning *arr,
                      uint32_t *count,
                      uint32_t cap,
                      const char *code,
                      enum xrt_status_level level,
                      const char *text)
{
	if (*count >= cap) {
		return false;
	}
	struct xrt_status_warning *w = &arr[(*count)++];
	memset(w, 0, sizeof(*w));
	(void)snprintf(w->code, sizeof(w->code), "%s", code);
	w->level = level;
	(void)snprintf(w->text, sizeof(w->text), "%s", text != NULL ? text : "");
	return true;
}

static void
screen_warn(struct xrt_status_screen *s, const char *code, enum xrt_status_level level, const char *text)
{
	(void)u_status_warning_push(s->warnings, &s->warning_count, XRT_STATUS_MAX_WARNINGS, code, level, text);
}

static const struct xrt_status_plugin *
find_plugin(const struct xrt_status_snapshot *snap, const char *id)
{
	if (id == NULL || id[0] == '\0') {
		return NULL;
	}
	for (uint32_t i = 0; i < snap->plugin_count && i < XRT_STATUS_MAX_PLUGINS; i++) {
		if (strcmp(snap->plugins[i].id, id) == 0) {
			return &snap->plugins[i];
		}
	}
	return NULL;
}

//! A load outcome that is a failure (the loader's spellings), not a choice.
static bool
load_is_failure(const char *load)
{
	static const char *const ok[] = {"", "ACTIVE", "LOADED", "DECLINED", "NOT_ATTEMPTED"};
	for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
		if (strcmp(load, ok[i]) == 0) {
			return false;
		}
	}
	return true;
}

//! A platform state the plug-in reported and that is not READY (UNKNOWN = not reported, never a warning).
static bool
platform_not_ready(uint32_t state)
{
	return state != XRT_PLUGIN_PLATFORM_STATE_UNKNOWN && state != XRT_PLUGIN_PLATFORM_STATE_READY;
}

/*!
 * The runtime cannot know whether a monitor is 3D-capable (phase 3's vendor
 * cell will). The proxy for "a 3D-capable monitor got only the fallback": a
 * registered VENDOR plug-in is unhealthy (failed to load, or reports a
 * platform state other than READY), so the fallback claim is the vendor's
 * absence and not the normal claim of a plain 2D monitor.
 */
static bool
vendor_plugin_unhealthy(const struct xrt_status_snapshot *snap)
{
	for (uint32_t i = 0; i < snap->plugin_count && i < XRT_STATUS_MAX_PLUGINS; i++) {
		const struct xrt_status_plugin *p = &snap->plugins[i];
		if (p->fallback) {
			continue;
		}
		if (load_is_failure(p->load) || platform_not_ready(p->platform_state)) {
			return true;
		}
	}
	return false;
}

static void
plugin_not_ready_text(const struct xrt_status_plugin *p, char *out, size_t cap)
{
	if (p->hint[0] != '\0') {
		(void)snprintf(out, cap, "%s", p->hint); // the plug-in's hint, verbatim
	} else {
		(void)snprintf(out, cap, "Plug-in '%s' reports %s: start or repair its platform.", p->id,
		               u_status_platform_state_str(p->platform_state));
	}
}

//! Provider id of a conversion task row ("?" when the index is out of range).
static const char *
conv_task_provider_id(const struct xrt_status_snapshot *snap, const struct xrt_status_conv_task *t)
{
	if (t->provider < snap->conv_provider_count && t->provider < XRT_STATUS_MAX_CONV_PROVIDERS) {
		return snap->conv_providers[t->provider].id;
	}
	return t->composed ? "composed" : "?";
}

/*!
 * ADR-053 conversion warnings (system level; at most one per code, naming the
 * first offender so the 8-slot array is never flooded by one bad provider).
 */
static void
conv_warnings_derive(struct xrt_status_snapshot *snap)
{
	const uint32_t nt =
	    snap->conv_task_count < XRT_STATUS_MAX_CONV_TASKS ? snap->conv_task_count : XRT_STATUS_MAX_CONV_TASKS;
	char text[XRT_STATUS_TEXT_MAX];

	// CONV_CRASH_LOOP — a capability cut off after 5 abnormal host exits in 10 min.
	for (uint32_t i = 0; i < nt; i++) {
		const struct xrt_status_conv_task *t = &snap->conv_tasks[i];
		if (t->state == XRT_CONV_STATE_FAILED && t->reason == XRT_CONV_FAIL_CRASH_LOOP) {
			(void)snprintf(text, sizeof(text),
			               "Conversion provider %s keeps crashing and is cut off for 30 min: update or "
			               "disable it.",
			               conv_task_provider_id(snap, t));
			(void)u_status_warning_push(snap->warnings, &snap->warning_count, XRT_STATUS_MAX_WARNINGS,
			                            U_STATUS_W_CONV_CRASH_LOOP, XRT_STATUS_LEVEL_CRITICAL, text);
			break;
		}
	}

	// CONV_RESEARCH_MODEL_ENABLED — a selected row whose model is not cleared for
	// commercial use. A RESEARCH_ONLY model always warns. An UNKNOWN licence
	// warns only when AllowResearchOnly is actually on: without it the gate
	// treats UNKNOWN as research-only and drops it, so a "selected" UNKNOWN
	// row with the setting off is a row nothing settled yet (a headless
	// describe with no model loaded), not a research model in use. The text
	// names the setting only when the row says it is on. The grandfathered
	// dp-lift adapter (and a user-installed model) is exempt and never warns.
	for (uint32_t i = 0; i < nt; i++) {
		const struct xrt_status_conv_task *t = &snap->conv_tasks[i];
		if (!t->selected) {
			continue;
		}
		const bool have_provider =
		    t->provider < snap->conv_provider_count && t->provider < XRT_STATUS_MAX_CONV_PROVIDERS;
		const struct xrt_status_conv_provider *p = have_provider ? &snap->conv_providers[t->provider] : NULL;
		if (p != NULL && p->licence_exempt) {
			continue;
		}
		const bool opt_in = p != NULL && p->research_opt_in;
		const bool research = t->licence_class == XRT_CONV_LICENCE_RESEARCH_ONLY;
		const bool unknown = t->licence_class == XRT_CONV_LICENCE_UNKNOWN;
		if (!research && !(unknown && opt_in)) {
			continue;
		}
		(void)snprintf(text, sizeof(text), "%s is served by a %s model (%s)%s", t->task_name,
		               research ? "research-only" : "licence-undeclared", conv_task_provider_id(snap, t),
		               opt_in ? ": AllowResearchOnly is on." : ".");
		(void)u_status_warning_push(snap->warnings, &snap->warning_count, XRT_STATUS_MAX_WARNINGS,
		                            U_STATUS_W_CONV_RESEARCH_MODEL_ENABLED, XRT_STATUS_LEVEL_WARN, text);
		break;
	}

	// CONV_TASK_UNSERVED — a task had ordered candidates but none is selectable.
	for (uint32_t i = 0; i < nt; i++) {
		const uint32_t task = snap->conv_tasks[i].task;
		bool first = true; // only evaluate a task at its first row
		for (uint32_t k = 0; k < i; k++) {
			first &= snap->conv_tasks[k].task != task;
		}
		if (!first) {
			continue;
		}
		bool ordered = false, selected = false;
		for (uint32_t k = i; k < nt; k++) {
			const struct xrt_status_conv_task *t = &snap->conv_tasks[k];
			if (t->task != task) {
				continue;
			}
			ordered |= t->order != XRT_STATUS_CONV_NOT_ORDERED;
			selected |= t->selected;
		}
		if (ordered && !selected) {
			(void)snprintf(text, sizeof(text),
			               "No conversion provider can serve %s now: every candidate failed or is absent.",
			               snap->conv_tasks[i].task_name);
			(void)u_status_warning_push(snap->warnings, &snap->warning_count, XRT_STATUS_MAX_WARNINGS,
			                            U_STATUS_W_CONV_TASK_UNSERVED, XRT_STATUS_LEVEL_WARN, text);
			break;
		}
	}

	// CONV_CPU_STAGING — a live stream copies through the CPU (service only).
	for (uint32_t i = 0; i < nt; i++) {
		const struct xrt_status_conv_task *t = &snap->conv_tasks[i];
		if (t->cpu_staging) {
			(void)snprintf(text, sizeof(text),
			               "A %s stream on %s uses CPU staging (no GPU-shared import): expect more latency.",
			               t->task_name, conv_task_provider_id(snap, t));
			(void)u_status_warning_push(snap->warnings, &snap->warning_count, XRT_STATUS_MAX_WARNINGS,
			                            U_STATUS_W_CONV_CPU_STAGING, XRT_STATUS_LEVEL_INFO, text);
			break;
		}
	}
}

void
u_status_native_resolve(struct xrt_status_native *n,
                        uint32_t mode_w,
                        uint32_t mode_h,
                        uint32_t preferred_w,
                        uint32_t preferred_h,
                        uint32_t desktop_w,
                        uint32_t desktop_h)
{
	n->current_width = 0;
	n->current_height = 0;
	if (preferred_w > 0 && preferred_h > 0) {
		n->basis = XRT_STATUS_NATIVE_BASIS_COMPOSITOR;
		n->width = preferred_w;
		n->height = preferred_h;
		n->current_width = mode_w;
		n->current_height = mode_h;
		n->is_native = mode_w == preferred_w && mode_h == preferred_h;
		return;
	}
	n->basis = XRT_STATUS_NATIVE_BASIS_DESKTOP;
	n->width = mode_w;
	n->height = mode_h;
	n->is_native = mode_w > 0 && mode_h > 0 && mode_w == desktop_w && mode_h == desktop_h;
}

void
u_status_native_resolve_backing(
    struct xrt_status_native *n, uint32_t backing_w, uint32_t backing_h, uint32_t panel_w, uint32_t panel_h)
{
	// Panel grid unknown: the native mode is unknown (0x0, never warns) —
	// NOT the backing compared against the point rect, which is the 2x Retina
	// false positive this basis exists to avoid.
	u_status_native_resolve(n, backing_w, backing_h, panel_w, panel_h, 0, 0);
	n->basis = XRT_STATUS_NATIVE_BASIS_BACKING;
	if (panel_w == 0 || panel_h == 0) {
		n->width = 0;
		n->height = 0;
		n->is_native = false;
		n->current_width = backing_w;
		n->current_height = backing_h;
	}
}

void
u_status_physical_pick(uint32_t confidence,
                       float plugin_w_m,
                       float plugin_h_m,
                       uint32_t edid_w_mm,
                       uint32_t edid_h_mm,
                       struct xrt_status_physical *out)
{
	memset(out, 0, sizeof(*out));
	const bool have_plugin = plugin_w_m > 0.0f && plugin_h_m > 0.0f;
	const bool have_edid = edid_w_mm > 0 && edid_h_mm > 0;
	// Plug-in mm win only under an EDID or VERIFIED claim.
	if (have_plugin && (confidence >= (uint32_t)XRT_DISPLAY_CLAIM_EDID || !have_edid)) {
		out->width_mm = (uint32_t)lroundf(plugin_w_m * 1000.0f);
		out->height_mm = (uint32_t)lroundf(plugin_h_m * 1000.0f);
		out->source = XRT_STATUS_MM_SOURCE_PLUGIN;
	} else if (have_edid) {
		out->width_mm = edid_w_mm;
		out->height_mm = edid_h_mm;
		out->source = XRT_STATUS_MM_SOURCE_EDID;
	}
}

void
u_status_warnings_derive(struct xrt_status_snapshot *snap)
{
	if (snap == NULL) {
		return;
	}
	snap->warning_count = 0;
	memset(snap->warnings, 0, sizeof(snap->warnings));

	const bool vendor_unhealthy = vendor_plugin_unhealthy(snap);
	const uint32_t nscreens =
	    snap->screen_count < XRT_STATUS_MAX_SCREENS ? snap->screen_count : XRT_STATUS_MAX_SCREENS;
	const uint32_t nclients =
	    snap->client_count < XRT_STATUS_MAX_CLIENTS ? snap->client_count : XRT_STATUS_MAX_CLIENTS;

	for (uint32_t i = 0; i < nscreens; i++) {
		struct xrt_status_screen *s = &snap->screens[i];
		s->warning_count = 0;
		memset(s->warnings, 0, sizeof(s->warnings));
		char text[XRT_STATUS_TEXT_MAX];
		const bool claimed = s->claim.plugin_id[0] != '\0';

		// NOT_NATIVE — only when the native mode is KNOWN; unknown never warns.
		// Compositor / backing basis (desktop Linux, macOS): the current mode
		// is not the preferred (panel-native) one, both device pixels.
		// Otherwise: the desktop rect is not the native mode.
		const bool native_known = s->native.width > 0 && s->native.height > 0;
		bool not_native = false;
		uint32_t now_w = s->desktop.width, now_h = s->desktop.height;
		const bool backing = s->native.basis == XRT_STATUS_NATIVE_BASIS_BACKING;
		if (s->native.basis == XRT_STATUS_NATIVE_BASIS_COMPOSITOR || backing) {
			now_w = s->native.current_width;
			now_h = s->native.current_height;
			not_native = native_known && now_w > 0 && now_h > 0 && !s->native.is_native;
		} else {
			not_native = native_known && now_w > 0 && now_h > 0 &&
			             (now_w != s->native.width || now_h != s->native.height);
		}
		if (claimed && not_native && backing) {
			// macOS renders a scaled resolution into a backing store of
			// another size and resamples it onto the panel; the fix is the
			// tile System Settings > Displays labels "Default", not a size to
			// type. Kept under XRT_STATUS_TEXT_MAX (128) at 4-digit sizes.
			const bool larger = (uint64_t)now_w * now_h > (uint64_t)s->native.width * s->native.height;
			(void)snprintf(
			    text, sizeof(text),
			    "macOS 'Displays' is set to a scaled resolution (rendered %ux%u, %s to the %ux%u "
			    "panel): choose Default.",
			    now_w, now_h, larger ? "downsampled" : "upsampled", s->native.width, s->native.height);
			screen_warn(s, U_STATUS_W_NOT_NATIVE, XRT_STATUS_LEVEL_CRITICAL, text);
		} else if (claimed && not_native) {
			(void)snprintf(
			    text, sizeof(text),
			    "Set this screen to its native %ux%u (now %ux%u): a 3D panel weaves correctly only "
			    "at native resolution.",
			    s->native.width, s->native.height, now_w, now_h);
			screen_warn(s, U_STATUS_W_NOT_NATIVE, XRT_STATUS_LEVEL_CRITICAL, text);
		}

		// PLUGIN_NOT_READY — the claiming plug-in reported a non-READY platform state.
		const struct xrt_status_plugin *owner = find_plugin(snap, s->claim.plugin_id);
		if (owner != NULL && platform_not_ready(owner->platform_state)) {
			plugin_not_ready_text(owner, text, sizeof(text));
			screen_warn(s, U_STATUS_W_PLUGIN_NOT_READY, XRT_STATUS_LEVEL_CRITICAL, text);
		}

		// CLAIM_FALLBACK / CLAIM_EDID_ONLY.
		if (s->claim.confidence == (uint32_t)XRT_DISPLAY_CLAIM_FALLBACK && vendor_unhealthy) {
			(void)snprintf(text, sizeof(text),
			               "Only the fallback '%s' claims this screen: check that the vendor plug-in is "
			               "installed and its platform is running.",
			               s->claim.plugin_id);
			screen_warn(s, U_STATUS_W_CLAIM_FALLBACK, XRT_STATUS_LEVEL_WARN, text);
		} else if (s->claim.confidence == (uint32_t)XRT_DISPLAY_CLAIM_EDID) {
			screen_warn(s, U_STATUS_W_CLAIM_EDID_ONLY, XRT_STATUS_LEVEL_INFO,
			            "Claimed by EDID identity, not verified by the vendor: check that the vendor "
			            "platform sees this display.");
		}

		// CLAIM_FORCED — a per-screen preference picked this screen's plug-in
		// (display dashboard phase 7): not a fault, but the dashboard shows it.
		if (claimed && s->claim.forced) {
			const char *src = u_status_pref_source_str(s->claim.preferred_source);
			(void)snprintf(text, sizeof(text), "Plug-in forced by a per-screen preference (%s)",
			               src != NULL ? src : "unknown");
			screen_warn(s, U_STATUS_W_CLAIM_FORCED, XRT_STATUS_LEVEL_INFO, text);
		}

		// DESKTOP_ORIGIN_UNKNOWN / DESKTOP_FROM_COMPOSITOR — the 2026-11-30
		// trap: a service whose environment lost DISPLAY / WAYLAND_DISPLAY has
		// no X11 desktop to place the panel on. Unresolved, the origin is a
		// plug-in's (0, 0) and every window weaves at the wrong offset; read
		// from the compositor it is right, but the environment wants fixing.
		// Kept under XRT_STATUS_TEXT_MAX (128).
		if (claimed && s->desktop.source == XRT_STATUS_DESKTOP_SOURCE_UNKNOWN) {
			screen_warn(s, U_STATUS_W_DESKTOP_ORIGIN_UNKNOWN, XRT_STATUS_LEVEL_CRITICAL,
			            "Desktop position unknown (no DISPLAY?): systemctl --user import-environment "
			            "DISPLAY WAYLAND_DISPLAY, then restart the service.");
		} else if (claimed && s->desktop.source == XRT_STATUS_DESKTOP_SOURCE_COMPOSITOR) {
			screen_warn(s, U_STATUS_W_DESKTOP_FROM_COMPOSITOR, XRT_STATUS_LEVEL_WARN,
			            "Position from Mutter (no X11 display in the env): systemctl --user "
			            "import-environment DISPLAY WAYLAND_DISPLAY, then restart.");
		}

		// NO_PHYSICAL_SIZE — the 0 m trap, for a screen a DP can be made for.
		if (claimed && s->physical.source == XRT_STATUS_MM_SOURCE_NONE &&
		    !(s->layout.width_m > 0.0f && s->layout.height_m > 0.0f)) {
			screen_warn(
			    s, U_STATUS_W_NO_PHYSICAL_SIZE, XRT_STATUS_LEVEL_WARN,
			    "No physical size from the plug-in or EDID: a window on this screen gets one view set "
			    "for the whole window.");
		}

		// SEGMENT_FLAT_2D — a live window has a segment on this screen with no DP.
		bool flat = false;
		for (uint32_t c = 0; c < nclients && !flat; c++) {
			const struct xrt_status_segments *sg = &snap->clients[c].segments;
			for (uint32_t k = 0; k < sg->count && k < XRT_STATUS_MAX_SEGMENTS; k++) {
				if (sg->items[k].screen == s->id && !sg->items[k].has_dp) {
					flat = true;
					break;
				}
			}
		}
		if (flat) {
			screen_warn(s, U_STATUS_W_SEGMENT_FLAT_2D, XRT_STATUS_LEVEL_WARN,
			            "A window spans this screen but its segment has no display processor; that half is "
			            "flat 2D.");
		}

		// TRACKER_DOWN — needs timing the headless snapshot does not have: it
		// fires only when the input carries `not_tracking_ms` (phase 2, the
		// service's DPs). Headless screens are NO_DP and never match.
		bool other_tracking = false;
		for (uint32_t j = 0; j < nscreens; j++) {
			if (j != i && snap->screens[j].eye_tracking.state == XRT_STATUS_TRACKING_TRACKING) {
				other_tracking = true;
			}
		}
		if (s->eye_tracking.supported != 0 && s->dp_count > 0 &&
		    s->eye_tracking.state == XRT_STATUS_TRACKING_NOT_TRACKING &&
		    s->eye_tracking.not_tracking_ms > U_STATUS_TRACKER_DOWN_MS && other_tracking) {
			(void)snprintf(
			    text, sizeof(text),
			    "No viewer tracked on this screen for %u s while another screen tracks: check this "
			    "screen's camera.",
			    s->eye_tracking.not_tracking_ms / 1000u);
			screen_warn(s, U_STATUS_W_TRACKER_DOWN, XRT_STATUS_LEVEL_WARN, text);
		}

		// DP_DEGRADED / DP_STALE — one per affected DP.
		for (uint32_t d = 0; d < s->dp_count && d < XRT_STATUS_MAX_SCREEN_DPS; d++) {
			const struct xrt_status_dp *dp = &s->dps[d];
			if (dp->backend == XRT_STATUS_DP_BACKEND_DEGRADED) {
				(void)snprintf(
				    text, sizeof(text),
				    "The display processor of client %u is reconnecting to its vendor backend; "
				    "wait, or restart the vendor service if it persists.",
				    dp->client_id);
				screen_warn(s, U_STATUS_W_DP_DEGRADED, XRT_STATUS_LEVEL_WARN, text);
			} else if (dp->backend == XRT_STATUS_DP_BACKEND_STALE) {
				(void)snprintf(
				    text, sizeof(text),
				    "The display processor of client %u lost its vendor backend and is being "
				    "recreated: restart the vendor service if this persists.",
				    dp->client_id);
				screen_warn(s, U_STATUS_W_DP_STALE, XRT_STATUS_LEVEL_CRITICAL, text);
			}
		}
	}

	// System level.
	if (snap->source == XRT_STATUS_SOURCE_HEADLESS) {
		char text[XRT_STATUS_TEXT_MAX];
		if (snap->source_detail[0] != '\0') {
			// Why, first: the rest of the sentence is the same every time.
			(void)snprintf(text, sizeof(text), "No service reached (%s): live rows are absent.",
			               snap->source_detail);
		} else {
			(void)snprintf(text, sizeof(text), "%s",
			               "No service reached: this is what a process starting now would get; live rows "
			               "are absent.");
		}
		(void)u_status_warning_push(snap->warnings, &snap->warning_count, XRT_STATUS_MAX_WARNINGS,
		                            U_STATUS_W_SERVICE_HEADLESS, XRT_STATUS_LEVEL_INFO, text);
	}
	// The active plug-in not READY and claiming no screen has nowhere else to show.
	for (uint32_t i = 0; i < snap->plugin_count && i < XRT_STATUS_MAX_PLUGINS; i++) {
		const struct xrt_status_plugin *p = &snap->plugins[i];
		if (!p->active || !platform_not_ready(p->platform_state)) {
			continue;
		}
		bool claims = false;
		for (uint32_t k = 0; k < nscreens; k++) {
			claims |= strcmp(snap->screens[k].claim.plugin_id, p->id) == 0;
		}
		if (!claims) {
			char text[XRT_STATUS_TEXT_MAX];
			plugin_not_ready_text(p, text, sizeof(text));
			(void)u_status_warning_push(snap->warnings, &snap->warning_count, XRT_STATUS_MAX_WARNINGS,
			                            U_STATUS_W_PLUGIN_NOT_READY, XRT_STATUS_LEVEL_CRITICAL, text);
		}
	}

	conv_warnings_derive(snap);
}


/*
 *
 * Wire pieces (phase 2).
 *
 */

void
u_status_snapshot_get_head(const struct xrt_status_snapshot *snap, struct xrt_status_head *out)
{
	memset(out, 0, sizeof(*out));
	if (snap == NULL) {
		return;
	}
	out->schema = snap->schema;
	out->source = snap->source;
	out->generation = snap->generation;
	out->runtime = snap->runtime;
	out->plugin_count = snap->plugin_count < XRT_STATUS_MAX_PLUGINS ? snap->plugin_count : XRT_STATUS_MAX_PLUGINS;
	memcpy(out->plugins, snap->plugins, sizeof(out->plugins));
	out->screen_count = snap->screen_count < XRT_STATUS_MAX_SCREENS ? snap->screen_count : XRT_STATUS_MAX_SCREENS;
	out->client_count = snap->client_count < XRT_STATUS_MAX_CLIENTS ? snap->client_count : XRT_STATUS_MAX_CLIENTS;
	for (uint32_t i = 0; i < out->client_count; i++) {
		out->client_ids[i] = snap->clients[i].id;
	}
	out->workspace = snap->workspace;
	out->warning_count =
	    snap->warning_count < XRT_STATUS_MAX_WARNINGS ? snap->warning_count : XRT_STATUS_MAX_WARNINGS;
	memcpy(out->warnings, snap->warnings, sizeof(out->warnings));
	out->conv_provider_count = snap->conv_provider_count < XRT_STATUS_MAX_CONV_PROVIDERS
	                               ? snap->conv_provider_count
	                               : XRT_STATUS_MAX_CONV_PROVIDERS;
	out->conv_task_count =
	    snap->conv_task_count < XRT_STATUS_MAX_CONV_TASKS ? snap->conv_task_count : XRT_STATUS_MAX_CONV_TASKS;
	out->service = snap->service;
}

void
u_status_snapshot_set_head(struct xrt_status_snapshot *snap, const struct xrt_status_head *head)
{
	memset(snap, 0, sizeof(*snap));
	if (head == NULL) {
		return;
	}
	snap->schema = head->schema;
	snap->source = head->source;
	snap->generation = head->generation;
	snap->runtime = head->runtime;
	snap->plugin_count = head->plugin_count < XRT_STATUS_MAX_PLUGINS ? head->plugin_count : XRT_STATUS_MAX_PLUGINS;
	memcpy(snap->plugins, head->plugins, sizeof(snap->plugins));
	snap->screen_count = head->screen_count < XRT_STATUS_MAX_SCREENS ? head->screen_count : XRT_STATUS_MAX_SCREENS;
	snap->client_count = head->client_count < XRT_STATUS_MAX_CLIENTS ? head->client_count : XRT_STATUS_MAX_CLIENTS;
	for (uint32_t i = 0; i < snap->client_count; i++) {
		snap->clients[i].id = head->client_ids[i];
	}
	snap->workspace = head->workspace;
	snap->warning_count =
	    head->warning_count < XRT_STATUS_MAX_WARNINGS ? head->warning_count : XRT_STATUS_MAX_WARNINGS;
	memcpy(snap->warnings, head->warnings, sizeof(snap->warnings));
	// The rows themselves are fetched by index (system_get_conv_*_row).
	snap->conv_provider_count = head->conv_provider_count < XRT_STATUS_MAX_CONV_PROVIDERS
	                                ? head->conv_provider_count
	                                : XRT_STATUS_MAX_CONV_PROVIDERS;
	snap->conv_task_count =
	    head->conv_task_count < XRT_STATUS_MAX_CONV_TASKS ? head->conv_task_count : XRT_STATUS_MAX_CONV_TASKS;
	snap->service = head->service;
	snap->service.git_tag[sizeof(snap->service.git_tag) - 1] = '\0'; // the wire is untrusted
	snap->service.log_path[sizeof(snap->service.log_path) - 1] = '\0';
}

bool
u_status_generation_equal(const struct xrt_status_generation *a, const struct xrt_status_generation *b)
{
	return a->topology == b->topology && a->status == b->status && a->conversion == b->conversion;
}


/*
 *
 * JSON (§3).
 *
 */

static void
add_hex_id(cJSON *o, const char *key, uint64_t id)
{
	if (id == 0) {
		cJSON_AddNullToObject(o, key);
		return;
	}
	char buf[24];
	(void)snprintf(buf, sizeof(buf), "0x%016llx", (unsigned long long)id);
	cJSON_AddStringToObject(o, key, buf);
}

void
u_status_unix_time_str(int64_t unix_s, bool with_time, char *buf, size_t cap)
{
	if (buf == NULL || cap == 0) {
		return;
	}
	buf[0] = '\0';
	// Days from civil, inverted (H. Hinnant's algorithm): no gmtime, so no
	// CRT difference between MSVC, MinGW and POSIX.
	int64_t days = unix_s / 86400;
	int64_t rem = unix_s % 86400;
	if (rem < 0) {
		rem += 86400;
		days -= 1;
	}
	const int64_t z = days + 719468;
	const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	const int64_t doe = z - era * 146097;
	const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const int64_t mp = (5 * doy + 2) / 153;
	const int64_t d = doy - (153 * mp + 2) / 5 + 1;
	const int64_t m = mp < 10 ? mp + 3 : mp - 9;
	const int64_t y = yoe + era * 400 + (m <= 2 ? 1 : 0);
	if (y < 1 || y > 9999) {
		return;
	}
	if (with_time) {
		(void)snprintf(buf, cap, "%04d-%02d-%02dT%02d:%02d:%02dZ", (int)y, (int)m, (int)d, (int)(rem / 3600),
		               (int)((rem % 3600) / 60), (int)(rem % 60));
	} else {
		(void)snprintf(buf, cap, "%04d-%02d-%02d", (int)y, (int)m, (int)d);
	}
}

//! `state`, `source`, `expires_unix`: the three keys every `licence` object starts with.
static void
licence_core(cJSON *lo, uint32_t state, uint32_t source, int64_t expiry_unix_s)
{
	cJSON_AddStringToObject(lo, "state", xrt_component_license_state_str(state));
	const char *src = xrt_component_license_source_str(source);
	if (src[0] != '\0') {
		cJSON_AddStringToObject(lo, "source", src);
	} else {
		cJSON_AddNullToObject(lo, "source");
	}
	if (expiry_unix_s != 0) {
		cJSON_AddNumberToObject(lo, "expires_unix", (double)expiry_unix_s);
	} else {
		cJSON_AddNullToObject(lo, "expires_unix");
	}
}

//! The compact `licence` object of a snapshot row (ADR-054 N5): state, source, expiry.
static void
add_licence(cJSON *o, const struct xrt_status_licence *l)
{
	licence_core(cJSON_AddObjectToObject(o, "licence"), l->state, l->source, l->expiry_unix_s);
}

void
u_status_license_add_cjson(cJSON *row, const struct xrt_component_license_state *lic)
{
	cJSON *o = cJSON_AddObjectToObject(row, "licence");
	licence_core(o, lic->state, lic->source, lic->expiry_unix_s);
	char iso[32];
	u_status_unix_time_str(lic->expiry_unix_s, true, iso, sizeof(iso));
	if (lic->expiry_unix_s != 0 && iso[0] != '\0') {
		cJSON_AddStringToObject(o, "expires", iso);
	} else {
		cJSON_AddNullToObject(o, "expires");
	}
	cJSON_AddStringToObject(o, "message", lic->message);
	cJSON_AddStringToObject(o, "purchase_url", lic->purchase_url);
	cJSON *act = cJSON_AddObjectToObject(o, "activation");
	cJSON_AddBoolToObject(act, "key", (lic->activation & XRT_COMPONENT_LICENSE_ACTIVATION_KEY) != 0);
	cJSON_AddBoolToObject(act, "deep_link", (lic->activation & XRT_COMPONENT_LICENSE_ACTIVATION_DEEP_LINK) != 0);
	cJSON_AddBoolToObject(o, "blocks", xrt_component_license_blocks(lic->state));
}

void
u_status_remedy_add_cjson(cJSON *row, const struct xrt_status_platform_remedy *r)
{
	static const struct xrt_status_platform_remedy none = {0};
	if (r == NULL) {
		r = &none;
	}
	cJSON_AddBoolToObject(row, "update_recommended", r->update_recommended);
	cJSON_AddBoolToObject(row, "update_required", r->update_required);
	cJSON_AddStringToObject(row, "installed_version", r->installed_version);
	cJSON_AddStringToObject(row, "required_version", r->required_version);
	cJSON_AddStringToObject(row, "action_label", r->action_label);
	cJSON_AddStringToObject(row, "action_url", r->action_url);
}

//! Append @p s to @p out (truncating, always NUL-terminated).
static void
remedy_append(char *out, size_t cap, const char *s)
{
	const size_t used = strlen(out);
	if (used + 1 < cap) {
		(void)snprintf(out + used, cap - used, "%s", s);
	}
}

bool
u_status_remedy_format(const struct xrt_status_platform_remedy *r, char *out, size_t cap)
{
	if (out == NULL || cap == 0) {
		return false;
	}
	out[0] = '\0';
	if (r == NULL || (!r->update_recommended && !r->update_required)) {
		return false;
	}
	const bool have_from = r->installed_version[0] != '\0';
	const bool have_to = r->required_version[0] != '\0';
	const bool have_label = r->action_label[0] != '\0';
	const bool have_url = r->action_url[0] != '\0';

	remedy_append(out, cap, r->update_required ? "Update required" : "Update recommended");
	if (have_from || have_to) {
		remedy_append(out, cap, ": ");
		remedy_append(out, cap, r->installed_version);
		remedy_append(out, cap, have_from && have_to ? " -> " : "");
		remedy_append(out, cap, r->required_version);
	}
	if (have_label || have_url) {
		remedy_append(out, cap, ". ");
		remedy_append(out, cap, r->action_label);
		remedy_append(out, cap, have_label && have_url ? ": " : "");
		remedy_append(out, cap, r->action_url);
	} else {
		remedy_append(out, cap, ".");
	}
	return true;
}

static void
add_str_or_null(cJSON *o, const char *key, const char *s)
{
	if (s == NULL || s[0] == '\0') {
		cJSON_AddNullToObject(o, key);
	} else {
		cJSON_AddStringToObject(o, key, s);
	}
}

static cJSON *
warning_to_cjson(const struct xrt_status_warning *w)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "code", w->code);
	cJSON_AddStringToObject(o, "level", u_status_level_str(w->level));
	cJSON_AddStringToObject(o, "text", w->text);
	return o;
}

static void
add_warnings(cJSON *o, const struct xrt_status_warning *arr, uint32_t count)
{
	cJSON *a = cJSON_AddArrayToObject(o, "warnings");
	for (uint32_t i = 0; i < count && i < XRT_STATUS_MAX_WARNINGS; i++) {
		cJSON_AddItemToArray(a, warning_to_cjson(&arr[i]));
	}
}

static void
add_eye_modes(cJSON *o, const char *key, uint32_t bits)
{
	cJSON *a = cJSON_AddArrayToObject(o, key);
	if ((bits & 0x1u) != 0) {
		cJSON_AddItemToArray(a, cJSON_CreateString("MANAGED"));
	}
	if ((bits & 0x2u) != 0) {
		cJSON_AddItemToArray(a, cJSON_CreateString("MANUAL"));
	}
}

static void
add_apis(cJSON *o, uint32_t bits)
{
	// Order of design §3: d3d11, d3d12, vk, gl (then metal).
	static const struct
	{
		uint32_t bit;
		const char *name;
	} apis[] = {
	    {XRT_STATUS_API_BIT_D3D11, "d3d11"}, {XRT_STATUS_API_BIT_D3D12, "d3d12"}, {XRT_STATUS_API_BIT_VK, "vk"},
	    {XRT_STATUS_API_BIT_GL, "gl"},       {XRT_STATUS_API_BIT_METAL, "metal"},
	};
	cJSON *a = cJSON_AddArrayToObject(o, "apis");
	for (size_t i = 0; i < sizeof(apis) / sizeof(apis[0]); i++) {
		if ((bits & apis[i].bit) != 0) {
			cJSON_AddItemToArray(a, cJSON_CreateString(apis[i].name));
		}
	}
}

static cJSON *
screen_to_cjson(const struct xrt_status_screen *s)
{
	cJSON *o = cJSON_CreateObject();
	add_hex_id(o, "id", s->id);
	cJSON_AddNumberToObject(o, "index", (double)s->index);
	cJSON_AddStringToObject(o, "device_name", s->device_name);
	cJSON_AddStringToObject(o, "friendly_name", s->friendly_name);
	add_str_or_null(o, "key", s->key);

	cJSON *edid = cJSON_AddObjectToObject(o, "edid");
	cJSON_AddStringToObject(edid, "manufacturer", s->edid.manufacturer);
	cJSON_AddStringToObject(edid, "product", s->edid.product);
	cJSON_AddNumberToObject(edid, "serial", (double)s->edid.serial);

	cJSON *desk = cJSON_AddObjectToObject(o, "desktop");
	cJSON_AddNumberToObject(desk, "left", (double)s->desktop.left);
	cJSON_AddNumberToObject(desk, "top", (double)s->desktop.top);
	cJSON_AddNumberToObject(desk, "width", (double)s->desktop.width);
	cJSON_AddNumberToObject(desk, "height", (double)s->desktop.height);
	cJSON_AddNumberToObject(desk, "scale", (double)s->desktop.scale);
	cJSON_AddStringToObject(desk, "source", u_status_desktop_source_str(s->desktop.source));

	cJSON *nat = cJSON_AddObjectToObject(o, "native");
	cJSON_AddNumberToObject(nat, "width", (double)s->native.width);
	cJSON_AddNumberToObject(nat, "height", (double)s->native.height);
	cJSON_AddNumberToObject(nat, "refresh_mhz", (double)s->native.refresh_mhz);
	cJSON_AddBoolToObject(nat, "is_native", s->native.is_native);

	cJSON *mm = cJSON_AddObjectToObject(o, "physical_mm");
	cJSON_AddNumberToObject(mm, "width", (double)s->physical.width_mm);
	cJSON_AddNumberToObject(mm, "height", (double)s->physical.height_mm);
	cJSON_AddStringToObject(mm, "source", u_status_mm_source_str(s->physical.source));

	cJSON *roles = cJSON_AddObjectToObject(o, "roles");
	cJSON_AddBoolToObject(roles, "os_main", s->roles.os_main);
	cJSON_AddBoolToObject(roles, "runtime_default", s->roles.runtime_default);
	cJSON_AddBoolToObject(roles, "vendor_primary", s->roles.vendor_primary);

	cJSON *claim = cJSON_AddObjectToObject(o, "claim");
	add_str_or_null(claim, "plugin_id", s->claim.plugin_id);
	cJSON_AddStringToObject(claim, "confidence", u_status_confidence_str(s->claim.confidence));
	cJSON_AddNumberToObject(claim, "confidence_value", (double)s->claim.confidence);
	cJSON_AddStringToObject(claim, "serial", s->claim.serial);
	add_apis(claim, s->claim.apis);
	cJSON_AddBoolToObject(claim, "forced", s->claim.forced);
	add_str_or_null(claim, "preferred_plugin", s->claim.preferred_plugin);
	add_str_or_null(claim, "preferred_source", u_status_pref_source_str(s->claim.preferred_source));
	cJSON_AddStringToObject(claim, "apply", u_status_apply_str(s->claim.apply));

	cJSON *lay = cJSON_AddObjectToObject(o, "layout");
	cJSON_AddNumberToObject(lay, "width_m", (double)s->layout.width_m);
	cJSON_AddNumberToObject(lay, "height_m", (double)s->layout.height_m);
	cJSON *viewer = cJSON_AddObjectToObject(lay, "nominal_viewer_m");
	cJSON_AddNumberToObject(viewer, "x", (double)s->layout.nominal_viewer_x_m);
	cJSON_AddNumberToObject(viewer, "y", (double)s->layout.nominal_viewer_y_m);
	cJSON_AddNumberToObject(viewer, "z", (double)s->layout.nominal_viewer_z_m);
	cJSON_AddStringToObject(lay, "source", u_status_layout_source_str(s->layout.source));

	cJSON *et = cJSON_AddObjectToObject(o, "eye_tracking");
	add_eye_modes(et, "supported", s->eye_tracking.supported);
	if (s->eye_tracking.supported != 0) {
		cJSON_AddStringToObject(et, "default", s->eye_tracking.default_mode == 1 ? "MANUAL" : "MANAGED");
	} else {
		cJSON_AddNullToObject(et, "default");
	}
	cJSON_AddStringToObject(et, "state", u_status_tracking_str(s->eye_tracking.state));
	// ADR-054 N6 Part 2: whose eyes the views follow, and why (a provider in standby says so).
	if (s->eye_tracking.viewer_source[0] != '\0') {
		cJSON_AddStringToObject(et, "viewer_source", s->eye_tracking.viewer_source);
		if (s->eye_tracking.viewer_reason[0] != '\0') {
			cJSON_AddStringToObject(et, "viewer_reason", s->eye_tracking.viewer_reason);
		} else {
			cJSON_AddNullToObject(et, "viewer_reason");
		}
	} else {
		cJSON_AddNullToObject(et, "viewer_source");
		cJSON_AddNullToObject(et, "viewer_reason");
	}
	// The display's viewer policy (OWN / EXTERNAL_OK / FIXED) where this process evaluated it.
	if (s->eye_tracking.viewer_policy[0] != '\0') {
		cJSON_AddStringToObject(et, "viewer_policy", s->eye_tracking.viewer_policy);
	} else {
		cJSON_AddNullToObject(et, "viewer_policy");
	}
	// "standby" (outranked: the display tracks) vs "paused" / "no_source" (no usable eyes from a provider).
	if (s->eye_tracking.viewer_provider[0] != '\0') {
		cJSON_AddStringToObject(et, "viewer_provider", s->eye_tracking.viewer_provider);
	} else {
		cJSON_AddNullToObject(et, "viewer_provider");
	}
	// Where the provider runs (§4a): {hosting, pid, state, restarts}; null when no provider serves here.
	if (s->eye_tracking.viewer_hosting[0] != '\0') {
		cJSON *vh = cJSON_AddObjectToObject(et, "viewer_host");
		cJSON_AddStringToObject(vh, "hosting", s->eye_tracking.viewer_hosting);
		cJSON_AddNumberToObject(vh, "pid", (double)s->eye_tracking.viewer_host_pid);
		if (s->eye_tracking.viewer_host_state[0] != '\0') {
			cJSON_AddStringToObject(vh, "state", s->eye_tracking.viewer_host_state);
		} else {
			cJSON_AddNullToObject(vh, "state");
		}
		cJSON_AddNumberToObject(vh, "restarts", (double)s->eye_tracking.viewer_host_restarts);
		add_licence(vh, &s->eye_tracking.viewer_licence); // ADR-054 N5: the serving provider's
	} else {
		cJSON_AddNullToObject(et, "viewer_host");
	}

	// ADR-066 Part B: the per-screen viewer-tracking setting (off / 3d / always), its
	// effect per slot and for the current mode, and whether it is offered here.
	const struct xrt_status_viewer_tracking *vt = &s->eye_tracking.viewer_tracking;
	if (vt->evaluated) {
		cJSON *v = cJSON_AddObjectToObject(o, "viewer_tracking");
		cJSON_AddStringToObject(v, "setting", vt->setting);
		cJSON_AddStringToObject(v, "setting_source", vt->setting_source);
		cJSON_AddStringToObject(v, "effective", vt->effective);
		cJSON *modes = cJSON_AddObjectToObject(v, "tracked");
		cJSON_AddBoolToObject(modes, "2d", vt->tracked_2d);
		cJSON_AddBoolToObject(modes, "3d", vt->tracked_3d);
		// The state in the CURRENT mode: needs the screen's mode (a service with a session on it).
		if (s->mode.valid) {
			cJSON_AddStringToObject(v, "current_mode", s->mode.is_3d ? "3d" : "2d");
			cJSON_AddBoolToObject(v, "active", s->mode.is_3d ? vt->tracked_3d : vt->tracked_2d);
		} else {
			cJSON_AddNullToObject(v, "current_mode");
			cJSON_AddNullToObject(v, "active");
		}
		add_str_or_null(v, "provider", vt->provider);
		cJSON_AddBoolToObject(v, "available", vt->available);
		// Unavailable: why (the dashboard greys the selector out with it). Available: what it tracks from.
		add_str_or_null(v, "reason", vt->available ? "" : vt->reason);
		add_str_or_null(v, "detail", vt->available ? vt->reason : "");
	} else {
		cJSON_AddNullToObject(o, "viewer_tracking");
	}

	if (s->mode.valid) {
		cJSON *mode = cJSON_AddObjectToObject(o, "mode");
		cJSON_AddNumberToObject(mode, "index", (double)s->mode.index);
		cJSON_AddStringToObject(mode, "name", s->mode.name);
		cJSON_AddNumberToObject(mode, "views", (double)s->mode.views);
		cJSON_AddBoolToObject(mode, "is_3d", s->mode.is_3d);
	} else {
		cJSON_AddNullToObject(o, "mode");
	}

	// ADR-066 C1: the screen's "3D mode" (null when nothing is known about it).
	cJSON_AddItemToObject(o, "mode_3d", u_status_mode_3d_to_cjson(&s->mode_3d));

	cJSON *dps = cJSON_AddArrayToObject(o, "dps");
	for (uint32_t i = 0; i < s->dp_count && i < XRT_STATUS_MAX_SCREEN_DPS; i++) {
		const struct xrt_status_dp *dp = &s->dps[i];
		cJSON *d = cJSON_CreateObject();
		cJSON_AddNumberToObject(d, "client_id", (double)dp->client_id);
		cJSON_AddStringToObject(d, "api", u_status_dp_api_str(dp->api));
		cJSON_AddStringToObject(d, "kind", u_status_dp_kind_str(dp->kind));
		cJSON_AddStringToObject(d, "backend", u_status_dp_backend_str(dp->backend));
		cJSON_AddItemToArray(dps, d);
	}

	const struct xrt_status_vendor *v = &s->vendor;
	cJSON *vo = cJSON_AddObjectToObject(o, "vendor");
	cJSON_AddBoolToObject(vo, "present", v->present);
	cJSON_AddBoolToObject(vo, "ready", v->ready);
	cJSON_AddBoolToObject(vo, "verified", v->verified);
	cJSON_AddBoolToObject(vo, "calibrated", v->calibrated);
	cJSON_AddStringToObject(vo, "tracker", u_status_vendor_tracker_str(v->tracker));
	cJSON_AddStringToObject(vo, "lens", u_status_vendor_lens_str(v->lens));
	cJSON_AddStringToObject(vo, "model", v->model);
	cJSON_AddStringToObject(vo, "serial", v->serial);
	if (v->worst_warning.code[0] != '\0') {
		cJSON_AddItemToObject(vo, "worst_warning", warning_to_cjson(&v->worst_warning));
	} else {
		cJSON_AddNullToObject(vo, "worst_warning");
	}
	add_str_or_null(vo, "dashboard_command", v->dashboard_command);

	add_warnings(o, s->warnings, s->warning_count);
	return o;
}

cJSON *
u_status_failure_to_cjson(const struct xrt_status_failure *f)
{
	cJSON *o = cJSON_CreateObject();
	if (o == NULL || f == NULL) {
		return o;
	}
	char iso[32];
	u_status_unix_time_str(f->time_unix_ms / 1000, true, iso, sizeof(iso));
	cJSON_AddNumberToObject(o, "time_unix_ms", (double)f->time_unix_ms);
	add_str_or_null(o, "time", iso);
	cJSON_AddNumberToObject(o, "pid", (double)f->pid);
	cJSON_AddNumberToObject(o, "client_id", (double)f->client_id);
	add_str_or_null(o, "exe", f->exe);
	add_str_or_null(o, "stage", f->stage);
	add_str_or_null(o, "code", f->code);
	cJSON_AddNumberToObject(o, "result", (double)f->result);
	add_str_or_null(o, "text", f->text);
	cJSON_AddNumberToObject(o, "repeat", (double)f->repeat);
	return o;
}

//! Copy a JSON string member into a fixed buffer ("" when absent / not a string).
static void
failure_str(const cJSON *o, const char *key, char *dst, size_t cap)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
	(void)snprintf(dst, cap, "%s", cJSON_IsString(v) && v->valuestring != NULL ? v->valuestring : "");
}

static double
failure_num(const cJSON *o, const char *key)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
	return cJSON_IsNumber(v) ? v->valuedouble : 0.0;
}

bool
u_status_failure_from_cjson(const cJSON *o, struct xrt_status_failure *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (!cJSON_IsObject(o)) {
		return false;
	}
	out->time_unix_ms = (int64_t)failure_num(o, "time_unix_ms");
	out->pid = (int64_t)failure_num(o, "pid");
	const double id = failure_num(o, "client_id");
	out->client_id = id > 0 && id < 4294967296.0 ? (uint32_t)id : 0u;
	const double rep = failure_num(o, "repeat");
	out->repeat = rep > 0 && rep < 4294967296.0 ? (uint32_t)rep : 0u;
	const double res = failure_num(o, "result");
	out->result = res >= -2147483648.0 && res <= 2147483647.0 ? (int32_t)res : 0;
	failure_str(o, "exe", out->exe, sizeof(out->exe));
	failure_str(o, "stage", out->stage, sizeof(out->stage));
	failure_str(o, "code", out->code, sizeof(out->code));
	failure_str(o, "text", out->text, sizeof(out->text));
	// A row needs a time and a stage or code; anything else is not one of ours.
	return out->time_unix_ms > 0 && (out->stage[0] != '\0' || out->code[0] != '\0');
}

static void
add_failures(cJSON *root, const char *key, const struct xrt_status_failure *rows, uint32_t count, uint32_t cap)
{
	cJSON *a = cJSON_AddArrayToObject(root, key);
	for (uint32_t i = 0; i < count && i < cap; i++) {
		cJSON_AddItemToArray(a, u_status_failure_to_cjson(&rows[i]));
	}
}

static cJSON *
client_to_cjson(const struct xrt_status_client *c)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddNumberToObject(o, "id", (double)c->id);
	cJSON_AddNumberToObject(o, "pid", (double)c->pid);
	cJSON_AddStringToObject(o, "class", u_status_client_class_str(c->client_class, c->class_verified));
	cJSON_AddStringToObject(o, "name", c->name);

	cJSON *fl = cJSON_AddObjectToObject(o, "flags");
	cJSON_AddBoolToObject(fl, "active", c->flags.active);
	cJSON_AddBoolToObject(fl, "visible", c->flags.visible);
	cJSON_AddBoolToObject(fl, "focused", c->flags.focused);
	cJSON_AddBoolToObject(fl, "overlay", c->flags.overlay);
	cJSON_AddBoolToObject(fl, "input_focused", c->flags.input_focused);

	cJSON_AddStringToObject(o, "presenter", u_status_presenter_str(c->presenter));
	cJSON_AddStringToObject(o, "lease", u_status_lease_str(c->lease));

	if (c->window.valid) {
		cJSON *w = cJSON_AddObjectToObject(o, "window");
		cJSON_AddNumberToObject(w, "left", (double)c->window.left);
		cJSON_AddNumberToObject(w, "top", (double)c->window.top);
		cJSON_AddNumberToObject(w, "width", (double)c->window.width);
		cJSON_AddNumberToObject(w, "height", (double)c->window.height);
	} else {
		cJSON_AddNullToObject(o, "window");
	}
	add_hex_id(o, "owner_screen", c->owner_screen);

	cJSON *sg = cJSON_AddObjectToObject(o, "segments");
	cJSON_AddNumberToObject(sg, "generation", (double)c->segments.generation);
	cJSON_AddBoolToObject(sg, "split", c->segments.split);
	cJSON *items = cJSON_AddArrayToObject(sg, "items");
	for (uint32_t i = 0; i < c->segments.count && i < XRT_STATUS_MAX_SEGMENTS; i++) {
		const struct xrt_status_segment *it = &c->segments.items[i];
		cJSON *io = cJSON_CreateObject();
		add_hex_id(io, "screen", it->screen);
		cJSON *cv = cJSON_AddObjectToObject(io, "canvas");
		cJSON_AddNumberToObject(cv, "x", (double)it->canvas.x);
		cJSON_AddNumberToObject(cv, "y", (double)it->canvas.y);
		cJSON_AddNumberToObject(cv, "w", (double)it->canvas.w);
		cJSON_AddNumberToObject(cv, "h", (double)it->canvas.h);
		cJSON_AddBoolToObject(io, "has_dp", it->has_dp);
		cJSON_AddBoolToObject(io, "woven", it->woven);
		cJSON_AddStringToObject(io, "eye_source", u_status_eye_source_str(it->eye_source));
		cJSON_AddItemToArray(items, io);
	}

	cJSON *vw = cJSON_AddObjectToObject(o, "views");
	cJSON_AddNumberToObject(vw, "capacity", (double)c->views.capacity);
	cJSON_AddNumberToObject(vw, "active", (double)c->views.active);
	cJSON_AddNumberToObject(vw, "reported", (double)c->views.reported);

	cJSON *in = cJSON_AddObjectToObject(o, "integrity");
	cJSON_AddNumberToObject(in, "paint", (double)c->integrity.paint);
	cJSON_AddNumberToObject(in, "present", (double)c->integrity.present);
	cJSON_AddNumberToObject(in, "skip", (double)c->integrity.skip);
	add_str_or_null(in, "weave_placement", c->integrity.weave_placement);

	// ADR-062 D1: null when the runtime does not track this client's window.
	if (c->visibility.tracked) {
		cJSON *vi = cJSON_AddObjectToObject(o, "visibility");
		cJSON_AddBoolToObject(vi, "hidden", c->visibility.hidden);
		cJSON_AddBoolToObject(vi, "hidden_everywhere", c->visibility.hidden_everywhere);
		add_str_or_null(vi, "reason", c->visibility.reason);
		add_str_or_null(vi, "occluder", c->visibility.occluder);
	} else {
		cJSON_AddNullToObject(o, "visibility");
	}
	// The client's last refused / failed operation (keys only added; the schema stays 1).
	if (c->last_error.time_unix_ms > 0) {
		cJSON_AddItemToObject(o, "last_error", u_status_failure_to_cjson(&c->last_error));
	} else {
		cJSON_AddNullToObject(o, "last_error");
	}
	return o;
}

cJSON *
u_status_conv_provider_to_cjson(const struct xrt_status_conv_provider *p)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "id", p->id);
	cJSON_AddStringToObject(o, "name", p->name);
	cJSON_AddStringToObject(o, "vendor", p->vendor);
	cJSON_AddStringToObject(o, "version", p->version);
	cJSON_AddStringToObject(o, "load", p->load);
	cJSON_AddStringToObject(o, "binary", p->binary);
	cJSON_AddNumberToObject(o, "abi", (double)p->abi);
	cJSON_AddNumberToObject(o, "probe_order", (double)p->probe_order);
	cJSON_AddStringToObject(o, "hosting", u_status_conv_hosting_str(p->hosting));
	cJSON_AddStringToObject(o, "status", u_status_platform_state_str(p->platform_state));
	cJSON_AddStringToObject(o, "hint", p->hint);
	cJSON_AddBoolToObject(o, "enabled", p->enabled);
	cJSON_AddBoolToObject(o, "fallback", p->fallback);
	cJSON_AddBoolToObject(o, "hidden", p->hidden);
	cJSON_AddBoolToObject(o, "licence_exempt", p->licence_exempt);
	cJSON_AddBoolToObject(o, "research_opt_in", p->research_opt_in);
	cJSON_AddBoolToObject(o, "described", p->described);
	cJSON_AddNumberToObject(o, "host_pid", (double)p->host_pid);
	cJSON_AddNumberToObject(o, "restarts", (double)p->restarts);
	cJSON_AddNumberToObject(o, "last_exit_code", (double)p->last_exit_code);
	add_hex_id(o, "adapter_luid", p->adapter_luid);
	cJSON_AddStringToObject(o, "backend", p->backend);
	cJSON_AddNumberToObject(o, "vram_used_mb", (double)p->vram_used_mb);
	cJSON_AddStringToObject(o, "licence_class", u_status_conv_licence_str(p->licence_class));
	cJSON_AddStringToObject(o, "licence_spdx", p->licence_spdx);
	cJSON_AddNumberToObject(o, "cap_count", (double)p->cap_count);
	cJSON_AddNumberToObject(o, "bad_descriptors", (double)p->bad_descriptors);
	add_str_or_null(o, "descriptor_error", p->descriptor_error);
	add_licence(o, &p->licence);
	return o;
}

cJSON *
u_status_conv_task_to_cjson(const struct xrt_status_conv_task *t,
                            const struct xrt_status_conv_provider *providers,
                            uint32_t provider_count)
{
	cJSON *o = cJSON_CreateObject();
	if (t->provider < provider_count && providers != NULL) {
		cJSON_AddNumberToObject(o, "provider_index", (double)t->provider);
		cJSON_AddStringToObject(o, "provider", providers[t->provider].id);
	} else {
		cJSON_AddNullToObject(o, "provider_index");
		cJSON_AddNullToObject(o, "provider");
	}
	cJSON_AddStringToObject(o, "task", t->task_name);
	cJSON_AddNumberToObject(o, "cap_id", (double)t->cap_id);
	cJSON_AddBoolToObject(o, "composed", t->composed);
	cJSON_AddStringToObject(o, "state", t->state_name);
	cJSON_AddStringToObject(o, "reason", t->reason_name);
	cJSON_AddNumberToObject(o, "progress", (double)t->progress);
	cJSON_AddBoolToObject(o, "selected", t->selected);
	if (t->order == XRT_STATUS_CONV_NOT_ORDERED) {
		cJSON_AddNullToObject(o, "order");
	} else {
		cJSON_AddNumberToObject(o, "order", (double)t->order);
	}
	cJSON_AddStringToObject(o, "verdict", t->verdict);
	cJSON_AddBoolToObject(o, "stream", (t->lanes & XRT_CONV_LANE_STREAM) != 0);
	cJSON_AddBoolToObject(o, "job", (t->lanes & XRT_CONV_LANE_JOB) != 0);
	cJSON_AddNumberToObject(o, "min_views", (double)t->min_views);
	cJSON_AddNumberToObject(o, "max_views", (double)t->max_views);
	cJSON_AddStringToObject(o, "licence_class", u_status_conv_licence_str(t->licence_class));
	cJSON_AddStringToObject(o, "backend", t->backend);
	cJSON_AddStringToObject(o, "model_id", t->model_id);
	cJSON_AddNumberToObject(o, "typical_latency_ms", (double)t->typical_latency_ms);
	cJSON_AddNumberToObject(o, "streams", (double)t->streams);
	cJSON_AddNumberToObject(o, "jobs_queued", (double)t->jobs_queued);
	cJSON_AddBoolToObject(o, "cpu_staging", t->cpu_staging);
	return o;
}

cJSON *
u_status_conv_pack_to_cjson(const struct xrt_status_conv_pack *p)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "pack", p->pack);
	cJSON_AddStringToObject(o, "provider", p->provider);
	cJSON_AddStringToObject(o, "state", p->state);
	cJSON_AddNumberToObject(o, "models", (double)p->models);
	cJSON_AddNumberToObject(o, "models_installed", (double)p->models_installed);
	cJSON_AddNumberToObject(o, "research_models", (double)p->research_models);
	cJSON_AddNumberToObject(o, "bytes_total", (double)p->bytes_total);
	cJSON_AddNumberToObject(o, "bytes_installed", (double)p->bytes_installed);
	cJSON_AddNumberToObject(o, "download_done", (double)p->download_done);
	cJSON_AddNumberToObject(o, "download_total", (double)p->download_total);
	cJSON_AddNumberToObject(o, "progress",
	                        p->download_total > 0 ? (double)p->download_done / (double)p->download_total : -1.0);
	return o;
}

void
u_status_conv_store_add_cjson(cJSON *root, const struct xrt_status_snapshot *snap)
{
	if (root == NULL || snap == NULL || snap->conv_model_store_root[0] == '\0') {
		return;
	}
	cJSON *st = cJSON_AddObjectToObject(root, "conv_model_store");
	cJSON_AddStringToObject(st, "root", snap->conv_model_store_root);
	cJSON_AddStringToObject(st, "source", snap->conv_model_store_source);
	cJSON *packs = cJSON_AddArrayToObject(root, "conv_packs");
	for (uint32_t i = 0; i < snap->conv_pack_count && i < XRT_STATUS_MAX_CONV_PACKS; i++) {
		cJSON_AddItemToArray(packs, u_status_conv_pack_to_cjson(&snap->conv_packs[i]));
	}
}

cJSON *
u_status_conv_to_cjson(const struct xrt_status_snapshot *snap)
{
	cJSON *root = cJSON_CreateObject();
	if (snap == NULL) {
		return root;
	}
	cJSON_AddNumberToObject(root, "schema", (double)XRT_STATUS_SCHEMA);
	cJSON_AddStringToObject(root, "source", u_status_source_str(snap->source));
	cJSON *gen = cJSON_AddObjectToObject(root, "generation");
	cJSON_AddNumberToObject(gen, "conversion", (double)snap->generation.conversion);
	cJSON_AddNumberToObject(gen, "status", (double)snap->generation.status);
	const uint32_t ncp = snap->conv_provider_count < XRT_STATUS_MAX_CONV_PROVIDERS ? snap->conv_provider_count
	                                                                               : XRT_STATUS_MAX_CONV_PROVIDERS;
	cJSON *cp = cJSON_AddArrayToObject(root, "providers");
	for (uint32_t i = 0; i < ncp; i++) {
		cJSON_AddItemToArray(cp, u_status_conv_provider_to_cjson(&snap->conv_providers[i]));
	}
	cJSON *ct = cJSON_AddArrayToObject(root, "tasks");
	for (uint32_t i = 0; i < snap->conv_task_count && i < XRT_STATUS_MAX_CONV_TASKS; i++) {
		cJSON_AddItemToArray(ct, u_status_conv_task_to_cjson(&snap->conv_tasks[i], snap->conv_providers, ncp));
	}
	cJSON *w = cJSON_AddArrayToObject(root, "warnings");
	for (uint32_t i = 0; i < snap->warning_count && i < XRT_STATUS_MAX_WARNINGS; i++) {
		if (strncmp(snap->warnings[i].code, "CONV_", 5) == 0) {
			cJSON_AddItemToArray(w, warning_to_cjson(&snap->warnings[i]));
		}
	}
	u_status_conv_store_add_cjson(root, snap);
	return root;
}

void
u_status_input_holders_add_cjson(cJSON *root, const struct xrt_input_client_holders *rows, uint32_t count)
{
	static const char *const family_keys[XRT_INPUT_ROLE_FAMILY_COUNT] = {"controllers", "hand_tracking", "gamepad"};
	cJSON *arr = cJSON_AddArrayToObject(root, "input_holders");
	for (uint32_t i = 0; rows != NULL && i < count; i++) {
		const struct xrt_input_client_holders *h = &rows[i];
		cJSON *o = cJSON_CreateObject();
		cJSON_AddNumberToObject(o, "client", (double)h->key);
		cJSON_AddStringToObject(o, "app", h->exe_basename);
		cJSON_AddNumberToObject(o, "generation", (double)h->generation);
		cJSON *held = cJSON_AddObjectToObject(o, "holders");
		cJSON *pref = cJSON_AddObjectToObject(o, "preferred");
		for (int f = 0; f < XRT_INPUT_ROLE_FAMILY_COUNT; f++) {
			if (h->holder[f][0] != '\0') {
				cJSON_AddStringToObject(held, family_keys[f], h->holder[f]);
			} else {
				cJSON_AddNullToObject(held, family_keys[f]);
			}
			if (h->preferred[f][0] != '\0') {
				cJSON_AddStringToObject(pref, family_keys[f], h->preferred[f]);
			} else {
				cJSON_AddNullToObject(pref, family_keys[f]);
			}
		}
		cJSON_AddItemToArray(arr, o);
	}
}

void
u_status_dp_preference_add_cjson(cJSON *root, const struct xrt_status_dp_preference *pref)
{
	cJSON *o = cJSON_AddObjectToObject(root, "dp_preference");
	const bool set = pref != NULL && pref->plugin_id[0] != '\0';
	add_str_or_null(o, "plugin_id", set ? pref->plugin_id : "");
	add_str_or_null(o, "source", set ? u_status_pref_source_str(pref->source) : NULL);
}

bool
u_status_dp_preference_format(const struct xrt_status_dp_preference *pref, char *out, size_t cap)
{
	if (out != NULL && cap > 0) {
		out[0] = '\0';
	}
	if (pref == NULL || pref->plugin_id[0] == '\0' || out == NULL || cap == 0) {
		return false;
	}
	const char *src = u_status_pref_source_str(pref->source);
	(void)snprintf(out, cap, "%.*s for every screen (%s); a per-screen choice still wins",
	               (int)sizeof(pref->plugin_id), pref->plugin_id, src != NULL ? src : "unknown source");
	return true;
}

void
u_status_service_add_cjson(cJSON *root, const struct xrt_status_snapshot *snap)
{
	const struct xrt_status_service *sv = &snap->service;
	const bool known = sv->pid != 0 || sv->start_unix_s != 0 || sv->git_tag[0] != '\0' || sv->log_path[0] != '\0';
	if (!known) {
		cJSON_AddNullToObject(root, "service");
	} else {
		cJSON *o = cJSON_AddObjectToObject(root, "service");
		if (sv->pid != 0) {
			cJSON_AddNumberToObject(o, "pid", (double)sv->pid);
		} else {
			cJSON_AddNullToObject(o, "pid");
		}
		if (sv->start_unix_s > 0) {
			char iso[32];
			u_status_unix_time_str(sv->start_unix_s, true, iso, sizeof(iso));
			cJSON_AddNumberToObject(o, "start_unix", (double)sv->start_unix_s);
			add_str_or_null(o, "start", iso);
		} else {
			cJSON_AddNullToObject(o, "start_unix");
			cJSON_AddNullToObject(o, "start");
		}
		add_str_or_null(o, "git_tag", sv->git_tag);
		add_str_or_null(o, "log_path", sv->log_path);
	}

	const struct xrt_status_reporter *rp = &snap->reporter;
	cJSON *r = cJSON_AddObjectToObject(root, "reporter");
	add_str_or_null(r, "git_tag", rp->git_tag);
	if (rp->pid != 0) {
		cJSON_AddNumberToObject(r, "pid", (double)rp->pid);
	} else {
		cJSON_AddNullToObject(r, "pid");
	}
	// The service's tag: its own block, else (from the service) the runtime block it filled.
	const char *svc_tag = sv->git_tag;
	if (svc_tag[0] == '\0' && snap->source == XRT_STATUS_SOURCE_SERVICE) {
		svc_tag = snap->runtime.git_tag;
	}
	if (rp->git_tag[0] == '\0' || svc_tag[0] == '\0') {
		cJSON_AddNullToObject(r, "matches_service");
	} else {
		cJSON_AddBoolToObject(r, "matches_service", strcmp(rp->git_tag, svc_tag) == 0);
	}
}

cJSON *
u_status_snapshot_to_cjson(const struct xrt_status_snapshot *snap)
{
	cJSON *root = cJSON_CreateObject();
	if (snap == NULL) {
		return root;
	}
	cJSON_AddNumberToObject(root, "schema", (double)snap->schema); // always first
	cJSON_AddStringToObject(root, "source", u_status_source_str(snap->source));

	cJSON *gen = cJSON_AddObjectToObject(root, "generation");
	cJSON_AddNumberToObject(gen, "topology", (double)snap->generation.topology);
	cJSON_AddNumberToObject(gen, "status", (double)snap->generation.status);
	cJSON_AddNumberToObject(gen, "conversion", (double)snap->generation.conversion);

	cJSON *rt = cJSON_AddObjectToObject(root, "runtime");
	cJSON_AddStringToObject(rt, "version", snap->runtime.version);
	cJSON_AddStringToObject(rt, "git_tag", snap->runtime.git_tag);
	cJSON_AddNumberToObject(rt, "plugin_abi", (double)snap->runtime.plugin_abi);
	add_str_or_null(rt, "active_openxr_runtime", snap->runtime.active_openxr_runtime);

	cJSON *pl = cJSON_AddArrayToObject(root, "plugins");
	for (uint32_t i = 0; i < snap->plugin_count && i < XRT_STATUS_MAX_PLUGINS; i++) {
		const struct xrt_status_plugin *p = &snap->plugins[i];
		cJSON *o = cJSON_CreateObject();
		cJSON_AddStringToObject(o, "id", p->id);
		cJSON_AddStringToObject(o, "name", p->name);
		cJSON_AddStringToObject(o, "vendor", p->vendor);
		cJSON_AddStringToObject(o, "version", p->version);
		cJSON_AddStringToObject(o, "load", p->load);
		cJSON_AddStringToObject(o, "platform_state", u_status_platform_state_str(p->platform_state));
		cJSON_AddStringToObject(o, "hint", p->hint);
		cJSON_AddBoolToObject(o, "fallback", p->fallback);
		cJSON_AddBoolToObject(o, "enabled", !p->disabled);
		cJSON_AddNumberToObject(o, "probe_order", (double)p->probe_order);
		add_licence(o, &p->licence);
		u_status_remedy_add_cjson(o, &p->remedy);
		cJSON_AddItemToArray(pl, o);
	}

	cJSON *sc = cJSON_AddArrayToObject(root, "screens");
	for (uint32_t i = 0; i < snap->screen_count && i < XRT_STATUS_MAX_SCREENS; i++) {
		cJSON_AddItemToArray(sc, screen_to_cjson(&snap->screens[i]));
	}

	cJSON *cl = cJSON_AddArrayToObject(root, "clients");
	for (uint32_t i = 0; i < snap->client_count && i < XRT_STATUS_MAX_CLIENTS; i++) {
		cJSON_AddItemToArray(cl, client_to_cjson(&snap->clients[i]));
	}

	cJSON *ws = cJSON_AddObjectToObject(root, "workspace");
	cJSON_AddBoolToObject(ws, "enabled", snap->workspace.enabled);
	add_str_or_null(ws, "controller", snap->workspace.controller);
	// ADR-052: the screens the workspace presents on (additive; [] when off).
	cJSON *wss = cJSON_AddArrayToObject(ws, "screens");
	for (uint32_t i = 0; i < snap->workspace.screen_count && i < XRT_STATUS_WORKSPACE_MAX_SCREENS; i++) {
		const struct xrt_status_workspace_screen *w = &snap->workspace.screens[i];
		cJSON *o = cJSON_CreateObject();
		add_hex_id(o, "id", w->id);
		cJSON_AddBoolToObject(o, "primary", w->primary);
		cJSON_AddBoolToObject(o, "woven", w->woven);
		cJSON_AddItemToArray(wss, o);
	}

	add_warnings(root, snap->warnings, snap->warning_count);

	// ADR-053: conversion providers + per-task rows (keys only added; schema stays 1).
	cJSON *cp = cJSON_AddArrayToObject(root, "conv_providers");
	const uint32_t ncp = snap->conv_provider_count < XRT_STATUS_MAX_CONV_PROVIDERS ? snap->conv_provider_count
	                                                                               : XRT_STATUS_MAX_CONV_PROVIDERS;
	for (uint32_t i = 0; i < ncp; i++) {
		cJSON_AddItemToArray(cp, u_status_conv_provider_to_cjson(&snap->conv_providers[i]));
	}
	cJSON *ct = cJSON_AddArrayToObject(root, "conv_tasks");
	for (uint32_t i = 0; i < snap->conv_task_count && i < XRT_STATUS_MAX_CONV_TASKS; i++) {
		cJSON_AddItemToArray(ct, u_status_conv_task_to_cjson(&snap->conv_tasks[i], snap->conv_providers, ncp));
	}
	// ADR-053 P4: the model store's packs (keys only added; the schema stays 1).
	u_status_conv_store_add_cjson(root, snap);
	// ADR-034 Am.5: per-client live input holders (keys only added; the schema stays 1).
	u_status_input_holders_add_cjson(root, snap->input_holders,
	                                 snap->input_holder_count < XRT_STATUS_MAX_CLIENTS ? snap->input_holder_count
	                                                                                   : XRT_STATUS_MAX_CLIENTS);
	// The global display-driver preference (keys only added; the schema stays 1).
	u_status_dp_preference_add_cjson(root, &snap->dp_preference);
	// Why headless (null from the service), the service process and the process
	// that rendered this (keys only added; the schema stays 1).
	add_str_or_null(root, "source_reason", snap->source_reason);
	add_str_or_null(root, "source_detail", snap->source_detail);
	u_status_service_add_cjson(root, snap);
	// The service's failure ring + the clients' pre-connect log tail, newest
	// first (keys only added; the schema stays 1).
	add_failures(root, "recent_failures", snap->recent_failures, snap->recent_failure_count,
	             XRT_STATUS_MAX_RECENT_FAILURES);
	cJSON *cf = cJSON_AddObjectToObject(root, "client_failures");
	add_str_or_null(cf, "path", snap->client_failures_path);
	add_failures(cf, "entries", snap->client_failures, snap->client_failure_count, XRT_STATUS_MAX_CLIENT_FAILURES);
	return root;
}


/*
 *
 * Text (§7).
 *
 */

//! Screen-table column widths (characters), design §7.
#define STATUS_COL_IDX 2
#define STATUS_COL_DEVICE 13
#define STATUS_COL_NAME 20
#define STATUS_COL_DESKTOP 22
#define STATUS_COL_MODE 13
#define STATUS_COL_CLAIM 21
#define STATUS_COL_TRACKING 12
#define STATUS_COL_LENS 5
#define STATUS_COL_VENDOR 15

struct text_buf
{
	char *buf;
	size_t cap;
	size_t len; //!< Length the full text needs so far.
};

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static void
tb_printf(struct text_buf *t, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	const size_t room = t->len < t->cap ? t->cap - t->len : 0;
	const int n = vsnprintf(room > 0 ? t->buf + t->len : NULL, room, fmt, ap);
	va_end(ap);
	if (n > 0) {
		t->len += (size_t)n;
	}
}

/*!
 * One table cell: @p s cut to @p width characters (code points, so "—" and
 * "·" count as one column) and padded with spaces to @p width, then one space.
 * A cut never splits a UTF-8 sequence.
 */
static void
tb_cell(struct text_buf *t, const char *s, uint32_t width)
{
	char cell[256];
	size_t out = 0;
	uint32_t cols = 0;
	for (size_t i = 0; s[i] != '\0';) {
		size_t n = 1;
		const unsigned char c = (unsigned char)s[i];
		if (c >= 0xF0) {
			n = 4;
		} else if (c >= 0xE0) {
			n = 3;
		} else if (c >= 0xC0) {
			n = 2;
		}
		if (cols == width || out + n >= sizeof(cell)) {
			break;
		}
		size_t k = 0;
		while (k < n && s[i + k] != '\0') {
			cell[out++] = s[i + k];
			k++;
		}
		i += k;
		cols++;
	}
	while (cols < width && out + 1 < sizeof(cell)) {
		cell[out++] = ' ';
		cols++;
	}
	cell[out] = '\0';
	tb_printf(t, "%s ", cell);
}

//! "\\.\DISPLAY5" -> "DISPLAY5"; empty -> the hex id.
static const char *
short_screen_name(const struct xrt_status_snapshot *snap, uint64_t id, char *buf, size_t cap)
{
	for (uint32_t i = 0; i < snap->screen_count && i < XRT_STATUS_MAX_SCREENS; i++) {
		const struct xrt_status_screen *s = &snap->screens[i];
		if (s->id != id || s->device_name[0] == '\0') {
			continue;
		}
		const char *n = s->device_name;
		if (strncmp(n, "\\\\.\\", 4) == 0) {
			n += 4;
		}
		(void)snprintf(buf, cap, "%s", n);
		return buf;
	}
	if (id == 0) {
		(void)snprintf(buf, cap, "—");
	} else {
		(void)snprintf(buf, cap, "0x%016llx", (unsigned long long)id);
	}
	return buf;
}

//! A long serial as "QALA…0011"; short ones verbatim.
static void
abbrev_serial(const char *serial, char *buf, size_t cap)
{
	const size_t n = strlen(serial);
	if (n > 10) {
		(void)snprintf(buf, cap, "%.4s…%s", serial, serial + n - 4);
	} else {
		(void)snprintf(buf, cap, "%s", serial);
	}
}

static void
format_screen(struct text_buf *t, const struct xrt_status_screen *s)
{
	char desk[64];
	if (s->desktop.scale > 0.0f) {
		(void)snprintf(desk, sizeof(desk), "%ux%u @%d,%d x%g", s->desktop.width, s->desktop.height,
		               s->desktop.left, s->desktop.top, (double)s->desktop.scale);
	} else {
		(void)snprintf(desk, sizeof(desk), "%ux%u @%d,%d", s->desktop.width, s->desktop.height, s->desktop.left,
		               s->desktop.top);
	}
	if (s->desktop.source == XRT_STATUS_DESKTOP_SOURCE_UNKNOWN) {
		(void)snprintf(desk, sizeof(desk), "%ux%u @unknown", s->desktop.width, s->desktop.height);
	}
	char mode[32];
	if (s->native.refresh_mhz > 0) {
		(void)snprintf(mode, sizeof(mode), "%ux%u@%u", s->desktop.width, s->desktop.height,
		               (s->native.refresh_mhz + 500u) / 1000u);
	} else {
		(void)snprintf(mode, sizeof(mode), "%ux%u", s->desktop.width, s->desktop.height);
	}
	char claim[96];
	if (s->claim.plugin_id[0] != '\0') {
		(void)snprintf(claim, sizeof(claim), "%s %s", s->claim.plugin_id,
		               u_status_confidence_str(s->claim.confidence));
	} else {
		(void)snprintf(claim, sizeof(claim), "unclaimed");
	}
	const char *lens = s->vendor.present ? u_status_vendor_lens_str(s->vendor.lens) : "—";
	char vendor[64];
	if (s->vendor.present) {
		char ser[32];
		abbrev_serial(s->vendor.serial, ser, sizeof(ser));
		(void)snprintf(vendor, sizeof(vendor), "%s  %s", s->vendor.model, ser);
	} else {
		(void)snprintf(vendor, sizeof(vendor), "—");
	}
	char warns[160] = "";
	size_t wl = 0;
	for (uint32_t i = 0; i < s->warning_count && i < XRT_STATUS_MAX_WARNINGS; i++) {
		int n = snprintf(warns + wl, sizeof(warns) - wl, "%s%s", i > 0 ? "," : "", s->warnings[i].code);
		if (n < 0 || (size_t)n >= sizeof(warns) - wl) {
			break;
		}
		wl += (size_t)n;
	}
	if (warns[0] == '\0') {
		(void)snprintf(warns, sizeof(warns), "—");
	}

	char idx[16];
	(void)snprintf(idx, sizeof(idx), "%u", s->index);
	tb_printf(t, " ");
	tb_cell(t, idx, STATUS_COL_IDX);
	tb_cell(t, s->device_name[0] != '\0' ? s->device_name : "—", STATUS_COL_DEVICE);
	tb_cell(t, s->friendly_name[0] != '\0' ? s->friendly_name : "—", STATUS_COL_NAME);
	tb_cell(t, desk, STATUS_COL_DESKTOP);
	tb_cell(t, mode, STATUS_COL_MODE);
	tb_cell(t, claim, STATUS_COL_CLAIM);
	tb_cell(t, u_status_tracking_str(s->eye_tracking.state), STATUS_COL_TRACKING);
	tb_cell(t, lens, STATUS_COL_LENS);
	tb_cell(t, vendor, STATUS_COL_VENDOR);
	tb_printf(t, "%s\n", warns);

	// Roles + bound DPs.
	char roles[96] = "";
	size_t rl = 0;
	const struct
	{
		bool on;
		const char *name;
	} rs[] = {{s->roles.os_main, "OS main"},
	          {s->roles.runtime_default, "runtime default"},
	          {s->roles.vendor_primary, "vendor primary"}};
	for (size_t i = 0; i < sizeof(rs) / sizeof(rs[0]); i++) {
		if (!rs[i].on) {
			continue;
		}
		int n = snprintf(roles + rl, sizeof(roles) - rl, "%s%s", rl > 0 ? " · " : "", rs[i].name);
		if (n > 0 && (size_t)n < sizeof(roles) - rl) {
			rl += (size_t)n;
		}
	}
	tb_printf(t, "    roles: %s · DPs: ", rl > 0 ? roles : "—");
	if (s->dp_count == 0) {
		tb_printf(t, "none");
	}
	for (uint32_t i = 0; i < s->dp_count && i < XRT_STATUS_MAX_SCREEN_DPS; i++) {
		const struct xrt_status_dp *dp = &s->dps[i];
		tb_printf(t, "%sclient %u %s %s (%s)", i > 0 ? ", " : "", dp->client_id, u_status_dp_api_str(dp->api),
		          u_status_dp_kind_str(dp->kind), u_status_dp_backend_str(dp->backend));
	}
	tb_printf(t, "\n");

	for (uint32_t i = 0; i < s->warning_count && i < XRT_STATUS_MAX_WARNINGS; i++) {
		const struct xrt_status_warning *w = &s->warnings[i];
		tb_printf(t, "    [%s] %s: %s\n", u_status_level_str(w->level), w->code, w->text);
	}
}

//! One failure line: `<prefix><time> <stage> <code>: <text> (xN) [exe pid]`.
static void
format_failure(struct text_buf *t, const char *prefix, const struct xrt_status_failure *f, bool who)
{
	char iso[32];
	u_status_unix_time_str(f->time_unix_ms / 1000, true, iso, sizeof(iso));
	tb_printf(t, "%s%s %s %s%s%s", prefix, iso, f->stage, f->code, f->text[0] != '\0' ? ": " : "", f->text);
	if (f->repeat > 0) {
		tb_printf(t, " (x%u)", f->repeat + 1);
	}
	if (who) {
		tb_printf(t, "  [%s pid %lld]", f->exe[0] != '\0' ? f->exe : "?", (long long)f->pid);
	}
	tb_printf(t, "\n");
}

static void
format_client(struct text_buf *t, const struct xrt_status_snapshot *snap, const struct xrt_status_client *c)
{
	char owner[80];
	short_screen_name(snap, c->owner_screen, owner, sizeof(owner));
	tb_printf(t, " %-2u %s  %s  %s  lease %s", c->id, c->name[0] != '\0' ? c->name : "?",
	          u_status_client_class_str(c->client_class, c->class_verified), u_status_presenter_str(c->presenter),
	          u_status_lease_str(c->lease));
	if (c->window.valid) {
		tb_printf(t, "  window %d,%d %ux%u", c->window.left, c->window.top, c->window.width, c->window.height);
	}
	tb_printf(t, "  owner %s\n", owner);

	tb_printf(t, "    segments gen %llu:", (unsigned long long)c->segments.generation);
	if (c->segments.count == 0) {
		tb_printf(t, " none");
	}
	for (uint32_t i = 0; i < c->segments.count && i < XRT_STATUS_MAX_SEGMENTS; i++) {
		const struct xrt_status_segment *it = &c->segments.items[i];
		char sn[80];
		short_screen_name(snap, it->screen, sn, sizeof(sn));
		tb_printf(t, " [%s %d,%d %ux%u %s eyes=%s]", sn, it->canvas.x, it->canvas.y, it->canvas.w, it->canvas.h,
		          it->woven ? "woven" : (it->has_dp ? "flat" : "flat no-DP"),
		          u_status_eye_source_str(it->eye_source));
	}
	tb_printf(t, "\n");
	tb_printf(t, "    views %u/%u (reported %u)   paint %llu present %llu skip %llu   weave: %s\n", c->views.active,
	          c->views.capacity, c->views.reported, (unsigned long long)c->integrity.paint,
	          (unsigned long long)c->integrity.present, (unsigned long long)c->integrity.skip,
	          c->integrity.weave_placement[0] != '\0' ? c->integrity.weave_placement : "—");
	if (c->visibility.tracked) {
		tb_printf(t, "    visibility: %s (%s%s%s)%s\n",
		          c->visibility.hidden_everywhere ? "hidden everywhere"
		          : c->visibility.hidden          ? "hidden"
		                                          : "visible",
		          c->visibility.reason, c->visibility.occluder[0] != '\0' ? ", covered by " : "",
		          c->visibility.occluder,
		          c->visibility.hidden_everywhere ? " - lens 2D, weave skipped"
		          : c->visibility.hidden          ? " - lens 2D"
		                                          : "");
	}
	if (c->last_error.time_unix_ms > 0) {
		format_failure(t, "    last error: ", &c->last_error, false);
	}
}

size_t
u_status_snapshot_format_text(const struct xrt_status_snapshot *snap, char *buf, size_t cap)
{
	struct text_buf t = {buf, buf != NULL ? cap : 0, 0};
	if (t.cap > 0) {
		t.buf[0] = '\0';
	}
	if (snap == NULL) {
		return 0;
	}

	// Header.
	tb_printf(&t, "DisplayXR %s (%s)  ·  source: %s", snap->runtime.version, snap->runtime.git_tag,
	          u_status_source_str(snap->source));
	if (snap->source == XRT_STATUS_SOURCE_HEADLESS && snap->source_reason[0] != '\0') {
		tb_printf(&t, " (%s)", snap->source_reason);
	}
	if (snap->source == XRT_STATUS_SOURCE_SERVICE) {
		tb_printf(&t, " (gen %llu/%llu/%llu)", (unsigned long long)snap->generation.topology,
		          (unsigned long long)snap->generation.status, (unsigned long long)snap->generation.conversion);
	}
	tb_printf(&t, "  ·  plug-ins: ");
	if (snap->plugin_count == 0) {
		tb_printf(&t, "none");
	}
	for (uint32_t i = 0; i < snap->plugin_count && i < XRT_STATUS_MAX_PLUGINS; i++) {
		const struct xrt_status_plugin *p = &snap->plugins[i];
		const char *state = p->fallback ? "fallback"
		                    : p->platform_state != XRT_PLUGIN_PLATFORM_STATE_UNKNOWN
		                        ? u_status_platform_state_str(p->platform_state)
		                        : p->load;
		tb_printf(&t, "%s%s %s", i > 0 ? ", " : "", p->id, state);
	}
	tb_printf(&t, "\n");
	// The service process, when one answered (or the version gate named it).
	if (snap->service.pid != 0 || snap->service.git_tag[0] != '\0') {
		const char *sep = "SERVICE  ";
		if (snap->service.pid != 0) {
			tb_printf(&t, "%spid %lld", sep, (long long)snap->service.pid);
			sep = "  ·  ";
		}
		if (snap->service.start_unix_s > 0) {
			char iso[32];
			u_status_unix_time_str(snap->service.start_unix_s, true, iso, sizeof(iso));
			tb_printf(&t, "%ssince %s", sep, iso);
			sep = "  ·  ";
		}
		if (snap->service.git_tag[0] != '\0') {
			tb_printf(&t, "%s%s", sep, snap->service.git_tag);
			sep = "  ·  ";
			if (snap->reporter.git_tag[0] != '\0' &&
			    strcmp(snap->reporter.git_tag, snap->service.git_tag) != 0) {
				tb_printf(&t, " (this CLI: %s)", snap->reporter.git_tag);
			}
		}
		if (snap->service.log_path[0] != '\0') {
			tb_printf(&t, "%slog %s", sep, snap->service.log_path);
		}
		tb_printf(&t, "\n");
	}
	// ADR-045 Amendment 2026-11-22: one line per plug-in with an update notice.
	for (uint32_t i = 0; i < snap->plugin_count && i < XRT_STATUS_MAX_PLUGINS; i++) {
		char line[512];
		if (u_status_remedy_format(&snap->plugins[i].remedy, line, sizeof(line))) {
			tb_printf(&t, "PLUG-IN  %s: %s\n", snap->plugins[i].id, line);
		}
	}
	// The global display-driver preference: one line, only when one is set.
	{
		char line[160];
		if (u_status_dp_preference_format(&snap->dp_preference, line, sizeof(line))) {
			tb_printf(&t, "DP PREF  %s\n", line);
		}
	}

	// Screens.
	uint32_t claimed = 0, verified = 0, tracking = 0;
	const uint32_t ns = snap->screen_count < XRT_STATUS_MAX_SCREENS ? snap->screen_count : XRT_STATUS_MAX_SCREENS;
	for (uint32_t i = 0; i < ns; i++) {
		const struct xrt_status_screen *s = &snap->screens[i];
		claimed += s->claim.plugin_id[0] != '\0' ? 1u : 0u;
		verified += s->claim.confidence == (uint32_t)XRT_DISPLAY_CLAIM_VERIFIED ? 1u : 0u;
		tracking += s->eye_tracking.state == XRT_STATUS_TRACKING_TRACKING ? 1u : 0u;
	}
	tb_printf(&t, "SCREENS  %u monitor%s · %u claimed (%u VERIFIED) · %u tracking\n", ns, ns == 1 ? "" : "s",
	          claimed, verified, tracking);
	tb_printf(&t, " ");
	tb_cell(&t, "#", STATUS_COL_IDX);
	tb_cell(&t, "device", STATUS_COL_DEVICE);
	tb_cell(&t, "name", STATUS_COL_NAME);
	tb_cell(&t, "desktop", STATUS_COL_DESKTOP);
	tb_cell(&t, "mode", STATUS_COL_MODE);
	tb_cell(&t, "claim", STATUS_COL_CLAIM);
	tb_cell(&t, "tracking", STATUS_COL_TRACKING);
	tb_cell(&t, "lens", STATUS_COL_LENS);
	tb_cell(&t, "vendor", STATUS_COL_VENDOR);
	tb_printf(&t, "warnings\n");
	for (uint32_t i = 0; i < ns; i++) {
		format_screen(&t, &snap->screens[i]);
	}

	// Windows.
	const uint32_t nc = snap->client_count < XRT_STATUS_MAX_CLIENTS ? snap->client_count : XRT_STATUS_MAX_CLIENTS;
	if (snap->source == XRT_STATUS_SOURCE_HEADLESS) {
		tb_printf(&t, "WINDOWS  — (headless: no live clients)\n");
	} else {
		tb_printf(&t, "WINDOWS  %u client%s\n", nc, nc == 1 ? "" : "s");
		for (uint32_t i = 0; i < nc; i++) {
			format_client(&t, snap, &snap->clients[i]);
		}
	}

	// ADR-053 conversion providers + the selected row per task.
	const uint32_t ncp = snap->conv_provider_count < XRT_STATUS_MAX_CONV_PROVIDERS ? snap->conv_provider_count
	                                                                               : XRT_STATUS_MAX_CONV_PROVIDERS;
	const uint32_t nct =
	    snap->conv_task_count < XRT_STATUS_MAX_CONV_TASKS ? snap->conv_task_count : XRT_STATUS_MAX_CONV_TASKS;
	if (ncp > 0 || nct > 0) {
		tb_printf(&t, "CONVERSION  %u provider%s", ncp, ncp == 1 ? "" : "s");
		for (uint32_t i = 0; i < ncp; i++) {
			const struct xrt_status_conv_provider *p = &snap->conv_providers[i];
			tb_printf(&t, "%s%s %s%s%s", i > 0 ? ", " : " · ", p->id, p->load,
			          p->enabled ? "" : " (disabled)", p->hidden ? " (hidden)" : "");
		}
		tb_printf(&t, "\n");
	}
	for (uint32_t i = 0; i < nct; i++) {
		const struct xrt_status_conv_task *c = &snap->conv_tasks[i];
		if (!c->selected) {
			continue;
		}
		const char *pid = c->provider < ncp ? snap->conv_providers[c->provider].id : "?";
		tb_printf(&t, "  %-18s %s%s/%u  %s", c->task_name, pid, c->composed ? "+viewsyn" : "", c->cap_id,
		          c->state_name);
		if (c->streams > 0 || c->jobs_queued > 0) {
			tb_printf(&t, "  streams %u jobs %u", c->streams, c->jobs_queued);
		}
		tb_printf(&t, "\n");
	}

	// The service's failure ring and the clients' pre-connect log (newest first; a few lines each).
	const uint32_t nrf = snap->recent_failure_count < XRT_STATUS_MAX_RECENT_FAILURES
	                         ? snap->recent_failure_count
	                         : XRT_STATUS_MAX_RECENT_FAILURES;
	if (nrf > 0) {
		tb_printf(&t, "FAILURES  %u recent (service)\n", nrf);
		for (uint32_t i = 0; i < nrf && i < 5; i++) {
			format_failure(&t, "  ", &snap->recent_failures[i], true);
		}
	}
	const uint32_t ncf = snap->client_failure_count < XRT_STATUS_MAX_CLIENT_FAILURES
	                         ? snap->client_failure_count
	                         : XRT_STATUS_MAX_CLIENT_FAILURES;
	if (ncf > 0) {
		tb_printf(&t, "CLIENT FAILURES  %u before reaching the service (%s)\n", ncf,
		          snap->client_failures_path);
		for (uint32_t i = 0; i < ncf && i < 5; i++) {
			format_failure(&t, "  ", &snap->client_failures[i], true);
		}
	}

	// Workspace + system warnings.
	if (snap->workspace.enabled) {
		tb_printf(&t, "WORKSPACE  on · controller %s",
		          snap->workspace.controller[0] != '\0' ? snap->workspace.controller : "?");
		// ADR-052: the screens it presents on (* = primary, ~ = no live DP).
		if (snap->workspace.screen_count > 0) {
			tb_printf(&t, " · screens");
			for (uint32_t i = 0; i < snap->workspace.screen_count && i < XRT_STATUS_WORKSPACE_MAX_SCREENS;
			     i++) {
				const struct xrt_status_workspace_screen *w = &snap->workspace.screens[i];
				tb_printf(&t, " 0x%llx%s%s", (unsigned long long)w->id, w->primary ? "*" : "",
				          w->woven ? "" : "~");
			}
		}
		tb_printf(&t, "\n");
	}
	if (snap->warning_count > 0) {
		tb_printf(&t, "WARNINGS\n");
		for (uint32_t i = 0; i < snap->warning_count && i < XRT_STATUS_MAX_WARNINGS; i++) {
			const struct xrt_status_warning *w = &snap->warnings[i];
			tb_printf(&t, "  [%s] %s: %s\n", u_status_level_str(w->level), w->code, w->text);
		}
	}
	return t.len;
}
