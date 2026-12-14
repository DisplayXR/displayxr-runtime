// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get `vendor-setup`: which vendor installer may be started, and
 *         that nothing else ever is (get_vendor_setup.h).
 *
 * The first half fakes the machine and runs everywhere. The second half
 * (Windows) runs the real file, hash, Authenticode and process code against a
 * signed program that is already on the machine, so CI executes the paths no
 * other platform can. It never starts a vendor's installer.
 *
 * Hidden cases, run by name: `[network]` (the download follows no redirect)
 * and `[vendor-live]` (download the real file from its vendor and check it
 * with the real rule; never started).
 */

#include "catch_amalgamated.hpp"

#include "get_vendor_setup.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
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

#define GOOD_SHA "e219438dc5031af3dc75e115f277c4e6e33475bad21fee1e90a278e77f5fadf1"
#define GOOD_URL                                                                                                       \
	"https://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/tracking-software/6.2.0/"                 \
	"tracking-software-windows-6.2.0.exe"
const uint64_t FILE_BYTES = 629594088;

//! The requirement as scripts/gen_catalog.py writes it.
cJSON *
good()
{
	return cJSON_Parse(R"json({ "kind": "external", "name": "Ultraleap tracking software",
	  "detect": [ { "kind": "file_exists", "path": "C:\\x" } ],
	  "vendor_setup": { "id": "ultraleap-tracking", "after": "Choose Desktop.",
	    "windows-x64": { "version": "6.2.0", "url": ")json" GOOD_URL R"json(", "size": 629594088,
	                     "sha256": ")json" GOOD_SHA R"json(" } } })json");
}

struct Read
{
	bool ok;
	std::string why;
	dxr_vendor_setup s;
};

Read
read(const std::function<void(cJSON *req, cJSON *vs, cJSON *win)> &edit = {},
     const char *item = "ultraleap",
     const char *platform = "windows-x64")
{
	cJSON *r = good();
	REQUIRE(r != nullptr);
	cJSON *vs = cJSON_GetObjectItemCaseSensitive(r, "vendor_setup");
	if (edit) {
		edit(r, vs, cJSON_GetObjectItemCaseSensitive(vs, "windows-x64"));
	}
	Read out{};
	char why[256];
	out.ok = dxr_vendor_setup_read(item, r, platform, &out.s, why, sizeof(why));
	out.why = why;
	cJSON_Delete(r);
	return out;
}

void
set(cJSON *o, const char *k, const char *v)
{
	REQUIRE(cJSON_ReplaceItemInObjectCaseSensitive(o, k, cJSON_CreateString(v)));
}

} // namespace

TEST_CASE("vendor setup: the catalog's entry is taken only inside the compiled rule", "[get][vendor]")
{
	Read r = read();
	INFO(r.why);
	REQUIRE(r.ok);
	CHECK(std::string(r.s.url) == GOOD_URL);
	CHECK(std::string(r.s.file) == "tracking-software-windows-6.2.0.exe");
	CHECK(std::string(r.s.sha256) == GOOD_SHA);
	CHECK(r.s.size == FILE_BYTES);
	CHECK(std::string(r.s.version) == "6.2.0");
	CHECK(std::string(r.s.after) == "Choose Desktop.");
	CHECK(std::string(r.s.rule->signer_cn) == "Ultraleap Limited");
	CHECK(std::string(r.s.rule->signer_org) == "Ultraleap Limited");

	// Another version of the same file, at its own address, needs a catalog edit only.
	CHECK(read([](cJSON *, cJSON *, cJSON *w) {
		      set(w, "version", "6.3.1");
		      set(w, "url",
		          "https://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/tracking-software/6.3.1/"
		          "tracking-software-windows-6.3.1.exe");
	      }).ok);
}

