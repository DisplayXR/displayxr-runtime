// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  `displayxr-cli report`: redaction, the log selection, the 5 MB budget
 *         and the zip writer (the pure half, cli_report.c).
 *
 * What must hold:
 *  - the profile path (as is, JSON-escaped, with forward slashes, its 8.3
 *    spelling), the user and the machine name never survive, and a longer
 *    name that merely starts with them is left alone;
 *  - the value after a secret-looking key is masked; a screen key, a LUID or
 *    a short ordinary value after `key=` is not; JSON stays JSON;
 *  - the zip budget keeps the newest files whole, cuts the one that crosses it
 *    to its tail and leaves older ones out, never exceeding the budget;
 *  - the zip is a valid stored archive (sizes, CRCs, central directory).
 */

#include "catch_amalgamated.hpp"

#include "cli_report.h"

#include <cjson/cJSON.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

std::string
redact(const cli_report_redact &r, const std::string &in)
{
	size_t n = 0;
	char *out = cli_report_redact_text(&r, in.data(), in.size(), &n);
	REQUIRE(out != nullptr);
	std::string s(out, n);
	free(out);
	return s;
}

cli_report_redact
windows_identity()
{
	cli_report_redact r{};
	r.profile_paths[0] = "C:\\Users\\jdoe";
	r.profile_paths[1] = "C:\\Users\\JDOE~1";
	r.user = "jdoe";
	r.host = "DESKTOP-AB12CD";
	return r;
}

} // namespace

TEST_CASE("cli_report_redact: profile, user and host")
{
	const cli_report_redact r = windows_identity();

	CHECK(redact(r, "log: C:\\Users\\jdoe\\AppData\\Local\\DisplayXR\\x.log") ==
	      "log: %USERPROFILE%\\AppData\\Local\\DisplayXR\\x.log");
	// JSON-escaped, as every path inside report.json is.
	CHECK(redact(r, "\"path\": \"C:\\\\Users\\\\jdoe\\\\AppData\"") == "\"path\": \"%USERPROFILE%\\\\AppData\"");
	// Forward slashes and another case.
	CHECK(redact(r, "c:/users/JDoe/x") == "%USERPROFILE%/x");
	// The 8.3 spelling (%TEMP% paths).
	CHECK(redact(r, "C:\\Users\\JDOE~1\\AppData\\Local\\Temp") == "%USERPROFILE%\\AppData\\Local\\Temp");
	// A longer profile that merely starts with this one is another user's.
	CHECK(redact(r, "C:\\Users\\jdoe2\\x") == "C:\\Users\\jdoe2\\x");

	CHECK(redact(r, "owner=jdoe; machine DESKTOP-AB12CD.") == "owner=<user>; machine <host>.");
	CHECK(redact(r, "desktop-ab12cd") == "<host>");
	// Not inside a longer word.
	CHECK(redact(r, "jdoes jdoe_x xjdoe") == "jdoes jdoe_x xjdoe");
}

