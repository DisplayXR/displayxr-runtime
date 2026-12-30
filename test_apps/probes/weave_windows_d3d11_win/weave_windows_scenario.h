// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The scenario engine of weave_windows_d3d11_win: scripts, expectations,
 *         the pixel oracle and the machine-readable log.
 *
 * No Windows, D3D or OpenXR in here, so tests/tests_weave_windows_scenario.cpp runs
 * it on every platform against a model of the service, a correct one and broken
 * ones. main.cpp implements @ref ww::Host and reports each submit back.
 *
 * Windows are counted from 0 in the code and from 1 on screen and in the log.
 */

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

namespace ww {

//! XR_WEAVE_MAX_WINDOWS_DXR, asserted in main.cpp.
constexpr int kMaxObjects = 8;
//! One more OS window than a session may have objects.
constexpr int kMaxWindows = kMaxObjects + 1;


/*
 *
 * What a submit did.
 *
 */

//! 1..7 are XrWeaveWindowStateDXR; the others are this client's own.
enum class State
{
	NoObject = 0, //!< The window has no weave window (limit, or fallback): never submitted.
	Woven = 1,
	Hidden = 2,
	NoScreen = 3,
	NotReady = 4,
	Budget = 5,
	Gone = 6,
	Empty = 7,
	Unknown = 8,  //!< A value newer than this client: drawn flat like any other.
	Refused = 9,  //!< The submit failed with "retry" (XR_ERROR_RUNTIME_FAILURE).
	Error = 10,   //!< The submit failed for good.
	Skipped = 11, //!< Fallback only: nothing to submit for the one implicit window.
	Count = 12,
};

inline const char *
StateName(State s)
{
	static const char *const names[] = {"NO_OBJECT",      "WOVEN",       "FLAT_HIDDEN", "FLAT_NO_SCREEN",
	                                    "FLAT_NOT_READY", "FLAT_BUDGET", "FLAT_GONE",   "FLAT_EMPTY",
	                                    "UNKNOWN",        "REFUSED",     "ERROR",       "SKIPPED"};
	return names[(int)s];
}

inline State
StateFromXr(int32_t v)
{
	return v >= 1 && v <= 7 ? (State)v : State::Unknown;
}

inline uint32_t
Bit(State s)
{
	return 1u << (int)s;
}

/*!
 * What the window shows after a submit. Only a WOVEN submit whose output this
 * client holds, at the size of the window, is shown; everything else is one flat view.
 */
inline bool
ShowWoven(State s, bool have_output, uint32_t out_w, uint32_t out_h, uint32_t client_w, uint32_t client_h)
{
	return s == State::Woven && have_output && out_w == client_w && out_h == client_h;
}


/*
 *
 * The picture, and the check that a window shows its own current one.
 *
 * Left view white, right view black. Two patches are the same in both views, so
 * every way of weaving leaves their colour alone: the upper one names the window
 * (with its number on it), the lower one names the step of the script. A window
 * that shows another window's output, or an old one of its own, shows the wrong patch.
 *
 */

struct Color
{
	uint8_t r, g, b;
};

inline Color
PaletteColor(int i, uint8_t lo, uint8_t hi)
{
	return {(i & 1) ? hi : lo, (i & 2) ? hi : lo, (i & 4) ? hi : lo};
}
inline Color
IdColor(int window)
{
	return PaletteColor(window & 7, 56, 152);
}
inline Color
EpochColor(int epoch)
{
	return PaletteColor(epoch & 7, 104, 200);
}

struct PixelStats
{
	int total = 0;
	int white = 0;
	int black = 0;
	int id[8] = {};
	int epoch[8] = {};

