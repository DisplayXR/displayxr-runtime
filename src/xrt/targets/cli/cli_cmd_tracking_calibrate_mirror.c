// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  `tracking calibrate mirror solve` — the mirror pattern calibration's
 *         solver on an observation file (marker corners per view; no camera
 *         frame, and no camera is opened).
 *
 *   tracking calibrate mirror solve --in <file|-> [--hfov-deg X] [--no-distortion] [--json]
 *       Reads a `displayxr-mirror-observations` file (util/u_mirror_observations.h),
 *       runs math/m_mirror_pose.h and prints the camera pose, the intrinsics,
 *       their spread and every gate. It writes nothing: storing the result
 *       comes with the store's intrinsics fields, in a later change.
 *       Exit 0 = solved and every gate passed, 2 = refused or rejected, 1 = usage / unreadable.
 *
 * Contract: docs/specs/runtime/tracking-provider-discovery.md, "Mirror pattern calibration".
 */

#include "cli_common.h"

#include "math/m_mirror_pose.h"
#include "util/u_mirror_observations.h"

#include <cjson/cJSON.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P(...) printf(__VA_ARGS__)

static const char *
opt_value(int argc, const char **argv, const char *name)
{
	for (int i = 3; i + 1 < argc; i++) {
		if (strcmp(argv[i], name) == 0) {
			return argv[i + 1];
		}
	}
	return NULL;
}

static char *
read_all(const char *path)
{
	FILE *f = (strcmp(path, "-") == 0) ? stdin : fopen(path, "rb");
	if (f == NULL) {
		return NULL;
	}
	size_t cap = 65536, len = 0;
	char *buf = malloc(cap);
	while (buf != NULL) {
		const size_t got = fread(buf + len, 1, cap - len - 1, f);
		len += got;
		if (got == 0) {
			break;
		}
		if (len + 1 >= cap) {
			char *nb = realloc(buf, cap * 2);
			if (nb == NULL) {
				free(buf);
				buf = NULL;
				break;
			}
			buf = nb;
			cap *= 2;
		}
	}
	if (f != stdin) {
		fclose(f);
	}
	if (buf != NULL) {
		buf[len] = '\0';
	}
	return buf;
}

static cJSON *
vec_json(const double *v, int n)
{
	cJSON *a = cJSON_CreateArray();
	for (int i = 0; i < n; i++) {
		cJSON_AddItemToArray(a, cJSON_CreateNumber(v[i]));
	}
	return a;
}

//! A number, or null for NaN / infinity (JSON has neither).
static void
add_num(cJSON *o, const char *name, double v)
{
	if (isfinite(v)) {
		cJSON_AddNumberToObject(o, name, v);
	} else {
		cJSON_AddNullToObject(o, name);
	}
}

static cJSON *
gates_json(uint32_t flags)
{
	cJSON *a = cJSON_CreateArray();
	for (int b = 0; b < M_MIRROR_POSE_GATE_COUNT; b++) {
		if (flags & (1u << b)) {
			cJSON_AddItemToArray(a, cJSON_CreateString(m_mirror_pose_gate_str(1u << b)));
		}
	}
	return a;
}

static void
gates_text(uint32_t flags, char *out, size_t out_size)
{
	out[0] = '\0';
	for (int b = 0; b < M_MIRROR_POSE_GATE_COUNT; b++) {
		if (flags & (1u << b)) {
			const size_t len = strlen(out);
			snprintf(out + len, out_size - len, "%s%s", len ? ", " : "", m_mirror_pose_gate_str(1u << b));
		}
	}
	if (out[0] == '\0') {
		snprintf(out, out_size, "none");
	}
}