TEST_CASE("cli_report_redact: secrets")
{
	cli_report_redact r{};

	CHECK(redact(r, "token=abcdef0123456789") == "token=<redacted>");
	CHECK(redact(r, "access_token: \"abc.def-ghi\"") == "access_token: \"<redacted>\"");
	CHECK(redact(r, "{\"password\": \"hunter2!\"}") == "{\"password\": \"<redacted>\"}");
	CHECK(redact(r, "LICENSE_KEY=DXR-SIM-TEST-KEY next") == "LICENSE_KEY=<redacted> next");
	CHECK(redact(r, "licence_key=\"DXR-SIM-TEST-KEY\"") == "licence_key=\"<redacted>\"");
	CHECK(redact(r, "Authorization: Bearer abcdefghijklmnopqrstuvwxyz012345") ==
	      "Authorization: Bearer <redacted>");
	CHECK(redact(r, "client_secret=s3cr3tvalue&x=1") == "client_secret=<redacted>&x=1");

	// A bare `key` only when the value is key material.
	CHECK(redact(r, "key=0123456789abcdef0123456789abcdef") == "key=<redacted>");
	CHECK(redact(r, "api key: QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVo=") == "api key: <redacted>");
	// ... and never a screen key, which the logs are full of.
	CHECK(redact(r, "screen key=SAM-7155-HNTW300041@DISPLAY2") == "screen key=SAM-7155-HNTW300041@DISPLAY2");
	CHECK(redact(r, "\"key\": \"LEI-0001-123456789012\"") == "\"key\": \"LEI-0001-123456789012\"");

	// Short / ordinary values stay: they carry no secret and help the reader.
	CHECK(redact(r, "token=none") == "token=none");
	CHECK(redact(r, "max_tokens=4096 token_count=5") == "max_tokens=4096 token_count=5");
	CHECK(redact(r, "\"licence\": {\"state\": \"licensed\"}") == "\"licence\": {\"state\": \"licensed\"}");

	// Bare well-known token shapes.
	CHECK(redact(r, "auth ghp_ABCDEFGHIJKLMNOPQRSTUVWXYZ0123 done") == "auth <redacted> done");
	CHECK(redact(r, "jwt eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjMifQ.abcdefghijk end") == "jwt <redacted> end");

	// Idempotent: a second pass leaves the first one's output as it is.
	const std::string once = redact(r, "token=abcdef0123456789 password=\"x1y2z3w4\"");
	CHECK(redact(r, once) == once);
}

TEST_CASE("cli_report_redact: JSON stays JSON")
{
	cli_report_redact r = windows_identity();
	const char *doc =
	    "{\"a\": \"C:\\\\Users\\\\jdoe\\\\x\", \"token\": \"abc\\\"defghijkl\", "
	    "\"b\": \"DESKTOP-AB12CD\", \"api_key\": \"0123456789abcdef0123\"}";
	const std::string out = redact(r, doc);
	cJSON *j = cJSON_Parse(out.c_str());
	REQUIRE(j != nullptr);
	CHECK(std::string(cJSON_GetObjectItem(j, "a")->valuestring) == "%USERPROFILE%\\x");
	CHECK(std::string(cJSON_GetObjectItem(j, "b")->valuestring) == "<host>");
	CHECK(std::string(cJSON_GetObjectItem(j, "api_key")->valuestring) == "<redacted>");
	cJSON_Delete(j);
}

