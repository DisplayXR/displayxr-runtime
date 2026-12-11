// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The clients' pre-connect failure log (util/u_client_failure_log.h):
 *         one JSON line per failure, rotation, the newest-first tail the CLI
 *         reads, and the thread-local cause the IPC client hands over.
 */

#include "catch_amalgamated.hpp"

#include "util/u_client_failure_log.h"
#include "util/u_status_snapshot.h"
#include "xrt/xrt_display_status.h"

#include <cjson/cJSON.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace {

#define SET(dst, s) (void)snprintf((dst), sizeof(dst), "%s", (s))

xrt_status_failure
row(int64_t t, const char *stage, const char *code, const char *text)
{
	xrt_status_failure f;
	memset(&f, 0, sizeof(f));
	f.time_unix_ms = t;
	f.pid = 4321;
	f.result = -2;
	SET(f.exe, "app.exe");
	SET(f.stage, stage);
	SET(f.code, code);
	SET(f.text, text);
	return f;
}

//! A fresh, unique path under the temp dir (removed with its rotation by the guard).
struct temp_log
{
	std::string path;
	temp_log()
	{
		const char *dir = std::getenv("TMPDIR");
		if (dir == nullptr || dir[0] == '\0') {
			dir = std::getenv("TEMP");
		}
		std::string base = dir != nullptr && dir[0] != '\0' ? dir : ".";
		if (base.back() != '/' && base.back() != '\\') {
			base += "/";
		}
		static int n = 0;
		path = base + "dxr_cfl_test_" + std::to_string(std::rand()) + "_" + std::to_string(n++) + ".jsonl";
		cleanup();
	}
	~temp_log()
	{
		cleanup();
	}
	void
	cleanup()
	{
		std::remove(path.c_str());
		std::remove((path + ".1").c_str());
	}
};

size_t
file_size(const std::string &p)
{
	FILE *f = std::fopen(p.c_str(), "rb");
	if (f == nullptr) {
		return 0;
	}
	std::fseek(f, 0, SEEK_END);
	const long n = std::ftell(f);
	std::fclose(f);
	return n < 0 ? 0 : (size_t)n;
}

} // namespace

TEST_CASE("client failure log: a row survives JSON both ways", "[status][failures]")
{
	xrt_status_failure f =
	    row(1798761599000, "xrCreateInstance", "tag_mismatch", "client v2 refused by service v1");
	f.client_id = 7;
	f.repeat = 3;
	cJSON *o = u_status_failure_to_cjson(&f);
	REQUIRE(o != nullptr);
	CHECK(std::string(cJSON_GetObjectItem(o, "time")->valuestring) == "2026-12-31T23:59:59Z");
	xrt_status_failure back;
	CHECK(u_status_failure_from_cjson(o, &back));
	cJSON_Delete(o);
	CHECK(back.time_unix_ms == f.time_unix_ms);
	CHECK(back.pid == 4321);
	CHECK(back.client_id == 7);
	CHECK(back.repeat == 3);
	CHECK(back.result == -2);
	CHECK(std::string(back.exe) == "app.exe");
	CHECK(std::string(back.stage) == "xrCreateInstance");
	CHECK(std::string(back.code) == "tag_mismatch");
	CHECK(std::string(back.text) == "client v2 refused by service v1");

	// Not a row: no time, or neither stage nor code.
	cJSON *junk = cJSON_Parse("{\"pid\": 1, \"code\": \"x\"}");
	CHECK_FALSE(u_status_failure_from_cjson(junk, &back));
	cJSON_Delete(junk);
	junk = cJSON_Parse("{\"time_unix_ms\": 5}");
	CHECK_FALSE(u_status_failure_from_cjson(junk, &back));
	cJSON_Delete(junk);
	CHECK_FALSE(u_status_failure_from_cjson(nullptr, &back));
}

