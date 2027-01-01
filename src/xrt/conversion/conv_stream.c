// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Conversion stream lane: stream objects, one dispatcher per host.
 * @ingroup aux_conversion
 */

#include "conv_core_internal.h"

#include "os/os_time.h"
#include "util/u_lift_reproject.h"
#include "util/u_lift_viewpoint.h"
#include "util/u_logging.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define CONV_REG_NONE 0xFFFFFFFFu
#define CONV_RING_VIEWS 0u
#define CONV_RING_DEPTH 1u
#define CONV_RING_CONFIDENCE 2u
#define CONV_RING_DISPARITY 3u
//! Lane wait when nothing is plannable (READY transitions also wake it).
#define CONV_LANE_IDLE_WAIT_NS (50ull * 1000000ull)
//! Longest begin_submit waits for a rebind of its stream (a provider-side
//! stream release); past it the frame is refused, as with two busy slots.
#define CONV_REBIND_WAIT_NS (250ull * 1000000ull)
//! Throttle of the per-stream INFO stats line (discovery spec §7.4: 10 s).
#define CONV_STATS_LOG_NS (10ull * 1000000000ull)

/*!
 * @name Refused creates
 *
 * stream_create answers one code for "not now" and "never", so a refusal is
 * never taken as final. The usual transient one: a stream composed while its
 * row was WARMING asks for what the pre-READY describe declared, the row turns
 * READY, and the describe that takes an output back arrives a moment later.
 * The frame stays pending (a still image's producer may never send another),
 * every attempt uses the pipeline refined against the current describe, and
 * attempts back off: 100 ms doubling up to CONV_REFUSED_MAX_NS, then at that
 * pace for as long as a frame waits: a client keeps its stream handle and never
 * learns of the refusal, so the stream has to recover by itself. The backoff
 * starts over when something changes: the provider's describe or a row state
 * (conv_host_slot::change_count), its host process, or a producer that resumes
 * after a pause (the user asking for the conversion again).
 * @{
 */
#define CONV_REFUSED_FIRST_NS (100ull * 1000000ull)
#define CONV_REFUSED_MAX_NS (30ull * 1000000000ull)
//! From this many refusals in a row on, the observer's depth (optional, never
//! published) is not asked for: it must not cost the stream its views.
#define CONV_REFUSED_DROP_OPTIONAL 4u
#define CONV_REFUSED_RESUME_NS (1000ull * 1000000ull)
/*! @} */

static uint64_t
now_ns(void)
{
	return os_monotonic_get_ns();
}

static struct conv_stream_lane *
lane_of(struct conv_core *core, const struct conv_stream *st)
{
	return &core->hosts[st->bind.provider].lane;
}

static void
signal_lane_locked(struct conv_core *core, uint32_t provider)
{
	struct conv_stream_lane *l = &core->hosts[provider].lane;
	if (l->started) {
		os_cond_broadcast(&l->cond);
	}
}

/*! @name Who owns AUTO convergence (conv_stream::conv_owner_logged) @{ */
#define CONV_STREAM_CONV_OWNER_PROVIDER 1u //!< the capability declares XRT_CONV_CAP_AUTO_CONVERGENCE
#define CONV_STREAM_CONV_OWNER_RUNTIME 2u  //!< the runtime's S7 observer
#define CONV_STREAM_CONV_OWNER_DEFAULT 3u  //!< no observer (off / module A/B): AUTO goes through
/*! @} */

/*!
 * ONE WARN per stream naming the owner of AUTO convergence; again only if it
 * changes (a rebind, a refined describe). Dispatcher thread only.
 */
static void
note_convergence_owner(struct conv_stream *st, bool provider_owns)
{
	const uint32_t owner = provider_owns      ? CONV_STREAM_CONV_OWNER_PROVIDER
	                       : st->has_observer ? CONV_STREAM_CONV_OWNER_RUNTIME
	                                          : CONV_STREAM_CONV_OWNER_DEFAULT;
	if (owner == st->conv_owner_logged) {
		return;
	}
	st->conv_owner_logged = owner;
	U_LOG_W("[conv] stream %llu: AUTO convergence owner = %s (an app-set plane still wins)",
	        (unsigned long long)st->id,
	        owner == CONV_STREAM_CONV_OWNER_PROVIDER
	            ? "provider (capability declares AUTO_CONVERGENCE; runtime observer off)"
	        : owner == CONV_STREAM_CONV_OWNER_RUNTIME ? "runtime observer"
	                                                  : "provider default (no runtime observer)");
}

//! Lines one stream may spend on its recentering state (an app may change it per frame).
#define CONV_STREAM_RECENTER_LOG_MAX 8u

/*!
 * One line per stream naming the viewpoint recentering in effect (ADR-048 D3)
 * and what decided it: at its first conversion, and again only when the mode or
 * the reason changes, at most CONV_STREAM_RECENTER_LOG_MAX times. Dispatcher
 * thread only.
 */
static void
note_recentering(struct conv_stream *st, const struct conv_policy_view_out *v, bool app_control)
{
	if (v->recenter_source == CONV_RECENTER_SRC_NONE) {
		return;
	}
	const bool on = v->recenter_mode != U_LIFT_RECENTER_OFF;
	const bool rig = v->source == XRT_CONV_VIEWPOINTS_CAMERA_RIG || //
	                 v->source == XRT_CONV_VIEWPOINTS_DISPLAY_RIG;
	// The control and the rig are only named on the EASE_BACK line.
	const uint32_t key =
	    (v->recenter_source << 8) | (on && app_control ? 0x20u : 0u) | (on && rig ? 0x10u : 0u) | v->recenter_mode;
	if (key == st->recenter_logged || st->recenter_log_count >= CONV_STREAM_RECENTER_LOG_MAX) {
		return;
	}
	st->recenter_logged = key;
	st->recenter_log_count++;
	if (on) {
		U_LOG_W(
		    "[conv] stream %llu: viewpoint recentering = EASE_BACK, hold %.2f s, time constant %.2f s (%s%s)",
		    (unsigned long long)st->id, v->recenter_hold_s, v->recenter_tau_s,
		    app_control ? "the app's XrLiftViewControlDXR" : "defaults", rig ? "; before the app's rig" : "");
		return;
	}
	U_LOG_W("[conv] stream %llu: viewpoint recentering = OFF (%s)", (unsigned long long)st->id,
	        v->recenter_source == CONV_RECENTER_SRC_ENV        ? "forced by DXR_LIFT_RECENTER"
	        : v->recenter_source == CONV_RECENTER_SRC_EXPLICIT ? "the app gives explicit viewpoints"
	                                                           : "the app's XrLiftViewControlDXR");
}

static struct conv_stream *
find_locked(struct conv_core *core, uint64_t id)
{
	for (struct conv_stream *st = core->streams; st != NULL; st = st->next) {
		if (st->id == id && !st->dead) {
			return st;
		}
	}
	return NULL;
}

static void
unlink_locked(struct conv_core *core, struct conv_stream *st)
{
	struct conv_stream **pp = &core->streams;
	while (*pp != NULL && *pp != st) {
		pp = &(*pp)->next;
	}
	if (*pp == st) {
		*pp = st->next;
	}
	st->next = NULL;
}

/*!
 * A producer is between begin_submit and commit / abort on one of the input
 * slots: it writes into that slot's images, and begin_submit (re)allocates
 * them, with no lock held. The deferred Linux weave completion (#2980) does
 * this on its own thread, so a destroy, rebind or disconnect from the client
 * can arrive meanwhile.
 */
static bool
input_writing(const struct conv_stream *st)
{
	for (uint32_t i = 0; i < U_LIFT_INPUT_SLOTS; i++) {
		if (st->mb.in_state[i] == U_LIFT_IN_WRITING) {
			return true;
		}
	}
	return false;
}

/*!
 * Someone outside the lane still holds part of the stream: a consumer a
 * result (an output pin), or a producer an input slot it is writing. A dead
 * stream is freed only once neither holds anything.
 */
static bool
pinned(const struct conv_stream *st)
{
	if (input_writing(st)) {
		return true;
	}
	for (uint32_t i = 0; i < U_LIFT_RING_SIZE; i++) {
		if (st->mb.out_pins[i] != 0) {
			return true;
		}
	}
	return false;
}

static void
free_image(struct conv_core *core, struct xrt_conv_image *img)
{
	if (img->memory_kind != 0 && core->cfg.alloc.free != NULL) {
		core->cfg.alloc.free(core->cfg.alloc.ud, img);
	}
	memset(img, 0, sizeof(*img));
}

/*!
 * The bound capability's import kinds (no lock held on entry). A composed
 * binding's provider / cap_id are its depth stage's row: that provider
 * consumes the stream's input and writes its depth, so its kinds apply to
 * them exactly as to a direct binding (the composed views are the runtime's,
 * see alloc_image).
 */
static void
bound_import_kinds(struct conv_core *core, const struct conv_binding *b, uint32_t *mem, uint32_t *sync)
{
	*mem = 0;
	*sync = 0;
	os_mutex_lock(&core->registry_mtx);
	struct xrt_conv_capability cap;
	if (conv_core_row_cap_locked(core, b->provider, b->cap_id, &cap)) {
		*mem = cap.import_memory_kinds;
		*sync = cap.import_sync_kinds;
	}
	os_mutex_unlock(&core->registry_mtx);
}

static bool
alloc_image(struct conv_core *core,
            const struct conv_stream *st,
            uint32_t w,
            uint32_t h,
            uint32_t format,
            uint32_t layers,
            uint32_t role,
            uint32_t usage,
            struct xrt_conv_image *out)
{
	memset(out, 0, sizeof(*out));
	if (w == 0 || h == 0) {
		return false;
	}
	struct conv_image_request req;
	memset(&req, 0, sizeof(req));
	req.width = w;
	req.height = h;
	req.format = format;
	req.array_layers = layers > 0 ? layers : 1;
	req.role = role;
	req.usage = usage;
	req.stream_id = st->id;
	struct conv_binding b = st->bind;
	// The composed views target is rendered by the runtime's S5, never seen
	// by the provider: no import constraint (the glue decides).
	if (!(b.composed && (usage & CONV_IMAGE_USAGE_RENDER_TARGET) != 0)) {
		bound_import_kinds(core, &b, &req.import_memory_kinds, &req.import_sync_kinds);
	}
	return core->cfg.alloc.alloc(core->cfg.alloc.ud, &req, out) && out->memory_kind != 0;
}


/*
 *
 * Teardown.
 *
 */

static void
unregister_in(struct conv_in_slot *s)
{
	if (s->reg_host != NULL) {
		for (uint32_t i = 0; i < CONV_STREAM_MAX_SUBMIT_IMAGES; i++) {
			if (s->reg_idx[i] != CONV_REG_NONE) {
				conv_host_unregister_image(s->reg_host, s->reg_idx[i]);
			}
			s->reg_idx[i] = CONV_REG_NONE;
		}
	}
	s->reg_host = NULL;
}