TEST_CASE("cli_report_log_classify")
{
	char exe[128];
	CHECK(cli_report_log_classify("DisplayXR_displayxr-service.exe.4242_2026-12-04_10-11-12.log", exe,
	                              sizeof(exe)) == CLI_REPORT_LOG_SERVICE);
	CHECK(std::string(exe) == "displayxr-service.exe");
	CHECK(cli_report_log_classify("DisplayXR_chrome.exe.77_2026-12-04_10-11-12.log", exe, sizeof(exe)) ==
	      CLI_REPORT_LOG_BROWSER);
	CHECK(std::string(exe) == "chrome.exe");
	CHECK(cli_report_log_classify("DisplayXR_my.app.v2.exe.9_2026-01-01_00-00-00.log", exe, sizeof(exe)) ==
	      CLI_REPORT_LOG_OTHER);
	CHECK(std::string(exe) == "my.app.v2.exe");
	CHECK(cli_report_log_classify("DisplayXR_displayxr-cli.exe.1_2026-01-01_00-00-00.log", exe, sizeof(exe)) ==
	      CLI_REPORT_LOG_SELF);
	CHECK(cli_report_log_classify("DisplayXR_displayxr-shell.exe.5_2026-01-01_00-00-00.log", exe, sizeof(exe)) ==
	      CLI_REPORT_LOG_SHELL);
	CHECK(cli_report_log_classify("displayxr-service.err.log", exe, sizeof(exe)) == CLI_REPORT_LOG_SERVICE);
	CHECK(cli_report_log_classify("install.log", exe, sizeof(exe)) == CLI_REPORT_LOG_NONE);
	CHECK(cli_report_log_classify("DisplayXR_x.txt", exe, sizeof(exe)) == CLI_REPORT_LOG_NONE);

	// A satellite host's stdout / stderr file and its rotated .1 (#2975).
	CHECK(cli_report_log_classify("DisplayXR_conversion-host_open-conversion.stderr.log", exe, sizeof(exe)) ==
	      CLI_REPORT_LOG_HOST_STDERR);
	CHECK(std::string(exe) == "conversion-host_open-conversion");
	CHECK(cli_report_log_classify("DisplayXR_conversion-host_open-conversion.stderr.log.1", exe, sizeof(exe)) ==
	      CLI_REPORT_LOG_HOST_STDERR);
	CHECK(std::string(exe) == "conversion-host_open-conversion");
	CHECK(cli_report_log_classify("displayxr_Conversion-Host_x.STDERR.LOG", exe, sizeof(exe)) ==
	      CLI_REPORT_LOG_HOST_STDERR);
	CHECK(std::string(exe) == "Conversion-Host_x");
	CHECK(std::string(cli_report_log_kind_str(CLI_REPORT_LOG_HOST_STDERR)) == "host_stderr");
	// The host's own per-incarnation log stays an ordinary per-process log.
	CHECK(cli_report_log_classify("DisplayXR_conversion-host_open-conversion.4242_2026-12-04_10-11-12.log", exe,
	                              sizeof(exe)) == CLI_REPORT_LOG_OTHER);
	CHECK(std::string(exe) == "conversion-host_open-conversion");
	// Only .1 is a rotation; nothing older exists, and no other suffix is taken.
	CHECK(cli_report_log_classify("DisplayXR_conversion-host_x.stderr.log.2", exe, sizeof(exe)) ==
	      CLI_REPORT_LOG_NONE);
	CHECK(cli_report_log_classify("DisplayXR_x.log.1", exe, sizeof(exe)) == CLI_REPORT_LOG_NONE);
	CHECK(cli_report_log_classify("DisplayXR_.stderr.log", exe, sizeof(exe)) == CLI_REPORT_LOG_NONE);
	CHECK(cli_report_log_classify("other.stderr.log", exe, sizeof(exe)) == CLI_REPORT_LOG_NONE);
	// A long name is cut to the buffer, never past it.
	char small[8];
	CHECK(cli_report_log_classify("DisplayXR_conversion-host_x.stderr.log", small, sizeof(small)) ==
	      CLI_REPORT_LOG_HOST_STDERR);
	CHECK(std::string(small) == "convers");
}

TEST_CASE("cli_report_select_logs keeps the newest of each kind")
{
	std::vector<cli_report_log> logs(20);
	for (int i = 0; i < 20; i++) {
		cli_report_log &l = logs[i];
		snprintf(l.name, sizeof(l.name), "log%02d", i);
		l.mtime = 1000 + i;
		l.kind = i < 5    ? CLI_REPORT_LOG_SERVICE
		         : i < 10 ? CLI_REPORT_LOG_BROWSER
		         : i < 12 ? CLI_REPORT_LOG_SELF
		                  : CLI_REPORT_LOG_OTHER;
	}
	const int n = cli_report_select_logs(logs.data(), 20);
	CHECK(n == CLI_REPORT_KEEP_SERVICE + CLI_REPORT_KEEP_BROWSER + CLI_REPORT_KEEP_OTHER);
	for (int i = 1; i < n; i++) {
		CHECK(logs[i - 1].mtime >= logs[i].mtime);
	}
	int service = 0;
	for (int i = 0; i < n; i++) {
		CHECK(logs[i].kind != CLI_REPORT_LOG_SELF);
		if (logs[i].kind == CLI_REPORT_LOG_SERVICE) {
			service++;
			CHECK(logs[i].mtime >= 1000 + 5 - CLI_REPORT_KEEP_SERVICE); // the newest ones
		}
	}
	CHECK(service == CLI_REPORT_KEEP_SERVICE);
}