TEST_CASE("vendor setup: an id, item or prerequisite the code does not bind runs nothing", "[get][vendor]")
{
	CHECK(dxr_vendor_rule_find("ultraleap-tracking") != nullptr);
	CHECK(dxr_vendor_rule_find("ultraleap") == nullptr);
	CHECK(dxr_vendor_rule_find("Ultraleap-Tracking") == nullptr);
	CHECK(dxr_vendor_rule_find("") == nullptr);
	CHECK(dxr_vendor_rule_find(nullptr) == nullptr);

	// The right signer and file under another id, another item or another prerequisite.
	CHECK_FALSE(read([](cJSON *, cJSON *vs, cJSON *) { set(vs, "id", "other-tracking"); }).ok);
	CHECK_FALSE(read({}, "leia-sr").ok);
	CHECK_FALSE(read({}, nullptr).ok);
	CHECK_FALSE(read([](cJSON *r, cJSON *, cJSON *) { set(r, "name", "LeiaSR Runtime"); }).ok);
	CHECK_FALSE(read([](cJSON *r, cJSON *, cJSON *) { set(r, "kind", "item"); }).ok);
	// Not next to an asset dxr-get would install silently itself.
	CHECK_FALSE(read([](cJSON *r, cJSON *, cJSON *) { cJSON_AddObjectToObject(r, "asset"); }).ok);
	// Windows only.
	CHECK_FALSE(read({}, "ultraleap", "linux-x86_64").ok);
	CHECK_FALSE(read({}, "ultraleap", nullptr).ok);
	// None at all is not an error, only nothing to offer.
	Read none = read([](cJSON *r, cJSON *, cJSON *) { cJSON_DeleteItemFromObject(r, "vendor_setup"); });
	CHECK_FALSE(none.ok);
	CHECK(none.why.empty());
}

TEST_CASE("vendor setup: only the one address of that version", "[get][vendor]")
{
	const char *bad[] = {
	    "http://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/tracking-software/6.2.0/"
	    "tracking-software-windows-6.2.0.exe",
	    // The same S3 host, somebody else's bucket: why a host allowlist alone is worth nothing.
	    "https://s3.eu-west-1.amazonaws.com/evil-bucket/software/tracking-software/6.2.0/"
	    "tracking-software-windows-6.2.0.exe",
	    "https://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/tracking-software/../../../evil/x.exe",
	    "https://s3.eu-west-1.amazonaws.com@evil.example/downloads.ultraleap.com/software/tracking-software/6.2.0/"
	    "tracking-software-windows-6.2.0.exe",
	    "https://evil.example/tracking-software-windows-6.2.0.exe",
	    "https://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/tracking-software/6.2.0/"
	    "tracking-software-windows-6.2.0.exe?versionId=1",
	    "https://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/tracking-software/6.1.0/"
	    "tracking-software-windows-6.1.0.exe",
	    "",
	};
	for (const char *u : bad) {
		INFO(u);
		CHECK_FALSE(read([u](cJSON *, cJSON *, cJSON *w) { set(w, "url", u); }).ok);
	}
	for (const char *v : {"", "6", "6.2.0.1.2", "6..2", "6.2.", ".6.2", "6.2.0/..", "6.2.0-beta", " 6.2.0",
	                      "11111111111111111111111111.22222222222222"}) {
		INFO(v);
		CHECK_FALSE(
		    read([v](cJSON *, cJSON *, cJSON *w) {
			    set(w, "version", v);
			    set(w, "url",
			        (std::string("https://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/"
			                     "tracking-software/") +
			         v + "/tracking-software-windows-" + v + ".exe")
			            .c_str());
		    }).ok);
	}
}

TEST_CASE("vendor setup: no hash or no size, no file", "[get][vendor]")
{
	for (const char *k : {"sha256", "size", "version", "url"}) {
		INFO(k);
		CHECK_FALSE(read([k](cJSON *, cJSON *, cJSON *w) { cJSON_DeleteItemFromObject(w, k); }).ok);
	}
	CHECK_FALSE(read([](cJSON *, cJSON *, cJSON *w) { set(w, "sha256", "abc"); }).ok);
	CHECK_FALSE(
	    read([](cJSON *, cJSON *, cJSON *w) { set(w, "sha256", (std::string(GOOD_SHA) + "0").c_str()); }).ok);
	for (double n : {0.0, -1.0, 0.5, 1e18}) {
		CHECK_FALSE(read([n](cJSON *, cJSON *, cJSON *w) {
			            cJSON_ReplaceItemInObjectCaseSensitive(w, "size", cJSON_CreateNumber(n));
		            }).ok);
	}
}