	void
	Add(uint8_t r, uint8_t g, uint8_t b)
	{
		auto near_ = [&](Color c, int tol) {
			return std::abs(r - c.r) <= tol && std::abs(g - c.g) <= tol && std::abs(b - c.b) <= tol;
		};
		total++;
		if (near_({255, 255, 255}, 20)) {
			white++;
		} else if (near_({0, 0, 0}, 20)) {
			black++;
		}
		for (int i = 0; i < 8; i++) {
			id[i] += near_(IdColor(i), 20) ? 1 : 0;
			epoch[i] += near_(EpochColor(i), 20) ? 1 : 0;
		}
	}
	double
	Pct(int n) const
	{
		return total > 0 ? 100.0 * n / total : 0.0;
	}
};

//! Empty = the 3D area shows what it should. Each patch covers 6.25 % of the area.
inline std::string
CheckPixels(const PixelStats &p, int window, int epoch, bool shown_woven)
{
	char buf[128];
	if (p.total == 0) {
		return "no pixels were read back";
	}
	for (int i = 0; i < 8; i++) {
		const double id = p.Pct(p.id[i]), ep = p.Pct(p.epoch[i]);
		if (i == (window & 7) ? id < 2.0 : id > 1.0) {
			snprintf(buf, sizeof(buf), "%s window %d's patch (%.1f %%)",
			         i == (window & 7) ? "does not show" : "shows", i + 1, id);
			return buf;
		}
		if (i == (epoch & 7) ? ep < 2.0 : ep > 1.0) {
			snprintf(buf, sizeof(buf), "%s the patch of step %d (%.1f %%)",
			         i == (epoch & 7) ? "old picture, does not show" : "old picture, shows", i, ep);
			return buf;
		}
	}
	if (!shown_woven && (p.Pct(p.white) < 50.0 || p.Pct(p.black) > 10.0)) {
		snprintf(buf, sizeof(buf), "not one flat view (white %.1f %%, black %.1f %%)", p.Pct(p.white),
		         p.Pct(p.black));
		return buf;
	}
	return "";
}


/*
 *
 * Log lines: one JSON object per line.
 *
 */

class Json
{
public:
	explicit Json(const char *event)
	{
		Str("event", event);
	}
	Json &
	Str(const char *key, const std::string &v)
	{
		Key(key);
		s_ += '"';
		for (char c : v) {
			if (c == '"' || c == '\\') {
				s_ += '\\';
				s_ += c;
			} else if ((unsigned char)c < 0x20) {
				s_ += ' ';
			} else {
				s_ += c;
			}
		}
		s_ += '"';
		return *this;
	}
	Json &
	Int(const char *key, long long v)
	{
		Key(key);
		s_ += std::to_string(v);
		return *this;
	}
	Json &
	Num(const char *key, double v)
	{
		char buf[48];
		snprintf(buf, sizeof(buf), "%.3f", v);
		Key(key);
		s_ += buf;
		return *this;
	}
	Json &
	Bool(const char *key, bool v)
	{
		Key(key);
		s_ += v ? "true" : "false";
		return *this;
	}
	std::string
	Line() const
	{
		return "{" + s_ + "}";
	}

private:
	void
	Key(const char *key)
	{
		if (!s_.empty()) {
			s_ += ',';
		}
		s_ += '"';
		s_ += key;
		s_ += "\":";
	}
	std::string s_;
};


/*
 *
 * Scripts.
 *
 */

struct Rect
{
	int x = 0, y = 0, w = 0, h = 0;
};

//! What the window declares.
enum class Areas
{
	Normal,    //!< One 3D area.
	None,      //!< rectCount 0.
	FlatStrip, //!< The 3D area with its top fifth declared flat.
	FlatAll,   //!< The 3D area, all of it declared flat.
};

enum class OpKind
{
	Reset,          //!< Windows 0..arg-1 open, restored, tiled, normal; the others closed.
	Open,           //!< New OS window and its weave window.
	OpenOverLimit,  //!< The same, and the weave window must be refused with "limit".
	CreateObject,   //!< Weave window for an OS window that has none.
	CloseOs,        //!< Only the OS window.
	DestroyObject,  //!< Only the weave window.
	CheckDestroyed, //!< A submit that names the destroyed weave window must be refused.
	Slide,          //!< Move and size over kSlideMs, as a drag does.
	Place,          //!< Move and size at once.
	Raise,
	Minimise,
	Restore,
	SetAreas,
	ScreenFlatOn, //!< xrWeaveWindowSetScreenFlatRegionsDXR over the window's upper half.
	ScreenFlatOff,
};

struct Op
{
	OpKind kind;
	int window = 0;
	Rect rect = {};
	Areas areas = Areas::Normal;
};

struct Expect
{
	uint32_t allowed = 0;   //!< 0 = not checked in this step.
	uint32_t tolerated = 0; //!< Passes too, with a note: needs a later work package.
	bool new_generation = false;
};

struct Step
{
	std::string name;
	std::vector<Op> ops;
	Expect expect[kMaxWindows];
	double hold_ms = 0; //!< 0 = the configured hold.
};

constexpr double kSlideMs = 1000.0;

struct Config
{
	int windows = 3;
	Rect work = {0, 0, 1920, 1040};
	double settle_ms = 8000; //!< Bring-up of a display processor, and the 1.5 s cover dwell.
	double hold_ms = 1000;
	double watch_ms = 30000;   //!< Scenario "hold".
	bool strict_cover = false; //!< A window covered by a sibling must be FLAT_HIDDEN.
	bool pixels = true;
};

//! The window's place in the grid: 70 % of its cell, so it can move without covering a neighbour.
inline Rect
TileRect(const Config &c, int window, int count)
{
	int cols = 1;
	while (cols * cols < count) {
		cols++;
	}
	const int rows = (count + cols - 1) / cols;
	const int margin = 24;
	const int cw = (c.work.w - 2 * margin) / cols, ch = (c.work.h - 2 * margin) / rows;
	return {c.work.x + margin + (window % cols) * cw, c.work.y + margin + (window / cols) * ch, cw * 7 / 10,
	        ch * 7 / 10};
}

inline const std::vector<std::string> &
ScenarioNames()
{
	// "limit" and "close-first" are last: they change the most.
	static const std::vector<std::string> names = {"tile",   "move",  "resize", "overlap", "minimise",
	                                               "reopen", "empty", "flat",   "limit",   "close-first"};
	return names;
}

/*!
 * The steps of one scenario, or none for an unknown name. "hold" (not part of "all")
 * keeps the tiled windows open for somebody to look at.
 */
inline std::vector<Step>
BuildScenario(const std::string &name, const Config &c)
{
	const int n = name == "limit"
	                  ? kMaxObjects
	                  : (name == "tile" || name == "hold" ? c.windows : (c.windows < 2 ? 2 : c.windows));
	const Rect a = TileRect(c, 0, n), b = TileRect(c, n > 1 ? 1 : 0, n);
	std::vector<Step> steps;

	// A step expects every window woven unless told otherwise.
	auto step = [&](const char *what, std::vector<Op> ops) -> Step & {
		Step s;
		s.name = name + "/" + what;
		s.ops = std::move(ops);
		for (int i = 0; i < n; i++) {
			s.expect[i].allowed = Bit(State::Woven);
		}
		steps.push_back(std::move(s));
		return steps.back();
	};
	auto want = [](Step &s, int window, State st) { s.expect[window].allowed = Bit(st); };

	step("tiled", {{OpKind::Reset, n}});

	if (name == "tile") {
		// The first step is the scenario.
	} else if (name == "hold") {
		steps.back().hold_ms = c.watch_ms;
	} else if (name == "move") {
		Rect to = b;
		to.x += b.w / 4;
		to.y += b.h / 4;
		step("drag-2", {{OpKind::Slide, 1, to}}).expect[1].new_generation = true;
	} else if (name == "resize") {
		Rect to = a;
		to.w = a.w * 5 / 4;
		to.h = a.h * 5 / 4;
		step("grow-1", {{OpKind::Slide, 0, to}}).expect[0].new_generation = true;
		to.w = a.w * 3 / 4;
		to.h = a.h * 3 / 4;
		step("shrink-1", {{OpKind::Place, 0, to}}).expect[0].new_generation = true;
	} else if (name == "overlap") {
		Rect half = {a.x + a.w / 2, a.y + a.h / 10, a.w, a.h};
		step("2-half-over-1", {{OpKind::Raise, 1}, {OpKind::Slide, 1, half}}).expect[1].new_generation = true;
		Rect cover = {a.x - 16, a.y - 16, a.w + 32, a.h + 32};
		Step &s = step("2-covers-1", {{OpKind::Raise, 1}, {OpKind::Place, 1, cover}});
		want(s, 0, State::Hidden);
		s.expect[0].tolerated = c.strict_cover ? 0 : Bit(State::Woven);
		s.expect[1].new_generation = true;
		step("2-moves-away", {{OpKind::Place, 1, b}}).expect[1].new_generation = true;
	} else if (name == "minimise") {
		want(step("minimise-1", {{OpKind::Minimise, 0}}), 0, State::Hidden);
		step("restore-1", {{OpKind::Restore, 0}});
	} else if (name == "reopen") {
		want(step("os-window-2-closed", {{OpKind::CloseOs, 1}}), 1, State::Gone);
		step("object-2-destroyed", {{OpKind::DestroyObject, 1}, {OpKind::CheckDestroyed, 1}}).expect[1] = {};
		step("2-opened-again", {{OpKind::Open, 1, b}});
	} else if (name == "empty") {
		want(step("no-3d-area-in-2", {{OpKind::SetAreas, 1, {}, Areas::None}}), 1, State::Empty);
		step("3d-area-back-in-2", {{OpKind::SetAreas, 1, {}, Areas::Normal}});
	} else if (name == "flat") {
		step("strip-in-1", {{OpKind::SetAreas, 0, {}, Areas::FlatStrip}});
		step("all-of-1", {{OpKind::SetAreas, 0, {}, Areas::FlatAll}});
		step("screen-regions-in-2", {{OpKind::SetAreas, 0, {}, Areas::Normal}, {OpKind::ScreenFlatOn, 1}});
		step("cleared", {{OpKind::ScreenFlatOff, 1}});
	} else if (name == "limit") {
		Rect ninth = {c.work.x + c.work.w / 3, c.work.y + c.work.h / 3, c.work.w / 8,
		              c.work.h / 6}; // smaller than a tile: covers none
		want(step("ninth-window", {{OpKind::OpenOverLimit, kMaxObjects, ninth}}), kMaxObjects, State::NoObject);
		Step &s = step("room-after-a-close",
		               {{OpKind::CloseOs, 7}, {OpKind::DestroyObject, 7}, {OpKind::CreateObject, kMaxObjects}});
		s.expect[7] = {};
		want(s, kMaxObjects, State::Woven);
	} else if (name == "close-first") {
		// The session was created with window 1: the others must survive its end.
		step("1-closed", {{OpKind::CloseOs, 0}, {OpKind::DestroyObject, 0}}).expect[0] = {};
	} else {
		steps.clear();
	}
	return steps;
}


/*
 *
 * The director.
 *
 */

enum class Create
{
	Ok,
	Unsupported, //!< This runtime or service weaves one window per session.
	Limit,
	Error,
};

enum class Mode
{
	Undecided,
	Windows,  //!< One weave window per OS window.
	Fallback, //!< One implicit window: window 1. The others are flat.
};

//! What the director asks of the client. Called from Tick only.
class Host
{
public:
	virtual ~Host() = default;
	virtual bool
	OpenWindow(int window, Rect outer) = 0;
	virtual void
	CloseWindow(int window) = 0;
	virtual Create
	CreateObject(int window) = 0;
	virtual void
	DestroyObject(int window) = 0;
	//! A submit naming the weave window destroyed last reports XR_ERROR_HANDLE_INVALID.
	virtual bool
	DestroyedObjectIsRefused(int window) = 0;
	//! Fallback: xrWeaveBindWindowDXR.
	virtual bool
	BindImplicit(int window) = 0;
	virtual void
	Place(int window, Rect outer) = 0;
	virtual void
	Raise(int window) = 0;
	virtual void
	Minimise(int window) = 0;
	virtual void
	Restore(int window) = 0;
	virtual void
	SetAreas(int window, Areas areas) = 0;
	virtual bool
	SetScreenFlat(int window, bool on) = 0;
	//! The number of the step, for the lower patch.
	virtual void
	SetEpoch(int epoch) = 0;
};

class Director
{
public:
	Director(Host &host, const Config &config, std::function<void(const std::string &)> log)
	    : host_(host), cfg_(config), log_(std::move(log))
	{}