TEST_CASE("cli_report_select_logs keeps the host stderr files beside the app logs")
{
	// Host stderr files have their own allowance: they never push an app log out.
	std::vector<cli_report_log> logs(12);
	for (int i = 0; i < 12; i++) {
		cli_report_log &l = logs[i];
		snprintf(l.name, sizeof(l.name), "log%02d", i);
		l.mtime = 1000 + i;
		l.kind = i < 6 ? CLI_REPORT_LOG_HOST_STDERR : CLI_REPORT_LOG_OTHER;
	}
	const int n = cli_report_select_logs(logs.data(), 12);
	CHECK(n == CLI_REPORT_KEEP_HOST_STDERR + CLI_REPORT_KEEP_OTHER);
	int host = 0;
	for (int i = 0; i < n; i++) {
		if (logs[i].kind == CLI_REPORT_LOG_HOST_STDERR) {
			host++;
			CHECK(logs[i].mtime >= 1000 + 6 - CLI_REPORT_KEEP_HOST_STDERR);
		}
	}
	CHECK(host == CLI_REPORT_KEEP_HOST_STDERR);
}

TEST_CASE("cli_report_tail_offset")
{
	const std::string t = "a\nb\nc\nd\n";
	CHECK(t.substr(cli_report_tail_offset(t.data(), t.size(), 2, 0)) == "c\nd\n");
	CHECK(t.substr(cli_report_tail_offset(t.data(), t.size(), 10, 0)) == t);
	const std::string u = "first\nsecond\nthird";
	CHECK(u.substr(cli_report_tail_offset(u.data(), u.size(), 1, 0)) == "third");
	// A byte cap starts at the next whole line inside the window.
	const std::string v = "aaaaaaaaaa\nbbbb\ncc\n";
	CHECK(v.substr(cli_report_tail_offset(v.data(), v.size(), 100, 9)) == "bbbb\ncc\n");
	CHECK(cli_report_tail_offset(nullptr, 0, 5, 0) == 0);
}

TEST_CASE("cli_report_plan_budget_reserved: host stderr files are served first from their share (#2975)")
{
	// A busy service log (newest) would take the whole budget; the reserved files still get theirs.
	const uint64_t sizes[] = {5000, 300, 200, 400};
	const bool reserved[] = {false, true, true, false};
	uint64_t keep[4];
	CHECK(cli_report_plan_budget_reserved(sizes, reserved, 4, 1000, 400, keep) == 1000);
	CHECK((keep[1] == 300 && keep[2] == 100)); // the reserve, newest first among them
	CHECK((keep[0] == 600 && keep[3] == 0));   // the rest of the budget, newest first
	// A reserve the reserved files do not use goes to the others.
	CHECK(cli_report_plan_budget_reserved(sizes, reserved, 4, 1000, 900, keep) == 1000);
	CHECK((keep[1] == 300 && keep[2] == 200 && keep[0] == 500 && keep[3] == 0));
	// A reserve larger than the budget is capped by it.
	CHECK(cli_report_plan_budget_reserved(sizes, reserved, 4, 250, 900, keep) == 250);
	CHECK((keep[1] == 250 && keep[2] == 0 && keep[0] == 0 && keep[3] == 0));
	// Nothing reserved: the plain plan.
	const bool none[] = {false, false, false, false};
	uint64_t plain[4];
	CHECK(cli_report_plan_budget_reserved(sizes, none, 4, 5500, 400, keep) ==
	      cli_report_plan_budget(sizes, 4, 5500, plain));
	CHECK((keep[0] == plain[0] && keep[1] == plain[1] && keep[2] == plain[2] && keep[3] == plain[3]));
}