TEST_CASE("vendor setup: the signer's two names must both match, whole", "[get][vendor]")
{
	const dxr_vendor_rule *r = dxr_vendor_rule_find("ultraleap-tracking");
	CHECK(dxr_vendor_signer_ok(r, "Ultraleap Limited", "Ultraleap Limited"));
	CHECK_FALSE(dxr_vendor_signer_ok(r, "Leia, Inc.", "Leia, Inc.")); // our own signer is not theirs
	CHECK_FALSE(dxr_vendor_signer_ok(r, "Ultraleap Limited", "Somebody Else"));
	CHECK_FALSE(dxr_vendor_signer_ok(r, "Somebody Else", "Ultraleap Limited"));
	CHECK_FALSE(dxr_vendor_signer_ok(r, "Ultraleap Limited (fake)", "Ultraleap Limited"));
	CHECK_FALSE(dxr_vendor_signer_ok(r, "Not Ultraleap Limited", "Not Ultraleap Limited"));
	CHECK_FALSE(dxr_vendor_signer_ok(r, "Ultraleap", "Ultraleap"));
	CHECK_FALSE(dxr_vendor_signer_ok(r, "ultraleap limited", "ultraleap limited"));
	CHECK_FALSE(dxr_vendor_signer_ok(r, "", ""));
	CHECK_FALSE(dxr_vendor_signer_ok(r, nullptr, nullptr));
	CHECK_FALSE(dxr_vendor_signer_ok(nullptr, "Ultraleap Limited", "Ultraleap Limited"));
}

namespace {

//! A machine whose every answer a test sets; it records what was done, in order.
struct Fake
{
	bool elevated = false, begin = true, hold = true, measure = true, signed_ok = true;
	int download = DXR_GET_OK;
	uint64_t size = FILE_BYTES;
	std::string sha = GOOD_SHA, cn = "Ultraleap Limited", org = "Ultraleap Limited";
	dxr_vendor_run run = DXR_VENDOR_RUN_ENDED;
	unsigned long code = 0;
	std::vector<bool> present = {false}; //!< one answer per look; the last one repeats
	size_t looks = 0;
	std::string did;

	dxr_vendor_ops
	ops()
	{
#define F static_cast<Fake *>(u)
		dxr_vendor_ops o{};
		o.user = this;
		o.is_elevated = [](void *u) { return F->elevated; };
		o.present = [](void *u) {
			const size_t i = F->looks++;
			return (bool)(i < F->present.size() ? F->present[i] : F->present.back());
		};
		o.begin = [](void *u, const dxr_vendor_setup *) {
			F->did += "begin ";
			return F->begin;
		};
		o.download = [](void *u, const dxr_vendor_setup *) {
			F->did += "download ";
			return F->download;
		};
		o.hold = [](void *u, const dxr_vendor_setup *) {
			F->did += "hold ";
			return F->hold;
		};
		o.measure = [](void *u, uint64_t *n, char sha256[65]) {
			*n = F->size;
			snprintf(sha256, 65, "%s", F->sha.c_str());
			return F->measure;
		};
		o.signer = [](void *u, char *cn, size_t a, char *org, size_t b) {
			snprintf(cn, a, "%s", F->cn.c_str());
			snprintf(org, b, "%s", F->org.c_str());
			return F->signed_ok;
		};
		o.run = [](void *u, unsigned long *code) {
			F->did += "RUN ";
			*code = F->code;
			return F->run;
		};
		o.end = [](void *u, bool keep) { F->did += keep ? "end-keep " : "end-delete "; };
		o.sleep_ms = [](unsigned) {};
#undef F
		return o;
	}