static void
unregister_out(struct conv_ring_slot *o)
{
	if (o->reg_host != NULL) {
		for (uint32_t i = 0; i < CONV_RING_TARGETS; i++) {
			if (o->reg_idx[i] != CONV_REG_NONE) {
				conv_host_unregister_image(o->reg_host, o->reg_idx[i]);
			}
			o->reg_idx[i] = CONV_REG_NONE;
		}
	}
	o->reg_host = NULL;
}

/*! Drop registrations a dead host incarnation took with it: the indices are
 *  stale, so they are forgotten, never unregistered (the images stay). */
static void
forget_in(struct conv_in_slot *s)
{
	for (uint32_t i = 0; i < CONV_STREAM_MAX_SUBMIT_IMAGES; i++) {
		s->reg_idx[i] = CONV_REG_NONE;
	}
	s->reg_host = NULL;
}

static void
forget_out(struct conv_ring_slot *o)
{
	for (uint32_t i = 0; i < CONV_RING_TARGETS; i++) {
		o->reg_idx[i] = CONV_REG_NONE;
	}
	o->reg_host = NULL;
}

/*! Destroy the provider-side stream and drop host registrations. Dispatcher
 *  (or shutdown) thread, no lock held. */
static void
release_provider_side(struct conv_core *core, struct conv_stream *st)
{
	struct conv_host *host = st->pstream_host;
	// A stale epoch: the provider stream died with its host process.
	const bool live = host != NULL && conv_host_get_epoch(host) == st->pstream_epoch;
	if (st->pstream_created && live && conv_core_host(core, st->bind.provider) == host) {
		struct conv_host_cmd cmd;
		memset(&cmd, 0, sizeof(cmd));
		cmd.op = CONV_OP_STREAM_DESTROY;
		cmd.cap_id = st->bind.cap_id;
		cmd.stream = st->pstream;
		conv_host_call(host, &cmd);
	}
	st->pstream_created = false;
	memset(&st->refused, 0, sizeof(st->refused));
	st->pstream_host = NULL;
	for (uint32_t i = 0; i < U_LIFT_INPUT_SLOTS; i++) {
		if (st->in[i].reg_host != NULL && conv_host_get_epoch(st->in[i].reg_host) != st->in[i].reg_epoch) {
			forget_in(&st->in[i]);
		}
		unregister_in(&st->in[i]);
	}
	for (uint32_t i = 0; i < U_LIFT_RING_SIZE; i++) {
		if (st->out[i].reg_host != NULL && conv_host_get_epoch(st->out[i].reg_host) != st->out[i].reg_epoch) {
			forget_out(&st->out[i]);
		}
		unregister_out(&st->out[i]);
	}
}

static void
teardown(struct conv_core *core, struct conv_stream *st)
{
	release_provider_side(core, st);
	for (uint32_t i = 0; i < U_LIFT_INPUT_SLOTS; i++) {
		for (uint32_t k = 0; k < CONV_STREAM_MAX_SUBMIT_IMAGES; k++) {
			free_image(core, &st->in[i].images[k]);
		}
	}
	for (uint32_t i = 0; i < U_LIFT_RING_SIZE; i++) {
		for (uint32_t k = 0; k < CONV_RING_TARGETS; k++) {
			free_image(core, &st->out[i].targets[k]);
			free_image(core, &st->out[i].mirror[k]);
		}
	}
	if (st->has_observer && st->observer.ops != NULL && st->observer.ops->destroy != NULL) {
		st->observer.ops->destroy(st->observer.ctx);
	}
	U_LOG_W("[conv] stream %llu destroyed: submitted=%llu converted=%llu dropped=%llu failed=%llu",
	        (unsigned long long)st->id, (unsigned long long)st->mb.submitted, (unsigned long long)st->mb.converted,
	        (unsigned long long)st->mb.dropped, (unsigned long long)st->mb.failed);
	free(st);
}


/*
 *
 * Rebinding.
 *
 */

static void
copy_provider_id_locked(struct conv_core *core, struct conv_stream *st)
{
	memset(st->stats.provider_id, 0, sizeof(st->stats.provider_id));
	if (st->bind.provider < core->reg.provider_count) {
		strncpy(st->stats.provider_id, core->reg.providers[st->bind.provider].id,
		        sizeof(st->stats.provider_id) - 1);
	}
	st->stats.cap_id = st->bind.cap_id;
	st->stats.composed = st->bind.composed;
}

/*! streams_mtx held on entry and exit; dropped around provider calls. */
static void
do_rebind(struct conv_core *core, struct conv_stream *st)
{
	const struct conv_binding from = st->bind;
	const struct conv_binding to = st->rebind;
	st->rebind_pending = false;
	st->converting = true; // keeps the stream ours while unlocked
	st->rebinding = true;  // and no producer starts a write meanwhile (begin_submit waits)
	os_mutex_unlock(&core->streams_mtx);

	release_provider_side(core, st);

	struct conv_pipeline pipe;
	bool ok = false;
	bool provider_owns = false; // the convergence owner follows the new binding
	os_mutex_lock(&core->registry_mtx);
	struct xrt_conv_capability cap;
	if (conv_core_row_cap_locked(core, to.provider, to.cap_id, &cap)) {
		const bool ready = conv_core_row_state_locked(core, to.provider, to.cap_id) == XRT_CONV_STATE_READY;
		provider_owns = conv_policy_provider_owns_auto_convergence(cap.flags, to.composed);
		ok = conv_pipeline_compose(&st->req, &cap, to.composed, ready, &pipe) == XRT_SUCCESS;
		conv_core_request_warm_locked(core, to.provider, to.cap_id, CONV_EV_CREATE_REQUESTED);
	}
	const char *from_id = from.provider < core->reg.provider_count ? core->reg.providers[from.provider].id : "?";
	const char *to_id = to.provider < core->reg.provider_count ? core->reg.providers[to.provider].id : "?";
	U_LOG_W("[conv] stream %llu rebound: %s cap %u -> %s cap %u%s (terminal failure; discontinuity)",
	        (unsigned long long)st->id, from_id, from.cap_id, to_id, to.cap_id, to.composed ? " composed" : "");
	os_mutex_unlock(&core->registry_mtx);

	os_mutex_lock(&core->streams_mtx);
	st->converting = false;
	st->rebinding = false;
	os_cond_broadcast(&core->rebind_cond); // writers waiting in begin_submit
	if (ok) {
		st->bind = to;
		st->pipe = pipe;
		st->unsatisfied = false;
		// An observer only when the stream asked for one and the new provider
		// does not own AUTO (one owner per stream).
		const bool want_observer = st->req.observers && !provider_owns;
		if (want_observer && !st->has_observer) {
			st->has_observer =
			    core->cfg.create_convergence_observer(core->cfg.observer_ud, &st->observer) &&
			    st->observer.ops != NULL;
		} else if (!want_observer && st->has_observer) {
			if (st->observer.ops->destroy != NULL) {
				st->observer.ops->destroy(st->observer.ctx);
			}
			memset(&st->observer, 0, sizeof(st->observer));
			st->has_observer = false;
		}
	} else {
		st->unsatisfied = true;
	}
	// The one rebinding rule: signalled by discontinuity, temporal state dropped.
	st->reset_pending = true;
	st->discontinuity_pending = true;
	st->has_last_depth = false;
	st->stats.rebinds++;
	os_mutex_lock(&core->registry_mtx);
	copy_provider_id_locked(core, st);
	core->status_gen++; // the stream moved rows: both rows' `streams` changed (#2029)
	os_mutex_unlock(&core->registry_mtx);
	signal_lane_locked(core, from.provider);
	signal_lane_locked(core, st->bind.provider);
}

void
conv_streams_rebind_check(struct conv_core *core)
{
	os_mutex_lock(&core->streams_mtx);
	for (struct conv_stream *st = core->streams; st != NULL; st = st->next) {
		if (st->dead || st->rebind_pending) {
			continue;
		}
		os_mutex_lock(&core->registry_mtx);
		const uint32_t state = conv_core_row_state_locked(core, st->bind.provider, st->bind.cap_id);
		const bool gone = core->hosts[st->bind.provider].hung;
		if (conv_state_is_terminal(state) || gone) {
			struct conv_binding nb;
			uint32_t ns = 0;
			const uint32_t r =
			    conv_core_select_locked(core, st->req.task, XRT_CONV_LANE_STREAM, st->req.input_kind,
			                            st->pipe.view_count, NULL, st->opts.preferred_provider, &nb, &ns);
			if (r <= CONV_SEL_OK_FALLTHROUGH &&
			    (nb.provider != st->bind.provider || nb.cap_id != st->bind.cap_id ||
			     nb.composed != st->bind.composed)) {
				st->rebind = nb;
				st->rebind_pending = true;
			}
		}
		os_mutex_unlock(&core->registry_mtx);
		if (st->rebind_pending) {
			signal_lane_locked(core, st->bind.provider);
		}
	}
	os_mutex_unlock(&core->streams_mtx);
}


/*
 *
 * One conversion.
 *
 */

//! A refusal is standing: start a new backoff series, at @p due_ns.
static void
refused_restart(struct conv_stream *st, uint64_t due_ns)
{
	st->refused.attempts = 0;
	st->refused.due_ns = due_ns;
}

//! The provider refused stream_create (dispatcher thread, streams_mtx not held).
static void
note_refused(struct conv_core *core, struct conv_stream *st, uint32_t epoch, uint32_t asked, xrt_result_t r)
{
	os_mutex_lock(&core->streams_mtx); // a commit may restart the series
	const uint64_t t = now_ns();
	st->pstream_epoch = epoch;
	st->refused.count++;
	st->refused.attempts++;
	st->refused.last_ns = t;
	const uint32_t doublings = st->refused.attempts - 1u;
	uint64_t wait = CONV_REFUSED_FIRST_NS << (doublings < 16u ? doublings : 16u);
	const bool slowest = wait >= CONV_REFUSED_MAX_NS;
	wait = slowest ? CONV_REFUSED_MAX_NS : wait;
	st->refused.due_ns = t + wait;
	const uint32_t count = st->refused.count;
	const bool say_slowest = slowest && !st->refused.slowest_logged;
	st->refused.slowest_logged = st->refused.slowest_logged || slowest;
	os_mutex_unlock(&core->streams_mtx);
	// Two lines at most until the provider accepts, whatever restarts the series.
	if (count == 1) {
		U_LOG_W(
		    "[conv] stream %llu: provider refused stream_create (cap %u, result %d, outputs asked 0x%x); the "
		    "frame is kept, retrying",
		    (unsigned long long)st->id, st->bind.cap_id, (int)r, asked);
	} else if (say_slowest) {
		U_LOG_W(
		    "[conv] stream %llu: provider still refuses stream_create after %u attempts (cap %u, result %d, "
		    "outputs asked 0x%x); retrying every 30 s, or sooner when the provider changes",
		    (unsigned long long)st->id, count, st->bind.cap_id, (int)r, asked);
	}
}

/*! May a stream whose create was refused be asked for again now? Both
 *  streams_mtx and registry_mtx held. */