TEST_CASE("cli_report_plan_budget: newest whole, the crossing one cut, older out")
{
	const uint64_t sizes[] = {100, 300, 200, 50};
	uint64_t keep[4];
	CHECK(cli_report_plan_budget(sizes, 4, 1000, keep) == 650);
	CHECK((keep[0] == 100 && keep[1] == 300 && keep[2] == 200 && keep[3] == 50));

	CHECK(cli_report_plan_budget(sizes, 4, 250, keep) == 250);
	CHECK((keep[0] == 100 && keep[1] == 150 && keep[2] == 0 && keep[3] == 0));

	CHECK(cli_report_plan_budget(sizes, 4, 0, keep) == 0);
	CHECK((keep[0] == 0 && keep[3] == 0));

	// The real cap: never more than 5 MB whatever the logs weigh.
	const uint64_t big[] = {4u << 20, 4u << 20, 4u << 20};
	uint64_t k3[3];
	CHECK(cli_report_plan_budget(big, 3, CLI_REPORT_ZIP_BUDGET, k3) == CLI_REPORT_ZIP_BUDGET);
	CHECK(k3[0] == (4u << 20));
	CHECK(k3[1] == CLI_REPORT_ZIP_BUDGET - (4u << 20));
	CHECK(k3[2] == 0);
}

namespace {

uint32_t
rd32(const std::vector<unsigned char> &b, size_t o)
{
	return (uint32_t)b[o] | ((uint32_t)b[o + 1] << 8) | ((uint32_t)b[o + 2] << 16) | ((uint32_t)b[o + 3] << 24);
}

uint16_t
rd16(const std::vector<unsigned char> &b, size_t o)
{
	return (uint16_t)(b[o] | (b[o + 1] << 8));
}

} // namespace

TEST_CASE("cli_report_zip writes a valid stored archive")
{
	CHECK(cli_report_crc32(0, "123456789", 9) == 0xCBF43926u); // the standard check value

	const auto path = std::filesystem::temp_directory_path() / "tests_cli_report.zip";
	FILE *f = fopen(path.string().c_str(), "wb");
	REQUIRE(f != nullptr);
	cli_report_zip z;
	cli_report_zip_begin(&z, f, 1764842400); // 2025-12-04T10:00:00Z
	const std::string a = "{\"report\": 1}\n";
	const std::string b = "line 1\nline 2\n";
	REQUIRE(cli_report_zip_add(&z, "report.json", a.data(), a.size()));
	REQUIRE(cli_report_zip_add(&z, "logs/x.log", b.data(), b.size()));
	REQUIRE(cli_report_zip_end(&z));
	fclose(f);

	std::ifstream in(path, std::ios::binary);
	std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	in.close();
	std::filesystem::remove(path);

	REQUIRE(bytes.size() > 22);
	const size_t eocd = bytes.size() - 22;
	CHECK(rd32(bytes, eocd) == 0x06054b50u);
	CHECK(rd16(bytes, eocd + 10) == 2);
	const uint32_t cd_size = rd32(bytes, eocd + 12);
	const uint32_t cd_off = rd32(bytes, eocd + 16);
	CHECK(cd_off + cd_size == eocd);

	// The first local header: name, sizes and CRC match what went in.
	CHECK(rd32(bytes, 0) == 0x04034b50u);
	CHECK(rd16(bytes, 8) == 0); // stored
	CHECK(rd32(bytes, 14) == cli_report_crc32(0, a.data(), a.size()));
	CHECK(rd32(bytes, 18) == a.size());
	CHECK(rd16(bytes, 26) == strlen("report.json"));
	CHECK(std::string((const char *)&bytes[30], 11) == "report.json");
	CHECK(std::string((const char *)&bytes[41], a.size()) == a);

	// The central directory points at the second entry's local header.
	const size_t cd2 = cd_off + 46 + strlen("report.json");
	CHECK(rd32(bytes, cd2) == 0x02014b50u);
	const uint32_t off2 = rd32(bytes, cd2 + 42);
	CHECK(rd32(bytes, off2) == 0x04034b50u);
	CHECK(std::string((const char *)&bytes[off2 + 30 + 10], b.size()) == b);

	char iso[32];
	cli_report_iso8601(1764842400, iso, sizeof(iso));
	CHECK(std::string(iso) == "2025-12-04T10:00:00Z");
}