	bool
	AddScenario(const std::string &name)
	{
		std::vector<Step> s = BuildScenario(name, cfg_);
		if (s.empty()) {
			return false;
		}
		scenarios_.push_back(std::move(s));
		return true;
	}

	//! Run the script. Call once per frame, before the submits.
	void
	Tick(double now)
	{
		now_ = now;
		if (Done()) {
			return;
		}
		if (!in_step_) {
			BeginStep();
			return;
		}
		Animate();
		if (step_failed_) {
			EndStep();
			return;
		}
		bool all = true;
		double since = 0;
		for (int i = 0; i < kMaxWindows; i++) {
			const Win &w = win_[i];
			if (Want(i).allowed != 0) {
				all = all && w.ok_since >= 0;
				since = w.ok_since > since ? w.ok_since : since;
			}
		}
		const double hold = CurStep().hold_ms > 0 ? CurStep().hold_ms : cfg_.hold_ms;
		if (all && now - since >= hold && now >= slide_end_) {
			if (!verifying_) {
				verifying_ = true;
				verify_deadline_ = now + 2000;
				for (Win &w : win_) {
					w.pixels_seen = false;
				}
			}
			if (!AnyWantsPixels()) {
				EndStep();
				return;
			}
		}
		if (verifying_ && now > verify_deadline_) {
			Fail(-1, "a window's pixels could not be read back");
		} else if (now > deadline_ + hold) {
			for (int i = 0; i < kMaxWindows; i++) {
				if (Want(i).allowed != 0 && win_[i].ok_since < 0) {
					Fail(i, std::string("expected ") + MaskName(Want(i).allowed) + ", is " +
					            StateName(win_[i].state) + WhyNotOk(i));
				}
			}
			if (!step_failed_) {
				Fail(-1, "the windows never held still together");
			}
		}
		if (step_failed_) {
			EndStep();
		}
	}