static bool
refused_due_locked(struct conv_core *core, struct conv_stream *st)
{
	const uint32_t change = core->hosts[st->bind.provider].change_count;
	if (st->refused.count == 0) {
		st->refused.change_seen = change;
		return true;
	}
	struct conv_host *host = conv_core_host(core, st->bind.provider);
	const uint32_t epoch = host != NULL ? conv_host_get_epoch(host) : 0u;
	if (change != st->refused.change_seen || epoch != st->pstream_epoch) {
		// Soon, but never faster than the first backoff step: a provider
		// that changes on every refusal must not be asked in a loop.
		st->refused.change_seen = change;
		st->pstream_epoch = epoch;
		refused_restart(st, st->refused.last_ns + CONV_REFUSED_FIRST_NS);
	}
	return now_ns() >= st->refused.due_ns;
}

static bool
ensure_pstream(struct conv_core *core,
               struct conv_stream *st,
               struct conv_host *host,
               uint32_t epoch,
               uint32_t w,
               uint32_t h,
               bool *out_refused)
{
	*out_refused = false;
	if (st->pstream_created && st->pstream_host == host && st->pstream_epoch == epoch) {
		return true;
	}
	struct xrt_conv_stream_info info;
	memset(&info, 0, sizeof(info));
	info.struct_size = (uint32_t)sizeof(info);
	info.input_kind = st->req.input_kind != 0 ? st->req.input_kind : XRT_CONV_INPUT_MONO;
	info.outputs = st->pipe.provider_outputs;
	info.content_hint = st->content_hint;
	info.view_count = st->pipe.composed ? 0 : st->pipe.view_count;
	info.views_layout = st->pipe.views_layout;
	info.max_input_width = st->max_input_w != 0 ? st->max_input_w : w;
	info.max_input_height = st->max_input_h != 0 ? st->max_input_h : h;

	struct conv_host_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.op = CONV_OP_STREAM_CREATE;
	cmd.cap_id = st->bind.cap_id;
	cmd.stream_info = &info;
	const xrt_result_t r = conv_host_call(host, &cmd);
	if (r != XRT_SUCCESS) {
		if (conv_host_get_epoch(host) != epoch || (cmd.blocked & CONV_CMD_HOST_DOWN) != 0 ||
		    conv_host_is_down(host)) {
			return false; // the host died / is down: retried on the next incarnation
		}
		note_refused(core, st, epoch, info.outputs, r);
		*out_refused = true;
		return false;
	}
	if (st->refused.count != 0) {
		U_LOG_W(
		    "[conv] stream %llu: provider accepted stream_create after %u refusal(s) (cap %u, outputs 0x%x)",
		    (unsigned long long)st->id, st->refused.count, st->bind.cap_id, info.outputs);
		os_mutex_lock(&core->streams_mtx);
		memset(&st->refused, 0, sizeof(st->refused));
		os_mutex_unlock(&core->streams_mtx);
	}
	st->pstream = cmd.stream;
	st->pstream_created = true;
	st->pstream_host = host;
	st->pstream_epoch = epoch;
	return true;
}

static bool
register_in(struct conv_stream *st,
            struct conv_in_slot *s,
            struct conv_host *host,
            uint32_t epoch,
            struct xrt_conv_frame_in *fin)
{
	if (s->reg_host == host && s->reg_epoch != epoch) {
		forget_in(s); // registered with a host process that is gone
	}
	if (s->reg_host != host) {
		unregister_in(s);
		for (uint32_t i = 0; i < s->image_count; i++) {
			if (conv_host_register_image(host, &s->images[i], &s->reg_idx[i]) != XRT_SUCCESS) {
				unregister_in(s);
				return false;
			}
		}
		s->reg_host = host;
		s->reg_epoch = epoch;
	}
	fin->image_count = s->image_count;
	for (uint32_t i = 0; i < s->image_count; i++) {
		fin->image_role[i] = s->role[i];
		if (!conv_host_lookup_image(host, s->reg_idx[i], &fin->images[i])) {
			return false;
		}
	}
	(void)st;
	return true;
}

/*! Size the ring slot's targets for a w x h input; (re)allocate + register. */
static bool
ensure_targets(struct conv_core *core,
               struct conv_stream *st,
               struct conv_ring_slot *o,
               struct conv_host *host,
               uint32_t epoch,
               uint32_t w,
               uint32_t h)
{
	const struct conv_pipeline *p = &st->pipe;
	const uint32_t key = p->outputs | (p->provider_outputs << 8) | (p->view_count << 16) | (p->views_layout << 24);
	if (o->in_w == w && o->in_h == h && o->reg_host == host && o->sized_key == key) {
		if (o->reg_epoch == epoch) {
			return true;
		}
		// Same targets, new host process: re-register them in place. The
		// images (and whatever result they hold) are the service's and stay.
		forget_out(o);
		bool ok = true;
		for (uint32_t k = 0; ok && k < CONV_RING_TARGETS; k++) {
			if (o->targets[k].memory_kind == 0 || (k == CONV_RING_VIEWS && p->composed)) {
				continue;
			}
			ok = conv_host_register_image(host, &o->targets[k], &o->reg_idx[k]) == XRT_SUCCESS;
		}
		o->reg_host = host;
		o->reg_epoch = epoch;
		if (!ok) {
			unregister_out(o);
		}
		return ok;
	}
	if (o->reg_host == host && o->reg_epoch != epoch) {
		forget_out(o);
	}
	unregister_out(o);
	for (uint32_t k = 0; k < CONV_RING_TARGETS; k++) {
		free_image(core, &o->targets[k]);
		free_image(core, &o->mirror[k]);
		o->mirrored[k] = false;
	}

	struct xrt_conv_output_desc desc;
	memset(&desc, 0, sizeof(desc));
	desc.struct_size = (uint32_t)sizeof(desc);
	const bool have_desc = conv_host_get_output_desc(host, st->pstream, w, h, &desc) == XRT_SUCCESS;

	const uint32_t n = p->view_count > 0 ? p->view_count : 1;
	const bool array = p->views_layout == XRT_CONV_VIEWS_ARRAY;
	bool ok = true;
	const uint32_t out_usage = CONV_IMAGE_USAGE_EXPORT;
	if ((p->outputs & XRT_CONV_OUT_VIEWS) != 0) {
		uint32_t vw = array ? w : n * w, vh = h, vf = XRT_CONV_FMT_RGBA8_UNORM;
		uint32_t usage = out_usage;
		if (p->composed) {
			usage |= CONV_IMAGE_USAGE_RENDER_TARGET;
		} else {
			usage |= CONV_IMAGE_USAGE_PROVIDER_OUT;
			if (have_desc && desc.views_width != 0) {
				vw = desc.views_width;
				vh = desc.views_height;
				vf = desc.views_format != 0 ? desc.views_format : vf;
			}
		}
		ok = ok && alloc_image(core, st, vw, vh, vf, array ? n : 1, XRT_CONV_OUT_VIEWS, usage,
		                       &o->targets[CONV_RING_VIEWS]);
	}
	if ((p->provider_outputs & XRT_CONV_OUT_DEPTH) != 0 || (p->outputs & XRT_CONV_OUT_DEPTH) != 0) {
		uint32_t dw = w, dh = h, df = XRT_CONV_FMT_R32_FLOAT;
		if (have_desc && desc.depth_width != 0) {
			dw = desc.depth_width;
			dh = desc.depth_height;
			df = desc.depth_format != 0 ? desc.depth_format : df;
		}
		ok = ok && alloc_image(core, st, dw, dh, df, 1, XRT_CONV_OUT_DEPTH,
		                       out_usage | CONV_IMAGE_USAGE_PROVIDER_OUT, &o->targets[CONV_RING_DEPTH]);
	}
	if ((p->provider_outputs & XRT_CONV_OUT_CONFIDENCE) != 0 && have_desc && desc.confidence_width != 0) {
		ok = ok && alloc_image(core, st, desc.confidence_width, desc.confidence_height, desc.confidence_format,
		                       1, XRT_CONV_OUT_CONFIDENCE, out_usage | CONV_IMAGE_USAGE_PROVIDER_OUT,
		                       &o->targets[CONV_RING_CONFIDENCE]);
	}
	if ((p->provider_outputs & XRT_CONV_OUT_DISPARITY) != 0) {
		uint32_t dw = w, dh = h, df = XRT_CONV_FMT_R32_FLOAT;
		if (have_desc && desc.disparity_width != 0) {
			dw = desc.disparity_width;
			dh = desc.disparity_height;
			df = desc.disparity_format != 0 ? desc.disparity_format : df;
		}
		ok = ok && alloc_image(core, st, dw, dh, df, 1, XRT_CONV_OUT_DISPARITY,
		                       out_usage | CONV_IMAGE_USAGE_PROVIDER_OUT, &o->targets[CONV_RING_DISPARITY]);
	}
	// Register what the PROVIDER writes (the composed views are runtime-rendered).
	for (uint32_t k = 0; ok && k < CONV_RING_TARGETS; k++) {
		o->reg_idx[k] = CONV_REG_NONE;
		if (o->targets[k].memory_kind == 0 || (k == CONV_RING_VIEWS && p->composed)) {
			continue;
		}
		ok = conv_host_register_image(host, &o->targets[k], &o->reg_idx[k]) == XRT_SUCCESS;
	}
	o->reg_host = host;
	o->reg_epoch = epoch;
	if (!ok) {
		unregister_out(o);
		for (uint32_t k = 0; k < CONV_RING_TARGETS; k++) {
			free_image(core, &o->targets[k]);
		}
		o->in_w = o->in_h = 0;
		return false;
	}
	o->in_w = w;
	o->in_h = h;
	o->sized_key = key;
	o->alloc_gen++;
	return true;
}

/*!
 * #2030: a CPU-memory views / depth result, uploaded into the slot's GPU
 * mirror (dispatcher thread, no lock held). False = publish the CPU image.
 */
static bool
upload_mirror(struct conv_core *core,
              struct conv_stream *st,
              struct conv_ring_slot *o,
              uint32_t k,
              const struct xrt_conv_image *src,
              uint32_t layers)
{
	if (core->cfg.alloc.upload == NULL || src->memory_kind != XRT_CONV_MEM_CPU || src->cpu_ptr == NULL) {
		return false;
	}
	struct xrt_conv_image *m = &o->mirror[k];
	if (m->memory_kind == 0 || m->width != src->width || m->height != src->height || m->format != src->format ||
	    o->mirror_layers[k] != layers) {
		free_image(core, m);
		struct conv_image_request req;
		memset(&req, 0, sizeof(req));
		req.width = src->width;
		req.height = src->height;
		req.format = src->format;
		req.array_layers = layers;
		req.role = k == CONV_RING_VIEWS ? XRT_CONV_OUT_VIEWS : XRT_CONV_OUT_DEPTH;
		req.usage = CONV_IMAGE_USAGE_MIRROR | CONV_IMAGE_USAGE_EXPORT;
		req.stream_id = st->id;
		// The runtime samples it, not the provider: any GPU kind will do.
		if (!core->cfg.alloc.alloc(core->cfg.alloc.ud, &req, m) || m->memory_kind == 0) {
			memset(m, 0, sizeof(*m));
			return false;
		}
		if (m->memory_kind == XRT_CONV_MEM_CPU) {
			free_image(core, m); // no GPU allocator: nothing to mirror into
			return false;
		}
		o->mirror_layers[k] = layers;
		o->alloc_gen++;
	}
	return core->cfg.alloc.upload(core->cfg.alloc.ud, src, m);
}

