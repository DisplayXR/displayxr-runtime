// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get `install <id> --update-prerequisites`: which of two builds is
 *         newer, and that an update is only called done when it is
 *         (get_update.h). The machine is faked; on Windows the held-file check
 *         also runs against a real loaded library.
 */

#include "catch_amalgamated.hpp"

#include "get_update.h"

#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

static std::string g_log;

extern "C" void
dxr_log(const char *fmt, ...)
{
	char b[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	g_log += b;
}

namespace {

const char *RC4_51 = "0.5.1-v0.5.1-rc4-QA+218.1219b29";
const char *RC6 = "0.5.2-v0.5.2-rc6-QA+228.afbeab2";
const char *RC8 = "0.5.2-v0.5.2-rc8-QA+231.d5393ea";
const char *RC10 = "0.5.2-v0.5.2-rc10-QA+9.abcdef0"; // a lower counter: never looked at
const char *FINAL = "0.5.2-v0.5.2+240.0123abc";
const char *FINAL_QA = "0.5.2-v0.5.2-QA+240.0123abc";
const char *LEIA1 = "0.5.1-v0.5.1-leia1-DEV+214.4278742";
const char *LEIA2 = "0.5.1-v0.5.1-leia2-DEV+216.4278742";
const char *NEXT_RC1 = "0.10.0-v0.10.0-rc1-QA+1.abcdef0";

bool
newer(const char *a, const char *b)
{
	dxr_build x, y;
	REQUIRE(dxr_build_parse(a, &x));
	REQUIRE(dxr_build_parse(b, &y));
	const bool r = dxr_build_newer(&x, &y);
	if (r) {
		CHECK_FALSE(dxr_build_newer(&y, &x));
		CHECK_FALSE(dxr_build_same(&x, &y));
	}
	return r;
}

std::string
label(const char *s)
{
	dxr_build b;
	REQUIRE(dxr_build_parse(s, &b));
	char out[48];
	dxr_build_label(&b, out, sizeof(out));
	return out;
}

} // namespace

TEST_CASE("builds: release candidates by number, then the release, then the next version", "[get][update]")
{
	const std::vector<const char *> order = {RC4_51, RC6, RC8, RC10, FINAL, NEXT_RC1};
	for (size_t i = 0; i < order.size(); i++) {
		for (size_t k = 0; k < order.size(); k++) {
			INFO(order[i] << " newer than " << order[k]);
			CHECK(newer(order[i], order[k]) == (i > k));
		}
	}
	CHECK(newer(FINAL_QA, RC10));
	CHECK(newer(LEIA2, LEIA1));
	CHECK(newer(RC6, LEIA2)); // a later version
	CHECK(label(RC6) == "0.5.2-rc6");
	CHECK(label(FINAL) == "0.5.2");
	CHECK(label(LEIA2) == "0.5.1-leia2");
}

TEST_CASE("builds: equal, or with no defined order, is newer in neither direction", "[get][update]")
{
	const struct
	{
		const char *a, *b;
	} pairs[] = {
	    {RC6, RC6},
	    {RC6, "0.5.2-v0.5.2-rc6-QA+300.0000000"}, // another build of rc6: the counter orders nothing
	    {FINAL, FINAL_QA},
	    {LEIA2, RC4_51}, // two naming schemes of one version
	    {LEIA2, "0.5.1-v0.5.1+220.0123abc"},
	};
	for (const auto &p : pairs) {
		INFO(p.a << " / " << p.b);
		CHECK_FALSE(newer(p.a, p.b));
		CHECK_FALSE(newer(p.b, p.a));
	}
}

TEST_CASE("builds: anything else does not parse", "[get][update]")
{
	dxr_build b;
	for (const char *s : {
	         "",
	         "0.5.2",
	         "v0.5.2-rc6",
	         "garbage",
	         "0.5.2-fix/gl-offaxis-blur-double+230.d5393ea", // a branch build
	         "0.5.0+207.36565b7",                            // no release tag
	         "0.5.2-v0.5.1-rc6-QA+228.afbeab2",              // a tag of another version
	         "0.5.2-v0.5.2-rc-QA+228.afbeab2",
	         "0.5.2-v0.5.2-rc6x-QA+228.afbeab2",
	         "0.5.2-v0.5.2-rc06-QA+228.afbeab2",
	         "0.5.2-v0.5.2-rc6-fix/x+228.afbeab2",
	         "0.5.2-v0.5.2-rc6-+228.afbeab2",
	         "0.5.2-v0.5.2-rc6-QA",
	         "0.5.2-v0.5.2-rc6-QA+228",
	         "0.5.2-v0.5.2-rc6-QA+228.",
	         "0.5.2-v0.5.2-rc6-QA+228.xyz1234",
	         "0.5.2-v0.5.2-rc6-QA+228.afbeab2-dirty",
	         "0.5.2-v0.5.2-rc6-QA+228.afbeab2 ",
	         " 0.5.2-v0.5.2-rc6-QA+228.afbeab2",
	         "0.5.2-v0.5.2-rc99999999999999999999-QA+228.afbeab2",
	         "0.5.2-v0.5.2-beta1-QA+228.afbeab2",
	         "0.5-v0.5-rc6-QA+228.afbeab2",
	         "0.5.2.1-v0.5.2.1-rc6-QA+228.afbeab2",
	     }) {
		INFO(s);
		CHECK_FALSE(dxr_build_parse(s, &b));
	}
	CHECK_FALSE(dxr_build_parse(nullptr, &b));
}

namespace {

struct Fake
{
	std::string version = RC6; //!< what the machine records
	std::string after = RC8;   //!< what the installer leaves there
	int exit = DXR_GET_OK;
	int held = 0; //!< how many looks find a held file (-1: every one)
	bool can_mark = true, can_unmark = true;
	std::string mark;
	std::string order;

	dxr_update_ops
	ops()
	{
		dxr_update_ops o = {};
		o.ud = this;
		o.in_use = [](void *u, const char *dir, char *which, size_t cap) {
			Fake *f = (Fake *)u;
			CHECK(std::string(dir) == "C:\\P\\N");
			f->order += "look ";
			if (f->held == 0) {
				return false;
			}
			f->held -= f->held > 0 ? 1 : 0;
			(void)snprintf(which, cap, "a.dll");
			return true;
		};
		o.quiesce = [](void *u) { ((Fake *)u)->order += "stop "; };
		o.mark = [](void *u, const char *name, const char *build) {
			Fake *f = (Fake *)u;
			CHECK(std::string(name) == "Runtime");
			f->order += build != nullptr ? "mark " : "unmark ";
			if (build != nullptr ? !f->can_mark : !f->can_unmark) {
				return false;
			}
			f->mark = build != nullptr ? build : "";
			return true;
		};
		o.run = [](void *u) {
			Fake *f = (Fake *)u;
			f->order += "run ";
			f->version = f->after;
			return f->exit;
		};
		o.installed = [](void *u, char *out, size_t cap) {
			Fake *f = (Fake *)u;
			(void)snprintf(out, cap, "%s", f->version.c_str());
			return !f->version.empty();
		};
		o.sleep_ms = [](void *, unsigned) {};
		return o;
	}

	int
	go()
	{
		g_log.clear();
		const dxr_update_ops o = ops();
		return dxr_update_run(&o, "Runtime", "C:\\P\\N", RC8);
	}
};

} // namespace

TEST_CASE("update: marked before the installer runs, unmarked only when the new build is recorded", "[get][update]")
{
	Fake f;
	CHECK(f.go() == DXR_GET_OK);
	CHECK(f.order == "look mark run stop unmark ");
	CHECK(f.mark.empty());
	CHECK(g_log.find("updated to " + std::string(RC8)) != std::string::npos);
}

TEST_CASE("update: a held file stops it before anything changes", "[get][update]")
{
	Fake f;
	f.held = -1;
	CHECK(f.go() == DXR_GET_IN_USE);
	CHECK(f.order.find("mark") == std::string::npos);
	CHECK(f.order.find("run") == std::string::npos);
	CHECK(f.version == RC6);
	CHECK(g_log.find("a.dll is in use") != std::string::npos);

	// A host that came back is stopped again, and the update goes on.
	Fake g;
	g.held = 2;
	CHECK(g.go() == DXR_GET_OK);
	CHECK(g.order == "look stop look stop look mark run stop unmark ");
}

TEST_CASE("update: one that did not finish is never called done, and stays marked", "[get][update]")
{
	SECTION("the installer failed, before or after it wrote the new version")
	{
		for (const char *after : {RC6, RC8, ""}) {
			Fake f;
			f.exit = DXR_GET_CHILD;
			f.after = after;
			CHECK(f.go() == DXR_GET_CHILD);
			CHECK(f.mark == RC8);
			CHECK(f.order == "look mark run stop "); // a service started meanwhile does not stay
		}
	}
	SECTION("it reported success, and something else is recorded")
	{
		for (const char *after : {RC6, "", "0.5.2", "0.5.2-fix/x+230.d5393ea", FINAL}) {
			INFO(after);
			Fake f;
			f.after = after;
			CHECK(f.go() == DXR_GET_NOT_UPDATED);
			CHECK(f.mark == RC8);
			CHECK(g_log.find("not updated") != std::string::npos);
			CHECK(g_log.find("updated to") == std::string::npos);
		}
	}
	SECTION("its start cannot be recorded: it does not start")
	{
		Fake f;
		f.can_mark = false;
		CHECK(f.go() == DXR_GET_NOT_UPDATED);
		CHECK(f.version == RC6);
	}
	SECTION("the record cannot be removed: not reported as done, since `list` would contradict it")
	{
		Fake f;
		f.can_unmark = false;
		CHECK(f.go() == DXR_GET_NOT_UPDATED);
	}
}

#ifdef _WIN32

#include "get_os.h"

#include <windows.h>

TEST_CASE("update (Windows): a loaded library under the directory is found, and only while it is loaded",
          "[get][update]")
{
	char tmp[MAX_PATH], dir[MAX_PATH], sub[MAX_PATH], dll[MAX_PATH], sys[MAX_PATH], which[300] = {0};
	REQUIRE(GetTempPathA(MAX_PATH, tmp) > 0);
	(void)snprintf(dir, sizeof(dir), "%sdxr-upd-%lu", tmp, GetCurrentProcessId());
	(void)snprintf(sub, sizeof(sub), "%s\\bin", dir);
	(void)snprintf(dll, sizeof(dll), "%s\\held.dll", sub);
	REQUIRE(CreateDirectoryA(dir, NULL));
	REQUIRE(CreateDirectoryA(sub, NULL));
	REQUIRE(GetSystemDirectoryA(sys, MAX_PATH) > 0);
	REQUIRE(CopyFileA((std::string(sys) + "\\version.dll").c_str(), dll, FALSE));

	CHECK_FALSE(dxr_os_files_in_use(dir, which, sizeof(which)));
	HMODULE h = LoadLibraryExA(dll, NULL, DONT_RESOLVE_DLL_REFERENCES);
	REQUIRE(h != NULL);
	CHECK(dxr_os_files_in_use(dir, which, sizeof(which)));
	CHECK(std::string(which) == "held.dll");
	CHECK(dxr_os_files_in_use((std::string(dir) + "\\").c_str(), which, sizeof(which)));
	FreeLibrary(h);
	CHECK_FALSE(dxr_os_files_in_use(dir, which, sizeof(which)));
	CHECK_FALSE(dxr_os_files_in_use((std::string(dir) + "\\none").c_str(), which, sizeof(which)));
	CHECK(dxr_os_files_in_use("C:\\", which, sizeof(which))); // never a whole drive

	CHECK(DeleteFileA(dll));
	CHECK(RemoveDirectoryA(sub));
	CHECK(RemoveDirectoryA(dir));
}

#endif
