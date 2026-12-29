// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The scenario engine of test_apps/probes/weave_windows_d3d11_win against a
 *         model of the service (ADR-067): a correct one passes every scenario, and
 *         each way of breaking it makes a named scenario fail.
 */

#include "catch_amalgamated.hpp"

#include "../test_apps/probes/weave_windows_d3d11_win/weave_windows_scenario.h"

#include <algorithm>

using namespace ww;

namespace {

enum class Fault
{
	None,
	FeatureOff,         //!< Today's service: create says unsupported.
	NothingWorks,       //!< And the implicit bind fails too.
	OtherWindowsOutput, //!< Window 2 gets window 1's output.
	StaleOutput,        //!< The output is never woven again after the first time.
	ShowsInput,         //!< A flat window shows the side-by-side input.
	SharedGeneration,   //!< A move of one window bumps every window's generation.
	FrozenGeneration,   //!< A move bumps nothing.
	MinimisedWoven,     //!< A minimised window is still "woven".
	GoneIgnored,        //!< A closed OS window is still "woven".
	NinthAccepted,
	LimitTooEarly,
	OpenStallsOthers, //!< While one window comes up, the others are not ready either.
	CoverHidesAll,
	EmptyWoven,
	HandleReused,     //!< The destroyed weave window is still accepted.
	FirstOwnsSession, //!< Closing the first window takes the others down.
	NeverReady,
	FlatRegionsRefused,
	OldSizeOutput, //!< The output keeps its first size.
	Retries,       //!< Now and then "retry": legal, must pass.
};

class Model : public Host
{
public:
	struct W
	{
		bool open = false, object = false, minimised = false;
		Rect rect = {};
		int z = 0;
		Areas areas = Areas::Normal;
		double ready_at = 0;
		uint64_t gen = 0;
		int woven_epoch = -1;
		int first_w = 0, first_h = 0;
	};

	Fault fault;
	bool sees_siblings = true; //!< Same-process windows count as occluders.
	double now = 0;
	W w[kMaxWindows];
	int epoch = 0, z = 0, frame = 0;
	bool first_closed = false;
	bool implicit = false;

	explicit Model(Fault f) : fault(f) {}

	bool
	OpenWindow(int i, Rect r) override
	{
		REQUIRE_FALSE(w[i].open);
		w[i] = W{};
		w[i].open = true;
		w[i].rect = r;
		w[i].z = ++z;
		return true;
	}
	void
	CloseWindow(int i) override
	{
		REQUIRE(w[i].open);
		w[i].open = false;
		first_closed = first_closed || i == 0;
	}
	Create
	CreateObject(int i) override
	{
		REQUIRE(w[i].open);
		REQUIRE_FALSE(w[i].object);
		if (fault == Fault::FeatureOff || fault == Fault::NothingWorks) {
			return Create::Unsupported;
		}
		const int live = (int)std::count_if(w, w + kMaxWindows, [](const W &x) { return x.object; });
		if (live >= (fault == Fault::NinthAccepted ? 9 : (fault == Fault::LimitTooEarly ? 6 : 8))) {
			return Create::Limit;
		}
		w[i].object = true;
		w[i].ready_at = now + (fault == Fault::NeverReady ? 1e12 : 200);
		w[i].gen++;
		return Create::Ok;
	}
	void
	DestroyObject(int i) override
	{
		REQUIRE(w[i].object);
		w[i].object = false;
	}
	bool
	DestroyedObjectIsRefused(int i) override
	{
		REQUIRE_FALSE(w[i].object);
		return fault != Fault::HandleReused;
	}
	bool
	BindImplicit(int i) override
	{
		REQUIRE(i == 0);
		implicit = fault != Fault::NothingWorks;
		return implicit;
	}
	void
	Place(int i, Rect r) override
	{
		const bool moved = r.x != w[i].rect.x || r.y != w[i].rect.y || r.w != w[i].rect.w || r.h != w[i].rect.h;
		w[i].rect = r;
		if (moved && fault != Fault::FrozenGeneration) {
			for (int k = 0; k < kMaxWindows; k++) {
				w[k].gen += k == i || fault == Fault::SharedGeneration ? 1 : 0;
			}
		}
	}
	void
	Raise(int i) override
	{
		w[i].z = ++z;
	}
	void
	Minimise(int i) override
	{
		w[i].minimised = true;
	}
	void
	Restore(int i) override
	{
		w[i].minimised = false;
	}
	void
	SetAreas(int i, Areas a) override
	{
		w[i].areas = a;
	}
	bool
	SetScreenFlat(int, bool) override
	{
		return fault != Fault::FlatRegionsRefused;
	}
	void
	SetEpoch(int e) override
	{
		epoch = e;
	}