static void
provider_targets(struct conv_ring_slot *o, struct conv_host *host, struct xrt_conv_frame_out *out)
{
	memset(out, 0, sizeof(*out));
	out->struct_size = (uint32_t)sizeof(*out);
	struct xrt_conv_image *dst[CONV_RING_TARGETS] = {&out->views, &out->depth, &out->confidence, &out->disparity};
	for (uint32_t k = 0; k < CONV_RING_TARGETS; k++) {
		if (o->reg_idx[k] != CONV_REG_NONE) {
			conv_host_lookup_image(host, o->reg_idx[k], dst[k]);
		}
	}
}

/*
 *
 * Still-image dedupe (#2030). A PHOTO stream's producer resubmits an unchanged
 * picture at page rate; converting it again buys nothing. When the input's
 * content and every S3 decision equal what the latest result was converted
 * from, that result is republished under the new frame id instead.
 *
 */

static uint64_t
mix64(uint64_t h, uint64_t v)
{
	h ^= v;
	h *= 0x9E3779B97F4A7C15ull;
	return h ^ (h >> 31);
}

//! The cheap content check for a CPU-memory input: every byte, 8 at a time.
static uint64_t
hash_cpu_image(uint64_t h, const struct xrt_conv_image *img)
{
	const uint8_t *p = (const uint8_t *)img->cpu_ptr;
	uint64_t n = img->byte_size;
	while (n >= 8) {
		uint64_t v;
		memcpy(&v, p, 8);
		h = mix64(h, v);
		p += 8;
		n -= 8;
	}
	uint64_t tail = 0;
	for (uint64_t i = 0; i < n; i++) {
		tail |= (uint64_t)p[i] << (8 * i);
	}
	return mix64(h, tail ^ (n << 56));
}

/*! The identity of a committed input's content: the producer's key, else the
 *  CPU pixels themselves. 0 = unknown (a GPU input without a key). */
static uint64_t
input_content_key(const struct conv_in_slot *in)
{
	const struct conv_frame_submit *fr = &in->frame;
	uint64_t h = mix64(0xCBF29CE484222325ull, fr->content_key);
	for (uint32_t i = 0; i < in->image_count; i++) {
		const struct xrt_conv_image *img = &in->images[i];
		h = mix64(h, ((uint64_t)img->width << 32) | img->height);
		h = mix64(h, ((uint64_t)img->format << 32) | in->role[i]);
		if (fr->content_key != 0) {
			continue;
		}
		if (img->memory_kind != XRT_CONV_MEM_CPU || img->cpu_ptr == NULL || img->byte_size == 0) {
			return 0;
		}
		h = hash_cpu_image(h, img);
	}
	return in->image_count == 0 ? 0 : (h != 0 ? h : 1);
}

static bool
near_eq(float a, float b)
{
	return fabsf(a - b) <= 1e-5f + 1e-5f * fabsf(b);
}

//! S3's decisions equal (frame id / time / flags excluded).
static bool
still_params_equal(const struct xrt_conv_params *a, const struct xrt_conv_params *b)
{
	if (a->convergence_mode != b->convergence_mode || a->view_count != b->view_count ||
	    a->content_hint != b->content_hint || a->viewpoint_frame != b->viewpoint_frame ||
	    a->viewpoint_source != b->viewpoint_source || a->axis_mode != b->axis_mode ||
	    a->viewpoint_count != b->viewpoint_count) {
		return false;
	}
	if (!near_eq(a->convergence, b->convergence) || !near_eq(a->strength, b->strength) ||
	    !near_eq(a->input_scale, b->input_scale) || !near_eq(a->focal_px, b->focal_px) ||
	    !near_eq(a->rect_width_m, b->rect_width_m) || !near_eq(a->rect_height_m, b->rect_height_m) ||
	    !near_eq(a->baseline_m, b->baseline_m) || !near_eq(a->max_offset_m, b->max_offset_m) ||
	    !near_eq(a->nominal_z_m, b->nominal_z_m)) {
		return false;
	}
	const uint32_t n = a->viewpoint_count < XRT_CONV_MAX_VIEWS ? a->viewpoint_count : XRT_CONV_MAX_VIEWS;
	for (uint32_t i = 0; i < n; i++) {
		for (uint32_t k = 0; k < 3; k++) {
			if (!near_eq(a->viewpoints_xyz[i][k], b->viewpoints_xyz[i][k])) {
				return false;
			}
		}
	}
	return memcmp(&a->stereo, &b->stereo, sizeof(a->stereo)) == 0;
}

static void
still_params_key(const struct xrt_conv_params *in, struct xrt_conv_params *out)
{
	memcpy(out, in, sizeof(*out));
	out->frame_flags = 0;
	out->source_time_ns = 0;
	out->frame_id = 0;
}

/*! streams_mtx held. Republish the latest result under @p meta's frame id
 *  (the new input's): consumers see a newer frame, the provider sees nothing. */
static void
republish_latest_locked(struct conv_stream *st,
                        const struct u_lift_frame_meta *meta,
                        const struct conv_frame_submit *fr)
{
	const int32_t l = st->mb.latest;
	const uint64_t t = now_ns();
	struct u_lift_frame_meta *m = &st->mb.out_meta[l];
	*m = *meta;
	m->done_ns = t;
	st->mb.last_publish_ns = t;
	// The echoes follow the new frame (a moved rect with the same picture).
	struct conv_ring_slot *o = &st->out[l];
	memcpy(o->active, fr->active, sizeof(o->active));
	if (fr->rect_valid) {
		memcpy(o->rect_center, fr->rect_center, sizeof(o->rect_center));
		o->rect_size[0] = fr->rect_w_m;
		o->rect_size[1] = fr->rect_h_m;
		u_lift_rect_active(o->rect_center, &o->rect_size[0], &o->rect_size[1], fr->active);
	}
}

struct convert_snapshot
{
	struct conv_binding bind;
	struct conv_pipeline pipe;
	struct conv_frame_submit frame;
	bool reset;
	bool discont;
	bool validated;
	uint32_t cap_flags;
	bool legacy_units; //!< CONV_PROV_LEGACY_UNITS (the dp-lift adapter)
	uint64_t eyes_dp;
	int32_t latest_slot; //!< the published result (dedupe); -1 = none
};