	/*!
	 * One frame of one window. Every window that is open or has a weave window
	 * reports one per frame.
	 */
	void
	Submitted(int i, State state, bool shown_woven, uint64_t generation, double submit_ms, double now)
	{
		now_ = now;
		Win &w = win_[i];
		if (state != w.state || !w.reported) {
			Emit(Json("state")
			         .Int("window", i + 1)
			         .Str("from", w.reported ? StateName(w.state) : "")
			         .Str("to", StateName(state))
			         .Bool("shown_woven", shown_woven)
			         .Int("generation", (long long)generation)
			         .Num("submit_ms", submit_ms));
		} else if (generation != w.generation) {
			Emit(Json("generation")
			         .Int("window", i + 1)
			         .Int("from", (long long)w.generation)
			         .Int("to", (long long)generation));
		}
		const bool generation_moved =
		    w.reported && state == State::Woven && w.state == State::Woven && generation != w.generation;
		w.pixels_due = w.pixels_due || !w.reported || shown_woven != w.shown_woven;
		w.reported = true;
		w.state = state;
		w.shown_woven = shown_woven;
		w.generation = generation;
		w.frames++;
		w.step_frames++;
		w.counts[(int)state]++;
		if (state != State::NoObject && state != State::Skipped) {
			w.submits++;
			w.submit_sum += submit_ms;
			w.submit_max = submit_ms > w.submit_max ? submit_ms : w.submit_max;
			w.step_submit_max = submit_ms > w.step_submit_max ? submit_ms : w.step_submit_max;
		}
		if (shown_woven && w.first_woven_ms < 0) {
			w.first_woven_ms = now - w.created_at;
			Emit(Json("first_woven").Int("window", i + 1).Num("ms_since_create", w.first_woven_ms));
		}
		if (!in_step_) {
			return;
		}
		if (shown_woven && state != State::Woven) {
			Fail(i, std::string("a woven picture is shown while the state is ") + StateName(state));
		}
		if (state == State::Error) {
			Fail(i, "the submit failed");
		}

		const Expect e = Want(i);
		if (e.allowed == 0) {
			return;
		}
		w.refused_run = state == State::Refused ? w.refused_run + 1 : 0;
		if (w.refused_run > 0 && w.refused_run <= 3) {
			return; // "retry" is an answer a caller has to live with
		}
		const bool ok = ((e.allowed | e.tolerated) & Bit(state)) != 0 &&
		                (state != State::Woven || shown_woven) &&
		                (!e.new_generation || generation != w.step_generation);
		if (!ok) {
			w.ok_since = -1;
			verifying_ = false;
			if (w.bystander) {
				Fail(i, std::string("disturbed by a step that is not about it: ") + StateName(state) +
				            WhyNotOk(i));
			}
		} else if (w.ok_since < 0) {
			w.ok_since = now;
		}
		if (w.bystander && generation_moved) {
			Fail(i, "geometryGeneration changed for a window that did not move");
		}
	}