	int
	go()
	{
		const Read r = read();
		REQUIRE(r.ok);
		const dxr_vendor_ops o = ops();
		return dxr_vendor_setup_run(&r.s, &o);
	}
};

} // namespace

TEST_CASE("vendor setup: installed only when the software is found afterwards", "[get][vendor]")
{
	Fake f;
	f.present = {false, true};
	CHECK(f.go() == DXR_GET_OK);
	CHECK(f.did == "begin download hold RUN end-delete ");

	// It ended with 0 and nothing is there: closed, or cancelled in a way that says 0.
	Fake zero;
	CHECK(zero.go() == DXR_GET_STILL_MISSING);
	CHECK(zero.did == "begin download hold RUN end-keep "); // the good download is kept for another try

	// Cancelled, with a code that says so.
	Fake cancel;
	cancel.code = 2;
	CHECK(cancel.go() == DXR_GET_STILL_MISSING);

	// There for a moment while the installer undoes its work, then gone.
	Fake undone;
	undone.code = 5;
	undone.present = {false, true, false};
	CHECK(undone.go() == DXR_GET_STILL_MISSING);

	// There a little late.
	Fake late;
	late.present = {false, false, false, true};
	CHECK(late.go() == DXR_GET_OK);

	// There, but its installer reported a problem: not called installed.
	Fake odd;
	odd.code = 1;
	odd.present = {false, true};
	CHECK(odd.go() == DXR_GET_VENDOR_UNSURE);
}

TEST_CASE("vendor setup: a file that is not exactly that file, by that signer, never runs", "[get][vendor]")
{
	auto refused = [](const char *what, const std::function<void(Fake &)> &edit) {
		INFO(what);
		Fake f;
		f.present = {false, true}; // even if the software then appeared
		edit(f);
		CHECK(f.go() == DXR_GET_VERIFY);
		CHECK(f.did == "begin download hold end-delete ");
	};
	refused("hash", [](Fake &f) { f.sha[0] = '0'; });
	refused("size", [](Fake &f) { f.size--; });
	refused("unreadable", [](Fake &f) { f.measure = false; });
	refused("unsigned or broken signature", [](Fake &f) { f.signed_ok = false; });
	refused("our own signer", [](Fake &f) { f.cn = f.org = "Leia, Inc."; });
	refused("organization", [](Fake &f) { f.org = "Ultraleap"; });
	refused("common name", [](Fake &f) { f.cn = "Ultraleap Limited x"; });
}

TEST_CASE("vendor setup: every other ending starts nothing or says what it is", "[get][vendor]")
{
	Fake elevated;
	elevated.elevated = true;
	CHECK(elevated.go() == DXR_GET_MUST_NOT_ELEVATE);
	CHECK(elevated.did.empty());

	Fake have;
	have.present = {true};
	CHECK(have.go() == DXR_GET_OK);
	CHECK(have.did.empty());

	Fake busy;
	busy.begin = false;
	CHECK(busy.go() == DXR_GET_STILL_RUNNING);
	CHECK(busy.did == "begin ");

	Fake net;
	net.download = DXR_GET_DOWNLOAD;
	CHECK(net.go() == DXR_GET_DOWNLOAD);
	CHECK(net.did == "begin download end-keep ");

	Fake hold;
	hold.hold = false;
	CHECK(hold.go() == DXR_GET_DOWNLOAD);
	CHECK(hold.did == "begin download hold end-keep ");

	Fake no;
	no.run = DXR_VENDOR_RUN_DECLINED;
	CHECK(no.go() == DXR_GET_STILL_MISSING);

	Fake cannot;
	cannot.run = DXR_VENDOR_RUN_FAILED;
	cannot.present = {false, true};
	CHECK(cannot.go() == DXR_GET_CHILD);

	Fake open;
	open.run = DXR_VENDOR_RUN_STILL_RUNNING;
	open.present = {false, true}; // files can be there while the installer is still at work
	CHECK(open.go() == DXR_GET_STILL_RUNNING);
}

#ifdef _WIN32

#include "get_vendor_setup_win.h"

#include <windows.h>
#include <shlobj.h>