/*! streams_mtx held on entry and exit. */
static void
convert_one(struct conv_stream_lane *lane, struct conv_stream *st)
{
	struct conv_core *core = lane->core;
	int32_t in_slot = -1;
	struct u_lift_frame_meta meta;
	memset(&meta, 0, sizeof(meta));
	if (!u_lift_mailbox_take_pending(&st->mb, now_ns(), &in_slot, &meta)) {
		return;
	}
	st->converting = true;

	// Wait while a consumer pins the only writable ring slot (one copy long).
	int32_t out_slot = -1;
	bool ok = true;
	while (!u_lift_mailbox_begin_output(&st->mb, &out_slot)) {
		if (st->dead || lane->stop) {
			ok = false;
			break;
		}
		os_cond_wait_timeout_ns(&lane->cond, &core->streams_mtx, 5ull * 1000000ull);
	}

	// A satellite host that restarted took the provider stream with it:
	// re-open it (implicit reset; the result says discontinuity).
	struct conv_host *host = conv_core_host(core, st->bind.provider);
	const uint32_t epoch = host != NULL ? conv_host_get_epoch(host) : 0u;
	if (st->pstream_created && st->pstream_host == host && st->pstream_epoch != epoch) {
		st->pstream_created = false;
		st->pstream_host = NULL;
		st->reset_pending = true;
		st->discontinuity_pending = true;
		st->has_last_depth = false;
		st->stats.reopens++;
		U_LOG_W("[conv] stream %llu: provider stream re-opened on the restarted host (epoch %u)",
		        (unsigned long long)st->id, epoch);
	}

	struct convert_snapshot s;
	memset(&s, 0, sizeof(s));
	s.bind = st->bind;
	s.pipe = st->pipe;
	s.frame = st->in[in_slot].frame;
	s.reset = st->reset_pending;
	s.discont = st->discontinuity_pending;
	s.eyes_dp = st->opts.eyes_dp;
	s.latest_slot = -1;
	if (st->mb.latest >= 0 && st->mb.latest < (int32_t)U_LIFT_RING_SIZE &&
	    st->mb.out_state[st->mb.latest] == U_LIFT_OUT_READY) {
		s.latest_slot = st->mb.latest;
	}
	st->reset_pending = false;
	st->discontinuity_pending = false;
	os_mutex_lock(&core->registry_mtx);
	struct xrt_conv_capability cap;
	if (conv_core_row_cap_locked(core, s.bind.provider, s.bind.cap_id, &cap)) {
		s.cap_flags = cap.flags;
	}
	s.validated = conv_core_row_validated_locked(core, s.bind.provider, s.bind.cap_id);
	s.legacy_units = s.bind.provider < core->reg.provider_count &&
	                 (core->reg.providers[s.bind.provider].flags & CONV_PROV_LEGACY_UNITS) != 0;
	os_mutex_unlock(&core->registry_mtx);
	os_mutex_unlock(&core->streams_mtx);
	// Evaluated per frame from the bound row, so a describe refined after
	// create (or a rebind) moves the owner without recreating the stream.
	const bool provider_owns = conv_policy_provider_owns_auto_convergence(s.cap_flags, s.bind.composed);

	const uint64_t t0 = now_ns();
	uint64_t placed_eyes_ns = t0; // ADR-058: refined to the S3 eyes' sample time
	struct conv_pipeline_frame *pf = (struct conv_pipeline_frame *)calloc(1, sizeof(*pf));
	xrt_result_t pr = XRT_SUCCESS;
	ok = ok && host != NULL && pf != NULL;
	bool refused = false;
	ok = ok && ensure_pstream(core, st, host, epoch, meta.width, meta.height, &refused);
	ok = ok && register_in(st, &st->in[in_slot], host, epoch, &pf->in);
	struct conv_ring_slot *o = out_slot >= 0 ? &st->out[out_slot] : NULL;
	ok = ok && o != NULL && ensure_targets(core, st, o, host, epoch, meta.width, meta.height);

	// Dedupe applies to PHOTO only, and never across a reset / rebind (which
	// still record what they converted, for the frames after them).
	const bool still = ok && st->content_hint == XRT_CONV_CONTENT_PHOTO;
	const uint64_t still_key = still ? input_content_key(&st->in[in_slot]) : 0;
	bool dedupe = false;
	struct xrt_conv_params still_params;
	memset(&still_params, 0, sizeof(still_params));

	if (ok) {
		// S3: policy (runtime-owned; the provider only receives its results).
		struct xrt_conv_params *pa = &pf->params;
		pa->struct_size = (uint32_t)sizeof(*pa);
		pa->frame_flags = (s.frame.frame_flags & ~XRT_CONV_FRAME_RESET) | (s.reset ? XRT_CONV_FRAME_RESET : 0u);
		pa->source_time_ns = (uint64_t)s.frame.source_time;
		pa->frame_id = meta.frame_id;
		pa->view_count = s.pipe.view_count;
		pa->content_hint = st->content_hint;
		pa->input_scale = 1.0f;
		pa->focal_px = s.frame.focal_px > 0.0f ? s.frame.focal_px : 0.0f;
		pa->strength = 1.0f;
		pa->stereo = s.frame.stereo;
		pf->rear_cap_m = core->cfg.rear_cap_m;
		if (s.reset) {
			conv_policy_observer_reset(st->has_observer ? &st->observer : NULL);
		}
		if ((s.pipe.stages & CONV_STAGE_S3_POLICY) != 0) {
			struct conv_eyes eyes;
			conv_core_eyes_read(core, s.eyes_dp, t0, &eyes);
			if (eyes.valid && eyes.timestamp_ns != 0) {
				placed_eyes_ns = eyes.timestamp_ns;
			}
			struct conv_policy_view_in vin;
			memset(&vin, 0, sizeof(vin));
			vin.view_count = s.pipe.view_count;
			vin.explicit_count = s.frame.explicit_count;
			memcpy(vin.explicit_xyz, s.frame.explicit_xyz, sizeof(vin.explicit_xyz));
			if (s.frame.has_view_control) {
				vin.vc = s.frame.vc;
			} else {
				u_lift_view_control_default(&vin.vc);
			}
			vin.rig = s.frame.rig;
			vin.recenter_off = core->cfg.recenter_off;
			vin.rect_valid = s.frame.rect_valid;
			memcpy(vin.rect_center, s.frame.rect_center, sizeof(vin.rect_center));
			vin.rect_w_m = s.frame.rect_w_m;
			vin.rect_h_m = s.frame.rect_h_m;
			// The provider converts the letterbox crop's active area only: its
			// screen is that area, not the whole rect (a 3:2 picture cropped
			// out of a 16:9 rect on a 16:9 screen gave views shifted ~16 %
			// against each other).
			u_lift_rect_active(vin.rect_center, &vin.rect_w_m, &vin.rect_h_m, s.frame.active);
			vin.nominal_z_m = core->cfg.nominal_z_m;
			vin.eyes = &eyes;
			vin.now_ns = t0;
			struct conv_policy_view_out vout;
			conv_policy_viewpoints(&vin, &st->vstate, pa, &vout);
			note_recentering(st, &vout, s.frame.has_view_control);

			note_convergence_owner(st, provider_owns);
			float obs = 0.0f;
			const bool obs_valid = !provider_owns && st->has_observer && st->observer.ops->value != NULL &&
			                       st->observer.ops->value(st->observer.ctx, t0, &obs);
			struct conv_policy_conv_in cin;
			memset(&cin, 0, sizeof(cin));
			cin.app_set = s.frame.convergence_set;
			cin.app_rel01 = s.frame.convergence_rel01;
			cin.observer_valid = obs_valid;
			cin.observer_rel01 = obs;
			cin.hint_allowed = s.validated && (s.cap_flags & XRT_CONV_CAP_SUGGESTS_CONVERGENCE) != 0;
			cin.provider_owns_auto = provider_owns;
			cin.last = st->has_last_depth ? &st->last_depth : NULL;
			conv_policy_convergence(&cin, pa, NULL);
			if (s.legacy_units) {
				// The legacy contract's RELATIVE plane, straight through: the
				// app's, else the observer's, else AUTO (the module's own).
				if (cin.app_set) {
					pa->convergence_mode = CONV_CONVERGENCE_MODE_LEGACY_RELATIVE;
					pa->convergence =
					    cin.app_rel01 < 0.0f ? 0.0f : (cin.app_rel01 > 1.0f ? 1.0f : cin.app_rel01);
				} else if (obs_valid) {
					pa->convergence_mode = CONV_CONVERGENCE_MODE_LEGACY_RELATIVE;
					pa->convergence = obs < 0.0f ? 0.0f : (obs > 1.0f ? 1.0f : obs);
				} else {
					pa->convergence_mode = XRT_CONV_CONVERGENCE_AUTO;
					pa->convergence = 0.0f;
				}
			}

			struct conv_policy_budget_in bin;
			memset(&bin, 0, sizeof(bin));
			bin.depth_kind = s.pipe.depth_kind;
			bin.last = cin.last;
			bin.strength = s.frame.strength;
			bin.default_budget = core->cfg.default_budget;
			bin.rear_cap_m = core->cfg.rear_cap_m;
			bin.viewer_distance_m = pa->nominal_z_m;
			bin.display_width_m = pa->rect_width_m;
			bin.corpus_validated = s.validated;
			struct conv_policy_budget_out bout;
			conv_policy_budget(&bin, &bout);
			pf->budget = bout.budget;
			pf->rear_cap_m = bout.rear_cap_m;
			// The budget's strength, unless the provider applies its own
			// amount: legacy units ("1 = the module's calibrated budget"), or
			// OWN_METRIC_BUDGET on metric depth, whose natural / default
			// already holds the scene's range (applied twice otherwise,
			// leia-conversion#66). Those get the app's strength as is.
			pa->strength = conv_policy_provider_strength(&bout, s.frame.strength, bin.depth_kind,
			                                             s.legacy_units, s.cap_flags);
		}

		still_params_key(pa, &still_params);
		dedupe = still_key != 0 && !s.reset && !s.discont && st->still.valid && st->still.content_key == still_key &&
		         s.latest_slot >= 0 && s.latest_slot == st->still.out_slot &&
		         st->still.bind.provider == s.bind.provider && st->still.bind.cap_id == s.bind.cap_id &&
		         st->still.bind.composed == s.bind.composed && st->still.outputs == s.pipe.outputs &&
		         st->still.provisional == s.pipe.provisional &&
		         still_params_equal(&still_params, &st->still.params) &&
		         near_eq(pf->budget, st->still.budget) && near_eq(pf->rear_cap_m, st->still.rear_cap_m);
	}

	if (ok && !dedupe) {
		pf->host = host;
		pf->cap_id = s.bind.cap_id;
		pf->provider_stream = st->pstream;
		pf->in.depth_in_info = s.frame.depth_in_info;
		provider_targets(o, host, &pf->provider_out);
		pf->views_target = o->targets[CONV_RING_VIEWS];
		pf->new_content = true;
		const xrt_result_t r = conv_pipeline_execute(&s.pipe, &core->cfg.viewsyn, &core->cfg.readback, pf);
		pr = pf->provider_result;
		ok = r == XRT_SUCCESS;

		// S7: observers, on the same inference only.
		// Not for a stream whose provider owns AUTO: one owner per stream.
		if (ok && (s.pipe.stages & CONV_STAGE_S7_OBSERVERS) != 0 && st->has_observer && !provider_owns) {
			conv_policy_observe(&st->observer, &pf->result.depth_info, &pf->samples, s.frame.active, t0);
		}
		conv_pipeline_frame_release(&core->cfg.readback, pf);
		// The provider's depth, published or observer-only (#2003). A frame
		// that reached S6 without samples (the readback is rate-limited) keeps
		// the previous range: a range that blinks per frame flipped the
		// convergence source per frame (observer DECODED <-> provider AUTO).
		if (ok && (pf->provider_out.written & XRT_CONV_OUT_DEPTH) != 0) {
			struct xrt_conv_depth_info di = pf->result.depth_info;
			conv_policy_depth_carry_range(&di, st->has_last_depth ? &st->last_depth : NULL);
			st->last_depth = di;
			st->has_last_depth = true;
		}
		// #2030: CPU-memory views / depth reach GPU-only consumers.
		if (ok) {
			const uint32_t vl = s.pipe.views_layout == XRT_CONV_VIEWS_ARRAY && s.pipe.view_count > 0
			                        ? s.pipe.view_count
			                        : 1u;
			o->mirrored[CONV_RING_VIEWS] =
			    (pf->result.written & XRT_CONV_OUT_VIEWS) != 0 &&
			    upload_mirror(core, st, o, CONV_RING_VIEWS, &pf->result.views, vl);
			o->mirrored[CONV_RING_DEPTH] =
			    (pf->result.written & XRT_CONV_OUT_DEPTH) != 0 &&
			    upload_mirror(core, st, o, CONV_RING_DEPTH, &pf->result.depth, 1u);
		}
	}

	// The host is down (crash backoff, closed for update): the frame was never
	// converted. Hand it back -- it stays pending, latest-wins, exactly as
	// while the task is WARMING -- instead of failing it (#2056).
	const bool host_down = !ok && host != NULL &&
	                       (conv_host_is_down(host) || (pf != NULL && (pf->blocked & CONV_CMD_HOST_DOWN) != 0));

	// S8: publish.
	os_mutex_lock(&core->streams_mtx);
	// A refused create never saw the frame either: it waits for the next
	// attempt (gate_locked), unless the producer sends a newer one.
	if (host_down || refused) {
		u_lift_mailbox_return_input(&st->mb, in_slot);
	} else {
		u_lift_mailbox_finish_input(&st->mb, in_slot);
	}
	if (pf != NULL) {
		if ((pf->blocked & CONV_CMD_BLOCKED_BY_JOB) != 0) {
			st->stats.blocked_by_job++;
		}
		if ((pf->blocked & CONV_CMD_BLOCKED_BY_WARM) != 0) {
			st->stats.blocked_by_warm++;
		}
	}
	if (out_slot >= 0) {
		if (dedupe) {
			u_lift_mailbox_abort_output(&st->mb, out_slot);
			st->mb.failed--; // the slot was never written: not a failed conversion
			republish_latest_locked(st, &meta, &s.frame);
			st->stats.deduped++;
		} else if (ok) {
			o->written = pf->result.written;
			o->provider_written = pf->provider_out.written;
			o->views_info = pf->result.views_info;
			o->depth_info = pf->result.depth_info;
			memcpy(o->active, s.frame.active, sizeof(o->active));
			if (s.frame.rect_valid) {
				memcpy(o->rect_center, s.frame.rect_center, sizeof(o->rect_center));
				o->rect_size[0] = s.frame.rect_w_m;
				o->rect_size[1] = s.frame.rect_h_m;
				// The rect the viewpoints were resolved against: the active area.
				u_lift_rect_active(o->rect_center, &o->rect_size[0], &o->rect_size[1], s.frame.active);
			} else {
				memset(o->rect_center, 0, sizeof(o->rect_center));
				memset(o->rect_size, 0, sizeof(o->rect_size));
			}
			o->discontinuity = s.discont;
			o->provisional = s.pipe.provisional;
			o->placed_eyes_ns = placed_eyes_ns;
			u_lift_mailbox_publish_output(&st->mb, out_slot, &meta, now_ns());
			st->still.valid = still_key != 0;
			if (st->still.valid) {
				st->still.content_key = still_key;
				st->still.out_slot = out_slot;
				st->still.bind = s.bind;
				st->still.outputs = s.pipe.outputs;
				st->still.provisional = s.pipe.provisional;
				st->still.params = still_params;
				st->still.budget = pf->budget;
				st->still.rear_cap_m = pf->rear_cap_m;
			}
			// Latest-wins may supersede this result before anyone reads it:
			// the reset must still reach the consumer (#2054).
			st->discontinuity_unread = st->discontinuity_unread || s.discont;
		} else {
			u_lift_mailbox_abort_output(&st->mb, out_slot);
		}
	} else if (!ok && !host_down) {
		st->mb.failed++;
	}
	if (!ok) {
		st->still.valid = false;
		// A failed conversion keeps the previous result and owes the flags.
		st->reset_pending = st->reset_pending || s.reset;
		st->discontinuity_pending = st->discontinuity_pending || s.discont;
	}
	st->converting = false;
	const uint64_t t = now_ns();
	if (t - st->last_stats_log_ns > CONV_STATS_LOG_NS) {
		st->last_stats_log_ns = t;
		U_LOG_I(
		    "[conv] stream %llu: submitted=%llu converted=%llu deduped=%llu dropped=%llu failed=%llu "
		    "blocked_by_job=%llu blocked_by_warm=%llu latency ema=%.1fms",
		    (unsigned long long)st->id, (unsigned long long)st->mb.submitted,
		    (unsigned long long)st->mb.converted, (unsigned long long)st->stats.deduped,
		    (unsigned long long)st->mb.dropped, (unsigned long long)st->mb.failed,
		    (unsigned long long)st->stats.blocked_by_job,
		    (unsigned long long)st->stats.blocked_by_warm, st->mb.lat_ema_ns / 1e6);
	}
	os_cond_broadcast(&lane->cond);
	free(pf);

	// A failure because the host process died is the crash path's (LOST),
	// never a provider failure of the row.
	if (!ok && !host_down && pr != XRT_SUCCESS && host != NULL && conv_host_get_epoch(host) == epoch) {
		os_mutex_unlock(&core->streams_mtx);
		conv_core_call_failed(core, s.bind.provider, s.bind.cap_id, pr);
		os_mutex_lock(&core->streams_mtx);
	}
}