TEST_CASE("client failure log: append, tail newest first, skip junk", "[status][failures]")
{
	temp_log t;
	xrt_status_failure out[16];
	CHECK(u_client_failure_read_tail(t.path.c_str(), out, 16) == 0); // no file yet

	for (int i = 1; i <= 5; i++) {
		const xrt_status_failure f = row(1000 * i, "xrCreateInstance", "not_running", "x");
		REQUIRE(u_client_failure_append_to(t.path.c_str(), &f, 0));
	}
	// A foreign line in the middle is skipped, not fatal.
	FILE *fp = std::fopen(t.path.c_str(), "ab");
	REQUIRE(fp != nullptr);
	std::fputs("not json at all\n{\"unrelated\": true}\n", fp);
	std::fclose(fp);
	const xrt_status_failure last = row(6000, "xrCreateInstance", "tag_mismatch", "y");
	REQUIRE(u_client_failure_append_to(t.path.c_str(), &last, 0));

	const uint32_t n = u_client_failure_read_tail(t.path.c_str(), out, 16);
	REQUIRE(n == 6);
	CHECK(out[0].time_unix_ms == 6000);
	CHECK(std::string(out[0].code) == "tag_mismatch");
	CHECK(out[5].time_unix_ms == 1000);

	// A smaller window keeps only the newest.
	CHECK(u_client_failure_read_tail(t.path.c_str(), out, 2) == 2);
	CHECK(out[0].time_unix_ms == 6000);
	CHECK(out[1].time_unix_ms == 5000);
}

TEST_CASE("client failure log: rotates past the cap and the tail spans both files", "[status][failures]")
{
	temp_log t;
	const size_t cap = 2048;
	for (int i = 1; i <= 40; i++) {
		const xrt_status_failure f = row(1000 * i, "xrCreateInstance", "not_running", "could not connect");
		REQUIRE(u_client_failure_append_to(t.path.c_str(), &f, cap));
		CHECK(file_size(t.path) <= cap); // never grows past the cap
	}
	CHECK(file_size(t.path + ".1") > 0); // rotated at least once
	CHECK(file_size(t.path + ".1") <= cap);

	xrt_status_failure out[16];
	const uint32_t n = u_client_failure_read_tail(t.path.c_str(), out, 16);
	REQUIRE(n == 16);
	// Newest first, contiguous, across the rotation boundary.
	for (uint32_t i = 0; i < n; i++) {
		CHECK(out[i].time_unix_ms == 1000 * (40 - (int64_t)i));
	}
}

#ifndef _WIN32
TEST_CASE("client failure log: record uses the thread's cause, then the fallback", "[status][failures]")
{
	// Point the per-user location at a scratch HOME / XDG_STATE_HOME.
	const std::string root =
	    std::filesystem::temp_directory_path().string() + "/dxr_cfl_home_" + std::to_string(std::rand());
	std::filesystem::create_directories(root);
	const char *old_home = std::getenv("HOME");
	const char *old_xdg = std::getenv("XDG_STATE_HOME");
	const std::string saved_home = old_home != nullptr ? old_home : "";
	const std::string saved_xdg = old_xdg != nullptr ? old_xdg : "";
	setenv("HOME", root.c_str(), 1);
	setenv("XDG_STATE_HOME", (root + "/state").c_str(), 1);

	char path[1100];
	REQUIRE(u_client_failure_log_path(path, sizeof(path)));
	CHECK(std::string(path).rfind(root, 0) == 0);
	CHECK(std::string(path).find("client_failures.jsonl") != std::string::npos);

	// Another thread's cause does not leak into this one.
	std::thread([] { u_client_failure_set_cause("timeout", "elsewhere"); }).join();
	u_client_failure_record("xrCreateInstance", "instance_failed", -2, "instance creation failed");
	// This thread's cause wins over the fallback, and is consumed.
	u_client_failure_set_cause("tag_mismatch", "client v2 refused by service v1");
	u_client_failure_record("xrCreateInstance", "instance_failed", -2, "instance creation failed");
	u_client_failure_record("xrCreateInstance", "system_failed", -3, "system creation failed");

	xrt_status_failure out[16];
	const uint32_t n = u_client_failure_read_tail(path, out, 16);
	REQUIRE(n == 3);
	CHECK(std::string(out[0].code) == "system_failed");
	CHECK(std::string(out[0].text) == "system creation failed");
	CHECK(std::string(out[1].code) == "tag_mismatch");
	CHECK(std::string(out[1].text) == "client v2 refused by service v1");
	CHECK(std::string(out[2].code) == "instance_failed");
	CHECK(out[0].pid > 0);
	CHECK(out[0].time_unix_ms > 0);
	CHECK(std::string(out[0].stage) == "xrCreateInstance");

	if (old_home != nullptr) {
		setenv("HOME", saved_home.c_str(), 1);
	} else {
		unsetenv("HOME");
	}
	if (old_xdg != nullptr) {
		setenv("XDG_STATE_HOME", saved_xdg.c_str(), 1);
	} else {
		unsetenv("XDG_STATE_HOME");
	}
	std::filesystem::remove_all(root);
}
#endif