#include <filesystem>
#include <fstream>
#include <thread>

namespace fs = std::filesystem;

// get_os_win.c holds dxr-get's main(), so the three small things it lends are here.
extern "C" bool
dxr_os_is_admin(void)
{
	return IsUserAnAdmin() != FALSE;
}
extern "C" void
dxr_os_sleep_ms(unsigned ms)
{
	Sleep(ms > 50 ? 50 : ms);
}
extern "C" uint64_t
dxr_os_file_size(const wchar_t *path)
{
	std::error_code ec;
	const auto n = fs::file_size(path, ec);
	return ec ? 0 : (uint64_t)n;
}

namespace {

/*
 * A program signed inside its own file, that runs with no arguments, changes
 * nothing and exits 0: vswhere, on every machine with Visual Studio 2017 or
 * later, so on every machine that builds this test with MSVC.
 */
fs::path
signed_program()
{
	const char *pf = getenv("ProgramFiles(x86)");
	fs::path p = fs::path(pf ? pf : "C:\\Program Files (x86)") / "Microsoft Visual Studio/Installer/vswhere.exe";
	return fs::exists(p) ? p : fs::path();
}

struct Win
{
	fs::path base, source;
	dxr_vendor_rule rule{};
	dxr_vendor_setup s{};
	std::vector<bool> present = {false};
	size_t looks = 0;
	int fetched = 0;
	std::wstring base_w;
	dxr_vendor_ops ops{};