/*
 *
 * Dispatcher.
 *
 */

//! Drop every pending frame (unsatisfied streams can never convert).
static void
drain_pending_locked(struct conv_stream *st)
{
	int32_t slot = -1;
	while (u_lift_mailbox_take_pending(&st->mb, now_ns(), &slot, NULL)) {
		u_lift_mailbox_finish_input(&st->mb, slot);
		st->mb.failed++;
	}
}

/*! Streams_mtx held. Returns true when the stream may convert now. */
static bool
gate_locked(struct conv_core *core, struct conv_stream *st)
{
	os_mutex_lock(&core->registry_mtx);
	const uint32_t state = conv_core_row_state_locked(core, st->bind.provider, st->bind.cap_id);
	st->stats.row_state = state;
	bool ready = state == XRT_CONV_STATE_READY;
	if (ready && conv_host_is_down(conv_core_host(core, st->bind.provider))) {
		ready = false; // the frame stays pending until the host is back (#2056)
	}
	// Refine the provisional pipeline against the READY capability. An
	// unsatisfied stream is re-tried on every gate pass: a provider's describe
	// is refined asynchronously (the control thread re-describes when the
	// host's generation moves), so the first READY pass may still see the
	// pre-READY capability and the row can gain the output a moment later.
	// Never latch for the stream's life (#2025, lifted-rect cursor). Nor does
	// the pipeline settle before the provider took the stream: the same late
	// describe can take back an output the first pass still saw (the observer's
	// depth), and a create asking for it is refused every time.
	if (ready && (st->pipe.provisional || st->unsatisfied || !st->pstream_created)) {
		struct xrt_conv_capability cap;
		if (conv_core_row_cap_locked(core, st->bind.provider, st->bind.cap_id, &cap)) {
			const bool was_unsatisfied = st->unsatisfied;
			st->pipe.observer_depth = st->req.observers && conv_task_produces_views(st->req.task) &&
			                          st->refused.attempts < CONV_REFUSED_DROP_OPTIONAL;
			if (conv_pipeline_refine(&st->pipe, st->req.required_outputs, &cap)) {
				st->unsatisfied = false;
				if (was_unsatisfied) {
					U_LOG_W("[conv] stream %llu: capability now declares every required output (0x%x): "
					        "converting",
					        (unsigned long long)st->id, st->req.required_outputs);
				}
			} else {
				st->unsatisfied = true;
				if (!was_unsatisfied) {
					U_LOG_W(
					    "[conv] stream %llu: capability READY but lacks a required output (0x%x of "
					    "0x%x) or its %u views (max %u): frames are dropped until the capability "
					    "is "
					    "refined",
					    (unsigned long long)st->id, st->req.required_outputs & ~cap.outputs,
					    st->req.required_outputs, st->pipe.view_count, cap.max_views);
				}
			}
		}
	}
	ready = ready && refused_due_locked(core, st);
	os_mutex_unlock(&core->registry_mtx);
	if (st->unsatisfied) {
		drain_pending_locked(st);
		return false;
	}
	return ready;
}

static void *
lane_main(void *ptr)
{
	struct conv_stream_lane *lane = (struct conv_stream_lane *)ptr;
	struct conv_core *core = lane->core;
	struct u_lift_sched_entry entries[64];
	uint64_t plan[64];

	os_mutex_lock(&core->streams_mtx);
	while (!lane->stop) {
		// Reap dead streams and move rebinding ones (provider calls unlocked).
		bool again = false;
		for (struct conv_stream *st = core->streams; st != NULL; st = st->next) {
			if (st->bind.provider != lane->provider || st->converting) {
				continue;
			}
			if (st->dead && !pinned(st)) {
				unlink_locked(core, st);
				os_mutex_unlock(&core->streams_mtx);
				teardown(core, st);
				os_mutex_lock(&core->streams_mtx);
				again = true;
				break;
			}
			// A rebind drops the input slots' registrations, which
			// begin_submit may be redoing unlocked: wait for the write
			// to commit or abort (both signal the lane).
			if (!st->dead && st->rebind_pending && !input_writing(st)) {
				do_rebind(core, st);
				again = true;
				break;
			}
		}
		if (again) {
			continue;
		}

		uint32_t count = 0;
		for (struct conv_stream *st = core->streams; st != NULL && count < 64; st = st->next) {
			if (st->bind.provider != lane->provider || st->dead || st->rebind_pending) {
				continue;
			}
			if (!gate_locked(core, st)) {
				continue; // frames wait, latest-wins, until READY
			}
			// The planner wants ascending ids; the list is newest-first.
			uint32_t pos = count;
			while (pos > 0 && entries[pos - 1].id > st->id) {
				entries[pos] = entries[pos - 1];
				pos--;
			}
			entries[pos].id = st->id;
			entries[pos].priority = st->priority;
			entries[pos].pending = u_lift_mailbox_has_pending(&st->mb);
			count++;
		}
		const uint32_t n = u_lift_sched_plan(&lane->sched, entries, count, plan, 64);
		if (n == 0) {
			os_cond_wait_timeout_ns(&lane->cond, &core->streams_mtx, CONV_LANE_IDLE_WAIT_NS);
			continue;
		}
		for (uint32_t i = 0; i < n && !lane->stop; i++) {
			struct conv_stream *st = find_locked(core, plan[i]);
			if (st == NULL || st->bind.provider != lane->provider || st->rebind_pending) {
				continue;
			}
			convert_one(lane, st);
		}
	}
	os_mutex_unlock(&core->streams_mtx);
	return NULL;
}

xrt_result_t
conv_stream_lane_start(struct conv_core *core, uint32_t provider)
{
	struct conv_stream_lane *lane = &core->hosts[provider].lane;
	os_mutex_lock(&core->streams_mtx);
	if (lane->started) {
		os_mutex_unlock(&core->streams_mtx);
		return XRT_SUCCESS;
	}
	lane->core = core;
	lane->provider = provider;
	lane->stop = false;
	u_lift_sched_init(&lane->sched);
	if (os_cond_init(&lane->cond) != 0 || os_thread_init(&lane->thread) != 0) {
		os_mutex_unlock(&core->streams_mtx);
		return XRT_ERROR_THREADING_INIT_FAILURE;
	}
	if (os_thread_start(&lane->thread, lane_main, lane) != 0) {
		os_cond_destroy(&lane->cond);
		os_mutex_unlock(&core->streams_mtx);
		return XRT_ERROR_THREADING_INIT_FAILURE;
	}
	lane->started = true;
	os_mutex_unlock(&core->streams_mtx);
	return XRT_SUCCESS;
}

void
conv_stream_lane_stop(struct conv_core *core, uint32_t provider)
{
	struct conv_stream_lane *lane = &core->hosts[provider].lane;
	os_mutex_lock(&core->streams_mtx);
	if (!lane->started) {
		os_mutex_unlock(&core->streams_mtx);
		return;
	}
	lane->stop = true;
	os_cond_broadcast(&lane->cond);
	os_mutex_unlock(&core->streams_mtx);
	os_thread_join(&lane->thread);
	os_thread_destroy(&lane->thread);
	os_mutex_lock(&core->streams_mtx);
	lane->started = false;
	os_cond_destroy(&lane->cond);
	os_mutex_unlock(&core->streams_mtx);
}

void
conv_streams_wake(struct conv_core *core)
{
	os_mutex_lock(&core->streams_mtx);
	for (uint32_t p = 0; p < CONV_REGISTRY_MAX_PROVIDERS; p++) {
		signal_lane_locked(core, p);
	}
	os_mutex_unlock(&core->streams_mtx);
}

uint32_t
conv_streams_bound_count(struct conv_core *core, uint32_t provider, uint32_t cap_id, bool any_cap)
{
	uint32_t n = 0;
	os_mutex_lock(&core->streams_mtx);
	for (struct conv_stream *st = core->streams; st != NULL; st = st->next) {
		if (!st->dead && st->bind.provider == provider && (any_cap || st->bind.cap_id == cap_id)) {
			n++;
		}
	}
	os_mutex_unlock(&core->streams_mtx);
	return n;
}

uint32_t
conv_streams_row_count(struct conv_core *core, uint32_t provider, uint32_t cap_id, bool composed)
{
	uint32_t n = 0;
	os_mutex_lock(&core->streams_mtx);
	for (struct conv_stream *st = core->streams; st != NULL; st = st->next) {
		if (!st->dead && st->bind.provider == provider && st->bind.cap_id == cap_id &&
		    st->bind.composed == composed) {
			n++;
		}
	}
	os_mutex_unlock(&core->streams_mtx);
	return n;
}

void
conv_streams_destroy_all(struct conv_core *core)
{
	os_mutex_lock(&core->streams_mtx);
	struct conv_stream *list = core->streams;
	core->streams = NULL;
	os_mutex_unlock(&core->streams_mtx);
	while (list != NULL) {
		struct conv_stream *next = list->next;
		if (!core->hosts[list->bind.provider].hung) {
			teardown(core, list);
		}
		list = next;
	}
}