static void
print_json_result(const struct u_mirror_observations *obs, const struct m_mirror_pose_result *r, bool ok)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddBoolToObject(o, "ok", ok);
	cJSON_AddStringToObject(o, "status", m_mirror_pose_status_str(r->status));
	cJSON_AddStringToObject(o, "reason", r->reason);
	cJSON_AddStringToObject(o, "method", "mirror-pattern");
	cJSON_AddStringToObject(o, "solver_mode", "m");
	cJSON_AddStringToObject(o, "camera_key", obs->camera_key);
	cJSON_AddStringToObject(o, "screen", obs->screen);
	cJSON_AddBoolToObject(o, "synthetic", obs->synthetic);
	cJSON *g = cJSON_AddObjectToObject(o, "gates");
	cJSON_AddItemToObject(g, "reject", gates_json(r->reject_flags));
	cJSON_AddItemToObject(g, "warn", gates_json(r->warn_flags));

	// A rejected solve keeps its numbers for the report, under "estimate": never under the
	// names a store would read.
	cJSON *holder = o;
	if (r->solved && !ok) {
		holder = cJSON_AddObjectToObject(o, "estimate");
		cJSON_AddStringToObject(holder, "note", "rejected: for the report only, not to be stored");
	}
	if (r->solved) {
		cJSON *p = cJSON_AddObjectToObject(holder, "pose");
		cJSON_AddItemToObject(p, "t_m", vec_json(r->t_m, 3));
		cJSON_AddItemToObject(p, "q", vec_json(r->q, 4));
		cJSON_AddNumberToObject(p, "pitch_deg", r->pitch_deg);
		cJSON_AddNumberToObject(p, "yaw_deg", r->yaw_deg);
		cJSON_AddNumberToObject(p, "roll_deg", r->roll_deg);
		cJSON_AddNumberToObject(p, "focal_scale", 1.0);
		cJSON_AddBoolToObject(p, "tz_observable", true);

		cJSON *in = cJSON_AddObjectToObject(holder, "intrinsics");
		cJSON_AddNumberToObject(in, "width", obs->stream_width);
		cJSON_AddNumberToObject(in, "height", obs->stream_height);
		if (obs->has_crop) {
			cJSON *c = cJSON_AddArrayToObject(in, "crop");
			for (int k = 0; k < 4; k++) {
				cJSON_AddItemToArray(c, cJSON_CreateNumber(obs->crop[k]));
			}
		} else {
			cJSON_AddNullToObject(in, "crop");
		}
		cJSON_AddStringToObject(in, "mode", obs->mode);
		cJSON_AddNumberToObject(in, "fx", r->fx);
		cJSON_AddNumberToObject(in, "fy", r->fy);
		cJSON_AddNumberToObject(in, "cx", r->cx);
		cJSON_AddNumberToObject(in, "cy", r->cy);
		cJSON_AddStringToObject(in, "model", "radial2");
		cJSON_AddItemToObject(in, "k", vec_json(r->k, 2));
		cJSON *sg = cJSON_AddObjectToObject(in, "sigma");
		cJSON_AddNumberToObject(sg, "f", r->sigma_f);
		cJSON_AddNumberToObject(sg, "cx", r->sigma_cx);
		cJSON_AddNumberToObject(sg, "cy", r->sigma_cy);
		cJSON_AddItemToObject(sg, "k", vec_json(r->sigma_k, 2));
		cJSON *fr = cJSON_AddArrayToObject(in, "refined");
		if (r->freed_focal) {
			cJSON_AddItemToArray(fr, cJSON_CreateString("f"));
		}
		if (r->freed_k1) {
			cJSON_AddItemToArray(fr, cJSON_CreateString("k1"));
		}
		if (r->freed_principal) {
			cJSON_AddItemToArray(fr, cJSON_CreateString("cx"));
			cJSON_AddItemToArray(fr, cJSON_CreateString("cy"));
		}
		if (r->freed_k2) {
			cJSON_AddItemToArray(fr, cJSON_CreateString("k2"));
		}
		cJSON_AddStringToObject(in, "focal_start",
		                        r->focal_source == M_MIRROR_POSE_FOCAL_PLANAR ? "planar" : "prior-hfov");
		cJSON_AddNumberToObject(in, "hfov_deg", r->hfov_deg);

		cJSON *ps = cJSON_AddObjectToObject(holder, "pose_sigma");
		cJSON_AddStringToObject(ps, "kind", "formal: reported, never a gate");
		cJSON_AddItemToObject(ps, "t_m", vec_json(r->sigma_t_m, 3));
		cJSON_AddItemToObject(ps, "angles_deg", vec_json(r->sigma_angle_deg, 3));

		cJSON_AddNumberToObject(holder, "rms_px", r->rms_px);
		cJSON_AddNumberToObject(holder, "max_px", r->max_px);
		cJSON_AddNumberToObject(holder, "view_count", r->used_count);
		if (ok) {
			char setting[200];
			snprintf(setting, sizeof(setting), "%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f", r->t_m[0], r->t_m[1],
			         r->t_m[2], r->q[0], r->q[1], r->q[2], r->q[3]);
			cJSON_AddStringToObject(o, "setting", setting);
		}

		cJSON *lo = cJSON_AddObjectToObject(o, "leave_one_out");
		add_num(lo, "rms_px", r->loo_rms_px);
		add_num(lo, "ratio", r->loo_ratio);
		cJSON *sp = cJSON_AddObjectToObject(o, "spread");
		cJSON_AddStringToObject(sp, "kind", "over view subsets (each view dropped, random halves): the gate");
		cJSON *st = cJSON_AddArrayToObject(sp, "t_m");
		cJSON *sa = cJSON_AddArrayToObject(sp, "angles_deg");
		for (int k = 0; k < 3; k++) {
			cJSON_AddItemToArray(st, isfinite(r->spread_t_m[k]) ? cJSON_CreateNumber(r->spread_t_m[k])
			                                                    : cJSON_CreateNull());
			cJSON_AddItemToArray(sa, isfinite(r->spread_angle_deg[k])
			                             ? cJSON_CreateNumber(r->spread_angle_deg[k])
			                             : cJSON_CreateNull());
		}
		add_num(sp, "tz_m", r->spread_t_m[2]);
		add_num(sp, "f_rel", r->spread_focal_rel);
		add_num(sp, "cx_px", r->spread_principal_px[0]);
		add_num(sp, "cy_px", r->spread_principal_px[1]);
		cJSON_AddNumberToObject(sp, "subsets", r->subset_count);
		cJSON *co = cJSON_AddObjectToObject(o, "correlation");
		cJSON_AddNumberToObject(co, "f_tz", r->corr_f_tz);
		cJSON_AddNumberToObject(co, "f_mirror_distance", r->corr_f_distance);
		cJSON *fc = cJSON_AddObjectToObject(o, "focus_check");
		cJSON_AddStringToObject(fc, "kind",
		                        "far views' focal length against the near views' (a refocus shows here)");
		add_num(fc, "f_far_near_rel", r->focal_far_near_rel);

		cJSON *bi = cJSON_AddObjectToObject(o, "built_in_check");
		cJSON_AddStringToObject(bi, "kind", "reported, never an input");
		cJSON_AddBoolToObject(bi, "looks_built_in", r->looks_built_in);
		cJSON_AddNumberToObject(bi, "rotation_from_identity_deg", r->rotation_from_identity_deg);
		cJSON_AddNumberToObject(bi, "tz_mm", r->t_m[2] * 1000.0);
		cJSON_AddNumberToObject(bi, "edge_distance_mm", r->bezel_distance_m * 1000.0);
		if (!r->looks_built_in) {
			cJSON_AddStringToObject(bi, "note",
			                        "this does not look like a built-in camera - check the panel size");
		}
	} else {
		cJSON_AddNullToObject(o, "pose");
		cJSON_AddNullToObject(o, "intrinsics");
	}

	cJSON *set = cJSON_AddObjectToObject(o, "set");
	cJSON_AddNumberToObject(set, "views", r->view_count);
	cJSON_AddNumberToObject(set, "used", r->used_count);
	cJSON_AddNumberToObject(set, "refused", r->refused_count);
	cJSON_AddNumberToObject(set, "outliers", r->outlier_count);
	cJSON_AddNumberToObject(set, "tilted_views", r->tilted_views);
	cJSON_AddBoolToObject(set, "tilt_two_directions", r->tilt_two_directions);
	cJSON_AddNumberToObject(set, "distance_ratio", r->distance_ratio);

	cJSON *rc = cJSON_AddObjectToObject(o, "ruler_check");
	cJSON_AddNumberToObject(rc, "marker_id", obs->ruler_marker_id);
	cJSON_AddNumberToObject(rc, "expected_mm", obs->ruler_expected_mm);
	if (obs->has_ruler_measured) {
		cJSON_AddNumberToObject(rc, "measured_mm", obs->ruler_measured_mm);
	} else {
		cJSON_AddNullToObject(rc, "measured_mm");
	}
	cJSON_AddStringToObject(rc, "size_source", obs->size_source);

	cJSON *views = cJSON_AddArrayToObject(o, "views");
	for (int j = 0; j < r->view_count; j++) {
		cJSON *v = cJSON_CreateObject();
		cJSON_AddNumberToObject(v, "index", r->view_index[j]);
		cJSON_AddStringToObject(v, "state", m_mirror_pose_view_state_str(r->view_state[j]));
		cJSON_AddNumberToObject(v, "markers", obs->input.views[j].marker_count);
		if (r->view_distance_m[j] > 0.0) {
			cJSON_AddNumberToObject(v, "virtual_tilt_deg", r->view_tilt_deg[j]);
			cJSON_AddNumberToObject(v, "tilt_direction_deg", r->view_tilt_dir_deg[j]);
			cJSON_AddNumberToObject(v, "mirror_distance_m", r->view_distance_m[j]);
			cJSON_AddItemToObject(v, "mirror_normal", vec_json(r->view_normal[j], 3));
		}
		if (r->solved && r->view_state[j] == M_MIRROR_POSE_VIEW_USED) {
			cJSON_AddNumberToObject(v, "rms_px", r->view_rms_px[j]);
			add_num(v, "leave_one_out_rms_px", r->view_loo_rms_px[j]);
		}
		cJSON_AddItemToArray(views, v);
	}

	char *s = cJSON_Print(o);
	if (s != NULL) {
		P("%s\n", s);
		cJSON_free(s);
	}
	cJSON_Delete(o);
}