	//! Read the window's pixels back this frame? On its first frame, whenever it changes
	//! between woven and flat, and at the end of every step.
	bool
	WantsPixels(int i) const
	{
		const Win &w = win_[i];
		return in_step_ && cfg_.pixels && w.open && !w.minimised &&
		       (w.pixels_due || (verifying_ && NeedsPixels(i)));
	}

	void
	Pixels(int i, const PixelStats &p, bool shown_woven)
	{
		if (!in_step_ || !cfg_.pixels) {
			return;
		}
		Win &w = win_[i];
		const std::string why = CheckPixels(p, i, epoch_, shown_woven);
		Emit(Json("pixels")
		         .Int("window", i + 1)
		         .Bool("shown_woven", shown_woven)
		         .Num("white_pct", p.Pct(p.white))
		         .Num("black_pct", p.Pct(p.black))
		         .Num("own_patch_pct", p.Pct(p.id[i & 7]))
		         .Num("step_patch_pct", p.Pct(p.epoch[epoch_ & 7]))
		         .Str("problem", why));
		if (!why.empty()) {
			Fail(i, why);
		}
		w.pixels_seen = true;
		w.pixels_due = false;
	}

	//! Something outside the script ended the run (a lost session, the user).
	void
	Abort(const std::string &why)
	{
		if (!Done()) {
			step_failed_ = false; // of an earlier step
			Fail(-1, why);
			scenario_ = scenarios_.size();
			in_step_ = false;
		}
	}

	bool
	Done() const
	{
		return scenario_ >= scenarios_.size();
	}
	Mode
	GetMode() const
	{
		return mode_;
	}
	int
	Failures() const
	{
		return failures_;
	}
	int
	Epoch() const
	{
		return epoch_;
	}

	/*!
	 * The exit code: 0 = passed, 1 = an expectation failed, 3 = everything passed, but
	 * in the other mode than @p expect ("windows", "fallback" or "any") asked for.
	 */
	int
	Finish(const std::string &expect)
	{
		for (int i = 0; i < kMaxWindows; i++) {
			const Win &w = win_[i];
			if (w.frames == 0) {
				continue;
			}
			Json j("window");
			j.Int("window", i + 1).Int("frames", w.frames).Int("submits", w.submits);
			j.Num("submit_avg_ms", w.submits > 0 ? w.submit_sum / w.submits : 0)
			    .Num("submit_max_ms", w.submit_max);
			j.Num("first_woven_ms", w.first_woven_ms).Int("generation", (long long)w.generation);
			for (int s = 0; s < (int)State::Count; s++) {
				if (w.counts[s] > 0) {
					j.Int(StateName((State)s), w.counts[s]);
				}
			}
			Emit(j);
		}
		int code = 0;
		if (failures_ > 0) {
			code = 1;
		} else if (mode_ == Mode::Undecided || (expect != "any" && expect != ModeName())) {
			code = 3;
		}
		Emit(Json("result")
		         .Str("mode", ModeName())
		         .Str("expected_mode", expect)
		         .Int("steps", steps_run_)
		         .Int("failures", failures_)
		         .Int("notes", notes_)
		         .Int("exit_code", code));
		return code;
	}