void
conv_streams_client_gone(struct conv_core *core, uint64_t client_id)
{
	bool any = false;
	os_mutex_lock(&core->streams_mtx);
	for (struct conv_stream *st = core->streams; st != NULL; st = st->next) {
		if (st->client_id == client_id && !st->dead) {
			st->dead = true;
			any = true;
			signal_lane_locked(core, st->bind.provider);
		}
	}
	os_mutex_unlock(&core->streams_mtx);
	if (any) {
		conv_core_activity_changed(core);
	}
}


/*
 *
 * Public stream API.
 *
 */

xrt_result_t
conv_core_stream_create(struct conv_core *core,
                        uint64_t client_id,
                        const struct xrt_conv_wire_stream_desc *desc,
                        const struct conv_stream_options *opts,
                        struct xrt_conv_wire_stream_created *out)
{
	if (desc == NULL || out == NULL || !conv_task_is_served(desc->task)) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	struct conv_stream_options o;
	memset(&o, 0, sizeof(o));
	o.eyes_dp = CONV_EYES_DP_ANY;
	if (opts != NULL) {
		o = *opts;
	}
	struct conv_pipeline_request req;
	memset(&req, 0, sizeof(req));
	req.task = desc->task;
	req.input_kind = desc->input_kind != 0 ? desc->input_kind : XRT_CONV_INPUT_MONO;
	req.required_outputs = desc->outputs;
	req.view_count = conv_task_produces_views(desc->task) ? (desc->view_count != 0 ? desc->view_count : 2u) : 0u;
	req.views_layout = desc->views_layout;
	req.source_format = o.source_format != 0 ? o.source_format : XRT_CONV_FMT_RGBA8_UNORM;
	req.weave_rect_source = o.weave_rect_source;
	req.observers = o.auto_convergence && core->cfg.create_convergence_observer != NULL;