	explicit Win(const fs::path &src) : source(src)
	{
		static int n = 0;
		base = fs::temp_directory_path() /
		       (L"dxr-vendor-\u00e9-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(n++));
		fs::create_directories(base);
		base_w = base.wstring();
		rule.id = "test-vendor";
		rule.item_id = "test";
		rule.prereq_name = "Test";
		rule.vendor = "Test";
		rule.signer_cn = "Microsoft Corporation";
		rule.signer_org = "Microsoft Corporation";
		s.rule = &rule;
		snprintf(s.file, sizeof(s.file), "vendor-setup-1.0.exe");
		snprintf(s.url, sizeof(s.url), "https://example.invalid/x.exe");
		s.size = fs::file_size(src);
		REQUIRE(dxr_sha256_file(src.c_str(), s.sha256));

		dxr_vendor_hooks h{};
		h.user = this;
		h.present = [](void *u) {
			Win *w = static_cast<Win *>(u);
			const size_t i = w->looks++;
			return (bool)(i < w->present.size() ? w->present[i] : w->present.back());
		};
		h.fetch = [](void *u, const char *, const wchar_t *path, uint64_t) {
			Win *w = static_cast<Win *>(u);
			w->fetched++;
			std::error_code ec;
			fs::copy_file(w->source, path, fs::copy_options::overwrite_existing, ec);
			return !ec;
		};
		h.base_dir = base_w.c_str();
		h.wait_ms = 120000;
		dxr_vendor_ops_win(&h, &ops);
		// CI's account is elevated; the refusal itself is its own case below.
		ops.is_elevated = [](void *) { return false; };
	}
	~Win()
	{
		std::error_code ec;
		fs::remove_all(base, ec);
	}
	int
	go()
	{
		g_log.clear();
		return dxr_vendor_setup_run(&s, &ops);
	}
	fs::path
	part() const
	{
		return base / (std::string(s.sha256) + ".part");
	}
	size_t
	left() const
	{
		return (size_t)std::distance(fs::directory_iterator(base), fs::directory_iterator());
	}
};

int g_started = 0;

//! As the real one would be, but it only counts: for the cases where starting anything is the failure.
enum dxr_vendor_run
never_run(void *, unsigned long *)
{
	g_started++;
	return DXR_VENDOR_RUN_ENDED;
}

#define NEED_SIGNED_PROGRAM(var)                                                                                       \
	const fs::path var = signed_program();                                                                         \
	if (var.empty()) {                                                                                             \
		if (getenv("CI") != nullptr) {                                                                         \
			FAIL("no signed program on this CI machine: these paths would go untested");                   \
		}                                                                                                      \
		SKIP("no signed program to test with");                                                                \
	}

} // namespace

TEST_CASE("vendor setup (Windows): a signed file is checked, started, waited for and cleaned up", "[get][vendor][win]")
{
	NEED_SIGNED_PROGRAM(exe);
	Win w(exe);
	w.present = {false, true};
	const int r = w.go();
	INFO(g_log);
	CHECK(r == DXR_GET_OK);
	CHECK(g_log.find("ended (code 0)") != std::string::npos);
	CHECK(g_log.find("signed by Microsoft Corporation") != std::string::npos);
	CHECK(w.left() == 0); // no download, no directory left

	// The same, and the software is not there: kept for another try, which needs no new download.
	Win c(exe);
	CHECK(c.go() == DXR_GET_STILL_MISSING);
	CHECK(c.left() == 1);
	CHECK(fs::exists(c.part()));
	char sha[65];
	REQUIRE(dxr_sha256_file(c.part().c_str(), sha));
	CHECK(std::string(sha) == c.s.sha256);
}

TEST_CASE("vendor setup (Windows): wrong signer, wrong hash, unsigned and altered files never start",
          "[get][vendor][win]")
{
	NEED_SIGNED_PROGRAM(exe);
	auto refused = [](const char *what, Win &w) {
		INFO(what);
		g_started = 0;
		w.present = {false, true};
		w.ops.run = never_run;
		const int r = w.go();
		INFO(g_log);
		CHECK(r == DXR_GET_VERIFY);
		CHECK(g_started == 0);
		CHECK(w.left() == 0); // a refused file is deleted
	};
	{
		Win w(exe);
		w.rule.signer_cn = w.rule.signer_org = "Ultraleap Limited";
		refused("validly signed by somebody else", w);
		CHECK(g_log.find("not by CN=\"Ultraleap Limited\"") != std::string::npos);
	}
	{
		Win w(exe);
		w.rule.signer_org = "Microsoft";
		refused("organization is only a part", w);
	}
	{
		Win w(exe);
		w.s.sha256[0] = w.s.sha256[0] == '0' ? '1' : '0';
		refused("hash", w);
		CHECK(g_log.find("SHA-256 mismatch") != std::string::npos);
	}
	{
		Win w(exe);
		w.s.size++;
		refused("size", w);
	}
	{
		wchar_t self[MAX_PATH];
		REQUIRE(GetModuleFileNameW(nullptr, self, MAX_PATH) > 0);
		Win w{fs::path(self)}; // this test program: not signed
		refused("unsigned", w);
		CHECK(g_log.find("no valid Authenticode signature") != std::string::npos);
	}
	{
		// One byte of a signed file changed, and the catalog hash made to fit it.
		const fs::path bent =
		    fs::temp_directory_path() / ("dxr-bent-" + std::to_string(GetCurrentProcessId()) + ".exe");
		fs::copy_file(exe, bent, fs::copy_options::overwrite_existing);
		{
			std::fstream f(bent, std::ios::in | std::ios::out | std::ios::binary);
			f.seekg(0x1000);
			const char b = (char)f.get();
			f.seekp(0x1000);
			f.put((char)(b ^ 1));
		}
		Win w(bent);
		refused("altered", w);
		CHECK(g_log.find("no valid Authenticode signature") != std::string::npos);
		fs::remove(bent);
	}
}

TEST_CASE("vendor setup (Windows): nobody can change the file between the check and the start", "[get][vendor][win]")
{
	NEED_SIGNED_PROGRAM(exe);
	Win w(exe);
	static fs::path s_base;
	static int s_tried;
	s_base = w.base;
	s_tried = 0;
	w.ops.run = [](void *, unsigned long *code) {
		*code = 0;
		for (const auto &e : fs::recursive_directory_iterator(s_base)) {
			if (e.path().extension() != ".exe") {
				continue;
			}
			s_tried++;
			const std::wstring p = e.path().wstring();
			HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE,
			                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
			                       OPEN_EXISTING, 0, nullptr);
			const DWORD err = GetLastError(); // before CHECK, which changes it
			CHECK(h == INVALID_HANDLE_VALUE);
			CHECK(err == ERROR_SHARING_VIOLATION);
			CHECK_FALSE(DeleteFileW(p.c_str()));
			CHECK_FALSE(MoveFileExW(p.c_str(), (p + L".x").c_str(), MOVEFILE_REPLACE_EXISTING));
			// Reading is allowed: the installer opens its own file.
			h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
			CHECK(h != INVALID_HANDLE_VALUE);
			CloseHandle(h);
		}
		return DXR_VENDOR_RUN_ENDED;
	};
	w.present = {false, true};
	CHECK(w.go() == DXR_GET_OK);
	CHECK(s_tried == 1);
	CHECK(w.left() == 0); // and it is let go of afterwards
}