static void
print_text_result(const struct u_mirror_observations *obs, const struct m_mirror_pose_result *r, bool ok)
{
	char gates[320];
	if (!r->solved) {
		P("refused (%s): %s\n", m_mirror_pose_status_str(r->status), r->reason);
	} else if (!ok) {
		P("REJECTED (%s): %s\n", m_mirror_pose_status_str(r->status), r->reason);
		P("The numbers below are for the report only. They are not to be stored.\n");
	}
	P(" :: views: %d given, %d used, %d refused, %d dropped by the fit; %d tilted by the minimum or more%s; "
	  "far / near mirror distance %.2f\n",
	  r->view_count, r->used_count, r->refused_count, r->outlier_count, r->tilted_views,
	  r->tilt_two_directions ? " (two directions)" : "", r->distance_ratio);
	for (int j = 0; j < r->view_count; j++) {
		P("\t  view %-3d %-18s %2d markers", r->view_index[j], m_mirror_pose_view_state_str(r->view_state[j]),
		  obs->input.views[j].marker_count);
		if (r->view_distance_m[j] > 0.0) {
			P("  tilt %5.1f deg toward %6.1f deg  mirror at %.3f m", r->view_tilt_deg[j],
			  r->view_tilt_dir_deg[j], r->view_distance_m[j]);
		}
		if (r->solved && r->view_state[j] == M_MIRROR_POSE_VIEW_USED) {
			P("  rms %.3f px (held out %.3f)", r->view_rms_px[j], r->view_loo_rms_px[j]);
		}
		P("\n");
	}
	if (r->solved) {
		P(" :: camera pose (mirror pattern, %d views)\n", r->used_count);
		P("\tT_x, T_y = (%.2f, %.2f) mm   spread %.2f, %.2f mm   (formal sigma %.2f, %.2f)\n", r->t_m[0] * 1e3,
		  r->t_m[1] * 1e3, r->spread_t_m[0] * 1e3, r->spread_t_m[1] * 1e3, r->sigma_t_m[0] * 1e3,
		  r->sigma_t_m[1] * 1e3);
		P("\tT_z      = %.2f mm             spread %.2f mm         (formal sigma %.2f)   [its own gate]\n",
		  r->t_m[2] * 1e3, r->spread_t_m[2] * 1e3, r->sigma_t_m[2] * 1e3);
		P("\tR  = pitch %.3f, yaw %.3f, roll %.3f deg   spread %.3f, %.3f, %.3f deg\n", r->pitch_deg,
		  r->yaw_deg, r->roll_deg, r->spread_angle_deg[0], r->spread_angle_deg[1], r->spread_angle_deg[2]);
		P("\tq  = (%.6f, %.6f, %.6f, %.6f)\n", r->q[0], r->q[1], r->q[2], r->q[3]);
		P(" :: intrinsics for stream mode %s (%dx%d), model radial2\n", obs->mode, obs->stream_width,
		  obs->stream_height);
		P("\tf  = %.2f px (%.1f deg horizontal)   spread %.2f %%   (formal sigma %.2f px)%s\n", r->fx,
		  r->hfov_deg, r->spread_focal_rel * 100.0, r->sigma_f,
		  r->freed_focal                                  ? ""
		  : r->focal_source == M_MIRROR_POSE_FOCAL_PLANAR ? "   [planar start, not refined]"
		                                                  : "   [PRIOR, not refined]");
		P("\tcx, cy = (%.2f, %.2f) px%s\n", r->cx, r->cy, r->freed_principal ? "" : "   [image centre]");
		P("\tk1, k2 = (%.5f, %.5f)%s%s\n", r->k[0], r->k[1], r->freed_k1 ? "" : "   [k1 not refined]",
		  r->freed_k2 ? "" : "   [k2 not refined]");
		P(" :: quality\n");
		P("\tRMS %.3f px, max %.3f px;  leave-one-view-out %.3f px (x %.2f)\n", r->rms_px, r->max_px,
		  r->loo_rms_px, r->loo_ratio);
		P("\tcorrelation of f with T_z %.3f, with the mean mirror distance %.3f;  %d subset solves\n",
		  r->corr_f_tz, r->corr_f_distance, r->subset_count);
		P("\trefocus check: the far views ask for a focal length %+.2f %% from the near views'\n",
		  r->focal_far_near_rel * 100.0);
		P("\tbuilt-in camera check (reported only): R %.2f deg from identity, T_z %.1f mm, %.1f mm from the "
		  "panel edge%s\n",
		  r->rotation_from_identity_deg, r->t_m[2] * 1e3, r->bezel_distance_m * 1e3,
		  r->looks_built_in ? "" : " - this does not look like a built-in camera: check the panel size");
	}
	P("\truler check: marker %d should measure %.1f mm across (panel size: %s)\n", obs->ruler_marker_id,
	  obs->ruler_expected_mm, obs->size_source);
	gates_text(r->reject_flags, gates, sizeof(gates));
	P("\tgates rejecting: %s\n", gates);
	gates_text(r->warn_flags, gates, sizeof(gates));
	P("\tgates warning:   %s\n", gates);
	if (ok) {
		P("\tpose: %.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f\n", r->t_m[0], r->t_m[1], r->t_m[2], r->q[0], r->q[1],
		  r->q[2], r->q[3]);
		P("\tNothing was stored: the store's intrinsics fields come with a later change.\n");
	}
}