	struct conv_binding b;
	struct conv_pipeline pipe;
	uint32_t max_streams = 4;
	os_mutex_lock(&core->registry_mtx);
	uint32_t state = 0;
	o.preferred_provider[sizeof(o.preferred_provider) - 1] = '\0';
	const uint32_t sel = conv_core_select_locked(core, req.task, XRT_CONV_LANE_STREAM, req.input_kind,
	                                             req.view_count, NULL, o.preferred_provider, &b, &state);
	if (sel > CONV_SEL_OK_FALLTHROUGH) {
		if (sel == CONV_SEL_NONE_ALL_TERMINAL) {
			// The "create for an unserved task" retry trigger (FAILED > 30 s ago).
			for (uint32_t i = 0; i < core->reg.row_count; i++) {
				const struct conv_cap_row *row = &core->reg.rows[i];
				if (row->cap.task == req.task && row->rd.state == XRT_CONV_STATE_FAILED) {
					conv_core_request_warm_locked(core, row->provider, row->cap.cap_id,
					                              CONV_EV_CREATE_REQUESTED);
				}
			}
		}
		os_mutex_unlock(&core->registry_mtx);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	struct xrt_conv_capability cap;
	conv_core_row_cap_locked(core, b.provider, b.cap_id, &cap);
	// The provider owns AUTO: no runtime observer for this stream. req.observers
	// stays as asked: the observer-only depth it requests also maps an app-set
	// plane into decoded units and feeds the lifted-rect cursor (#2003).
	const bool provider_owns = conv_policy_provider_owns_auto_convergence(cap.flags, b.composed);
	const xrt_result_t cr = conv_pipeline_compose(&req, &cap, b.composed, state == XRT_CONV_STATE_READY, &pipe);
	if (cr != XRT_SUCCESS) {
		os_mutex_unlock(&core->registry_mtx);
		return cr;
	}
	if (cap.max_streams != 0) {
		max_streams = cap.max_streams;
	}
	if (sel == CONV_SEL_OK_FALLTHROUGH) {
		U_LOG_W("[conv] stream create for %s fell through to %s cap %u", conv_task_name(req.task),
		        core->reg.providers[b.provider].id, b.cap_id);
	}
	if (!core->first_create_seen) {
		core->first_create_seen = true;
		if (core->cfg.prewarm_on == CONV_PREWARM_FIRST_CREATE) {
			const uint64_t m =
			    core->cfg.prewarm_task_mask != 0 ? core->cfg.prewarm_task_mask : CONV_PREWARM_DEFAULT_MASK;
			for (uint32_t task = XRT_CONV_TASK_DEPTH_MONO; task < XRT_CONV_TASK_RESERVED_FIRST; task++) {
				struct conv_binding pb;
				if ((m & (1ull << task)) != 0 &&
				    conv_core_select_locked(core, task, 0, 0, conv_task_produces_views(task) ? 2u : 0u,
				                            NULL, NULL, &pb, NULL) <= CONV_SEL_OK_FALLTHROUGH) {
					conv_core_request_warm_locked(core, pb.provider, pb.cap_id,
					                              CONV_EV_WARM_REQUESTED);
				}
			}
		}
	}
	conv_core_request_warm_locked(core, b.provider, b.cap_id, CONV_EV_CREATE_REQUESTED);
	os_mutex_unlock(&core->registry_mtx);

	struct conv_stream *st = (struct conv_stream *)calloc(1, sizeof(*st));
	if (st == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	st->client_id = client_id;
	st->priority = o.priority != 0 ? o.priority : U_LIFT_PRIORITY_NORMAL;
	st->quality_hint = desc->quality_hint;
	st->content_hint = desc->content_hint;
	st->max_input_w = desc->max_input_width;
	st->max_input_h = desc->max_input_height;
	st->opts = o;
	st->req = req;
	st->pipe = pipe;
	st->bind = b;
	u_lift_mailbox_init(&st->mb);
	for (uint32_t i = 0; i < U_LIFT_INPUT_SLOTS; i++) {
		for (uint32_t k = 0; k < CONV_STREAM_MAX_SUBMIT_IMAGES; k++) {
			st->in[i].reg_idx[k] = CONV_REG_NONE;
		}
	}
	for (uint32_t i = 0; i < U_LIFT_RING_SIZE; i++) {
		for (uint32_t k = 0; k < CONV_RING_TARGETS; k++) {
			st->out[i].reg_idx[k] = CONV_REG_NONE;
		}
	}
	if (req.observers && !provider_owns) {
		st->has_observer = core->cfg.create_convergence_observer(core->cfg.observer_ud, &st->observer) &&
		                   st->observer.ops != NULL;
		if (st->has_observer) {
			conv_policy_observer_reset(&st->observer);
		}
	}

	os_mutex_lock(&core->streams_mtx);
	uint32_t bound = 0;
	for (struct conv_stream *it = core->streams; it != NULL; it = it->next) {
		if (!it->dead && it->bind.provider == b.provider && it->bind.cap_id == b.cap_id) {
			bound++;
		}
	}
	if (bound >= max_streams) {
		os_mutex_unlock(&core->streams_mtx);
		if (st->has_observer && st->observer.ops->destroy != NULL) {
			st->observer.ops->destroy(st->observer.ctx);
		}
		free(st);
		return XRT_ERROR_CLIENT_LIMIT_REACHED;
	}
	st->id = core->next_stream_id++;
	st->next = core->streams;
	core->streams = st;
	os_mutex_lock(&core->registry_mtx);
	copy_provider_id_locked(core, st);
	core->status_gen++; // the row's `streams` column moved (#2029)
	os_mutex_unlock(&core->registry_mtx);
	st->stats.provisional = pipe.provisional;
	signal_lane_locked(core, b.provider);
	os_mutex_unlock(&core->streams_mtx);

	memset(out, 0, sizeof(*out));
	out->struct_size = (uint32_t)sizeof(*out);
	out->family_version = XRT_CONV_WIRE_FAMILY_VERSION_CURRENT;
	out->stream_id = st->id;
	out->task = req.task;
	out->outputs = pipe.outputs;
	out->view_count = pipe.view_count;
	out->views_layout = pipe.views_layout;
	out->desc_flags = b.composed ? XRT_CONV_WIRE_DESC_COMPOSED : 0u;
	U_LOG_W("[conv] stream %llu created: task=%s provider=%s cap=%u%s views=%u outputs=0x%x%s",
	        (unsigned long long)st->id, conv_task_name(req.task), st->stats.provider_id, b.cap_id,
	        b.composed ? " (composed: depth + reference view synthesis)" : "", pipe.view_count, pipe.outputs,
	        pipe.provisional ? " (provisional until READY)" : "");
	return XRT_SUCCESS;
}

xrt_result_t
conv_core_stream_destroy(struct conv_core *core, uint64_t stream_id)
{
	os_mutex_lock(&core->streams_mtx);
	struct conv_stream *st = find_locked(core, stream_id);
	if (st == NULL) {
		os_mutex_unlock(&core->streams_mtx);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	st->dead = true;
	signal_lane_locked(core, st->bind.provider);
	conv_core_activity_changed(core); // streams_mtx -> registry_mtx: the lock order
	os_mutex_unlock(&core->streams_mtx);
	return XRT_SUCCESS;
}

xrt_result_t
conv_core_stream_reset(struct conv_core *core, uint64_t stream_id)
{
	os_mutex_lock(&core->streams_mtx);
	struct conv_stream *st = find_locked(core, stream_id);
	if (st != NULL) {
		st->reset_pending = true;
		st->discontinuity_pending = true;
	}
	os_mutex_unlock(&core->streams_mtx);
	return st != NULL ? XRT_SUCCESS : XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

xrt_result_t
conv_core_stream_set_priority(struct conv_core *core, uint64_t stream_id, uint32_t priority)
{
	if (priority > U_LIFT_PRIORITY_HIGH) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	os_mutex_lock(&core->streams_mtx);
	struct conv_stream *st = find_locked(core, stream_id);
	if (st != NULL) {
		st->priority = priority;
		signal_lane_locked(core, st->bind.provider);
	}
	os_mutex_unlock(&core->streams_mtx);
	return st != NULL ? XRT_SUCCESS : XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

xrt_result_t
conv_core_stream_begin_submit(struct conv_core *core,
                              uint64_t stream_id,
                              const struct conv_submit_layout *layout,
                              struct conv_submit_slot *out)
{
	if (layout == NULL || out == NULL || layout->image_count == 0 ||
	    layout->image_count > CONV_STREAM_MAX_SUBMIT_IMAGES) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	os_mutex_lock(&core->streams_mtx);
	struct conv_stream *st = find_locked(core, stream_id);
	// A rebind in progress owns the slots' registrations and the binding
	// while it runs unlocked: wait for it, bounded, rather than refuse. A
	// refusal reaches an IPC client as FEATURE_NOT_SUPPORTED, which the
	// OpenXR layer reports as permanent for the mode.
	const uint64_t give_up_ns = (uint64_t)os_monotonic_get_ns() + CONV_REBIND_WAIT_NS;
	while (st != NULL && st->rebinding) {
		const uint64_t now = (uint64_t)os_monotonic_get_ns();
		if (now >= give_up_ns) {
			break; // a provider wedged in stream_destroy: refuse this one frame
		}
		os_cond_wait_timeout_ns(&core->rebind_cond, &core->streams_mtx, give_up_ns - now);
		st = find_locked(core, stream_id); // it may have been destroyed meanwhile
	}
	int32_t slot = -1;
	if (st == NULL || st->rebinding || !u_lift_mailbox_begin_submit(&st->mb, &slot)) {
		os_mutex_unlock(&core->streams_mtx);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	os_mutex_unlock(&core->streams_mtx);

	// The slot is WRITING: the producer owns it. Allocation happens unlocked.
	struct conv_in_slot *s = &st->in[slot];
	bool same = s->image_count == layout->image_count;
	for (uint32_t i = 0; same && i < layout->image_count; i++) {
		same = s->images[i].width == layout->width[i] && s->images[i].height == layout->height[i] &&
		       s->images[i].format == layout->format[i];
	}
	bool ok = true;
	if (!same) {
		unregister_in(s);
		for (uint32_t i = 0; i < CONV_STREAM_MAX_SUBMIT_IMAGES; i++) {
			free_image(core, &s->images[i]);
		}
		s->image_count = 0;
		for (uint32_t i = 0; ok && i < layout->image_count; i++) {
			ok = alloc_image(core, st, layout->width[i], layout->height[i], layout->format[i], 1, 0,
			                 CONV_IMAGE_USAGE_INPUT, &s->images[i]);
			s->images[i].color_space = layout->color_space[i];
		}
		s->image_count = ok ? layout->image_count : 0;
	}
	for (uint32_t i = 0; i < layout->image_count; i++) {
		s->role[i] = layout->role[i];
	}
	if (!ok) {
		os_mutex_lock(&core->streams_mtx);
		u_lift_mailbox_abort_submit(&st->mb, slot);
		signal_lane_locked(core, st->bind.provider); // a reap or rebind may wait for it
		os_mutex_unlock(&core->streams_mtx);
		return XRT_ERROR_ALLOCATION;
	}
	memset(out, 0, sizeof(*out));
	out->slot = slot;
	out->image_count = s->image_count;
	memcpy(out->images, s->images, sizeof(out->images));
	return XRT_SUCCESS;
}

xrt_result_t
conv_core_stream_commit_submit(struct conv_core *core,
                               uint64_t stream_id,
                               int32_t slot,
                               const struct conv_frame_submit *frame,
                               uint64_t *out_frame_id)
{
	if (frame == NULL || slot < 0 || slot >= U_LIFT_INPUT_SLOTS) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	os_mutex_lock(&core->streams_mtx);
	// Dead streams included: one destroyed while the producer wrote is kept
	// alive by that write (pinned), and only this call or an abort ends it.
	struct conv_stream *st = core->streams;
	while (st != NULL && st->id != stream_id) {
		st = st->next;
	}
	if (st == NULL || st->mb.in_state[slot] != U_LIFT_IN_WRITING) {
		os_mutex_unlock(&core->streams_mtx);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	if (st->dead) {
		// Destroyed while the producer wrote: drop the frame and give the
		// slot back, so the lane can reap the stream.
		u_lift_mailbox_abort_submit(&st->mb, slot);
		signal_lane_locked(core, st->bind.provider);
		os_mutex_unlock(&core->streams_mtx);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	st->in[slot].frame = *frame;
	if (frame->eyes_dp_set) {
		st->opts.eyes_dp = frame->eyes_dp; // the rect moved to another DP's screen: follow it
	}
	if ((frame->frame_flags & XRT_CONV_FRAME_RESET) != 0) {
		// Applies even when this frame is superseded before conversion.
		st->reset_pending = true;
		st->discontinuity_pending = true;
	}
	const struct xrt_conv_image *img = &st->in[slot].images[0];
	const uint64_t t = now_ns();
	if (st->refused.count != 0 && t - st->last_commit_ns >= CONV_REFUSED_RESUME_NS) {
		refused_restart(st, t); // asked for again after a pause (clients keep their stream)
	}
	st->last_commit_ns = t;
	const uint64_t fid =
	    u_lift_mailbox_commit_submit(&st->mb, slot, frame->source_time, t, img->width, img->height);
	signal_lane_locked(core, st->bind.provider);
	os_mutex_unlock(&core->streams_mtx);
	if (out_frame_id != NULL) {
		*out_frame_id = fid;
	}
	return XRT_SUCCESS;
}

xrt_result_t
conv_core_stream_bind_eyes(struct conv_core *core, uint64_t stream_id, uint64_t dp_key)
{
	os_mutex_lock(&core->streams_mtx);
	struct conv_stream *st = find_locked(core, stream_id);
	if (st != NULL) {
		st->opts.eyes_dp = dp_key;
	}
	os_mutex_unlock(&core->streams_mtx);
	return st != NULL ? XRT_SUCCESS : XRT_ERROR_FEATURE_NOT_SUPPORTED;
}

void
conv_core_stream_abort_submit(struct conv_core *core, uint64_t stream_id, int32_t slot)
{
	os_mutex_lock(&core->streams_mtx);
	for (struct conv_stream *st = core->streams; st != NULL; st = st->next) {
		if (st->id == stream_id && slot >= 0 && slot < U_LIFT_INPUT_SLOTS &&
		    st->mb.in_state[slot] == U_LIFT_IN_WRITING) {
			u_lift_mailbox_abort_submit(&st->mb, slot);
			// A reap or rebind may have been waiting for this write.
			signal_lane_locked(core, st->bind.provider);
			break;
		}
	}
	os_mutex_unlock(&core->streams_mtx);
}

xrt_result_t
conv_core_stream_acquire(struct conv_core *core, uint64_t stream_id, bool only_newer, struct conv_result *out)
{
	os_mutex_lock(&core->streams_mtx);
	struct conv_stream *st = find_locked(core, stream_id);
	int32_t slot = -1;
	struct u_lift_frame_meta meta;
	if (st == NULL) {
		os_mutex_unlock(&core->streams_mtx);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	if (!u_lift_mailbox_pin_latest(&st->mb, only_newer, &slot, &meta)) {
		os_mutex_unlock(&core->streams_mtx);
		return XRT_ERROR_NO_IMAGE_AVAILABLE;
	}
	const struct conv_ring_slot *o = &st->out[slot];
	memset(out, 0, sizeof(*out));
	out->frame_id = meta.frame_id;
	out->source_time = meta.source_time;
	out->latency_ns = meta.done_ns > meta.submit_ns ? meta.done_ns - meta.submit_ns : 0;
	out->ring_slot = (uint32_t)slot;
	out->written = o->written;
	out->provider_written = o->provider_written | o->written;
	out->views = o->mirrored[CONV_RING_VIEWS] ? o->mirror[CONV_RING_VIEWS] : o->targets[CONV_RING_VIEWS];
	out->depth = o->mirrored[CONV_RING_DEPTH] ? o->mirror[CONV_RING_DEPTH] : o->targets[CONV_RING_DEPTH];
	out->confidence = o->targets[CONV_RING_CONFIDENCE];
	out->disparity = o->targets[CONV_RING_DISPARITY];
	out->views_info = o->views_info;
	out->depth_info = o->depth_info;
	memcpy(out->active, o->active, sizeof(out->active));
	memcpy(out->rect_center, o->rect_center, sizeof(out->rect_center));
	memcpy(out->rect_size, o->rect_size, sizeof(out->rect_size));
	// A discontinuity on a result latest-wins skipped rides on this one.
	out->discontinuity = o->discontinuity || st->discontinuity_unread;
	st->discontinuity_unread = false;
	out->provisional = o->provisional;
	out->output_realloc = o->alloc_gen != st->consumer_alloc_gen;
	st->consumer_alloc_gen = o->alloc_gen;
	os_mutex_unlock(&core->streams_mtx);
	return XRT_SUCCESS;
}

void
conv_core_stream_release(struct conv_core *core, uint64_t stream_id, uint32_t ring_slot)
{
	os_mutex_lock(&core->streams_mtx);
	for (struct conv_stream *st = core->streams; st != NULL; st = st->next) {
		if (st->id == stream_id && ring_slot < U_LIFT_RING_SIZE && st->mb.out_pins[ring_slot] > 0) {
			u_lift_mailbox_unpin(&st->mb, (int32_t)ring_slot);
			os_cond_broadcast(&lane_of(core, st)->cond);
			break;
		}
	}
	os_mutex_unlock(&core->streams_mtx);
}

bool
conv_core_stream_input_kinds(struct conv_core *core,
                             uint64_t stream_id,
                             uint32_t *out_memory_kinds,
                             uint32_t *out_sync_kinds)
{
	*out_memory_kinds = 0;
	*out_sync_kinds = 0;
	os_mutex_lock(&core->streams_mtx);
	struct conv_stream *st = find_locked(core, stream_id);
	const bool found = st != NULL;
	struct conv_binding b;
	if (found) {
		b = st->bind;
	}
	os_mutex_unlock(&core->streams_mtx);
	if (found) {
		bound_import_kinds(core, &b, out_memory_kinds, out_sync_kinds);
	}
	return found;
}

uint32_t
conv_core_stream_content_hint(struct conv_core *core, uint64_t stream_id)
{
	os_mutex_lock(&core->streams_mtx);
	struct conv_stream *st = find_locked(core, stream_id);
	const uint32_t hint = st != NULL ? st->content_hint : 0u;
	os_mutex_unlock(&core->streams_mtx);
	return hint;
}

xrt_result_t
conv_core_stream_get_stats(struct conv_core *core, uint64_t stream_id, struct conv_stream_stats *out)
{
	os_mutex_lock(&core->streams_mtx);
	struct conv_stream *st = find_locked(core, stream_id);
	if (st == NULL) {
		os_mutex_unlock(&core->streams_mtx);
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	*out = st->stats;
	out->submitted = st->mb.submitted;
	out->converted = st->mb.converted;
	out->dropped = st->mb.dropped;
	out->failed = st->mb.failed;
	out->lat_last_ns = st->mb.lat_last_ns;
	out->lat_ema_ns = st->mb.lat_ema_ns;
	out->rate_hz = u_lift_mailbox_rate_hz(&st->mb);
	out->provisional = st->pipe.provisional;
	out->unsatisfied = st->unsatisfied;
	out->content_age_ns = 0;
	out->placement_age_ns = 0;
	if (st->mb.latest >= 0 && st->mb.latest < U_LIFT_RING_SIZE) {
		struct u_lift_reproject_ages ages;
		u_lift_reproject_compute_ages(now_ns(), st->mb.out_meta[st->mb.latest].submit_ns,
		                              st->out[st->mb.latest].placed_eyes_ns, &ages);
		out->content_age_ns = ages.content_age_ns;
		out->placement_age_ns = ages.placement_age_ns;
	}
	os_mutex_lock(&core->registry_mtx);
	out->row_state = conv_core_row_state_locked(core, st->bind.provider, st->bind.cap_id);
	os_mutex_unlock(&core->registry_mtx);
	os_mutex_unlock(&core->streams_mtx);
	return XRT_SUCCESS;
}