	const char *
	ModeName() const
	{
		return mode_ == Mode::Windows ? "windows" : (mode_ == Mode::Fallback ? "fallback" : "undecided");
	}

private:
	struct Win
	{
		bool open = false;   //!< Has an OS window.
		bool object = false; //!< Has a weave window (or is the bound implicit one).
		bool minimised = false;
		bool screen_flat = false;
		Rect rect = {};
		// Script, this step.
		bool touched = false;
		bool bystander = false;
		uint32_t last_allowed = 0; //!< What the previous step ended on; 0 = it failed.
		uint64_t step_generation = 0;
		double ok_since = -1;
		bool pixels_seen = false;
		bool pixels_due = false;
		int refused_run = 0;
		long long step_frames = 0;
		double step_submit_max = 0;
		// Reports.
		bool reported = false;
		State state = State::NoObject;
		bool shown_woven = false;
		uint64_t generation = 0;
		double created_at = 0;
		double first_woven_ms = -1; //!< Of the newest weave window.
		long long frames = 0, submits = 0;
		double submit_sum = 0, submit_max = 0;
		long long counts[(int)State::Count] = {};
	};

	void
	Emit(Json j)
	{
		log_(j.Num("t_ms", now_).Line());
	}

	void
	Fail(int window, const std::string &why)
	{
		if (step_failed_) {
			return; // the first cause is the one worth reading
		}
		step_failed_ = true;
		failures_++;
		Emit(Json("fail").Str("step", Done() ? "" : CurStep().name).Int("window", window + 1).Str("why", why));
	}

	void
	Note(int window, const std::string &why)
	{
		notes_++;
		Emit(Json("note").Str("step", CurStep().name).Int("window", window + 1).Str("why", why));
	}

	const Step &
	CurStep() const
	{
		return scenarios_[scenario_][step_];
	}

	static std::string
	MaskName(uint32_t mask)
	{
		std::string s;
		for (int i = 0; i < (int)State::Count; i++) {
			if (mask & (1u << i)) {
				s += (s.empty() ? "" : " or ") + std::string(StateName((State)i));
			}
		}
		return s;
	}

	std::string
	WhyNotOk(int i) const
	{
		const Win &w = win_[i];
		if (w.state == State::Woven && !w.shown_woven) {
			return " but its output is missing or has another size";
		}
		if (Want(i).new_generation && w.generation == w.step_generation) {
			return " with an unchanged geometryGeneration";
		}
		return "";
	}

	//! The step's expectation, in the mode the runtime gave us.
	Expect
	Want(int i) const
	{
		Expect e = CurStep().expect[i];
		if (mode_ == Mode::Windows || e.allowed == 0) {
			return e;
		}
		// Fallback: window 1 is woven where the script leaves it alone, what it does
		// hidden is today's behaviour and not judged. The others are never submitted.
		e.new_generation = false;
		e.tolerated = 0;
		if (i > 0) {
			e.allowed = win_[i].open ? Bit(State::NoObject) : 0;
		} else if (e.allowed != Bit(State::Woven)) {
			e = {};
		}
		return e;
	}

	bool
	NeedsPixels(int i) const
	{
		return cfg_.pixels && Want(i).allowed != 0 && win_[i].open && !win_[i].minimised &&
		       !win_[i].pixels_seen;
	}
	bool
	AnyWantsPixels() const
	{
		for (int i = 0; i < kMaxWindows; i++) {
			if (NeedsPixels(i)) {
				return true;
			}
		}
		return false;
	}

	void
	SetMode(Mode m, const char *why)
	{
		mode_ = m;
		Emit(Json("mode").Str("mode", ModeName()).Str("why", why));
	}

	void
	CreateObject(int i, bool over_limit)
	{
		Win &w = win_[i];
		w.reported = false;
		w.created_at = now_;
		w.first_woven_ms = -1;
		if (mode_ == Mode::Fallback) {
			if (i == 0) {
				w.object = host_.BindImplicit(0);
				if (!w.object) {
					Fail(0, "xrWeaveBindWindowDXR failed: nothing can be woven here");
				}
			}
			return;
		}
		const Create r = host_.CreateObject(i);
		static const char *const names[] = {"ok", "unsupported", "limit", "error"};
		Emit(Json("create").Int("window", i + 1).Str("result", names[(int)r]));
		w.object = r == Create::Ok;
		if (r == Create::Ok && mode_ == Mode::Undecided) {
			SetMode(Mode::Windows, "xrCreateWeaveWindowDXR succeeded");
		}
		if (r == Create::Unsupported && mode_ == Mode::Undecided) {
			SetMode(Mode::Fallback,
			        "this runtime weaves one window per session: window 1 is woven, the others are flat");
			CreateObject(i, over_limit);
			return;
		}
		if (over_limit ? r != Create::Limit : r != Create::Ok) {
			Fail(i, std::string("xrCreateWeaveWindowDXR: expected ") + (over_limit ? "limit" : "ok") +
			            ", got " + names[(int)r]);
			if (w.object && over_limit) {
				host_.DestroyObject(i);
				w.object = false;
			}
		}
	}