static int
cmd_solve(int argc, const char **argv)
{
	const bool json = cli_has_flag(argc, argv, "--json");
	const char *in = opt_value(argc, argv, "--in");
	if (in == NULL) {
		P("error: 'tracking calibrate mirror solve' needs --in <file|->.\n");
		return 1;
	}
	struct m_mirror_pose_options opt;
	m_mirror_pose_options_init(&opt);
	const char *hfov = opt_value(argc, argv, "--hfov-deg");
	if (hfov != NULL) {
		char *end = NULL;
		const double v = strtod(hfov, &end);
		if (end == hfov || *end != '\0' || !(v > 1.0) || !(v < 179.0)) {
			P("error: --hfov-deg must be a number between 1 and 179.\n");
			return 1;
		}
		opt.prior_hfov_deg = v;
	}
	opt.no_distortion = cli_has_flag(argc, argv, "--no-distortion");

	char *text = read_all(in);
	if (text == NULL) {
		P("error: cannot read '%s'.\n", in);
		return 1;
	}
	struct u_mirror_observations *obs = calloc(1, sizeof(*obs));
	struct m_mirror_pose_result *res = calloc(1, sizeof(*res));
	if (obs == NULL || res == NULL) {
		free(text);
		free(obs);
		free(res);
		return 1;
	}
	char why[256] = {0};
	if (!u_mirror_observations_parse(text, obs, why, sizeof(why))) {
		free(text);
		if (json) {
			cJSON *o = cJSON_CreateObject();
			cJSON_AddBoolToObject(o, "ok", false);
			cJSON_AddStringToObject(o, "status", "invalid_input");
			cJSON_AddStringToObject(o, "reason", why);
			char *s = cJSON_Print(o);
			if (s != NULL) {
				P("%s\n", s);
				cJSON_free(s);
			}
			cJSON_Delete(o);
		} else {
			P("refused (invalid_input): %s\n", why);
		}
		free(obs);
		free(res);
		return 2;
	}
	free(text);

	const bool ok = m_mirror_pose_solve(&obs->input, &opt, res);
	if (json) {
		print_json_result(obs, res, ok);
	} else {
		print_text_result(obs, res, ok);
	}
	free(obs);
	free(res);
	return ok ? 0 : 2;
}

static int
usage(void)
{
	P("Usage: displayxr-cli tracking calibrate mirror solve --in <file|-> [--hfov-deg X] [--no-distortion] "
	  "[--json]\n");
	P("        Camera pose AND intrinsics from views of the screen's marker pattern in a real mirror:\n");
	P("        solves an observation file (marker corners per view, format displayxr-mirror-observations).\n");
	P("        --hfov-deg: the camera's horizontal field of view, used only when the views cannot start\n");
	P("        the focal length themselves (default 60). --no-distortion: keep k1 = k2 = 0.\n");
	P("        Prints the result and every gate; stores nothing. Exit 0 = passed, 2 = refused or rejected.\n");
	P("        No camera is opened: the capture verb is a later stage.\n");
	return 1;
}

int
cli_cmd_tracking_calibrate_mirror(int argc, const char **argv)
{
	// argv: displayxr-cli tracking calibrate mirror solve ...
	if (argc >= 5 && strcmp(argv[4], "solve") == 0) {
		return cmd_solve(argc, argv);
	}
	if (argc >= 5 && strcmp(argv[4], "help") != 0 && strcmp(argv[4], "--help") != 0) {
		P("error: 'tracking calibrate mirror' has one verb so far: solve.\n\n");
	}
	return usage();
}