TEST_CASE("vendor setup (Windows): an elevated process is refused before anything is downloaded", "[get][vendor][win]")
{
	NEED_SIGNED_PROGRAM(exe);
	Win w(exe);
	dxr_vendor_hooks h{};
	h.user = &w;
	h.present = [](void *) { return false; };
	h.fetch = [](void *u, const char *, const wchar_t *, uint64_t) {
		static_cast<Win *>(u)->fetched++;
		return false; // go no further in a process that is not elevated
	};
	h.base_dir = w.base_w.c_str();
	dxr_vendor_ops_win(&h, &w.ops); // the real is_elevated
	const int r = w.go();
	if (IsUserAnAdmin()) {
		CHECK(r == DXR_GET_MUST_NOT_ELEVATE);
		CHECK(w.fetched == 0);
	} else {
		CHECK(r == DXR_GET_DOWNLOAD);
		CHECK(w.fetched == 1);
	}
	CHECK(w.left() == 0);
}

TEST_CASE("vendor setup (Windows): a file Windows cannot start is a plain failure", "[get][vendor][win]")
{
	const fs::path junk =
	    fs::temp_directory_path() / ("dxr-junk-" + std::to_string(GetCurrentProcessId()) + ".exe");
	std::ofstream(junk, std::ios::binary) << "this is not a program";
	Win w(junk);
	// Past the signature check on purpose: what is tested is the start.
	w.ops.signer = [](void *, char *cn, size_t a, char *org, size_t b) {
		snprintf(cn, a, "Microsoft Corporation");
		snprintf(org, b, "Microsoft Corporation");
		return true;
	};
	const int r = w.go();
	INFO(g_log);
	CHECK(r == DXR_GET_CHILD);
	CHECK(g_log.find("was not started") != std::string::npos);
	fs::remove(junk);
}

TEST_CASE("vendor setup (Windows): one at a time, and what a killed run left is removed", "[get][vendor][win]")
{
	NEED_SIGNED_PROGRAM(exe);
	Win w(exe);
	// Another run of the same setup (its own thread: a mutex may be taken twice by one thread).
	HANDLE held = CreateMutexW(nullptr, FALSE, L"Local\\DisplayXR-vendor-setup-test-vendor");
	HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr), go_on = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	std::thread t([&] {
		WaitForSingleObject(held, INFINITE);
		SetEvent(ready);
		WaitForSingleObject(go_on, INFINITE);
		ReleaseMutex(held);
	});
	WaitForSingleObject(ready, INFINITE);
	CHECK(w.go() == DXR_GET_STILL_RUNNING);
	CHECK(w.fetched == 0);
	SetEvent(go_on);
	t.join();
	CloseHandle(held);
	CloseHandle(ready);
	CloseHandle(go_on);

	fs::create_directories(w.base / "run-dead");
	std::ofstream(w.base / "run-dead" / "old.exe") << "x";
	w.present = {false, true};
	w.looks = 0; // the refused run above looked once already
	CHECK(w.go() == DXR_GET_OK);
	CHECK(w.fetched == 1);
	CHECK(w.left() == 0);
}