	bool
	Covered(int i) const
	{
		const Rect &a = w[i].rect;
		for (int k = 0; k < kMaxWindows; k++) {
			const Rect &b = w[k].rect;
			if (k != i && w[k].open && !w[k].minimised && w[k].z > w[i].z && b.x <= a.x && b.y <= a.y &&
			    b.x + b.w >= a.x + a.w && b.y + b.h >= a.y + a.h) {
				return sees_siblings || fault == Fault::CoverHidesAll;
			}
		}
		return false;
	}

	State
	Submit(int i)
	{
		const W &x = w[i];
		if (!x.object) {
			return i == 0 && implicit && x.open ? State::Woven : State::NoObject;
		}
		if (fault == Fault::Retries && (frame + i) % 40 < 2) {
			return State::Refused;
		}
		if (!x.open && fault != Fault::GoneIgnored) {
			return State::Gone;
		}
		if (first_closed && fault == Fault::FirstOwnsSession) {
			return State::Error;
		}
		if (x.areas == Areas::None && fault != Fault::EmptyWoven) {
			return State::Empty;
		}
		if (x.minimised && fault != Fault::MinimisedWoven) {
			return State::Hidden;
		}
		for (int k = 0; k < kMaxWindows; k++) {
			if (w[k].object && (k == i || fault == Fault::OpenStallsOthers) && now < w[k].ready_at) {
				return State::NotReady;
			}
			if (fault == Fault::CoverHidesAll && w[k].open && Covered(k)) {
				return State::Hidden;
			}
		}
		return Covered(i) ? State::Hidden : State::Woven;
	}

	//! What the window's pixels are, painted by the same rules as main.cpp.
	PixelStats
	Picture(int i, bool woven)
	{
		int id = i, ep = epoch;
		if (woven && fault == Fault::OtherWindowsOutput && i == 1) {
			id = 0;
		}
		if (woven && fault == Fault::StaleOutput) {
			ep = w[i].woven_epoch;
		}
		const bool two_views = woven || fault == Fault::ShowsInput;
		PixelStats p;
		for (int y = 0; y < 40; y++) {
			for (int x = 0; x < 40; x++) {
				const bool patch = x >= 15 && x < 25;
				Color c = two_views && x % 2 ? Color{0, 0, 0} : Color{255, 255, 255};
				if (patch && y >= 10 && y < 20) {
					c = IdColor(id);
				} else if (patch && y >= 20 && y < 30) {
					c = EpochColor(ep);
				}
				p.Add(c.r, c.g, c.b);
			}
		}
		return p;
	}
};

struct Result
{
	int code = -1;
	int failures = 0;
	Mode mode = Mode::Undecided;
	std::string failed_step; //!< Of the first failure.
	std::string log;
	int notes = 0;
};

Result
RunScenarios(const std::vector<std::string> &names, Model &m, Config cfg = {}, const char *expect = "windows")
{
	Result r;
	Director d(m, cfg, [&](const std::string &line) {
		r.log += line + "\n";
		if (line.find("\"event\":\"fail\"") != std::string::npos && r.failed_step.empty()) {
			const size_t at = line.find("\"step\":\"") + 8;
			r.failed_step = line.substr(at, line.find('"', at) - at);
		}
		r.notes += line.find("\"event\":\"note\"") != std::string::npos ? 1 : 0;
	});
	for (const std::string &n : names) {
		REQUIRE(d.AddScenario(n));
	}
	for (int f = 0; f < 200000 && !d.Done(); f++) {
		m.now += 16;
		m.frame = f;
		d.Tick(m.now);
		if (d.Done()) {
			break;
		}
		for (int i = 0; i < kMaxWindows; i++) {
			Model::W &w = m.w[i];
			if (!w.open && !w.object) {
				continue;
			}
			const State s = m.Submit(i);
			if (s == State::Woven && w.first_w == 0) {
				w.first_w = w.rect.w;
				w.first_h = w.rect.h;
				w.woven_epoch = m.epoch;
			}
			const bool old = m.fault == Fault::OldSizeOutput;
			const bool shown = ShowWoven(s, true, old ? w.first_w : w.rect.w, old ? w.first_h : w.rect.h,
			                             w.rect.w, w.rect.h);
			d.Submitted(i, s, shown, w.gen, 1.0, m.now);
			if (d.WantsPixels(i)) {
				d.Pixels(i, m.Picture(i, shown), shown);
			}
		}
	}
	REQUIRE(d.Done());
	r.code = d.Finish(expect);
	r.failures = d.Failures();
	r.mode = d.GetMode();
	return r;
}

} // namespace

