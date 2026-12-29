// Copyright 2019, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Common file for the CLI program.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 */

#pragma once

#include <stdbool.h>
#include <stdio.h>
#include <string.h>


#ifdef __cplusplus
extern "C" {
#endif


int
cli_cmd_info(int argc, const char **argv);

int
cli_cmd_selftest(int argc, const char **argv);

int
cli_cmd_dp(int argc, const char **argv);

//! `perf` - read/write the persisted performance settings (#1252).
int
cli_cmd_perf(int argc, const char **argv);

int
cli_cmd_input(int argc, const char **argv);

//! `tracking` - viewer-tracking providers (ADR-054 N6 Part 2).
int
cli_cmd_tracking(int argc, const char **argv);

//! `tracking calibrate [solve|apply]` - mirror-alignment camera-pose calibration (tracking-provider-discovery.md).
int
cli_cmd_tracking_calibrate(int argc, const char **argv);

//! `tracking calibrate mirror solve` - mirror pattern calibration solver on an observation file.
int
cli_cmd_tracking_calibrate_mirror(int argc, const char **argv);

int
cli_cmd_runtime(int argc, const char **argv);

int
cli_cmd_displays(int argc, const char **argv);

int
cli_cmd_probe(int argc, const char **argv);

//! `status [--json] [--watch [--interval ms]]` — the display status snapshot (ADR-051).
int
cli_cmd_status(int argc, const char **argv);

struct xrt_status_snapshot;

/*!
 * Build the HEADLESS status snapshot in this process (an instance + system,
 * no compositor — what a process starting now would get). Shared by `status`
 * and `dp list`'s `screens[]`.
 */
void
cli_status_build_headless(struct xrt_status_snapshot *out);

/*!
 * The status snapshot `status` would print: the running service's over DIAG,
 * else the headless build. Returns 1 (service), 0 (headless) or -1 (the
 * service is wedged: nothing built, cli_ipc_connect said why).
 */
int
cli_status_fetch(struct xrt_status_snapshot *out);

struct cJSON;

/*!
 * `report`: the document `status --json` prints (the service's snapshot over
 * DIAG, else the headless build), or NULL when none was built (a wedged
 * service). @p out_fetch always gets `{ service_reached, xrt_result, reason,
 * source }`. The caller deletes both.
 */
struct cJSON *
cli_status_report_json(struct cJSON **out_fetch);

//! `runtime status --json`: the OpenXR loader's ActiveRuntime chain and its conflicts.
struct cJSON *
cli_runtime_status_json(void);

/*!
 * `catalog <argv[2..]>` with its results written to @p out instead of stdout
 * (`report` reads `catalog list --installed --json` this way). Returns the exit code.
 */
int
cli_catalog_run_to(FILE *out, int argc, const char **argv);

//! `report [--json] [--zip <path>]`: one support report (status, info, runtime, components, providers, logs).
int
cli_cmd_report(int argc, const char **argv);

/*!
 * Resolve a typed screen key against the connected screens (full claim
 * resolution, as `dp use --screen`): @p out_key the current key, @p out_legacy
 * its legacy EDID form ("" when the same). False when no connected screen has it.
 */
bool
cli_screen_key_lookup(const char *key, char *out_key, size_t key_cap, char *out_legacy, size_t legacy_cap);

//! What cli_poke_service_reprobe_quiet got.
enum cli_poke_result
{
	CLI_POKE_DONE = 0,         //!< the service re-probed
	CLI_POKE_REFUSED = 1,      //!< it refused the request (@p out_xret says why)
	CLI_POKE_NO_SERVICE = 2,   //!< no service reachable
	CLI_POKE_VERSION_SKEW = 3, //!< a service of another build refused this CLI (the git-tag gate)
};

//! Ask a running service to re-probe the displays (DIAG), silently: an enum cli_poke_result.
int
cli_poke_service_reprobe_quiet(int *out_xret);

//! Say that a service of another build refused this CLI and who sees the stored write.
void
cli_poke_say_version_skew(bool live_setting);

int
cli_cmd_clients(int argc, const char **argv);

//! `camera calibration list|show|set-placement|reset` — the camera calibration store (local).
int
cli_cmd_camera_calibration(int argc, const char **argv);

struct cJSON;

//! `status --json`: each `screens[i]` gains `camera_calibrations`, the root `camera_calibration`.
void
cli_camera_calibration_annotate_status(struct cJSON *root);

//! `info --json`: the root gains `camera_calibration` (store paths, viewer iris scale, every record).
void
cli_camera_calibration_annotate_info(struct cJSON *root);

/*! ADR-057: `conv run <task> <in> [<in-right>] <out>` (a job, file to file),
 *  `conv consent <id> grant|revoke|status` and `conv camera-block <sog> --facts <json>`. */
int
cli_cmd_conv_run(int argc, const char **argv);

int
cli_cmd_conv_consent(int argc, const char **argv);

int
cli_cmd_conv_camera_block(int argc, const char **argv);

//! `conv credential set|delete|status <name>`: the OS credential store a provider setting names.
int
cli_cmd_conv_credential(int argc, const char **argv);

//! `conv list|status|warm|enable|disable|use|reset|models` — conversion providers (ADR-053).
int
cli_cmd_conv(int argc, const char **argv);

//! `catalog list|show|install|uninstall|update|outdated` — the DisplayXR Catalog through dxr-get (ADR-064 step 4).
int
cli_cmd_catalog(int argc, const char **argv);

struct cli_query_result;

/*!
 * `lift_caps` from the RUNNING service (ADR-053 §7.1: the CLI never loads a
 * second model instance): one DIAG `lift_get_properties` when a service is
 * listening (never launched), recorded with @ref cli_query_set_lift_caps.
 * No service, or a build without IPC: @p r is left as the headless pass
 * filled it (the static dp-lift row note).
 *
 * TODO(#2003): once the service publishes its `dp-lift` conversion row, read
 * that row from the snapshot instead (same `lift_caps` JSON shape).
 */
void
cli_query_lift_caps_from_service(struct cli_query_result *r);

//! `workspace list|set|reset|launch` — workspace controllers + launch settings (dashboard phase 8).
int
cli_cmd_workspace(int argc, const char **argv);

int
cli_cmd_test(int argc, const char **argv);

//! `lift` — XR_DXR_lift (ADR-042): `lift caps`, `lift probe <image|dir>`.
int
cli_cmd_lift(int argc, const char **argv);

//! `camera` — XR_DXR_stereo_camera (ADR-043): `camera list|calib|probe`, over IPC (DIAG).
int
cli_cmd_camera(int argc, const char **argv);

//! `share` — XR_DXR_app_share (ADR-061): `share list|probe` aliases of `camera` for app entries, `share settings`.
int
cli_cmd_share(int argc, const char **argv);

//! `desktop` — XR_DXR_desktop_control (ADR-056): `desktop status|stop|resume|allow|deny|forget|audit`
//! over the user's store and audit log (local; never a backend, never the desktop).
int
cli_cmd_desktop(int argc, const char **argv);

/*!
 * True if @p flag appears anywhere in argv[2..]. Commands take raw
 * argc/argv; this is the one shared option-scan (e.g. `--json`).
 */
static inline bool
cli_has_flag(int argc, const char **argv, const char *flag)
{
	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], flag) == 0) {
			return true;
		}
	}
	return false;
}


#ifdef __cplusplus
}
#endif