	void
	DestroyObject(int i)
	{
		Win &w = win_[i];
		if (w.object && mode_ == Mode::Windows) {
			host_.DestroyObject(i);
			Emit(Json("destroy").Int("window", i + 1));
		}
		w.object = false;
		w.reported = false;
	}

	void
	Open(int i, Rect r, bool over_limit)
	{
		Win &w = win_[i];
		w.minimised = false;
		w.screen_flat = false;
		w.rect = r;
		w.open = host_.OpenWindow(i, r);
		if (!w.open) {
			Fail(i, "the OS window could not be opened");
			return;
		}
		CreateObject(i, over_limit);
	}

	void
	Close(int i)
	{
		if (win_[i].open) {
			host_.CloseWindow(i);
			win_[i].open = false;
		}
	}

	void
	Reset(int count)
	{
		for (int i = 0; i < kMaxWindows; i++) {
			win_[i].touched = true;
			// A window left without its weave window (or the reverse) starts again.
			if (i >= count || !win_[i].open || (!win_[i].object && (mode_ != Mode::Fallback || i == 0))) {
				Close(i);
				DestroyObject(i);
			}
		}
		for (int i = 0; i < count; i++) {
			Win &w = win_[i];
			const Rect r = TileRect(cfg_, i, count);
			if (!w.open) {
				Open(i, r, false);
			} else {
				if (w.minimised) {
					host_.Restore(i);
					w.minimised = false;
				}
				host_.Place(i, r);
				w.rect = r;
				if (w.screen_flat) {
					host_.SetScreenFlat(i, false);
					w.screen_flat = false;
				}
			}
			host_.SetAreas(i, Areas::Normal);
		}
	}

	void
	Run(const Op &op)
	{
		const int i = op.window;
		if (op.kind == OpKind::Reset) {
			Reset(op.window);
			return;
		}
		Win &w = win_[i];
		w.touched = true;
		switch (op.kind) {
		case OpKind::Open: Open(i, op.rect, false); break;
		case OpKind::OpenOverLimit: Open(i, op.rect, true); break;
		case OpKind::CreateObject: CreateObject(i, false); break;
		case OpKind::CloseOs: Close(i); break;
		case OpKind::DestroyObject: DestroyObject(i); break;
		case OpKind::CheckDestroyed:
			if (mode_ == Mode::Windows && !host_.DestroyedObjectIsRefused(i)) {
				Fail(i,
				     "a submit for the destroyed weave window was not refused with "
				     "XR_ERROR_HANDLE_INVALID");
			}
			break;
		case OpKind::Slide:
			slide_window_ = i;
			slide_from_ = w.rect;
			slide_to_ = op.rect;
			slide_end_ = now_ + kSlideMs;
			w.rect = op.rect;
			break;
		case OpKind::Place:
			host_.Place(i, op.rect);
			w.rect = op.rect;
			break;
		case OpKind::Raise: host_.Raise(i); break;
		case OpKind::Minimise:
			host_.Minimise(i);
			w.minimised = true;
			break;
		case OpKind::Restore:
			host_.Restore(i);
			w.minimised = false;
			break;
		case OpKind::SetAreas: host_.SetAreas(i, op.areas); break;
		case OpKind::ScreenFlatOn:
		case OpKind::ScreenFlatOff:
			w.screen_flat = op.kind == OpKind::ScreenFlatOn;
			// Fallback: only the bound window has regions to set.
			if (w.object && !host_.SetScreenFlat(i, w.screen_flat)) {
				Fail(i, "the screen flat regions were refused");
			}
			break;
		case OpKind::Reset: break;
		}
	}

	void
	Animate()
	{
		if (slide_window_ < 0) {
			return;
		}
		double t = 1.0 - (slide_end_ - now_) / kSlideMs;
		t = t < 0 ? 0 : (t > 1 ? 1 : t);
		auto mix = [t](int a, int b) { return a + (int)((b - a) * t); };
		host_.Place(slide_window_, {mix(slide_from_.x, slide_to_.x), mix(slide_from_.y, slide_to_.y),
		                            mix(slide_from_.w, slide_to_.w), mix(slide_from_.h, slide_to_.h)});
		if (t >= 1) {
			slide_window_ = -1;
		}
	}