TEST_CASE("weave_windows: a correct service passes every scenario")
{
	for (int n = 1; n <= kMaxObjects; n++) {
		Config cfg;
		cfg.windows = n;
		cfg.strict_cover = true;
		Model m(Fault::None);
		Result r = RunScenarios(ScenarioNames(), m, cfg);
		INFO("windows " << n << "\n" << r.log);
		CHECK(r.failures == 0);
		CHECK(r.notes == 0);
		CHECK(r.code == 0);
		CHECK(r.mode == Mode::Windows);
	}
}

TEST_CASE("weave_windows: a service that does not see siblings passes with a note, or fails when strict")
{
	Model m(Fault::None);
	m.sees_siblings = false;
	Result r = RunScenarios({"overlap"}, m);
	INFO(r.log);
	CHECK(r.code == 0);
	CHECK(r.notes == 1);

	Config strict;
	strict.strict_cover = true;
	Model m2(Fault::None);
	m2.sees_siblings = false;
	Result r2 = RunScenarios({"overlap"}, m2, strict);
	CHECK(r2.code == 1);
	CHECK(r2.failed_step == "overlap/2-covers-1");
}

TEST_CASE("weave_windows: today's service gives the fallback, says so, and is not a pass")
{
	Model m(Fault::FeatureOff);
	Result r = RunScenarios(ScenarioNames(), m);
	INFO(r.log);
	CHECK(r.failures == 0);
	CHECK(r.mode == Mode::Fallback);
	CHECK(r.code == 3);
	CHECK(r.log.find("\"mode\":\"fallback\"") != std::string::npos);

	Model m2(Fault::FeatureOff);
	CHECK(RunScenarios(ScenarioNames(), m2, {}, "fallback").code == 0);
	Model m3(Fault::FeatureOff);
	CHECK(RunScenarios(ScenarioNames(), m3, {}, "any").code == 0);
	Model m4(Fault::None);
	CHECK(RunScenarios({"tile"}, m4, {}, "fallback").code == 3);
	Model m5(Fault::NothingWorks);
	CHECK(RunScenarios({"tile"}, m5, {}, "any").code == 1);
}