TEST_CASE("vendor setup (Windows): what was still held is removed later, what is in use stays", "[get][vendor][win]")
{
	const fs::path base = fs::temp_directory_path() / ("dxr-sweep-" + std::to_string(GetCurrentProcessId()));
	fs::create_directories(base / "run-done");
	fs::create_directories(base / "run-held");
	fs::create_directories(base / "other");
	std::ofstream(base / "run-done" / "a.exe") << "x";
	std::ofstream(base / "run-held" / "b.exe") << "x";
	std::ofstream(base / "other" / "c.exe") << "x";
	std::ofstream(base / "kept.part") << "x"; // a download to go on with
	HANDLE held = CreateFileW((base / "run-held" / "b.exe").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
	                          OPEN_EXISTING, 0, nullptr);
	REQUIRE(held != INVALID_HANDLE_VALUE);
	dxr_vendor_sweep_win(base.c_str());
	CHECK_FALSE(fs::exists(base / "run-done"));
	CHECK(fs::exists(base / "run-held" / "b.exe"));
	CHECK(fs::exists(base / "other" / "c.exe"));
	CHECK(fs::exists(base / "kept.part"));

	// A run in progress holds the lock: nothing is touched.
	CloseHandle(held);
	std::thread([&] { // a mutex is the thread's own
		HANDLE m = CreateMutexW(nullptr, TRUE, L"Local\\DisplayXR-vendor-setup-ultraleap-tracking");
		std::thread([&] { dxr_vendor_sweep_win(base.c_str()); }).join();
		CHECK(fs::exists(base / "run-held" / "b.exe"));
		ReleaseMutex(m);
		CloseHandle(m);
	})
	    .join();
	dxr_vendor_sweep_win(base.c_str());
	CHECK_FALSE(fs::exists(base / "run-held"));
	std::error_code ec;
	fs::remove_all(base, ec);
}

TEST_CASE("vendor setup (Windows): a service is absent only when Windows says so", "[get][vendor][win]")
{
	CHECK_FALSE(dxr_service_absent("EventLog")); // on every Windows
	CHECK(dxr_service_exists("EventLog"));
	CHECK(dxr_service_absent("DisplayXR-no-such-service"));
	CHECK_FALSE(dxr_service_exists("DisplayXR-no-such-service"));
}

TEST_CASE("vendor setup (Windows): a redirect is refused, never followed", "[.][network]")
{
	const fs::path out = fs::temp_directory_path() / ("dxr-net-" + std::to_string(GetCurrentProcessId()));
	// GitHub answers 302 for a release asset, to another host.
	const char *moved =
	    "https://github.com/DisplayXR/displayxr-runtime/releases/download/v2.76.3/DisplayXRSetup-2.76.3.exe";
	fs::remove(out);
	CHECK_FALSE(dxr_http_get_file_direct(moved, out.c_str(), 50868880));
	INFO(g_log);
	CHECK(g_log.find("HTTP 302") != std::string::npos);
	CHECK_FALSE(fs::exists(out));
	// The ordinary download still follows it.
	CHECK(dxr_http_get_file(moved, out.c_str(), 50868880, false));
	fs::remove(out);
}

TEST_CASE("vendor setup (Windows): the real file passes the real check (downloaded, never started)", "[.][vendor-live]")
{
	Read real = read();
	REQUIRE(real.ok);
	const fs::path base = fs::temp_directory_path() / ("dxr-live-" + std::to_string(GetCurrentProcessId()));
	const std::wstring base_w = base.wstring();
	dxr_vendor_hooks h{};
	h.present = [](void *) { return false; };
	h.base_dir = base_w.c_str();
	dxr_vendor_ops ops{};
	dxr_vendor_ops_win(&h, &ops);
	ops.is_elevated = [](void *) { return false; };
	ops.run = never_run;
	g_started = 0;
	g_log.clear();
	const int r = dxr_vendor_setup_run(&real.s, &ops);
	WARN(g_log);
	CHECK(r == DXR_GET_STILL_MISSING); // checked, "ended", and not there
	CHECK(g_started == 1);             // every check passed
	fs::remove_all(base);
}

#endif // _WIN32