	void
	BeginStep()
	{
		in_step_ = true;
		step_failed_ = false;
		verifying_ = false;
		slide_window_ = -1;
		slide_end_ = now_;
		epoch_++;
		host_.SetEpoch(epoch_);
		Emit(Json("step").Str("step", CurStep().name).Int("epoch", epoch_ & 7));
		for (Win &w : win_) {
			w.touched = false;
			w.ok_since = -1;
			w.pixels_seen = false;
			w.refused_run = 0;
			w.step_frames = 0;
			w.step_submit_max = 0;
			w.step_generation = w.generation;
		}
		for (const Op &op : CurStep().ops) {
			if (!step_failed_) {
				Run(op);
			}
		}
		deadline_ = (slide_end_ > now_ ? slide_end_ : now_) + cfg_.settle_ms;
		for (int i = 0; i < kMaxWindows; i++) {
			Win &w = win_[i];
			w.bystander = !w.touched && Want(i).allowed != 0 && Want(i).allowed == w.last_allowed;
		}
	}

	void
	EndStep()
	{
		for (int i = 0; i < kMaxWindows; i++) {
			Win &w = win_[i];
			const Expect e = Want(i);
			if (!step_failed_ && (e.tolerated & Bit(w.state)) != 0) {
				Note(i, std::string(StateName(w.state)) + " instead of " + MaskName(e.allowed) +
				            ": accepted until the service tells siblings that cover each other apart");
			}
			w.last_allowed = step_failed_ ? 0 : e.allowed;
			if (w.step_frames > 0) {
				Emit(Json("step_window")
				         .Int("window", i + 1)
				         .Str("state", StateName(w.state))
				         .Bool("shown_woven", w.shown_woven)
				         .Int("generation", (long long)w.generation)
				         .Int("frames", w.step_frames)
				         .Num("submit_max_ms", w.step_submit_max));
			}
		}
		Emit(Json("step_end").Str("step", CurStep().name).Bool("ok", !step_failed_));
		steps_run_++;
		in_step_ = false;
		step_++;
		// The steps of a scenario build on each other; the next scenario starts clean.
		if (step_failed_ || step_ >= scenarios_[scenario_].size()) {
			step_ = 0;
			scenario_++;
		}
	}

	Host &host_;
	Config cfg_;
	std::function<void(const std::string &)> log_;
	std::vector<std::vector<Step>> scenarios_;
	size_t scenario_ = 0, step_ = 0;
	bool in_step_ = false, step_failed_ = false, verifying_ = false;
	double now_ = 0, deadline_ = 0, verify_deadline_ = 0;
	int slide_window_ = -1;
	double slide_end_ = 0;
	Rect slide_from_ = {}, slide_to_ = {};
	Mode mode_ = Mode::Undecided;
	Win win_[kMaxWindows];
	int epoch_ = 0;
	int steps_run_ = 0, failures_ = 0, notes_ = 0;
};


/*
 *
 * Command line.
 *
 */

struct Options
{
	Config config;
	std::vector<std::string> scenarios; //!< Never empty after a successful parse.
	std::string expect = "windows";
	std::string log_path;
	int monitor = 0; //!< 0 = the primary one, else 1.. in the order Windows lists them.
	bool help = false;
};

//! Empty = parsed; otherwise what is wrong.
inline std::string
ParseOptions(const std::vector<std::string> &args, Options &o)
{
	for (const std::string &a : args) {
		const size_t eq = a.find('=');
		const std::string key = a.substr(0, eq), val = eq == std::string::npos ? "" : a.substr(eq + 1);
		char *end = nullptr;
		const double num = strtod(val.c_str(), &end);
		const bool is_num = !val.empty() && *end == '\0' && num >= 0;
		if (key == "--help") {
			o.help = true;
		} else if (key == "--windows" && is_num && num >= 1 && num <= kMaxObjects) {
			o.config.windows = (int)num;
		} else if (key == "--monitor" && is_num) {
			o.monitor = (int)num;
		} else if (key == "--settle-ms" && is_num) {
			o.config.settle_ms = num;
		} else if (key == "--hold-ms" && is_num) {
			o.config.hold_ms = num;
		} else if (key == "--seconds" && is_num) {
			o.config.watch_ms = num * 1000.0;
		} else if (key == "--strict-cover") {
			o.config.strict_cover = true;
		} else if (key == "--pixels" && (val == "on" || val == "off")) {
			o.config.pixels = val == "on";
		} else if (key == "--expect" && (val == "windows" || val == "fallback" || val == "any")) {
			o.expect = val;
		} else if (key == "--log" && !val.empty()) {
			o.log_path = val;
		} else if (key == "--scenario") {
			size_t at = 0;
			while (at <= val.size()) {
				size_t comma = val.find(',', at);
				comma = comma == std::string::npos ? val.size() : comma;
				const std::string name = val.substr(at, comma - at);
				if (name == "all") {
					o.scenarios.insert(o.scenarios.end(), ScenarioNames().begin(),
					                   ScenarioNames().end());
				} else if (!BuildScenario(name, o.config).empty()) {
					o.scenarios.push_back(name);
				} else {
					return "unknown scenario '" + name + "'";
				}
				at = comma + 1;
			}
		} else {
			return "bad argument '" + a + "'";
		}
	}
	if (o.scenarios.empty()) {
		o.scenarios = ScenarioNames();
	}
	return "";
}

} // namespace ww