TEST_CASE("weave_windows: each fault fails in the step that is about it")
{
	struct
	{
		Fault fault;
		const char *step;
	} const rows[] = {
	    {Fault::OtherWindowsOutput, "tile/tiled"},
	    {Fault::StaleOutput, "move/tiled"},
	    {Fault::ShowsInput, "tile/tiled"},
	    {Fault::SharedGeneration, "move/drag-2"},
	    {Fault::FrozenGeneration, "move/drag-2"},
	    {Fault::MinimisedWoven, "minimise/minimise-1"},
	    {Fault::GoneIgnored, "reopen/os-window-2-closed"},
	    {Fault::NinthAccepted, "limit/ninth-window"},
	    {Fault::LimitTooEarly, "limit/tiled"},
	    {Fault::OpenStallsOthers, "reopen/2-opened-again"},
	    {Fault::CoverHidesAll, "overlap/2-covers-1"},
	    {Fault::EmptyWoven, "empty/no-3d-area-in-2"},
	    {Fault::HandleReused, "reopen/object-2-destroyed"},
	    {Fault::FirstOwnsSession, "close-first/1-closed"},
	    {Fault::NeverReady, "tile/tiled"},
	    {Fault::FlatRegionsRefused, "flat/screen-regions-in-2"},
	    {Fault::OldSizeOutput, "resize/grow-1"},
	};
	for (const auto &row : rows) {
		Model m(row.fault);
		Result r = RunScenarios(ScenarioNames(), m);
		INFO("expected to fail in " << row.step << "\n" << r.log);
		CHECK(r.code == 1);
		CHECK(r.failed_step == row.step);
	}

	Model m(Fault::Retries);
	Result r = RunScenarios(ScenarioNames(), m);
	INFO(r.log);
	CHECK(r.code == 0);
}

TEST_CASE("weave_windows: only a current woven output is shown")
{
	CHECK(ShowWoven(State::Woven, true, 640, 360, 640, 360));
	CHECK_FALSE(ShowWoven(State::Woven, false, 640, 360, 640, 360));
	CHECK_FALSE(ShowWoven(State::Woven, true, 640, 360, 641, 360));
	for (int s = 0; s < (int)State::Count; s++) {
		if ((State)s != State::Woven) {
			CHECK_FALSE(ShowWoven((State)s, true, 640, 360, 640, 360));
		}
	}
	CHECK(StateFromXr(1) == State::Woven);
	CHECK(StateFromXr(7) == State::Empty);
	CHECK(StateFromXr(8) == State::Unknown);
	CHECK(StateFromXr(0) == State::Unknown);
}

TEST_CASE("weave_windows: the tiles of every count are on the screen and apart")
{
	Config c;
	c.work = {-1920, 40, 1920, 1000};
	for (int n = 1; n <= kMaxWindows; n++) {
		for (int i = 0; i < n; i++) {
			const Rect a = TileRect(c, i, n);
			CHECK(a.x >= c.work.x);
			CHECK(a.y >= c.work.y);
			CHECK(a.x + a.w * 5 / 4 <= c.work.x + c.work.w);
			CHECK(a.y + a.h * 5 / 4 <= c.work.y + c.work.h);
			for (int k = 0; k < i; k++) {
				const Rect b = TileRect(c, k, n);
				// Apart even when one of them moves or grows by a quarter.
				CHECK((b.x + b.w * 5 / 4 <= a.x || a.x + a.w * 5 / 4 <= b.x ||
				       b.y + b.h * 5 / 4 <= a.y || a.y + a.h * 5 / 4 <= b.y));
			}
		}
	}
}

TEST_CASE("weave_windows: command line")
{
	Options o;
	CHECK(ParseOptions({}, o).empty());
	CHECK(o.scenarios == ScenarioNames());

	o = {};
	CHECK(ParseOptions({"--windows=6", "--scenario=move,hold", "--expect=any", "--log=C:\\a b\\x.jsonl",
	                    "--pixels=off", "--seconds=5"},
	                   o)
	          .empty());
	CHECK(o.config.windows == 6);
	CHECK(o.scenarios == std::vector<std::string>{"move", "hold"});
	CHECK(o.expect == "any");
	CHECK(o.log_path == "C:\\a b\\x.jsonl");
	CHECK_FALSE(o.config.pixels);
	CHECK(o.config.watch_ms == 5000);

	for (const char *bad :
	     {"--windows=0", "--windows=9", "--windows=x", "--scenario=nope", "--expect=maybe", "move", "--log="}) {
		Options b;
		INFO(bad);
		CHECK_FALSE(ParseOptions({bad}, b).empty());
	}
	CHECK(Json("a").Str("p", "C:\\x\"y\n").Line() == "{\"event\":\"a\",\"p\":\"C:\\\\x\\\"y \"}");
}
